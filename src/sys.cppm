module;

#include <unistd.h>
#include <sys/wait.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <termios.h>
#include <errno.h>
#include <stdlib.h>
#include <cstring>
#include <csignal>

export module sys;

import std;

namespace {

volatile std::sig_atomic_t g_sigint_flag = 0;

extern "C" {
static void larness_sigint_handler(int /*signo*/) noexcept {
    g_sigint_flag = 1;
}
}

class UniqueFd {
public:
    UniqueFd() noexcept = default;
    explicit UniqueFd(int fd) noexcept : fd_(fd) {}

    UniqueFd(const UniqueFd&) = delete;
    UniqueFd& operator=(const UniqueFd&) = delete;

    ~UniqueFd() {
        reset();
    }

    [[nodiscard]] int get() const noexcept { return fd_; }
    [[nodiscard]] explicit operator bool() const noexcept { return fd_ >= 0; }

    int release() noexcept { return std::exchange(fd_, -1); }

    void reset(int new_fd = -1) noexcept {
        if (fd_ >= 0) {
            ::close(fd_);
        }
        fd_ = new_fd;
    }

private:
    int fd_ = -1;
};

template <typename Fn>
struct ScopeExit {
    Fn fn;
    ~ScopeExit() { fn(); }
};
template <typename Fn>
ScopeExit(Fn) -> ScopeExit<Fn>;

void set_cloexec(int fd) noexcept {
    if (fd >= 0) {
        int flags = ::fcntl(fd, F_GETFD);
        if (flags >= 0) {
            ::fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
        }
    }
}

bool set_nonblocking(int fd) noexcept {
    int flags = ::fcntl(fd, F_GETFL);
    if (flags < 0) {
        return false;
    }
    return ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

bool make_pipe(UniqueFd& read_end, UniqueFd& write_end) noexcept {
    int fds[2]{-1, -1};
    if (::pipe(fds) != 0) {
        return false;
    }
    read_end.reset(fds[0]);
    write_end.reset(fds[1]);
    return true;
}

bool make_cloexec_pipe(UniqueFd& read_end, UniqueFd& write_end) noexcept {
    if (!make_pipe(read_end, write_end)) {
        return false;
    }
    set_cloexec(read_end.get());
    set_cloexec(write_end.get());
    return true;
}

struct PreparedArgv {
    std::vector<std::string> storage;
    std::vector<char*> c_argv;
};

PreparedArgv prepare_argv(std::span<const std::string_view> argv) {
    PreparedArgv out;
    out.storage.reserve(argv.size());
    for (std::string_view arg : argv) {
        out.storage.emplace_back(arg);
    }
    out.c_argv.reserve(out.storage.size() + 1);
    for (std::string& arg : out.storage) {
        out.c_argv.push_back(arg.data());
    }
    out.c_argv.push_back(nullptr);
    return out;
}

int dup2_retry(int oldfd, int newfd) noexcept {
    int rc = -1;
    do {
        rc = ::dup2(oldfd, newfd);
    } while (rc < 0 && errno == EINTR);
    return rc;
}

pid_t waitpid_retry(pid_t pid, int* status, int options) noexcept {
    pid_t rc = -1;
    do {
        rc = ::waitpid(pid, status, options);
    } while (rc < 0 && errno == EINTR);
    return rc;
}

bool write_all(int fd, std::string_view data) noexcept {
    std::size_t off = 0;
    while (off < data.size()) {
        ssize_t n = ::write(fd, data.data() + off, data.size() - off);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (n == 0) {
            return false;
        }
        off += static_cast<std::size_t>(n);
    }
    return true;
}

template <typename T>
void write_pod_best_effort(int fd, const T& value) noexcept {
    const auto* ptr = reinterpret_cast<const char*>(&value);
    std::size_t off = 0;
    while (off < sizeof(T)) {
        ssize_t n = ::write(fd, ptr + off, sizeof(T) - off);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (n == 0) {
            break;
        }
        off += static_cast<std::size_t>(n);
    }
}

template <typename T>
bool read_pod_exact(int fd, T& out) noexcept {
    auto* ptr = reinterpret_cast<char*>(&out);
    std::size_t off = 0;
    while (off < sizeof(T)) {
        ssize_t n = ::read(fd, ptr + off, sizeof(T) - off);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (n == 0) {
            return false;
        }
        off += static_cast<std::size_t>(n);
    }
    return true;
}

int exit_code_from_status(int status) noexcept {
    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    }
    if (WIFSIGNALED(status)) {
        return 128 + WTERMSIG(status);
    }
    return -1;
}

void reset_sigint_default() noexcept {
    struct sigaction dfl{};
    dfl.sa_handler = SIG_DFL;
    ::sigemptyset(&dfl.sa_mask);
    dfl.sa_flags = 0;
    ::sigaction(SIGINT, &dfl, nullptr);
}

std::string_view trim_ascii(std::string_view sv) noexcept {
    constexpr std::string_view ws = " \t\r\n";
    const auto first = sv.find_first_not_of(ws);
    if (first == std::string_view::npos) {
        return {};
    }
    const auto last = sv.find_last_not_of(ws);
    return sv.substr(first, last - first + 1);
}

std::string to_lower_ascii(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (unsigned char ch : sv) {
        if (ch >= 'A' && ch <= 'Z') {
            out.push_back(static_cast<char>(ch - 'A' + 'a'));
        } else {
            out.push_back(static_cast<char>(ch));
        }
    }
    return out;
}

struct ChildExecError {
    int stage = 0; // 1 = chdir, 2 = execvp
    int err = 0;
};

template <typename DrainFn>
void terminate_child_and_drain(
    pid_t pid,
    bool own_pgrp,
    int pipe_fd,
    DrainFn& drain_pipe,
    int& status,
    bool& reaped) noexcept
{
    const pid_t target = own_pgrp ? -pid : pid;
    ::kill(target, SIGTERM);

    bool eof = false;
    for (int i = 0; i < 10 && !reaped; ++i) {
        struct pollfd pfd{pipe_fd, POLLIN, 0};
        ::poll(&pfd, 1, 20);
        drain_pipe(eof);
        if (::waitpid(pid, &status, WNOHANG) == pid) {
            reaped = true;
            drain_pipe(eof);
            return;
        }
    }

    if (!reaped) {
        ::kill(target, SIGKILL);
        if (waitpid_retry(pid, &status, 0) == pid) {
            reaped = true;
        }
        drain_pipe(eof);
    }
}

} // namespace

export namespace sys {

struct CmdResult {
    int exit_code = -1;
    std::string output;
    bool timed_out = false;
    bool interrupted = false;
};

enum class Approval { Once, Deny, AllowSession, DenySession };

void install_sigint_handler() {
    struct sigaction sa{};
    sa.sa_handler = larness_sigint_handler;
    ::sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0; // No SA_RESTART so poll/read interrupt cleanly with EINTR.
    ::sigaction(SIGINT, &sa, nullptr);
}

bool sigint_requested() {
    return g_sigint_flag != 0;
}

void clear_sigint() {
    g_sigint_flag = 0;
}

std::string get_env_or(std::string_view name, std::string_view fallback) {
    if (name.empty()) {
        return std::string{fallback};
    }
    std::string key{name};
    const char* val = ::getenv(key.c_str());
    if (val != nullptr && *val != '\0') {
        return std::string{val};
    }
    return std::string{fallback};
}

std::string home_dir()
    post(r: !r.empty())
{
    return get_env_or("HOME", "/tmp");
}

std::string uname_summary()
    post(r: !r.empty())
{
    struct utsname uts{};
    if (::uname(&uts) != 0) {
        return "unknown";
    }
    return std::format("{} {} {}", uts.sysname, uts.release, uts.machine);
}

std::expected<int, std::string> run_interactive(std::span<const std::string_view> argv) {
    if (argv.empty() || argv[0].empty()) {
        return std::unexpected("run_interactive: empty argv");
    }

    PreparedArgv pargv = prepare_argv(argv);

    UniqueFd err_r;
    UniqueFd err_w;
    if (!make_cloexec_pipe(err_r, err_w)) {
        return std::unexpected(std::format("pipe failed: {}", std::strerror(errno)));
    }

    // Ignore SIGINT in parent while interactive child owns the terminal.
    struct sigaction ign_sa{};
    struct sigaction old_sa{};
    ign_sa.sa_handler = SIG_IGN;
    ::sigemptyset(&ign_sa.sa_mask);
    const bool sig_saved = (::sigaction(SIGINT, &ign_sa, &old_sa) == 0);
    ScopeExit restore_sig{[&] {
        if (sig_saved) {
            ::sigaction(SIGINT, &old_sa, nullptr);
        }
    }};

    const pid_t pid = ::fork();
    if (pid < 0) {
        return std::unexpected(std::format("fork failed: {}", std::strerror(errno)));
    }

    if (pid == 0) {
        err_r.reset();
        reset_sigint_default();
        ::execvp(pargv.c_argv[0], pargv.c_argv.data());
        const int err = errno;
        write_pod_best_effort(err_w.get(), err);
        err_w.reset();
        ::_exit(127);
    }

    err_w.reset();
    int child_err = 0;
    const bool exec_failed = read_pod_exact(err_r.get(), child_err);
    err_r.reset();

    int status = 0;
    if (waitpid_retry(pid, &status, 0) < 0) {
        return std::unexpected(std::format("waitpid failed: {}", std::strerror(errno)));
    }

    if (exec_failed) {
        return std::unexpected(std::format("execvp({}) failed: {}", argv[0], std::strerror(child_err)));
    }
    return exit_code_from_status(status);
}

} // namespace sys

namespace {

std::expected<sys::CmdResult, std::string> run_captured_impl(
    std::span<const std::string_view> argv,
    std::string_view cwd,
    bool stream_to_tty,
    int idle_timeout_sec,
    std::size_t max_capture_bytes,
    bool inherit_tty_stdin,
    std::stop_token stoken)
{
    if (argv.empty() || argv[0].empty()) {
        return std::unexpected("run_captured: empty argv");
    }

    if (sys::sigint_requested() || stoken.stop_requested()) {
        return sys::CmdResult{.exit_code = -1, .output = {}, .timed_out = false, .interrupted = true};
    }

    PreparedArgv pargv = prepare_argv(argv);
    std::string cwd_str{cwd};

    UniqueFd out_r;
    UniqueFd out_w;
    if (!make_pipe(out_r, out_w)) {
        return std::unexpected(std::format("pipe failed: {}", std::strerror(errno)));
    }

    UniqueFd err_r;
    UniqueFd err_w;
    if (!make_cloexec_pipe(err_r, err_w)) {
        return std::unexpected(std::format("pipe failed: {}", std::strerror(errno)));
    }

    const bool own_pgrp = !inherit_tty_stdin;
    const pid_t pid = ::fork();
    if (pid < 0) {
        return std::unexpected(std::format("fork failed: {}", std::strerror(errno)));
    }

    if (pid == 0) {
        out_r.reset();
        err_r.reset();
        reset_sigint_default();

        if (own_pgrp) {
            ::setpgid(0, 0);
        }

        if (inherit_tty_stdin) {
            int tty_fd = ::open("/dev/tty", O_RDONLY);
            if (tty_fd >= 0) {
                dup2_retry(tty_fd, STDIN_FILENO);
                if (tty_fd != STDIN_FILENO) {
                    ::close(tty_fd);
                }
            }
        } else {
            int null_fd = ::open("/dev/null", O_RDONLY);
            if (null_fd >= 0) {
                dup2_retry(null_fd, STDIN_FILENO);
                if (null_fd != STDIN_FILENO) {
                    ::close(null_fd);
                }
            }
        }

        dup2_retry(out_w.get(), STDOUT_FILENO);
        dup2_retry(out_w.get(), STDERR_FILENO);
        if (out_w.get() != STDOUT_FILENO && out_w.get() != STDERR_FILENO) {
            out_w.reset();
        } else {
            out_w.release();
        }

        if (!cwd_str.empty() && ::chdir(cwd_str.c_str()) != 0) {
            write_pod_best_effort(err_w.get(), ChildExecError{1, errno});
            err_w.reset();
            ::_exit(126);
        }

        ::execvp(pargv.c_argv[0], pargv.c_argv.data());
        write_pod_best_effort(err_w.get(), ChildExecError{2, errno});
        err_w.reset();
        ::_exit(127);
    }

    if (own_pgrp) {
        ::setpgid(pid, pid);
    }
    out_w.reset();
    err_w.reset();
    set_cloexec(out_r.get());

    ChildExecError child_err{};
    const bool child_failed = read_pod_exact(err_r.get(), child_err);
    err_r.reset();

    if (child_failed) {
        out_r.reset();
        int status = 0;
        waitpid_retry(pid, &status, 0);
        if (child_err.stage == 1) {
            return std::unexpected(std::format("chdir({}) failed: {}", cwd_str, std::strerror(child_err.err)));
        }
        return std::unexpected(std::format("execvp({}) failed: {}", argv[0], std::strerror(child_err.err)));
    }

    set_nonblocking(out_r.get());

    const std::size_t cap = std::max<std::size_t>(max_capture_bytes, std::size_t{65536});
    sys::CmdResult res{};
    bool tty_ok = stream_to_tty;

    auto drain_pipe = [&](bool& eof) -> bool {
        char buf[8192];
        bool got_bytes = false;
        for (;;) {
            const ssize_t n = ::read(out_r.get(), buf, sizeof(buf));
            if (n > 0) {
                got_bytes = true;
                const auto chunk_len = static_cast<std::size_t>(n);
                const std::string_view chunk{buf, chunk_len};
                if (tty_ok && !write_all(STDOUT_FILENO, chunk)) {
                    tty_ok = false;
                }
                res.output.append(chunk);
                if (res.output.size() > cap * 2) {
                    res.output.erase(0, res.output.size() - cap);
                }
            } else if (n == 0) {
                eof = true;
                break;
            } else {
                if (errno == EINTR) {
                    continue;
                }
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    break;
                }
                eof = true;
                break;
            }
        }
        return got_bytes;
    };

    auto last_activity = std::chrono::steady_clock::now();
    bool eof = false;
    bool reaped = false;
    int status = 0;

    while (!eof) {
        if (sys::sigint_requested() || stoken.stop_requested()) {
            res.interrupted = true;
            terminate_child_and_drain(pid, own_pgrp, out_r.get(), drain_pipe, status, reaped);
            break;
        }
        if (idle_timeout_sec > 0 &&
            std::chrono::steady_clock::now() - last_activity >= std::chrono::seconds{idle_timeout_sec}) {
            res.timed_out = true;
            terminate_child_and_drain(pid, own_pgrp, out_r.get(), drain_pipe, status, reaped);
            break;
        }

        struct pollfd pfd{out_r.get(), POLLIN, 0};
        const int pr = ::poll(&pfd, 1, 200);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            const int poll_err = errno;
            terminate_child_and_drain(pid, own_pgrp, out_r.get(), drain_pipe, status, reaped);
            return std::unexpected(std::format("poll failed: {}", std::strerror(poll_err)));
        }

        if (pr > 0 && (pfd.revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) != 0) {
            if (drain_pipe(eof)) {
                last_activity = std::chrono::steady_clock::now();
            }
            if (!eof && (pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) != 0) {
                if (::waitpid(pid, &status, WNOHANG) == pid) {
                    reaped = true;
                    drain_pipe(eof);
                    break;
                }
            }
        } else if (::waitpid(pid, &status, WNOHANG) == pid) {
            reaped = true;
            drain_pipe(eof);
            break;
        }
    }

    out_r.reset();

    if (!reaped && waitpid_retry(pid, &status, 0) == pid) {
        reaped = true;
    }
    if (reaped) {
        res.exit_code = exit_code_from_status(status);
    }
    if (res.output.size() > cap) {
        res.output.erase(0, res.output.size() - cap);
    }

    return res;
}

} // namespace

export namespace sys {

std::expected<CmdResult, std::string> run_captured(
    std::span<const std::string_view> argv,
    std::string_view cwd,
    bool stream_to_tty,
    int idle_timeout_sec,
    std::size_t max_capture_bytes,
    std::stop_token stoken = {})
    pre(idle_timeout_sec >= 0)
{
    return run_captured_impl(
        argv, cwd, stream_to_tty, idle_timeout_sec, max_capture_bytes, false, std::move(stoken));
}

std::expected<CmdResult, std::string> run_shell_captured(
    std::string_view cmd,
    std::string_view cwd,
    bool stream_to_tty,
    int idle_timeout_sec,
    std::size_t max_capture_bytes,
    bool inherit_tty_stdin = false,
    std::stop_token stoken = {})
    pre(idle_timeout_sec >= 0)
{
    if (cmd.empty()) {
        return std::unexpected("run_shell_captured: empty command");
    }
    const std::array<std::string_view, 3> argv{"/bin/sh", "-c", cmd};
    return run_captured_impl(
        argv, cwd, stream_to_tty, idle_timeout_sec, max_capture_bytes, inherit_tty_stdin, std::move(stoken));
}

std::expected<Approval, std::string> prompt_tty_approval(std::string_view cmd, bool allow_session_cache) {
    UniqueFd tty{::open("/dev/tty", O_RDWR)};
    if (!tty) {
        return std::unexpected(std::format("unable to open /dev/tty: {}", std::strerror(errno)));
    }
    set_cloexec(tty.get());
    ::tcflush(tty.get(), TCIFLUSH);

    std::string box = "\n┌─ Command Approval ───────────────────────────────────\n│ ";
    for (char ch : cmd) {
        box.push_back(ch);
        if (ch == '\n') {
            box += "│ ";
        }
    }
    box.push_back('\n');
    if (allow_session_cache) {
        box += "└─ [y]es / [n]o / [a]llow session / [d]isallow session: ";
    } else {
        box += "│ (sudo/destructive cmds always prompt)\n";
        box += "└─ [y]es / [n]o / [d]isallow session: ";
    }

    if (!write_all(tty.get(), box)) {
        return std::unexpected(std::format("write /dev/tty failed: {}", std::strerror(errno)));
    }

    for (;;) {
        std::string line;
        char ch = '\0';
        for (;;) {
            const ssize_t n = ::read(tty.get(), &ch, 1);
            if (n < 0) {
                if (errno == EINTR) {
                    if (sigint_requested()) {
                        write_all(tty.get(), "\n");
                        return Approval::Deny;
                    }
                    continue;
                }
                return std::unexpected(std::format("read /dev/tty failed: {}", std::strerror(errno)));
            }
            if (n == 0) {
                if (line.empty()) {
                    return Approval::Deny;
                }
                break;
            }
            if (ch == '\n') {
                break;
            }
            line.push_back(ch);
        }

        const std::string choice = to_lower_ascii(trim_ascii(line));
        if (choice.empty() || choice == "n" || choice == "no") {
            return Approval::Deny;
        }
        if (choice == "y" || choice == "yes") {
            return Approval::Once;
        }
        if (choice == "d" || choice == "deny" || choice == "disallow") {
            return Approval::DenySession;
        }
        if (choice == "a" || choice == "allow") {
            if (allow_session_cache) {
                return Approval::AllowSession;
            }
            write_all(tty.get(), "  Session allow disabled for sudo/destructive cmds. Choice [y/n/d]: ");
            continue;
        }

        write_all(
            tty.get(),
            allow_session_cache
                ? "  Invalid choice. Enter [y]es, [n]o, [a]llow session, or [d]isallow session: "
                : "  Invalid choice. Enter [y]es, [n]o, or [d]isallow session: ");
    }
}

std::expected<std::string, std::string> open_editor_for_prompt(const int turn_num, std::string_view status_hint)
    pre(turn_num >= 0)
{
    std::string tmpl = "/tmp/larness_prompt_XXXXXX.md";
    UniqueFd fd{::mkstemps(tmpl.data(), 3)};
    if (!fd) {
        return std::unexpected(std::format("mkstemps failed: {}", std::strerror(errno)));
    }

    ScopeExit unlink_guard{[&] {
        ::unlink(tmpl.c_str());
    }};

    std::string initial = "\n";
    initial += std::format("# larness turn {} — write prompt above, save & quit (:wq).\n", turn_num);
    if (!status_hint.empty()) {
        initial += "# ";
        for (std::size_t i = 0; i < status_hint.size(); ++i) {
            const char ch = status_hint[i];
            initial.push_back(ch);
            if (ch == '\n' && i + 1 < status_hint.size()) {
                initial += "# ";
            }
        }
        if (status_hint.back() != '\n') {
            initial.push_back('\n');
        }
    }
    initial += "# Lines starting with '#' are ignored.\n";

    if (!write_all(fd.get(), initial)) {
        return std::unexpected(std::format("write temp prompt failed: {}", std::strerror(errno)));
    }
    fd.reset();

    std::expected<int, std::string> ed_res = std::unexpected(std::string{"no editor found"});
    const std::string editor = get_env_or("EDITOR", "");
    std::vector<std::string_view> argv;
    std::string_view sv{editor};
    std::size_t pos = 0;
    while (pos < sv.size()) {
        const auto start = sv.find_first_not_of(" \t\r\n", pos);
        if (start == std::string_view::npos) {
            break;
        }
        const auto end = sv.find_first_of(" \t\r\n", start);
        argv.push_back(sv.substr(start, end == std::string_view::npos ? sv.size() - start : end - start));
        pos = end;
    }

    if (!argv.empty()) {
        argv.push_back(tmpl);
        ed_res = run_interactive(argv);
    } else {
        const std::array<std::string_view, 2> nvim_argv{"nvim", tmpl};
        ed_res = run_interactive(nvim_argv);
        if (!ed_res) {
            const std::array<std::string_view, 2> vi_argv{"vi", tmpl};
            ed_res = run_interactive(vi_argv);
        }
    }

    if (!ed_res) {
        return std::unexpected(std::move(ed_res.error()));
    }
    if (*ed_res != 0) {
        return std::unexpected(std::format("editor exited with status {}", *ed_res));
    }

    UniqueFd rfd{::open(tmpl.c_str(), O_RDONLY)};
    if (!rfd) {
        return std::unexpected(std::format("open({}) failed: {}", tmpl, std::strerror(errno)));
    }

    std::string raw;
    char buf[4096];
    for (;;) {
        const ssize_t n = ::read(rfd.get(), buf, sizeof(buf));
        if (n > 0) {
            raw.append(buf, static_cast<std::size_t>(n));
        } else if (n == 0) {
            break;
        } else if (errno != EINTR) {
            return std::unexpected(std::format("read({}) failed: {}", tmpl, std::strerror(errno)));
        }
    }

    std::string filtered;
    filtered.reserve(raw.size());
    std::string_view raw_sv{raw};
    std::size_t raw_pos = 0;
    while (raw_pos < raw_sv.size()) {
        const auto nl = raw_sv.find('\n', raw_pos);
        const std::string_view line =
            (nl == std::string_view::npos) ? raw_sv.substr(raw_pos) : raw_sv.substr(raw_pos, nl - raw_pos);
        const std::string_view trimmed = trim_ascii(line);
        if (!trimmed.starts_with('#')) {
            filtered.append(line);
            if (nl != std::string_view::npos) {
                filtered.push_back('\n');
            }
        }
        if (nl == std::string_view::npos) {
            break;
        }
        raw_pos = nl + 1;
    }

    return std::string{trim_ascii(filtered)};
}

} // namespace sys
