module;

#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>

export module tui;

import std;

namespace {

bool env_nonempty(const char* name) noexcept {
    const char* val = std::getenv(name);
    return val != nullptr && val[0] != '\0';
}

bool color_allowed_for_fd(int fd) noexcept {
    if (::isatty(fd) != 1) {
        return false;
    }
    if (env_nonempty("NO_COLOR")) {
        return false;
    }
    if (const char* term = std::getenv("TERM"); term != nullptr && std::string_view(term) == "dumb") {
        return false;
    }
    return true;
}

void write_all(int fd, std::string_view data) noexcept {
    while (!data.empty()) {
        const ssize_t n = ::write(fd, data.data(), data.size());
        if (n > 0) {
            data.remove_prefix(static_cast<std::size_t>(n));
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        break;
    }
}

class UniqueFd {
public:
    UniqueFd() noexcept = default;
    explicit UniqueFd(int fd) noexcept : fd_(fd) {}
    UniqueFd(const UniqueFd&) = delete;
    UniqueFd& operator=(const UniqueFd&) = delete;
    ~UniqueFd() { reset(); }

    [[nodiscard]] int get() const noexcept { return fd_; }
    [[nodiscard]] explicit operator bool() const noexcept { return fd_ >= 0; }

    void reset(int new_fd = -1) noexcept {
        if (fd_ >= 0) {
            ::close(fd_);
        }
        fd_ = new_fd;
    }

private:
    int fd_ = -1;
};

class TermiosGuard {
public:
    TermiosGuard(int fd, const struct termios& orig) noexcept
        : fd_(fd), orig_(orig), active_(true) {}
    TermiosGuard(const TermiosGuard&) = delete;
    TermiosGuard& operator=(const TermiosGuard&) = delete;
    ~TermiosGuard() {
        if (active_ && fd_ >= 0) {
            ::tcsetattr(fd_, TCSANOW, &orig_);
        }
    }

private:
    int fd_ = -1;
    struct termios orig_{};
    bool active_ = false;
};

// Decode one UTF-8 code point safely; advances pos by at least 1.
char32_t utf8_next_cp(std::string_view sv, std::size_t& pos) noexcept {
    if (pos >= sv.size()) {
        return 0;
    }
    const auto b0 = static_cast<unsigned char>(sv[pos]);
    if (b0 < 0x80) {
        ++pos;
        return static_cast<char32_t>(b0);
    }
    std::size_t len = 0;
    char32_t cp = 0;
    char32_t min_cp = 0;
    if ((b0 & 0xE0u) == 0xC0u) {
        len = 2;
        cp = b0 & 0x1Fu;
        min_cp = 0x80;
    } else if ((b0 & 0xF0u) == 0xE0u) {
        len = 3;
        cp = b0 & 0x0Fu;
        min_cp = 0x800;
    } else if ((b0 & 0xF8u) == 0xF0u) {
        len = 4;
        cp = b0 & 0x07u;
        min_cp = 0x10000;
    } else {
        ++pos;
        return 0xFFFD;
    }
    if (pos + len > sv.size()) {
        ++pos;
        return 0xFFFD;
    }
    for (std::size_t i = 1; i < len; ++i) {
        const auto bi = static_cast<unsigned char>(sv[pos + i]);
        if ((bi & 0xC0u) != 0x80u) {
            ++pos;
            return 0xFFFD;
        }
        cp = (cp << 6) | (bi & 0x3Fu);
    }
    pos += len;
    if (cp < min_cp || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
        return 0xFFFD;
    }
    return cp;
}

int cp_display_width(char32_t cp) noexcept {
    if (cp < 0x20 || (cp >= 0x7F && cp < 0xA0)) {
        return 0;
    }
    if ((cp >= 0x0300 && cp <= 0x036F) ||
        (cp >= 0x1AB0 && cp <= 0x1AFF) ||
        (cp >= 0x1DC0 && cp <= 0x1DFF) ||
        (cp >= 0x200B && cp <= 0x200D) ||
        (cp >= 0x20D0 && cp <= 0x20FF) ||
        (cp >= 0xFE00 && cp <= 0xFE0F) ||
        (cp >= 0xFE20 && cp <= 0xFE2F) ||
        cp == 0xFEFF ||
        (cp >= 0xE0100 && cp <= 0xE01EF)) {
        return 0;
    }
    if ((cp >= 0x1100 && cp <= 0x115F) ||
        cp == 0x2329 || cp == 0x232A ||
        (cp >= 0x2E80 && cp <= 0x303E) ||
        (cp >= 0x3040 && cp <= 0xA4CF) ||
        (cp >= 0xAC00 && cp <= 0xD7A3) ||
        (cp >= 0xF900 && cp <= 0xFAFF) ||
        (cp >= 0xFE10 && cp <= 0xFE19) ||
        (cp >= 0xFE30 && cp <= 0xFE6F) ||
        (cp >= 0xFF00 && cp <= 0xFF60) ||
        (cp >= 0xFFE0 && cp <= 0xFFE6) ||
        (cp >= 0x1F300 && cp <= 0x1FAFF) ||
        (cp >= 0x20000 && cp <= 0x3FFFD)) {
        return 2;
    }
    return 1;
}

std::size_t display_width(std::string_view sv) noexcept {
    std::size_t w = 0;
    std::size_t i = 0;
    while (i < sv.size()) {
        if (sv[i] == '\033' && i + 1 < sv.size() && sv[i + 1] == '[') {
            i += 2;
            while (i < sv.size() && (static_cast<unsigned char>(sv[i]) < 0x40 ||
                                     static_cast<unsigned char>(sv[i]) > 0x7E)) {
                ++i;
            }
            if (i < sv.size()) {
                ++i;
            }
            continue;
        }
        const char32_t cp = utf8_next_cp(sv, i);
        w += static_cast<std::size_t>(cp_display_width(cp));
    }
    return w;
}

std::string truncate_display(std::string_view sv, std::size_t max_cols) {
    if (display_width(sv) <= max_cols) {
        return std::string(sv);
    }
    if (max_cols == 0) {
        return {};
    }
    if (max_cols == 1) {
        return "…";
    }
    const std::size_t budget = max_cols - 1;
    std::size_t w = 0;
    std::size_t i = 0;
    std::size_t cut = 0;
    while (i < sv.size()) {
        const std::size_t prev = i;
        const char32_t cp = utf8_next_cp(sv, i);
        const std::size_t cw = static_cast<std::size_t>(cp_display_width(cp));
        if (w + cw > budget) {
            break;
        }
        w += cw;
        cut = i;
        if (prev == i) {
            break;
        }
    }
    std::string out(sv.substr(0, cut));
    out += "…";
    return out;
}

std::string shorten_cwd(std::string_view cwd, std::size_t max_cols) {
    std::string s;
    if (const char* home = std::getenv("HOME"); home != nullptr && home[0] != '\0') {
        const std::string_view hv(home);
        if (cwd == hv) {
            s = "~";
        } else if (cwd.size() > hv.size() && cwd.starts_with(hv) && cwd[hv.size()] == '/') {
            s = "~";
            s.append(cwd.substr(hv.size()));
        } else {
            s = std::string(cwd);
        }
    } else {
        s = std::string(cwd);
    }
    if (display_width(s) <= max_cols || max_cols < 5) {
        return truncate_display(s, max_cols);
    }
    // Keep tail path components after ".../"
    const std::size_t budget = max_cols - 3; // "..."
    std::size_t i = s.size();
    std::size_t kept_w = 0;
    std::size_t last_slash = s.size();
    while (i > 0) {
        std::size_t cp_start = i - 1;
        while (cp_start > 0 && (static_cast<unsigned char>(s[cp_start]) & 0xC0u) == 0x80u) {
            --cp_start;
        }
        std::size_t tmp = cp_start;
        const char32_t cp = utf8_next_cp(s, tmp);
        const std::size_t cw = static_cast<std::size_t>(cp_display_width(cp));
        if (kept_w + cw > budget) {
            break;
        }
        kept_w += cw;
        i = cp_start;
        if (s[cp_start] == '/') {
            last_slash = cp_start;
        }
    }
    const std::size_t tail_pos = (last_slash < s.size() && last_slash >= i) ? last_slash : i;
    return std::string("...") + s.substr(tail_pos);
}

std::string repeat_str(std::string_view unit, std::size_t count) {
    std::string out;
    out.reserve(unit.size() * count);
    for (std::size_t i = 0; i < count; ++i) {
        out.append(unit);
    }
    return out;
}

std::string make_indent(std::size_t depth, bool color) {
    if (depth == 0) {
        return {};
    }
    std::string out;
    if (color) {
        out.append("\033[2m");
    }
    for (std::size_t i = 0; i < depth; ++i) {
        out.append("│ ");
    }
    if (color) {
        out.append("\033[0m");
    }
    return out;
}

std::string collapse_ws(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    bool prev_space = false;
    for (char c : sv) {
        if (c == '\r' || c == '\n' || c == '\t' || c == ' ') {
            if (!out.empty() && !prev_space) {
                out.push_back(' ');
            }
            prev_space = true;
        } else {
            out.push_back(c);
            prev_space = false;
        }
    }
    while (!out.empty() && out.back() == ' ') {
        out.pop_back();
    }
    return out;
}

std::string_view trim_sv(std::string_view sv) noexcept {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' ||
                           sv.front() == '\r' || sv.front() == '\n')) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' ||
                           sv.back() == '\r' || sv.back() == '\n')) {
        sv.remove_suffix(1);
    }
    return sv;
}

bool starts_with_ci(std::string_view text, std::string_view prefix) noexcept {
    if (text.size() < prefix.size()) {
        return false;
    }
    for (std::size_t i = 0; i < prefix.size(); ++i) {
        const auto a = static_cast<unsigned char>(text[i]);
        const auto b = static_cast<unsigned char>(prefix[i]);
        if (std::tolower(a) != std::tolower(b)) {
            return false;
        }
    }
    return true;
}

std::vector<std::string_view> split_lines(std::string_view text) {
    std::vector<std::string_view> lines;
    std::size_t pos = 0;
    while (pos <= text.size()) {
        const std::size_t nl = text.find('\n', pos);
        if (nl == std::string_view::npos) {
            std::string_view line = text.substr(pos);
            if (!line.empty() && line.back() == '\r') {
                line.remove_suffix(1);
            }
            lines.push_back(line);
            break;
        }
        std::string_view line = text.substr(pos, nl - pos);
        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1);
        }
        lines.push_back(line);
        pos = nl + 1;
        if (pos == text.size()) {
            break;
        }
    }
    return lines;
}

std::string format_ctx_bar(
    std::uint32_t kv_used,
    std::uint32_t n_ctx,
    std::size_t cells,
    bool color
) {
    const std::uint64_t pct = (n_ctx > 0)
        ? std::min<std::uint64_t>(100, (static_cast<std::uint64_t>(kv_used) * 100ULL) / n_ctx)
        : 0ULL;
    const std::size_t filled = std::min(
        cells,
        static_cast<std::size_t>((pct * cells + 50ULL) / 100ULL)
    );
    const std::string bar = repeat_str("█", filled) + repeat_str("░", cells - filled);
    if (!color) {
        return std::format("[{}] {}%", bar, pct);
    }
    const std::string_view tone = (pct >= 85) ? "\033[31m"
                                : (pct >= 60) ? "\033[33m"
                                              : "\033[32m";
    return std::format("[{}{}\033[0m] {}%", tone, bar, pct);
}

void wrap_line(
    std::string_view line,
    std::size_t max_cols,
    std::vector<std::string_view>& out
) {
    if (line.empty()) {
        out.push_back({});
        return;
    }
    std::size_t start = 0;
    while (start < line.size()) {
        std::size_t i = start;
        std::size_t w = 0;
        std::size_t last_space_end = std::string_view::npos;
        std::size_t last_fit = start;
        bool exceeded = false;
        while (i < line.size()) {
            const std::size_t cp_start = i;
            const char32_t cp = utf8_next_cp(line, i);
            const std::size_t cw = static_cast<std::size_t>(cp_display_width(cp));
            if (w + cw > max_cols) {
                exceeded = true;
                break;
            }
            w += cw;
            last_fit = i;
            if (cp == U' ' || cp == U'\t') {
                last_space_end = cp_start;
            }
        }
        if (!exceeded) {
            out.push_back(line.substr(start));
            break;
        }
        if (last_space_end != std::string_view::npos && last_space_end > start) {
            out.push_back(line.substr(start, last_space_end - start));
            start = last_space_end + 1;
            while (start < line.size() && line[start] == ' ') {
                ++start;
            }
        } else {
            if (last_fit == start) {
                std::size_t tmp = start;
                (void)utf8_next_cp(line, tmp);
                last_fit = tmp;
            }
            out.push_back(line.substr(start, last_fit - start));
            start = last_fit;
        }
    }
}

} // namespace

export namespace tui {

enum class Action { OpenEditor, Undo, MarkGood, Reset, ToggleThink, Status, Help, Quit };

struct TermInfo {
    int cols = 80;
    int rows = 24;
    bool is_tty = false;
    bool color = false;
};

[[nodiscard]] TermInfo query_term() {
    TermInfo info{};
    struct winsize ws{};
    if (::ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0) {
        if (ws.ws_col > 0) {
            info.cols = static_cast<int>(ws.ws_col);
        }
        if (ws.ws_row > 0) {
            info.rows = static_cast<int>(ws.ws_row);
        }
    }
    const bool in_tty = (::isatty(STDIN_FILENO) == 1);
    const bool out_tty = (::isatty(STDOUT_FILENO) == 1);
    info.is_tty = in_tty && out_tty;
    info.color = info.is_tty && !env_nonempty("NO_COLOR") &&
                 !(std::getenv("TERM") != nullptr && std::string_view(std::getenv("TERM")) == "dumb");
    return info;
}

class Spinner {
public:
    explicit Spinner(std::string label)
        : label_(std::move(label)), color_(query_term().color) {
        if (!color_) {
            if (!label_.empty()) {
                write_all(STDERR_FILENO, std::format("... {}\n", label_));
            }
            return;
        }
        thread_ = std::jthread([this](std::stop_token st) { run(st); });
    }

    Spinner(const Spinner&) = delete;
    Spinner& operator=(const Spinner&) = delete;
    Spinner(Spinner&&) = delete;
    Spinner& operator=(Spinner&&) = delete;

    ~Spinner() {
        stop();
    }

    void update(std::string label) {
        std::lock_guard lk(mu_);
        label_ = std::move(label);
        if (stopped_) {
            return;
        }
        if (!color_) {
            if (!label_.empty()) {
                write_all(STDERR_FILENO, std::format("... {}\n", label_));
            }
            return;
        }
        dirty_ = true;
        cv_.notify_all();
    }

    void stop(std::string_view final_line = {}) {
        {
            std::lock_guard lk(mu_);
            if (stopped_) {
                return;
            }
            stopped_ = true;
        }
        cv_.notify_all();
        if (thread_.joinable()) {
            thread_.request_stop();
            thread_.join();
        }
        if (color_) {
            if (final_line.empty()) {
                write_all(STDERR_FILENO, "\r\033[2K");
            } else {
                write_all(STDERR_FILENO, std::format("\r\033[2K{}\n", final_line));
            }
        } else if (!final_line.empty()) {
            write_all(STDERR_FILENO, std::format("{}\n", final_line));
        }
    }

private:
    void run(std::stop_token st) {
        static constexpr std::array<std::string_view, 10> frames{
            "⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏"
        };
        std::size_t idx = 0;
        std::unique_lock lk(mu_);
        while (!st.stop_requested() && !stopped_) {
            dirty_ = false;
            const std::string frame_line = std::format(
                "\r\033[2K  \033[36m{}\033[0m \033[2m{}\033[0m",
                frames[idx % frames.size()],
                label_
            );
            ++idx;
            write_all(STDERR_FILENO, frame_line);
            cv_.wait_for(lk, st, std::chrono::milliseconds{80}, [this] {
                return stopped_ || dirty_;
            });
        }
    }

    std::mutex mu_;
    std::condition_variable_any cv_;
    std::string label_;
    bool color_ = false;
    bool stopped_ = false;
    bool dirty_ = false;
    std::jthread thread_;
};

void print_banner(
    std::string_view model_name,
    std::string_view model_size,
    std::string_view distro,
    std::string_view pkg_mgr,
    std::string_view nvim_short,
    std::string_view cwd,
    std::uint32_t kv_used,
    std::uint32_t n_ctx,
    std::size_t mem_runs,
    std::optional<std::uint64_t> last_undo
) {
    const TermInfo term = query_term();
    const std::size_t cols = static_cast<std::size_t>(std::max(term.cols, 24));
    const std::size_t min_w = std::min<std::size_t>(cols, 56);
    const std::size_t bar_w = std::clamp(cols, min_w, std::size_t{88});

    std::string title = std::string(model_name);
    if (!model_size.empty()) {
        title.append(std::format(" ({})", model_size));
    }
    const std::string plain_top = std::format("╭─ larness · {} ", title);
    const std::size_t top_w = display_width(plain_top);
    const std::size_t fill_top = (bar_w > top_w + 1) ? (bar_w - top_w) : 3;

    // Build environment line
    std::string env_prefix;
    auto append_part = [&](std::string_view part) {
        if (part.empty()) {
            return;
        }
        if (!env_prefix.empty()) {
            env_prefix.append(" · ");
        }
        env_prefix.append(part);
    };
    append_part(distro);
    append_part(pkg_mgr);
    append_part(nvim_short);

    const std::size_t prefix_w = display_width(env_prefix) + (env_prefix.empty() ? 2 : 5);
    const std::size_t cwd_budget = (bar_w > prefix_w + 8) ? (bar_w - prefix_w) : 20;
    const std::string short_dir = cwd.empty() ? std::string{} : shorten_cwd(cwd, cwd_budget);
    append_part(short_dir);

    const std::string ctx_bar = format_ctx_bar(kv_used, n_ctx, 8, term.color);
    const std::string runs_word = (mem_runs == 1) ? "run" : "runs";
    const std::string undo_str = last_undo
        ? std::format("turn {}", *last_undo)
        : std::string("none");

    if (term.color) {
        std::println(
            std::cout,
            "\033[2;36m╭─\033[0m \033[1;36mlarness\033[0m \033[2m·\033[0m \033[1m{}\033[0m{} \033[2;36m{}\033[0m",
            model_name,
            model_size.empty() ? std::string{} : std::format(" \033[2m({})\033[0m", model_size),
            repeat_str("─", fill_top)
        );
        std::println(
            std::cout,
            "\033[2;36m│\033[0m \033[2m{}\033[0m",
            env_prefix
        );
        std::println(
            std::cout,
            "\033[2;36m│\033[0m \033[2mctx\033[0m {} \033[2m· mem {} {} · undo {}\033[0m",
            ctx_bar, mem_runs, runs_word, undo_str
        );
        std::println(
            std::cout,
            "\033[2;36m╰{}\033[0m",
            repeat_str("─", bar_w > 1 ? bar_w - 1 : 20)
        );
    } else {
        std::println(std::cout, "{}{}", plain_top, repeat_str("─", fill_top));
        std::println(std::cout, "│ {}", env_prefix);
        std::println(std::cout, "│ ctx {} · mem {} {} · undo {}", ctx_bar, mem_runs, runs_word, undo_str);
        std::println(std::cout, "╰{}", repeat_str("─", bar_w > 1 ? bar_w - 1 : 20));
    }
}

void print_user_prompt(std::string_view prompt) {
    const TermInfo term = query_term();
    const std::size_t wrap_w = (term.cols > 12) ? static_cast<std::size_t>(term.cols - 4) : 40;
    const std::vector<std::string_view> raw_lines = split_lines(prompt);
    std::println(std::cout, "");
    for (std::string_view raw : raw_lines) {
        std::vector<std::string_view> wrapped;
        wrap_line(raw, wrap_w, wrapped);
        for (std::string_view seg : wrapped) {
            if (term.color) {
                std::println(std::cout, "\033[1;34m┃\033[0m {}", seg);
            } else {
                std::println(std::cout, "┃ {}", seg);
            }
        }
    }
}

void print_tool_call(
    std::string_view name,
    std::string_view arg_summary,
    bool ok,
    std::string_view result_summary,
    std::size_t indent_depth = 0
) {
    const TermInfo term = query_term();
    const std::string indent = make_indent(indent_depth, term.color);
    const std::string args_clean = collapse_ws(arg_summary);
    const std::string res_clean = collapse_ws(result_summary);

    const std::size_t cols = static_cast<std::size_t>(std::max(term.cols, 40));
    const std::size_t prefix_w = indent_depth * 2 + 4 + display_width(name) + 6;
    const std::size_t rem = (cols > prefix_w) ? (cols - prefix_w) : 24;
    const std::string args_fit = truncate_display(args_clean, std::max<std::size_t>(rem / 2, 16));
    const std::string res_fit = truncate_display(res_clean, std::max<std::size_t>(rem / 2, 16));

    if (term.color) {
        std::print(std::cout, "{}\033[36m⚙ {}\033[0m", indent, name);
        if (!args_fit.empty()) {
            std::print(std::cout, "  \033[2m{}\033[0m", args_fit);
        }
        std::print(std::cout, "  {}", ok ? "\033[32m✓\033[0m" : "\033[31m✗\033[0m");
        if (!res_fit.empty()) {
            std::print(std::cout, " {}{}\033[0m", ok ? "\033[2m" : "\033[31m", res_fit);
        }
        std::println(std::cout, "");
    } else {
        std::print(std::cout, "{}⚙ {}", indent, name);
        if (!args_fit.empty()) {
            std::print(std::cout, "  {}", args_fit);
        }
        std::print(std::cout, "  {}", ok ? "✓" : "✗");
        if (!res_fit.empty()) {
            std::print(std::cout, " {}", res_fit);
        }
        std::println(std::cout, "");
    }
}

void print_diff_preview(
    std::string_view old_text,
    std::string_view new_text,
    std::size_t max_lines = 8,
    std::size_t indent_depth = 0
) {
    if (old_text == new_text || max_lines == 0) {
        return;
    }
    const TermInfo term = query_term();
    const std::string indent = make_indent(indent_depth, term.color) + "  ";
    const std::size_t cols = static_cast<std::size_t>(std::max(term.cols, 40));
    const std::size_t line_budget = (cols > indent_depth * 2 + 6)
        ? (cols - indent_depth * 2 - 6)
        : 24;

    const auto old_lines = split_lines(old_text);
    const auto new_lines = split_lines(new_text);

    std::size_t head = 0;
    while (head < old_lines.size() && head < new_lines.size() &&
           old_lines[head] == new_lines[head]) {
        ++head;
    }
    std::size_t old_tail = old_lines.size();
    std::size_t new_tail = new_lines.size();
    while (old_tail > head && new_tail > head &&
           old_lines[old_tail - 1] == new_lines[new_tail - 1]) {
        --old_tail;
        --new_tail;
    }

    const std::size_t del_count = old_tail - head;
    const std::size_t add_count = new_tail - head;
    if (del_count == 0 && add_count == 0) {
        return;
    }

    std::size_t show_del = del_count;
    std::size_t show_add = add_count;
    if (show_del + show_add > max_lines) {
        const std::size_t half = std::max<std::size_t>(max_lines / 2, 1);
        if (show_del <= half) {
            show_add = max_lines - show_del;
        } else if (show_add <= max_lines - half) {
            show_del = max_lines - show_add;
        } else {
            show_del = half;
            show_add = max_lines - half;
        }
    }

    for (std::size_t i = 0; i < show_del; ++i) {
        const std::string line = truncate_display(old_lines[head + i], line_budget);
        if (term.color) {
            std::println(std::cout, "{}\033[31m- {}\033[0m", indent, line);
        } else {
            std::println(std::cout, "{}- {}", indent, line);
        }
    }
    for (std::size_t i = 0; i < show_add; ++i) {
        const std::string line = truncate_display(new_lines[head + i], line_budget);
        if (term.color) {
            std::println(std::cout, "{}\033[32m+ {}\033[0m", indent, line);
        } else {
            std::println(std::cout, "{}+ {}", indent, line);
        }
    }

    const std::size_t omitted = (del_count - show_del) + (add_count - show_add);
    if (omitted > 0) {
        if (term.color) {
            std::println(std::cout, "{}\033[2m… (+{} more lines)\033[0m", indent, omitted);
        } else {
            std::println(std::cout, "{}… (+{} more lines)", indent, omitted);
        }
    }
}

void print_subagent_start(std::string_view role, std::size_t depth) {
    const TermInfo term = query_term();
    const std::size_t outer = (depth > 0) ? (depth - 1) : 0;
    const std::string indent = make_indent(outer, term.color);
    if (term.color) {
        std::println(
            std::cout,
            "{}\033[2;36m╭─\033[0m \033[36msubagent\033[0m \033[2m·\033[0m \033[1m{}\033[0m \033[2m(depth {})\033[0m",
            indent, role, depth
        );
    } else {
        std::println(std::cout, "{}╭─ subagent · {} (depth {})", indent, role, depth);
    }
}

void print_subagent_end(
    std::string_view role,
    std::size_t depth,
    std::string_view normalized_result
) {
    const TermInfo term = query_term();
    const std::size_t outer = (depth > 0) ? (depth - 1) : 0;
    const std::string indent = make_indent(outer, term.color);

    std::string_view body = trim_sv(normalized_result);
    bool ok = true;
    std::string_view tag = "[done]";
    if (starts_with_ci(body, "[done]")) {
        ok = true;
        tag = "[done]";
        body.remove_prefix(tag.size());
    } else if (starts_with_ci(body, "[failure]")) {
        ok = false;
        tag = "[failure]";
        body.remove_prefix(tag.size());
    }
    body = trim_sv(body);

    const auto lines = split_lines(body);
    std::string summary;
    for (std::string_view ln : lines) {
        const std::string_view t = trim_sv(ln);
        if (!t.empty()) {
            summary = std::string(t);
            break;
        }
    }
    const std::size_t cols = static_cast<std::size_t>(std::max(term.cols, 40));
    const std::size_t avail = (cols > outer * 2 + 24) ? (cols - outer * 2 - 24) : 24;
    summary = truncate_display(summary, avail);

    if (term.color) {
        const std::string_view tone = ok ? "\033[32m" : "\033[31m";
        const std::string_view icon = ok ? "✓" : "✗";
        std::print(
            std::cout,
            "{}\033[2;36m╰─\033[0m {}{} {}\033[0m \033[2m{}\033[0m",
            indent, tone, icon, tag, role
        );
        if (!summary.empty()) {
            std::print(std::cout, " \033[2m·\033[0m {}", summary);
        }
        std::println(std::cout, "");
    } else {
        std::print(std::cout, "{}╰─ {} {} {}", indent, ok ? "✓" : "✗", tag, role);
        if (!summary.empty()) {
            std::print(std::cout, " · {}", summary);
        }
        std::println(std::cout, "");
    }
}

class AssistantRenderer {
public:
    explicit AssistantRenderer(bool show_think = false, std::size_t indent_depth = 0)
        : show_think_(show_think),
          indent_depth_(indent_depth),
          term_(query_term()),
          indent_str_(make_indent(indent_depth, term_.color)) {}

    AssistantRenderer(const AssistantRenderer&) = delete;
    AssistantRenderer& operator=(const AssistantRenderer&) = delete;
    AssistantRenderer(AssistantRenderer&&) = delete;
    AssistantRenderer& operator=(AssistantRenderer&&) = delete;

    ~AssistantRenderer() {
        finish();
    }

    void feed(std::string_view piece) {
        if (finished_ || piece.empty()) {
            return;
        }
        tag_buf_.append(piece);
        process_tags(false);
        std::cout.flush();
    }

    void finish() {
        if (finished_) {
            return;
        }
        finished_ = true;
        process_tags(true);

        if (zone_ == Zone::Think) {
            exit_think();
        }
        flush_pending_normal();

        if (term_.color && (in_inline_code_ || in_bold_ || in_code_block_)) {
            std::print(std::cout, "\033[0m");
        }
        in_inline_code_ = false;
        in_bold_ = false;
        in_code_block_ = false;

        if ((header_printed_ || (indent_depth_ > 0 && has_visible_output_)) && !at_line_start_) {
            std::println(std::cout, "");
            at_line_start_ = true;
        }
        std::cout.flush();
    }

private:
    enum class Zone { Normal, Think, ToolCall };

    void process_tags(bool eof) {
        static constexpr std::array<std::string_view, 2> stop_tags{
            "<|im_end|>", "<|eot_id|>"
        };

        while (!tag_buf_.empty()) {
            const std::size_t lt = tag_buf_.find('<');
            if (lt == std::string_view::npos) {
                emit_zone_text(tag_buf_);
                tag_buf_.clear();
                return;
            }
            if (lt > 0) {
                emit_zone_text(std::string_view(tag_buf_).substr(0, lt));
                tag_buf_.erase(0, lt);
            }

            // Now tag_buf_[0] == '<'
            auto check_tag = [&](std::string_view tag) -> int {
                if (tag_buf_.starts_with(tag)) {
                    return 1; // exact prefix match
                }
                if (!eof && tag.starts_with(tag_buf_)) {
                    return 0; // partial prefix, wait for more bytes
                }
                return -1;
            };

            bool need_more = false;
            bool matched = false;

            auto try_tag = [&](std::string_view tag, auto&& on_match) {
                if (matched || need_more) {
                    return;
                }
                const int r = check_tag(tag);
                if (r == 1) {
                    tag_buf_.erase(0, tag.size());
                    on_match();
                    matched = true;
                } else if (r == 0) {
                    need_more = true;
                }
            };

            if (zone_ == Zone::Normal) {
                try_tag("<think>", [this] { enter_think(); });
                try_tag("<tool_call>", [this] { zone_ = Zone::ToolCall; });
            } else if (zone_ == Zone::Think) {
                try_tag("</think>", [this] { exit_think(); });
            } else if (zone_ == Zone::ToolCall) {
                try_tag("</tool_call>", [this] { zone_ = Zone::Normal; });
            }

            for (std::string_view st : stop_tags) {
                try_tag(st, [] {});
            }

            if (matched) {
                continue;
            }
            if (need_more) {
                return;
            }

            // Not any recognized tag: emit single '<' and advance
            emit_zone_text("<");
            tag_buf_.erase(0, 1);
        }
    }

    void enter_think() {
        zone_ = Zone::Think;
        think_start_ = std::chrono::steady_clock::now();
        last_think_tick_ = think_start_;
        think_frame_ = 0;
        think_had_text_ = false;
        think_at_line_start_ = true;
        if (!show_think_ && term_.color) {
            render_think_spinner(0.0);
        }
    }

    void exit_think() {
        const auto elapsed = std::chrono::duration<double>(
            std::chrono::steady_clock::now() - think_start_
        ).count();
        if (!show_think_) {
            if (term_.color) {
                std::print(std::cout, "\r\033[2K{}  \033[2m◇ thought {:.1f}s\033[0m\n", indent_str_, elapsed);
            } else {
                std::println(std::cout, "{}  ◇ thought {:.1f}s", indent_str_, elapsed);
            }
        } else {
            if (term_.color) {
                std::print(std::cout, "\033[0m");
            }
            if (think_had_text_ && !think_at_line_start_) {
                std::println(std::cout, "");
            }
        }
        zone_ = Zone::Normal;
        at_line_start_ = true;
        skip_leading_ws_ = true;
    }

    void render_think_spinner(double elapsed) {
        static constexpr std::array<std::string_view, 10> frames{
            "⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏"
        };
        std::print(
            std::cout,
            "\r\033[2K{}  \033[2m{} thinking... {:.1f}s\033[0m",
            indent_str_,
            frames[think_frame_ % frames.size()],
            elapsed
        );
        ++think_frame_;
    }

    void emit_zone_text(std::string_view text) {
        if (text.empty()) {
            return;
        }
        if (zone_ == Zone::ToolCall) {
            return;
        }
        if (zone_ == Zone::Think) {
            emit_think_text(text);
            return;
        }
        emit_normal_text(text);
    }

    void emit_think_text(std::string_view text) {
        if (!show_think_) {
            if (!term_.color) {
                return;
            }
            const auto now = std::chrono::steady_clock::now();
            if (now - last_think_tick_ >= std::chrono::milliseconds{80}) {
                last_think_tick_ = now;
                const double elapsed = std::chrono::duration<double>(now - think_start_).count();
                render_think_spinner(elapsed);
            }
            return;
        }

        for (char c : text) {
            if (!think_had_text_ && (c == '\n' || c == '\r')) {
                continue;
            }
            think_had_text_ = true;
            if (think_at_line_start_) {
                if (term_.color) {
                    std::print(std::cout, "{}  \033[2m│ ", indent_str_);
                } else {
                    std::print(std::cout, "{}  │ ", indent_str_);
                }
                think_at_line_start_ = false;
            }
            if (c == '\n') {
                if (term_.color) {
                    std::print(std::cout, "\033[0m");
                }
                std::print(std::cout, "\n");
                think_at_line_start_ = true;
            } else if (c != '\r') {
                std::print(std::cout, "{}", c);
            }
        }
    }

    void emit_normal_text(std::string_view text) {
        for (char c : text) {
            if (skip_leading_ws_) {
                if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                    continue;
                }
                skip_leading_ws_ = false;
                if (indent_depth_ == 0 && !header_printed_) {
                    header_printed_ = true;
                    if (term_.color) {
                        std::println(std::cout, "\n\033[1;32m◆ larness\033[0m");
                    } else {
                        std::println(std::cout, "\n◆ larness");
                    }
                    at_line_start_ = true;
                }
            }
            has_visible_output_ = true;
            feed_normal_char(c);
        }
    }

    void feed_normal_char(char c) {
        if (c == '\r') {
            return;
        }
        // Handle fence detection at the start of a line
        if (fence_state_ == FenceState::LineStart) {
            if (c == '`') {
                fence_ticks_.push_back('`');
                if (fence_ticks_.size() == 3) {
                    fence_state_ = FenceState::InFenceHeader;
                    fence_ticks_.clear();
                    fence_lang_.clear();
                }
                return;
            }
            fence_state_ = FenceState::None;
            if (!fence_ticks_.empty()) {
                const std::string saved = std::move(fence_ticks_);
                fence_ticks_.clear();
                for (char bt : saved) {
                    emit_inline_char(bt);
                }
            }
        } else if (fence_state_ == FenceState::InFenceHeader) {
            if (c == '\n') {
                fence_state_ = FenceState::LineStart;
                if (!in_code_block_) {
                    // Opening fence
                    if (term_.color && (in_inline_code_ || in_bold_)) {
                        std::print(std::cout, "\033[0m");
                    }
                    in_inline_code_ = false;
                    in_bold_ = false;
                    pending_star_ = false;
                    in_code_block_ = true;
                    const std::string_view lang = trim_sv(fence_lang_);
                    if (term_.color) {
                        if (lang.empty()) {
                            std::println(std::cout, "{}  \033[2m│\033[0m", indent_str_);
                        } else {
                            std::println(std::cout, "{}  \033[2m│ {}\033[0m", indent_str_, lang);
                        }
                    } else {
                        if (lang.empty()) {
                            std::println(std::cout, "{}  │", indent_str_);
                        } else {
                            std::println(std::cout, "{}  │ {}", indent_str_, lang);
                        }
                    }
                } else {
                    // Closing fence
                    in_code_block_ = false;
                }
                at_line_start_ = true;
                fence_lang_.clear();
                return;
            }
            fence_lang_.push_back(c);
            return;
        }

        emit_inline_char(c);
    }

    void emit_inline_char(char c) {
        if (at_line_start_) {
            if (in_code_block_) {
                if (term_.color) {
                    std::print(std::cout, "{}  \033[2m│ \033[0m", indent_str_);
                } else {
                    std::print(std::cout, "{}  │ ", indent_str_);
                }
            } else if (!indent_str_.empty()) {
                std::print(std::cout, "{}", indent_str_);
            }
            at_line_start_ = false;
        }

        if (in_code_block_) {
            std::print(std::cout, "{}", c);
            if (c == '\n') {
                at_line_start_ = true;
                fence_state_ = FenceState::LineStart;
            }
            return;
        }

        if (c == '\n') {
            if (pending_star_) {
                pending_star_ = false;
                std::print(std::cout, "*");
            }
            if (in_inline_code_) {
                in_inline_code_ = false;
                if (term_.color) {
                    std::print(std::cout, "\033[0m");
                    if (in_bold_) {
                        std::print(std::cout, "\033[1m");
                    }
                }
            }
            if (prev_was_newline_ && in_bold_) {
                in_bold_ = false;
                if (term_.color) {
                    std::print(std::cout, "\033[0m");
                }
            }
            std::print(std::cout, "\n");
            prev_was_newline_ = true;
            at_line_start_ = true;
            fence_state_ = FenceState::LineStart;
            return;
        }

        prev_was_newline_ = false;

        if (!in_inline_code_ && c == '*') {
            if (pending_star_) {
                pending_star_ = false;
                in_bold_ = !in_bold_;
                if (term_.color) {
                    std::print(std::cout, "{}", in_bold_ ? "\033[1m" : "\033[0m");
                }
            } else {
                pending_star_ = true;
            }
            return;
        }

        if (pending_star_) {
            pending_star_ = false;
            std::print(std::cout, "*");
        }

        if (c == '`') {
            if (!in_inline_code_) {
                in_inline_code_ = true;
                if (term_.color) {
                    std::print(std::cout, "\033[36m");
                }
            } else {
                in_inline_code_ = false;
                if (term_.color) {
                    std::print(std::cout, "\033[0m");
                    if (in_bold_) {
                        std::print(std::cout, "\033[1m");
                    }
                }
            }
            return;
        }

        std::print(std::cout, "{}", c);
    }

    void flush_pending_normal() {
        if (!fence_ticks_.empty()) {
            const std::string saved = std::move(fence_ticks_);
            fence_ticks_.clear();
            fence_state_ = FenceState::None;
            for (char bt : saved) {
                emit_inline_char(bt);
            }
        }
        if (fence_state_ == FenceState::InFenceHeader) {
            fence_state_ = FenceState::None;
            if (!in_code_block_) {
                const std::string header = "```" + fence_lang_;
                for (char ch : header) {
                    emit_inline_char(ch);
                }
            } else {
                in_code_block_ = false;
            }
            fence_lang_.clear();
        }
        if (pending_star_) {
            pending_star_ = false;
            if (at_line_start_ && !indent_str_.empty()) {
                std::print(std::cout, "{}", indent_str_);
                at_line_start_ = false;
            }
            std::print(std::cout, "*");
        }
    }

    enum class FenceState { LineStart, InFenceHeader, None };

    bool show_think_ = false;
    std::size_t indent_depth_ = 0;
    TermInfo term_{};
    std::string indent_str_;

    Zone zone_ = Zone::Normal;
    std::string tag_buf_;
    bool finished_ = false;

    std::chrono::steady_clock::time_point think_start_{};
    std::chrono::steady_clock::time_point last_think_tick_{};
    std::size_t think_frame_ = 0;
    bool think_had_text_ = false;
    bool think_at_line_start_ = true;

    bool skip_leading_ws_ = true;
    bool header_printed_ = false;
    bool has_visible_output_ = false;
    bool at_line_start_ = true;
    bool prev_was_newline_ = false;

    FenceState fence_state_ = FenceState::LineStart;
    std::string fence_ticks_;
    std::string fence_lang_;
    bool in_code_block_ = false;
    bool in_inline_code_ = false;
    bool in_bold_ = false;
    bool pending_star_ = false;
};

void print_turn_footer(
    std::uint32_t kv_used,
    std::uint32_t n_ctx,
    double tok_per_sec,
    std::size_t touched_count,
    std::optional<std::uint64_t> undo_turn
) {
    const TermInfo term = query_term();
    const std::string ctx_bar = format_ctx_bar(kv_used, n_ctx, 10, term.color);
    const std::string file_word = (touched_count == 1) ? "file" : "files";
    const std::string undo_str = undo_turn
        ? std::format("undo turn {}", *undo_turn)
        : std::string("undo none");

    if (term.color) {
        std::println(
            std::cout,
            "  \033[2mctx\033[0m {} \033[2m· {:.1f} tok/s · {} {} · {}\033[0m",
            ctx_bar, tok_per_sec, touched_count, file_word, undo_str
        );
    } else {
        std::println(
            std::cout,
            "  ctx {} · {:.1f} tok/s · {} {} · {}",
            ctx_bar, tok_per_sec, touched_count, file_word, undo_str
        );
    }
}

[[nodiscard]] Action wait_idle_action(bool show_think, bool has_undo, bool has_runs) {
    const TermInfo term = query_term();
    const std::string_view think_state = show_think ? "on" : "off";
    if (term.color) {
        std::println(
            std::cout,
            "  \033[36m[Enter]\033[0m nvim  {}[u] undo\033[0m  {}[g] good\033[0m  "
            "\033[36m[r]\033[0m reset  \033[36m[t]\033[0m think:{}  "
            "\033[36m[s]\033[0m status  \033[36m[?]\033[0m help  \033[36m[q]\033[0m quit",
            has_undo ? "\033[36m" : "\033[2m",
            has_runs ? "\033[36m" : "\033[2m",
            think_state
        );
    } else {
        std::println(
            std::cout,
            "  [Enter] nvim  [u] undo  [g] good  [r] reset  [t] think:{}  [s] status  [?] help  [q] quit",
            think_state
        );
    }
    std::cout.flush();

    UniqueFd tty_fd(::open("/dev/tty", O_RDONLY | O_CLOEXEC));
    if (tty_fd && ::isatty(tty_fd.get()) == 1) {
        struct termios orig{};
        if (::tcgetattr(tty_fd.get(), &orig) == 0) {
            TermiosGuard guard(tty_fd.get(), orig);
            struct termios raw = orig;
            raw.c_lflag &= ~static_cast<tcflag_t>(ICANON | ECHO | ISIG);
            raw.c_iflag &= ~static_cast<tcflag_t>(IXON | ICRNL);
            raw.c_cc[VMIN] = 1;
            raw.c_cc[VTIME] = 0;
            if (::tcsetattr(tty_fd.get(), TCSANOW, &raw) == 0) {
                while (true) {
                    char ch = 0;
                    const ssize_t n = ::read(tty_fd.get(), &ch, 1);
                    if (n < 0) {
                        if (errno == EINTR) {
                            continue;
                        }
                        return Action::Quit;
                    }
                    if (n == 0) {
                        return Action::Quit;
                    }
                    if (ch == '\x1b') {
                        // Drain trailing escape sequence bytes if any
                        struct pollfd pfd{tty_fd.get(), POLLIN, 0};
                        while (::poll(&pfd, 1, 20) > 0 && (pfd.revents & POLLIN) != 0) {
                            char discard = 0;
                            if (::read(tty_fd.get(), &discard, 1) <= 0) {
                                break;
                            }
                        }
                        continue;
                    }
                    switch (ch) {
                    case '\r':
                    case '\n':
                        return Action::OpenEditor;
                    case 'u':
                    case 'U':
                        return Action::Undo;
                    case 'g':
                    case 'G':
                        return Action::MarkGood;
                    case 'r':
                    case 'R':
                        return Action::Reset;
                    case 't':
                    case 'T':
                        return Action::ToggleThink;
                    case 's':
                    case 'S':
                        return Action::Status;
                    case '?':
                    case 'h':
                    case 'H':
                        return Action::Help;
                    case 'q':
                    case 'Q':
                    case '\x03':
                    case '\x04':
                        return Action::Quit;
                    default:
                        break;
                    }
                }
            }
        }
    }

    // Fallback when /dev/tty is unavailable or not a TTY
    while (true) {
        std::string line;
        if (!std::getline(std::cin, line)) {
            return Action::Quit;
        }
        const std::string_view cmd = trim_sv(line);
        if (cmd.empty()) {
            return Action::OpenEditor;
        }
        if (cmd == "u" || cmd == "U" || cmd == "/undo") {
            return Action::Undo;
        }
        if (cmd == "g" || cmd == "G" || cmd == "/good") {
            return Action::MarkGood;
        }
        if (cmd == "r" || cmd == "R" || cmd == "/reset") {
            return Action::Reset;
        }
        if (cmd == "t" || cmd == "T" || cmd == "/think") {
            return Action::ToggleThink;
        }
        if (cmd == "s" || cmd == "S" || cmd == "/status") {
            return Action::Status;
        }
        if (cmd == "?" || cmd == "h" || cmd == "H" || cmd == "/help") {
            return Action::Help;
        }
        if (cmd == "q" || cmd == "Q" || cmd == "/quit" || cmd == "/exit") {
            return Action::Quit;
        }
    }
}

void print_help_bar() {
    const TermInfo term = query_term();
    if (term.color) {
        std::println(
            std::cout,
            "  \033[1mlarness keys\033[0m: "
            "\033[36mEnter\033[0m open $EDITOR  "
            "\033[36mu\033[0m undo last turn  "
            "\033[36mg\033[0m mark good  "
            "\033[36mr\033[0m reset session\n"
            "                "
            "\033[36mt\033[0m toggle <think>  "
            "\033[36ms\033[0m status  "
            "\033[36m?\033[0m help  "
            "\033[36mq\033[0m quit\n"
            "  \033[2mslash commands inside $EDITOR: /undo /good /reset /status /help /quit\033[0m"
        );
    } else {
        std::println(
            std::cout,
            "  larness keys: Enter open $EDITOR  u undo last turn  g mark good  r reset session\n"
            "                t toggle <think>  s status  ? help  q quit\n"
            "  slash commands inside $EDITOR: /undo /good /reset /status /help /quit"
        );
    }
}

void print_info(std::string_view msg) {
    if (color_allowed_for_fd(STDOUT_FILENO)) {
        std::println(std::cout, "  \033[36mℹ\033[0m {}", msg);
    } else {
        std::println(std::cout, "  ℹ {}", msg);
    }
}

void print_warn(std::string_view msg) {
    if (color_allowed_for_fd(STDERR_FILENO)) {
        std::println(std::cerr, "  \033[33m⚠ {}\033[0m", msg);
    } else {
        std::println(std::cerr, "  ⚠ {}", msg);
    }
}

void print_error(std::string_view msg) {
    if (color_allowed_for_fd(STDERR_FILENO)) {
        std::println(std::cerr, "  \033[31m✗ {}\033[0m", msg);
    } else {
        std::println(std::cerr, "  ✗ {}", msg);
    }
}

} // namespace tui
