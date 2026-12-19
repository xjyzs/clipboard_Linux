#pragma once

#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <functional>
#include <mutex>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <thread>
#include <time.h>
#include <unistd.h>

namespace cb {
    class Clipboard {
    public:
        using ChangeCallback = std::function<void(const std::string &)>;

        Clipboard() = default;

        ~Clipboard() { stop(); }

        Clipboard(const Clipboard &) = delete;

        Clipboard &operator=(const Clipboard &) = delete;

        static bool bootstrap(int argc, char **argv) {
            if (argc > 0) self_argv0() = argv[0];
            if (argc >= 3 && std::strcmp(argv[1], "--wlclip-notify") == 0) {
                relay_stdin_to_socket(argv[2]);
                return true;
            }
            return false;
        }

        bool copy(const std::string &text) {
            if (text.empty()) return false;

            std::string prev_text;
            bool had_prev = false;
            {
                // 先记录目标文本，防止 wl-copy 触发 watch 后被当作外部变化重复上报
                std::lock_guard<std::mutex> lock(self_mutex_);
                prev_text = last_self_text_;
                had_prev = has_last_self_text_;
                last_self_text_ = text;
                has_last_self_text_ = true;
            }

            auto rollback = [&]() {
                std::lock_guard<std::mutex> lock(self_mutex_);
                if (last_self_text_ == text) {
                    last_self_text_ = std::move(prev_text);
                    has_last_self_text_ = had_prev;
                }
            };

            int pipefd[2];
            if (pipe(pipefd) != 0) {
                rollback();
                return false;
            }

            pid_t pid = fork();
            if (pid < 0) {
                close(pipefd[0]);
                close(pipefd[1]);
                rollback();
                return false;
            }
            if (pid == 0) {
                close(pipefd[1]);
                if (dup2(pipefd[0], STDIN_FILENO) < 0) _exit(127);
                close(pipefd[0]);
                execlp("wl-copy", "wl-copy", "--type", "text/plain", (char *) nullptr);
                _exit(127);
            }

            close(pipefd[0]);
            bool write_ok = write_all_ignoring_sigpipe(pipefd[1], text.data(), text.size());
            close(pipefd[1]);

            int status = 0;
            while (waitpid(pid, &status, 0) < 0) {
                if (errno != EINTR) {
                    rollback();
                    return false;
                }
            }
            bool ok = write_ok && WIFEXITED(status) && WEXITSTATUS(status) == 0;
            if (!ok) rollback();
            return ok;
        }

        bool matches_last_copied(const std::string &text) {
            std::lock_guard<std::mutex> lock(self_mutex_);
            return has_last_self_text_ && text == last_self_text_;
        }

        bool watch(ChangeCallback cb) {
            if (running_.exchange(true)) return true; // 已在监听

            std::string self_exe = resolve_self_exe();
            if (self_exe.empty()) {
                running_ = false;
                return false;
            }

            if (!setup_listener_socket()) {
                running_ = false;
                return false;
            }

            pid_t pid = fork();
            if (pid < 0) {
                running_ = false;
                cleanup_listener_socket();
                return false;
            }
            if (pid == 0) {
                close(listen_fd_);
                setpgid(0, 0);
                execlp("wl-paste", "wl-paste",
                       "--type", "text",
                       "--no-newline",
                       "--watch", self_exe.c_str(), "--wlclip-notify", sock_path_.c_str(),
                       (char *) nullptr);
                _exit(127); // exec 失败(例如没装 wl-clipboard)
            }
            paste_pid_ = pid;
            callback_ = std::move(cb);
            worker_ = std::thread([this] { reader_loop(); });
            return true;
        }

        void stop() {
            if (!running_.exchange(false)) return;
            if (worker_.joinable()) worker_.join();

            if (paste_pid_ > 0) {
                kill(-paste_pid_, SIGTERM);
                bool exited = false;
                for (int i = 0; i < 20; ++i) {
                    int status;
                    pid_t r = waitpid(paste_pid_, &status, WNOHANG);
                    if (r == paste_pid_ || (r < 0 && errno == ECHILD)) {
                        exited = true;
                        break;
                    }
                    usleep(50 * 1000);
                }
                if (!exited) {
                    kill(-paste_pid_, SIGKILL);
                    waitpid(paste_pid_, nullptr, 0);
                }
                paste_pid_ = -1;
            }
            cleanup_listener_socket();
        }

    private:
        static constexpr size_t kMaxClipboardSize = 16 * 1024 * 1024; // 16 MiB

        static std::string &self_argv0() {
            static std::string v;
            return v;
        }

        static std::string resolve_self_exe() {
            char buf[4096];
            ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
            if (n > 0) {
                buf[n] = '\0';
                return std::string(buf);
            }
            const std::string &a0 = self_argv0();
            if (!a0.empty()) {
                char resolved[4096];
                if (realpath(a0.c_str(), resolved)) {
                    return std::string(resolved);
                }
            }
            return {};
        }

        static bool fill_sockaddr(struct sockaddr_un &addr, const std::string &path) {
            if (path.empty() || path.size() >= sizeof(addr.sun_path)) return false;
            std::memset(&addr, 0, sizeof(addr));
            addr.sun_family = AF_UNIX;
            std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
            return true;
        }

        bool setup_listener_socket() {
            const char *runtime_dir = std::getenv("XDG_RUNTIME_DIR");
            std::string dir = (runtime_dir && runtime_dir[0] != '\0') ? runtime_dir : "/tmp";
            sock_path_ = dir + "/wlclip_" + std::to_string(getpid()) + ".sock";

            struct sockaddr_un addr{};
            if (!fill_sockaddr(addr, sock_path_)) {
                sock_path_.clear();
                return false;
            }

            unlink(sock_path_.c_str());
            int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
            if (fd < 0) {
                sock_path_.clear();
                return false;
            }
            if (bind(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0 ||
                chmod(sock_path_.c_str(), 0600) != 0 ||
                listen(fd, 16) != 0) {
                close(fd);
                unlink(sock_path_.c_str());
                sock_path_.clear();
                return false;
            }
            listen_fd_ = fd;
            return true;
        }

        void cleanup_listener_socket() {
            if (listen_fd_ >= 0) {
                close(listen_fd_);
                listen_fd_ = -1;
            }
            if (!sock_path_.empty()) {
                unlink(sock_path_.c_str());
                sock_path_.clear();
            }
        }

        static bool write_all_ignoring_sigpipe(int fd, const char *data, size_t size) {
            // 临时屏蔽当前线程的 SIGPIPE，避免 wl-copy 提前退出杀死主进程
            sigset_t sigpipe_mask;
            sigemptyset(&sigpipe_mask);
            sigaddset(&sigpipe_mask, SIGPIPE);
            sigset_t old_mask;
            bool masked = (pthread_sigmask(SIG_BLOCK, &sigpipe_mask, &old_mask) == 0);

            size_t off = 0;
            bool ok = true;
            while (off < size) {
                ssize_t w = write(fd, data + off, size - off);
                if (w > 0) {
                    off += static_cast<size_t>(w);
                } else if (w < 0 && errno == EINTR) {
                    continue;
                } else {
                    ok = false;
                    break;
                }
            }

            if (masked) {
                if (!sigismember(&old_mask, SIGPIPE)) {
                    struct timespec zero{0, 0};
                    while (sigtimedwait(&sigpipe_mask, nullptr, &zero) < 0 && errno == EINTR) {
                    }
                }
                pthread_sigmask(SIG_SETMASK, &old_mask, nullptr);
            }
            return ok;
        }

        static bool send_all(int fd, const void *buf, size_t len) {
            const char *p = static_cast<const char *>(buf);
            size_t off = 0;
            while (off < len) {
                ssize_t w = send(fd, p + off, len - off, MSG_NOSIGNAL);
                if (w > 0) {
                    off += static_cast<size_t>(w);
                } else if (w < 0 && errno == EINTR) {
                    continue;
                } else {
                    return false;
                }
            }
            return true;
        }

        static bool recv_exact(int fd, void *buf, size_t len) {
            char *p = static_cast<char *>(buf);
            size_t off = 0;
            while (off < len) {
                ssize_t r = recv(fd, p + off, len - off, 0);
                if (r > 0) {
                    off += static_cast<size_t>(r);
                } else if (r < 0 && errno == EINTR) {
                    continue;
                } else {
                    return false;
                }
            }
            return true;
        }

        static void relay_stdin_to_socket(const std::string &sock_path) {
            // 仅在剪贴板有正常数据时上报
            if (const char *state = std::getenv("CLIPBOARD_STATE")) {
                if (std::strcmp(state, "data") != 0) {
                    return;
                }
            }

            std::string data;
            char buf[8192];
            size_t n;
            while ((n = fread(buf, 1, sizeof(buf), stdin)) > 0) {
                if (data.size() + n > kMaxClipboardSize) {
                    return; // 超出上限，避免损坏内容或占用过多内存
                }
                data.append(buf, n);
            }
            if (data.empty()) return;

            struct sockaddr_un addr{};
            if (!fill_sockaddr(addr, sock_path)) return;

            int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
            if (fd < 0) return;
            if (connect(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
                close(fd);
                return;
            }

            uint64_t len = static_cast<uint64_t>(data.size());
            if (send_all(fd, &len, sizeof(len))) {
                send_all(fd, data.data(), data.size());
            }
            close(fd);
        }

        void handle_client(int client_fd) {
            uint64_t len = 0;
            if (!recv_exact(client_fd, &len, sizeof(len)) || len == 0 || len > kMaxClipboardSize) {
                close(client_fd);
                return;
            }

            std::string text(static_cast<size_t>(len), '\0');
            if (!recv_exact(client_fd, text.data(), static_cast<size_t>(len))) {
                close(client_fd);
                return;
            }
            close(client_fd);
            handle_change(text);
        }

        void reader_loop() {
            while (running_) {
                struct pollfd pfd{listen_fd_, POLLIN, 0};
                int pr = poll(&pfd, 1, 200);
                if (pr < 0) {
                    if (errno == EINTR) continue;
                    break;
                }
                if (pr == 0) continue;
                if (pfd.revents & (POLLERR | POLLNVAL)) break;

                if (pfd.revents & POLLIN) {
                    while (running_) {
                        int client_fd = accept4(listen_fd_, nullptr, nullptr, SOCK_CLOEXEC);
                        if (client_fd < 0) {
                            if (errno == EINTR) continue;
                            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                            break;
                        }
                        handle_client(client_fd);
                    }
                }
            }
        }

        void handle_change(const std::string &text) {
            {
                std::lock_guard<std::mutex> lock(self_mutex_);
                if (has_last_self_text_ && text == last_self_text_) {
                    return;
                }
                last_self_text_ = text;
                has_last_self_text_ = true;
            }
            if (callback_) callback_(text);
        }

        pid_t paste_pid_ = -1;
        int listen_fd_ = -1;
        std::string sock_path_;
        std::thread worker_;
        std::atomic<bool> running_{false};
        ChangeCallback callback_;

        std::mutex self_mutex_;
        std::string last_self_text_;
        bool has_last_self_text_ = false;
    };
}
