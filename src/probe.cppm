export module probe;

import std;
import sys;

namespace fs = std::filesystem;

namespace {

constexpr std::string_view trim(std::string_view sv) noexcept {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' || sv.front() == '\n')) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r' || sv.back() == '\n')) {
        sv.remove_suffix(1);
    }
    return sv;
}

constexpr std::string_view unquote(std::string_view sv) noexcept {
    sv = trim(sv);
    if (sv.size() >= 2 && ((sv.front() == '"' && sv.back() == '"') || (sv.front() == '\'' && sv.back() == '\''))) {
        sv.remove_prefix(1);
        sv.remove_suffix(1);
    }
    return sv;
}

std::string first_line(std::string_view sv) {
    for (auto part : sv | std::views::split('\n')) {
        const auto line = trim(std::string_view{part});
        if (!line.empty()) {
            return std::string{line};
        }
    }
    return {};
}

std::string extract_version_token(std::string_view line) {
    for (auto part : line | std::views::split(' ')) {
        auto tok = trim(std::string_view{part});
        if (!tok.empty() && tok.front() >= '0' && tok.front() <= '9' && tok.contains('.')) {
            while (!tok.empty() && (tok.back() == ',' || tok.back() == ';' || tok.back() == ')')) {
                tok.remove_suffix(1);
            }
            return std::string{tok};
        }
    }
    return {};
}

template <std::ranges::input_range Range>
std::string join_with_comma(const Range& items) {
    std::string out;
    bool first = true;
    for (const auto& item : items) {
        if (!first) {
            out += ", ";
        }
        out += item;
        first = false;
    }
    return out;
}

std::vector<fs::path> collect_path_dirs() {
    const auto path_env = sys::get_env_or("PATH", "/usr/local/bin:/usr/bin:/bin");
    std::vector<fs::path> dirs;
    for (auto part : std::string_view{path_env} | std::views::split(':')) {
        const std::string_view seg{part};
        if (seg.empty()) {
            continue;
        }
        fs::path dir{seg};
        std::error_code ec;
        if (fs::is_directory(dir, ec)) {
            dirs.push_back(std::move(dir));
        }
    }
    return dirs;
}

bool has_binary(std::span<const fs::path> path_dirs, const std::string_view name)
    pre(!name.empty())
{
    constexpr auto exec_mask = fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec;
    for (const auto& dir : path_dirs) {
        std::error_code ec;
        const auto st = fs::status(dir / name, ec);
        if (!ec && fs::is_regular_file(st) && (st.permissions() & exec_mask) != fs::perms::none) {
            return true;
        }
    }
    return false;
}

template <typename Res>
std::string extract_cmd_output(const Res& res) {
    auto unwrap = [](const auto& r) -> std::string {
        if constexpr (requires { r.timed_out; }) {
            if (r.timed_out) {
                return {};
            }
        }
        bool ok = true;
        if constexpr (requires { r.exit_code; }) {
            ok = (r.exit_code == 0);
        } else if constexpr (requires { r.status; }) {
            ok = (r.status == 0);
        } else if constexpr (requires { r.code; }) {
            ok = (r.code == 0);
        }
        if (!ok) {
            return {};
        }

        if constexpr (requires { r.output; }) {
            return std::string{r.output};
        } else if constexpr (requires { r.stdout_str; }) {
            return std::string{r.stdout_str};
        } else if constexpr (requires { r.stdout_text; }) {
            return std::string{r.stdout_text};
        } else if constexpr (requires { r.out; }) {
            return std::string{r.out};
        } else if constexpr (requires { r.combined; }) {
            return std::string{r.combined};
        } else {
            return {};
        }
    };

    if constexpr (requires { res.has_value(); *res; }) {
        if (!res) {
            return {};
        }
        return unwrap(*res);
    } else {
        return unwrap(res);
    }
}

template <typename Tag = void>
std::string run_version_first_line(std::string_view bin, const fs::path& cwd) {
    auto try_call = []<typename A, typename C>(A&& a, C&& c)
        -> decltype(sys::run_captured(std::forward<A>(a), std::forward<C>(c),
                                      false, 2, std::size_t{4096}, std::stop_token{})) {
        return sys::run_captured(std::forward<A>(a), std::forward<C>(c),
                                 false, 2, std::size_t{4096}, std::stop_token{});
    };

    std::string raw;
    if constexpr (requires { try_call(std::array<std::string_view, 2>{bin, "--version"}, cwd); }) {
        raw = extract_cmd_output(try_call(std::array<std::string_view, 2>{bin, "--version"}, cwd));
    } else if constexpr (requires { try_call(std::array<std::string_view, 2>{bin, "--version"}, cwd.string()); }) {
        raw = extract_cmd_output(try_call(std::array<std::string_view, 2>{bin, "--version"}, cwd.string()));
    } else if constexpr (requires { try_call(std::vector<std::string>{std::string{bin}, "--version"}, cwd); }) {
        raw = extract_cmd_output(try_call(std::vector<std::string>{std::string{bin}, "--version"}, cwd));
    } else {
        raw = extract_cmd_output(try_call(std::vector<std::string>{std::string{bin}, "--version"}, cwd.string()));
    }
    return first_line(raw);
}

std::string detect_distro() {
    std::ifstream in{"/etc/os-release"};
    if (!in.is_open()) {
        in.open("/usr/lib/os-release");
    }
    if (!in.is_open()) {
        return "Linux";
    }

    std::string pretty;
    std::string name;
    for (std::string line; std::getline(in, line);) {
        const auto sv = trim(line);
        if (sv.empty() || sv.starts_with('#')) {
            continue;
        }
        if (sv.starts_with("PRETTY_NAME=")) {
            pretty = std::string{unquote(sv.substr(12))};
            break;
        }
        if (sv.starts_with("NAME=") && name.empty()) {
            name = std::string{unquote(sv.substr(5))};
        }
    }
    if (!pretty.empty()) {
        return pretty;
    }
    return !name.empty() ? name : "Linux";
}

std::string detect_pkg_manager(std::span<const fs::path> path_dirs) {
    constexpr std::array<std::string_view, 7> candidates{
        "pacman", "yay", "paru", "apt", "dnf", "zypper", "apk"
    };
    const auto it = std::ranges::find_if(candidates, [path_dirs](std::string_view bin) {
        return has_binary(path_dirs, bin);
    });
    return it != candidates.end() ? std::string{*it} : "unknown";
}

std::string detect_display() {
    const auto wayland = sys::get_env_or("WAYLAND_DISPLAY", "");
    if (!wayland.empty()) {
        return std::format("Wayland ({})", wayland);
    }
    const auto x11 = sys::get_env_or("DISPLAY", "");
    if (!x11.empty()) {
        return std::format("X11 ({})", x11);
    }
    return "headless";
}

std::string read_head(const fs::path& file, std::size_t max_bytes = 8192) {
    std::ifstream in{file, std::ios::binary};
    if (!in.is_open()) {
        return {};
    }
    std::string buf(max_bytes, '\0');
    in.read(buf.data(), static_cast<std::streamsize>(max_bytes));
    buf.resize(static_cast<std::size_t>(in.gcount()));
    return buf;
}

std::string detect_nvim_config() {
    const auto xdg_cfg = sys::get_env_or("XDG_CONFIG_HOME", "");
    const fs::path home{sys::home_dir()};
    const fs::path cfg_root = !xdg_cfg.empty()
                                  ? fs::path{xdg_cfg}
                                  : (home.empty() ? fs::path{} : home / ".config");
    if (cfg_root.empty()) {
        return "none";
    }

    const fs::path nvim_dir = cfg_root / "nvim";
    std::error_code ec;
    if (!fs::is_directory(nvim_dir, ec)) {
        return "none";
    }

    std::inplace_vector<std::string_view, 5> tags;
    const fs::path init_lua = nvim_dir / "init.lua";
    const fs::path init_vim = nvim_dir / "init.vim";
    const bool has_lua = fs::is_regular_file(init_lua, ec);
    const bool has_vim = fs::is_regular_file(init_vim, ec);
    if (has_lua) {
        tags.push_back("init.lua");
    }
    if (has_vim) {
        tags.push_back("init.vim");
    }

    const auto xdg_data = sys::get_env_or("XDG_DATA_HOME", "");
    const fs::path data_root = !xdg_data.empty()
                                   ? fs::path{xdg_data}
                                   : (home.empty() ? fs::path{} : home / ".local/share");

    std::string init_snippet;
    auto init_contains = [&](std::string_view needle) {
        if (init_snippet.empty() && (has_lua || has_vim)) {
            init_snippet = read_head(has_lua ? init_lua : init_vim);
        }
        return init_snippet.contains(needle);
    };

    const bool has_lazy = fs::exists(nvim_dir / "lazy-lock.json", ec) ||
                          (!data_root.empty() && fs::exists(data_root / "nvim/lazy/lazy.nvim", ec)) ||
                          init_contains("lazy");
    if (has_lazy) {
        tags.push_back("lazy.nvim");
    }

    const bool has_packer = fs::exists(nvim_dir / "plugin/packer_compiled.lua", ec) ||
                            (!data_root.empty() && fs::exists(data_root / "nvim/site/pack/packer", ec)) ||
                            init_contains("packer");
    if (has_packer) {
        tags.push_back("packer");
    }

    const bool has_plug = fs::exists(nvim_dir / "autoload/plug.vim", ec) ||
                          (!data_root.empty() && fs::exists(data_root / "nvim/site/autoload/plug.vim", ec)) ||
                          init_contains("plug#begin") || init_contains("vim-plug");
    if (has_plug) {
        tags.push_back("plug");
    }

    const std::string display_dir = xdg_cfg.empty() ? "~/.config/nvim" : nvim_dir.string();
    if (tags.empty()) {
        return std::format("{} (empty)", display_dir);
    }
    return std::format("{} ({})", display_dir, join_with_comma(tags));
}

std::string detect_compilers(std::span<const fs::path> path_dirs, const fs::path& cwd) {
    constexpr std::array<std::string_view, 8> tools{
        "g++", "clang++", "cmake", "ninja", "meson", "pkg-config", "git", "curl"
    };
    std::inplace_vector<std::string, 8> found;
    for (const auto tool : tools) {
        if (!has_binary(path_dirs, tool)) {
            continue;
        }
        if (tool == "g++" || tool == "cmake") {
            const auto ver = extract_version_token(run_version_first_line(tool, cwd));
            found.push_back(ver.empty() ? std::string{tool} : std::format("{} {}", tool, ver));
        } else {
            found.emplace_back(tool);
        }
    }
    return found.empty() ? "none" : join_with_comma(found);
}

std::string_view or_fallback(std::string_view val, std::string_view fallback) noexcept {
    return val.empty() ? fallback : val;
}

} // namespace

export namespace probe {

struct SystemInfo {
    std::string distro;        // from /etc/os-release PRETTY_NAME
    std::string pkg_manager;   // detected first of: pacman, yay, paru, apt, dnf, zypper, apk
    std::string kernel;        // sys::uname_summary()
    std::string display;       // Wayland ($WAYLAND_DISPLAY) vs X11 ($DISPLAY) vs headless
    std::string shell;         // $SHELL
    std::string editor;        // $EDITOR
    std::string nvim_version;  // first line of `nvim --version` if found
    std::string nvim_config;   // detects ~/.config/nvim (init.lua / init.vim + lazy.nvim / packer / plug)
    std::string compilers;     // checks g++, clang++, cmake, ninja, meson, pkg-config, git, curl availability
    std::string cwd;           // initial std::filesystem::current_path()
};

SystemInfo gather()
    post(r: !r.cwd.empty() && !r.kernel.empty())
{
    std::error_code ec;
    fs::path cwd_path = fs::current_path(ec);
    if (ec || cwd_path.empty()) {
        cwd_path = ".";
    }

    const auto path_dirs = collect_path_dirs();

    SystemInfo info;
    info.distro = detect_distro();
    info.pkg_manager = detect_pkg_manager(path_dirs);
    info.kernel = sys::uname_summary();
    if (info.kernel.empty()) {
        info.kernel = "unknown";
    }
    info.display = detect_display();
    info.shell = sys::get_env_or("SHELL", "unknown");
    info.editor = sys::get_env_or("EDITOR", "unset");
    if (has_binary(path_dirs, "nvim")) {
        info.nvim_version = run_version_first_line("nvim", cwd_path);
    }
    info.nvim_config = detect_nvim_config();
    info.compilers = detect_compilers(path_dirs, cwd_path);
    info.cwd = cwd_path.string();
    return info;
}

std::string format_env_block(const SystemInfo& info)
    post(r: r.starts_with("<system_env>\n") && r.ends_with("\n</system_env>"))
{
    const std::string nvim_line = info.nvim_version.empty()
                                      ? std::format("not found | {}", or_fallback(info.nvim_config, "none"))
                                      : std::format("{} | {}", info.nvim_version, or_fallback(info.nvim_config, "none"));

    return std::format(
        "<system_env>\n"
        "distro: {}\n"
        "pkg: {}\n"
        "kernel: {}\n"
        "display: {}\n"
        "shell: {}\n"
        "editor: {}\n"
        "nvim: {}\n"
        "tools: {}\n"
        "cwd: {}\n"
        "</system_env>",
        or_fallback(info.distro, "unknown"),
        or_fallback(info.pkg_manager, "unknown"),
        or_fallback(info.kernel, "unknown"),
        or_fallback(info.display, "headless"),
        or_fallback(info.shell, "unknown"),
        or_fallback(info.editor, "unset"),
        nvim_line,
        or_fallback(info.compilers, "none"),
        or_fallback(info.cwd, "."));
}

} // namespace probe
