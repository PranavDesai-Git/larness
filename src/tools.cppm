export module tools;

import std;
import config;
import json;
import sys;
import undo;
import search;
import shell;

namespace tools {

namespace detail {

inline constexpr std::array LS_SKIP_DIRS = {
    std::string_view{".git"},
    std::string_view{".agent"},
    std::string_view{"build"},
    std::string_view{"node_modules"},
    std::string_view{"__pycache__"},
};

inline constexpr std::array WALK_SKIP_DIRS = {
    std::string_view{".git"},
    std::string_view{"build"},
    std::string_view{"node_modules"},
};

[[nodiscard]] bool is_skipped(std::string_view name, std::span<const std::string_view> list) noexcept {
    return std::ranges::contains(list, name);
}

[[nodiscard]] std::filesystem::path resolve_path(const std::filesystem::path& cwd, std::string_view raw) {
    if (raw.empty()) {
        return cwd;
    }
    const std::string expanded = sys::expand_tilde(raw);
    const std::filesystem::path p(expanded);
    if (p.is_absolute()) {
        return p.lexically_normal();
    }
    return (cwd / p).lexically_normal();
}

[[nodiscard]] std::expected<std::string_view, std::string> req_str(
    const json::Value& args,
    std::string_view key,
    bool allow_empty = false)
{
    const auto v = args.get_str(key);
    if (!v) {
        return std::unexpected(std::format("missing or non-string argument '{}'", key));
    }
    if (!allow_empty && v->empty()) {
        return std::unexpected(std::format("argument '{}' must not be empty", key));
    }
    return *v;
}

[[nodiscard]] std::expected<std::string_view, std::string> opt_str(
    const json::Value& args,
    std::string_view key,
    std::string_view fallback)
{
    const auto* v = args.get(key);
    if (!v || v->is_null()) {
        return fallback;
    }
    if (const auto sv = v->as_str()) {
        return *sv;
    }
    return std::unexpected(std::format("argument '{}' must be a string", key));
}

[[nodiscard]] std::expected<std::int64_t, std::string> opt_int(
    const json::Value& args,
    std::string_view key,
    std::int64_t fallback)
{
    const auto* v = args.get(key);
    if (!v || v->is_null()) {
        return fallback;
    }
    if (const auto iv = v->as_int()) {
        return *iv;
    }
    return std::unexpected(std::format("argument '{}' must be an integer", key));
}

[[nodiscard]] std::expected<std::string, std::string> read_file_bytes(const std::filesystem::path& p)
    pre(!p.empty())
{
    std::error_code ec;
    if (!std::filesystem::exists(p, ec) || ec) {
        return std::unexpected(std::format("file does not exist: {}", p.string()));
    }
    if (std::filesystem::is_directory(p, ec)) {
        return std::unexpected(std::format("path is a directory: {}", p.string()));
    }
    if (!std::filesystem::is_regular_file(p, ec) || ec) {
        return std::unexpected(std::format("not a regular file: {}", p.string()));
    }

    std::ifstream in(p, std::ios::binary | std::ios::ate);
    if (!in) {
        return std::unexpected(std::format("failed to open file for reading: {}", p.string()));
    }
    const auto sz = in.tellg();
    if (sz < 0) {
        return std::unexpected(std::format("failed to determine file size: {}", p.string()));
    }
    in.seekg(0, std::ios::beg);

    std::string content;
    content.resize(static_cast<std::size_t>(sz));
    if (sz > 0 && !in.read(content.data(), sz)) {
        return std::unexpected(std::format("failed to read file: {}", p.string()));
    }
    return content;
}

[[nodiscard]] std::expected<void, std::string> write_file_bytes(
    const std::filesystem::path& p,
    std::string_view content)
    pre(!p.empty())
{
    std::error_code ec;
    if (p.has_parent_path() && !p.parent_path().empty()) {
        std::filesystem::create_directories(p.parent_path(), ec);
        if (ec) {
            return std::unexpected(std::format(
                "failed to create parent directories for {}: {}", p.string(), ec.message()));
        }
    }

    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    if (!out) {
        return std::unexpected(std::format("failed to open file for writing: {}", p.string()));
    }
    if (!content.empty() && !out.write(content.data(), static_cast<std::streamsize>(content.size()))) {
        return std::unexpected(std::format("failed to write file: {}", p.string()));
    }
    if (!out.flush()) {
        return std::unexpected(std::format("failed to flush file: {}", p.string()));
    }
    return {};
}

[[nodiscard]] std::vector<std::string_view> split_lines(std::string_view sv) {
    std::vector<std::string_view> lines;
    std::size_t pos = 0;
    while (pos < sv.size()) {
        const std::size_t nl = sv.find('\n', pos);
        if (nl == std::string_view::npos) {
            auto line = sv.substr(pos);
            if (!line.empty() && line.back() == '\r') {
                line.remove_suffix(1);
            }
            lines.push_back(line);
            break;
        }
        auto line = sv.substr(pos, nl - pos);
        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1);
        }
        lines.push_back(line);
        pos = nl + 1;
    }
    return lines;
}

[[nodiscard]] bool is_binary_file(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    if (!in) {
        return true;
    }
    std::array<char, 512> buf{};
    in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
    const auto n = static_cast<std::size_t>(in.gcount());
    return std::ranges::contains(std::span{buf.data(), n}, '\0');
}

[[nodiscard]] std::vector<std::string_view> split_path_segments(std::string_view sv) {
    std::vector<std::string_view> segs;
    std::size_t pos = 0;
    while (pos < sv.size()) {
        while (pos < sv.size() && sv[pos] == '/') {
            ++pos;
        }
        if (pos >= sv.size()) {
            break;
        }
        const std::size_t end = sv.find('/', pos);
        if (end == std::string_view::npos) {
            segs.push_back(sv.substr(pos));
            break;
        }
        segs.push_back(sv.substr(pos, end - pos));
        pos = end + 1;
    }
    return segs;
}

[[nodiscard]] bool match_segment(std::string_view pat, std::string_view text) noexcept {
    std::size_t pi = 0;
    std::size_t ti = 0;
    std::size_t star_pi = std::string_view::npos;
    std::size_t star_ti = 0;

    while (ti < text.size()) {
        if (pi < pat.size() && (pat[pi] == '?' || pat[pi] == text[ti])) {
            ++pi;
            ++ti;
        } else if (pi < pat.size() && pat[pi] == '*') {
            star_pi = pi++;
            star_ti = ti;
        } else if (star_pi != std::string_view::npos) {
            pi = star_pi + 1;
            ti = ++star_ti;
        } else {
            return false;
        }
    }

    while (pi < pat.size() && pat[pi] == '*') {
        ++pi;
    }
    return pi == pat.size();
}

[[nodiscard]] bool match_segments(
    std::span<const std::string_view> pat_segs,
    std::span<const std::string_view> path_segs) noexcept
{
    std::size_t pi = 0;
    std::size_t si = 0;
    std::size_t star_pi = std::string_view::npos;
    std::size_t star_si = 0;

    while (si < path_segs.size()) {
        if (pi < pat_segs.size() && pat_segs[pi] == "**") {
            star_pi = pi++;
            star_si = si;
        } else if (pi < pat_segs.size() && match_segment(pat_segs[pi], path_segs[si])) {
            ++pi;
            ++si;
        } else if (star_pi != std::string_view::npos) {
            pi = star_pi + 1;
            si = ++star_si;
        } else {
            return false;
        }
    }

    while (pi < pat_segs.size() && pat_segs[pi] == "**") {
        ++pi;
    }
    return pi == pat_segs.size();
}

[[nodiscard]] bool glob_match(std::string_view pattern, std::string_view rel_path) {
    const bool has_slash = pattern.contains('/');
    while (pattern.starts_with("./")) {
        pattern.remove_prefix(2);
    }
    if (!has_slash) {
        const auto slash = rel_path.rfind('/');
        const std::string_view base = (slash == std::string_view::npos)
            ? rel_path
            : rel_path.substr(slash + 1);
        return match_segment(pattern, base);
    }
    const auto pat_segs = split_path_segments(pattern);
    const auto path_segs = split_path_segments(rel_path);
    return match_segments(pat_segs, path_segs);
}

[[nodiscard]] std::expected<std::string, std::string> sanitize_artifact_name(std::string_view raw) {
    if (raw.empty() || raw.contains('\0')) {
        return std::unexpected("invalid artifact name");
    }
    std::string safe;
    std::size_t pos = 0;
    while (pos < raw.size()) {
        while (pos < raw.size() && (raw[pos] == '/' || raw[pos] == '\\')) {
            ++pos;
        }
        if (pos >= raw.size()) {
            break;
        }
        const std::size_t end = raw.find_first_of("/\\", pos);
        const std::string_view seg = (end == std::string_view::npos)
            ? raw.substr(pos)
            : raw.substr(pos, end - pos);
        pos = (end == std::string_view::npos) ? raw.size() : end + 1;

        if (seg.empty() || seg == "." || seg == "..") {
            continue;
        }
        if (!safe.empty()) {
            safe.push_back('/');
        }
        safe.append(seg);
    }
    if (safe.empty()) {
        return std::unexpected("invalid artifact name");
    }
    return safe;
}

[[nodiscard]] std::string artifact_base_dir() {
    std::string home = sys::home_dir();
    while (home.size() > 1 && home.back() == '/') {
        home.pop_back();
    }
    std::string_view rel = cfg::DATA_REL_DIR;
    if (home == "/" && rel.starts_with('/')) {
        rel.remove_prefix(1);
    }
    return std::format("{}{}/{}", home, rel, cfg::ARTIFACTS_DIR_NAME);
}

[[nodiscard]] std::expected<std::string, std::string> tool_ls(
    const std::filesystem::path& cwd,
    const json::Value& args)
{
    auto path_arg = opt_str(args, "path", ".");
    if (!path_arg) return std::unexpected(std::move(path_arg.error()));
    auto depth_arg = opt_int(args, "depth", 1);
    if (!depth_arg) return std::unexpected(std::move(depth_arg.error()));

    const std::int64_t depth = std::clamp<std::int64_t>(*depth_arg, 1, 3);
    const auto root = resolve_path(cwd, *path_arg);

    std::error_code ec;
    if (!std::filesystem::exists(root, ec) || ec) {
        return std::unexpected(std::format("path does not exist: {}", root.string()));
    }
    if (!std::filesystem::is_directory(root, ec)) {
        if (std::filesystem::is_regular_file(root, ec) && !ec) {
            const auto sz = std::filesystem::file_size(root, ec);
            if (ec) {
                return std::format("[file] {}", root.filename().string());
            }
            return std::format("[file] {} ({} B)", root.filename().string(), sz);
        }
        return std::unexpected(std::format("not a directory: {}", root.string()));
    }

    struct Entry {
        bool is_dir = false;
        std::string rel;
        std::uintmax_t size = 0;
        bool has_size = false;
    };

    std::vector<Entry> entries;
    bool scan_capped = false;
    const std::size_t scan_limit = cfg::LS_MAX_ENTRIES * 8;

    auto it = std::filesystem::recursive_directory_iterator(
        root, std::filesystem::directory_options::skip_permission_denied, ec);
    const std::filesystem::recursive_directory_iterator end;

    for (; !ec && it != end; it.increment(ec)) {
        const auto& de = *it;
        const std::string fname = de.path().filename().string();
        std::error_code entry_ec;
        const bool is_dir = de.is_directory(entry_ec);

        if (is_skipped(fname, LS_SKIP_DIRS)) {
            if (is_dir) {
                it.disable_recursion_pending();
            }
            continue;
        }

        if (is_dir && static_cast<std::int64_t>(it.depth()) + 1 >= depth) {
            it.disable_recursion_pending();
        }

        if (entries.size() >= scan_limit) {
            scan_capped = true;
            break;
        }

        std::uintmax_t sz = 0;
        bool has_sz = false;
        if (!is_dir && de.is_regular_file(entry_ec) && !entry_ec) {
            sz = de.file_size(entry_ec);
            has_sz = !entry_ec;
        }

        entries.push_back(Entry{
            .is_dir = is_dir,
            .rel = de.path().lexically_relative(root).generic_string(),
            .size = sz,
            .has_size = has_sz,
        });
    }

    if (entries.empty()) {
        return std::string{"(empty directory)"};
    }

    std::ranges::sort(entries, [](const Entry& a, const Entry& b) {
        if (a.is_dir != b.is_dir) {
            return a.is_dir > b.is_dir;
        }
        return a.rel < b.rel;
    });

    const bool truncated = scan_capped || entries.size() > cfg::LS_MAX_ENTRIES;
    const std::size_t count = std::min(entries.size(), cfg::LS_MAX_ENTRIES);

    std::string out;
    for (std::size_t i = 0; i < count; ++i) {
        const auto& e = entries[i];
        if (e.is_dir) {
            out += std::format("[dir]  {}/\n", e.rel);
        } else if (e.has_size) {
            out += std::format("[file] {} ({} B)\n", e.rel, e.size);
        } else {
            out += std::format("[file] {}\n", e.rel);
        }
    }
    if (truncated) {
        out += std::format("[truncated: showing {} entries]\n", count);
    }
    if (!out.empty() && out.back() == '\n') {
        out.pop_back();
    }
    return out;
}

[[nodiscard]] std::expected<std::string, std::string> tool_read_file(
    const std::filesystem::path& cwd,
    const json::Value& args)
{
    auto path_arg = req_str(args, "path");
    if (!path_arg) return std::unexpected(std::move(path_arg.error()));
    auto start_arg = opt_int(args, "start_line", 1);
    if (!start_arg) return std::unexpected(std::move(start_arg.error()));
    auto end_arg = opt_int(args, "end_line", 0);
    if (!end_arg) return std::unexpected(std::move(end_arg.error()));

    const auto p = resolve_path(cwd, *path_arg);
    auto content = read_file_bytes(p);
    if (!content) return std::unexpected(std::move(content.error()));

    const auto lines = split_lines(*content);
    const std::size_t total_lines = lines.size();
    if (total_lines == 0) {
        return std::format("{} (0 lines, empty file)", p.string());
    }

    const std::size_t start_line = static_cast<std::size_t>(std::max<std::int64_t>(1, *start_arg));
    if (start_line > total_lines) {
        return std::unexpected(std::format(
            "start_line {} exceeds total lines ({}) in {}", start_line, total_lines, p.string()));
    }

    std::size_t end_line = 0;
    if (*end_arg <= 0) {
        end_line = start_line + cfg::READ_DEFAULT_LINES - 1;
    } else {
        end_line = static_cast<std::size_t>(*end_arg);
        if (end_line < start_line) {
            return std::unexpected(std::format(
                "end_line ({}) must be >= start_line ({})", end_line, start_line));
        }
    }

    if (end_line - start_line + 1 > cfg::READ_MAX_LINES) {
        end_line = start_line + cfg::READ_MAX_LINES - 1;
    }
    const std::size_t shown_end = std::min(end_line, total_lines);
    const bool truncated = shown_end < total_lines || start_line > 1;

    std::string out;
    for (const auto [idx, line] :
         lines | std::views::enumerate
               | std::views::drop(start_line - 1)
               | std::views::take(shown_end - start_line + 1))
    {
        out += std::format("{}: {}\n", static_cast<std::size_t>(idx) + 1, line);
    }

    if (shown_end < total_lines) {
        out += std::format(
            "[lines {}-{} of {} (truncated; use start_line={} to continue)]",
            start_line, shown_end, total_lines, shown_end + 1);
    } else if (truncated) {
        out += std::format("[lines {}-{} of {}]", start_line, shown_end, total_lines);
    } else {
        out += std::format("[{} lines total]", total_lines);
    }
    return out;
}

[[nodiscard]] std::expected<std::string, std::string> tool_write_file(
    const std::filesystem::path& cwd,
    undo::TurnJournal& undo,
    const json::Value& args)
{
    auto path_arg = req_str(args, "path");
    if (!path_arg) return std::unexpected(std::move(path_arg.error()));
    auto content_arg = req_str(args, "content", true);
    if (!content_arg) return std::unexpected(std::move(content_arg.error()));

    const auto p = resolve_path(cwd, *path_arg);
    std::error_code ec;
    if (std::filesystem::is_directory(p, ec)) {
        return std::unexpected(std::format("cannot overwrite directory: {}", p.string()));
    }

    if (auto snap = undo.snapshot_before_write(p); !snap) {
        return std::unexpected(std::move(snap.error()));
    }
    if (auto wr = write_file_bytes(p, *content_arg); !wr) {
        return std::unexpected(std::move(wr.error()));
    }
    return std::format("wrote {} bytes to {}", content_arg->size(), p.string());
}

[[nodiscard]] std::expected<std::string, std::string> tool_edit_file(
    const std::filesystem::path& cwd,
    undo::TurnJournal& undo,
    const json::Value& args)
{
    auto path_arg = req_str(args, "path");
    if (!path_arg) return std::unexpected(std::move(path_arg.error()));
    auto old_arg = req_str(args, "old_text");
    if (!old_arg) return std::unexpected(std::move(old_arg.error()));
    auto new_arg = req_str(args, "new_text", true);
    if (!new_arg) return std::unexpected(std::move(new_arg.error()));

    const auto p = resolve_path(cwd, *path_arg);
    auto content_exp = read_file_bytes(p);
    if (!content_exp) return std::unexpected(std::move(content_exp.error()));

    const std::string& content = *content_exp;
    const std::string_view old_sv = *old_arg;
    const std::string_view new_sv = *new_arg;

    std::size_t count = 0;
    std::size_t match_pos = std::string::npos;
    std::size_t search_pos = 0;
    while (true) {
        const std::size_t found = content.find(old_sv, search_pos);
        if (found == std::string::npos) {
            break;
        }
        if (count == 0) {
            match_pos = found;
        }
        ++count;
        search_pos = found + old_sv.size();
    }

    if (count == 0) {
        return std::unexpected(std::format("old_text not found in {}", p.string()));
    }
    if (count > 1) {
        return std::unexpected(std::format(
            "old_text matched {} times in {}; provide more surrounding context to make the match unique",
            count, p.string()));
    }

    if (auto snap = undo.snapshot_before_write(p); !snap) {
        return std::unexpected(std::move(snap.error()));
    }

    std::string updated;
    updated.reserve(content.size() - old_sv.size() + new_sv.size());
    updated.append(content, 0, match_pos);
    updated.append(new_sv);
    updated.append(content, match_pos + old_sv.size(), std::string::npos);

    if (auto wr = write_file_bytes(p, updated); !wr) {
        return std::unexpected(std::move(wr.error()));
    }
    return std::format(
        "edited {} (replaced 1 occurrence, {} -> {} bytes)",
        p.string(), old_sv.size(), new_sv.size());
}

[[nodiscard]] std::expected<std::string, std::string> tool_grep(
    const std::filesystem::path& cwd,
    const json::Value& args)
{
    auto pat_arg = req_str(args, "pattern");
    if (!pat_arg) return std::unexpected(std::move(pat_arg.error()));
    auto path_arg = opt_str(args, "path", ".");
    if (!path_arg) return std::unexpected(std::move(path_arg.error()));

    const std::string_view pattern = *pat_arg;
    const auto root = resolve_path(cwd, *path_arg);

    std::error_code ec;
    if (!std::filesystem::exists(root, ec) || ec) {
        return std::unexpected(std::format("path does not exist: {}", root.string()));
    }

    std::string out;
    std::size_t hits = 0;
    bool hit_limit = false;

    auto search_file = [&](const std::filesystem::path& fp, std::string_view rel) {
        if (is_binary_file(fp)) {
            return;
        }
        std::ifstream in(fp, std::ios::binary);
        if (!in) {
            return;
        }
        std::string line;
        std::size_t line_no = 0;
        while (std::getline(in, line)) {
            ++line_no;
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            if (line.contains(pattern)) {
                if (hits >= cfg::GREP_MAX_HITS) {
                    hit_limit = true;
                    return;
                }
                constexpr std::size_t max_line_chars = 2048;
                if (line.size() > max_line_chars) {
                    out += std::format("{}:{}: {}...\n", rel, line_no, std::string_view{line}.substr(0, max_line_chars));
                } else {
                    out += std::format("{}:{}: {}\n", rel, line_no, line);
                }
                ++hits;
            }
        }
    };

    if (std::filesystem::is_regular_file(root, ec) && !ec) {
        search_file(root, root.filename().string());
    } else if (std::filesystem::is_directory(root, ec) && !ec) {
        auto it = std::filesystem::recursive_directory_iterator(
            root, std::filesystem::directory_options::skip_permission_denied, ec);
        const std::filesystem::recursive_directory_iterator end;

        for (; !ec && it != end && !hit_limit; it.increment(ec)) {
            const auto& de = *it;
            std::error_code entry_ec;
            const bool is_dir = de.is_directory(entry_ec);
            if (is_dir) {
                if (is_skipped(de.path().filename().string(), WALK_SKIP_DIRS)) {
                    it.disable_recursion_pending();
                }
                continue;
            }
            if (!de.is_regular_file(entry_ec) || entry_ec) {
                continue;
            }
            const std::string rel = de.path().lexically_relative(root).generic_string();
            search_file(de.path(), rel);
        }
    } else {
        return std::unexpected(std::format("unsupported path type: {}", root.string()));
    }

    if (hits == 0) {
        return std::string{"no matches found"};
    }
    if (hit_limit) {
        out += std::format("[truncated at {} hits]", cfg::GREP_MAX_HITS);
    } else if (!out.empty() && out.back() == '\n') {
        out.pop_back();
    }
    return out;
}

[[nodiscard]] std::expected<std::string, std::string> tool_glob(
    const std::filesystem::path& cwd,
    const json::Value& args)
{
    auto pat_arg = req_str(args, "pattern");
    if (!pat_arg) return std::unexpected(std::move(pat_arg.error()));
    auto path_arg = opt_str(args, "path", ".");
    if (!path_arg) return std::unexpected(std::move(path_arg.error()));

    const std::string_view pattern = *pat_arg;
    const bool match_dirs = pattern.ends_with('/');
    const auto root = resolve_path(cwd, *path_arg);

    std::error_code ec;
    if (!std::filesystem::exists(root, ec) || ec) {
        return std::unexpected(std::format("path does not exist: {}", root.string()));
    }
    if (!std::filesystem::is_directory(root, ec) || ec) {
        return std::unexpected(std::format("not a directory: {}", root.string()));
    }

    std::vector<std::string> matches;
    bool hit_limit = false;

    auto it = std::filesystem::recursive_directory_iterator(
        root, std::filesystem::directory_options::skip_permission_denied, ec);
    const std::filesystem::recursive_directory_iterator end;

    for (; !ec && it != end; it.increment(ec)) {
        const auto& de = *it;
        std::error_code entry_ec;
        const bool is_dir = de.is_directory(entry_ec);
        if (is_dir && is_skipped(de.path().filename().string(), WALK_SKIP_DIRS)) {
            it.disable_recursion_pending();
            continue;
        }
        if (is_dir != match_dirs) {
            continue;
        }
        if (!is_dir && (!de.is_regular_file(entry_ec) || entry_ec)) {
            continue;
        }

        const std::string rel = de.path().lexically_relative(root).generic_string();
        if (glob_match(pattern, rel)) {
            if (matches.size() >= cfg::LS_MAX_ENTRIES) {
                hit_limit = true;
                break;
            }
            matches.push_back(rel);
        }
    }

    if (matches.empty()) {
        return std::string{"no matching files found"};
    }

    std::ranges::sort(matches);
    std::string out;
    for (const auto& m : matches) {
        out += m;
        out.push_back('\n');
    }
    if (hit_limit) {
        out += std::format("[truncated at {} entries]", cfg::LS_MAX_ENTRIES);
    } else if (!out.empty() && out.back() == '\n') {
        out.pop_back();
    }
    return out;
}

[[nodiscard]] std::expected<std::string, std::string> tool_write_artifact(const json::Value& args) {
    auto name_arg = req_str(args, "name");
    if (!name_arg) return std::unexpected(std::move(name_arg.error()));
    auto content_arg = req_str(args, "content", true);
    if (!content_arg) return std::unexpected(std::move(content_arg.error()));

    auto safe_name = sanitize_artifact_name(*name_arg);
    if (!safe_name) return std::unexpected(std::move(safe_name.error()));

    const std::filesystem::path out_path =
        std::filesystem::path(std::format("{}/{}", artifact_base_dir(), *safe_name))
            .lexically_normal();

    if (auto wr = write_file_bytes(out_path, *content_arg); !wr) {
        return std::unexpected(std::move(wr.error()));
    }
    return out_path.string();
}

[[nodiscard]] std::expected<std::string, std::string> tool_web_search(const json::Value& args) {
    auto query_arg = req_str(args, "query");
    if (!query_arg) return std::unexpected(std::move(query_arg.error()));

    auto res = search::web_search(*query_arg);
    if (!res) return std::unexpected(std::move(res.error()));
    if (res->empty()) {
        return std::string{"No search results found."};
    }

    std::string out;
    for (const auto [idx, r] : *res | std::views::enumerate) {
        if (idx > 0) {
            out += "\n\n";
        }
        out += std::format("[{}] {}\nURL: {}", static_cast<std::size_t>(idx) + 1, r.title, r.url);
        if (!r.snippet.empty()) {
            out += std::format("\n{}", r.snippet);
        }
    }
    return out;
}

[[nodiscard]] std::expected<std::string, std::string> tool_mkdir(
    const std::filesystem::path& cwd,
    const json::Value& args)
{
    auto path_arg = req_str(args, "path");
    if (!path_arg) return std::unexpected(std::move(path_arg.error()));
    const auto p = resolve_path(cwd, *path_arg);
    std::error_code ec;
    const bool created = std::filesystem::create_directories(p, ec);
    if (ec) {
        return std::unexpected(std::format("mkdir {} failed: {}", p.string(), ec.message()));
    }
    if (!std::filesystem::is_directory(p, ec) || ec) {
        return std::unexpected(std::format("path exists and is not a directory: {}", p.string()));
    }
    return std::format("{} {}", created ? "created" : "exists", p.string());
}

inline constexpr std::string_view DEFINITIONS_PROMPT =
R"TOOLS(You are a function calling AI model. You are provided with function signatures within <tools></tools> XML tags. You may call one or more functions to assist with the user query. Don't make assumptions about what values to plug into functions. Here are the available tools: <tools>
{"type": "function", "function": {"name": "pwd", "description": "Print current working directory.", "parameters": {"type": "object", "properties": {}, "required": []}}}
{"type": "function", "function": {"name": "cd", "description": "Change working directory.", "parameters": {"type": "object", "properties": {"path": {"type": "string", "description": "Target directory path"}}, "required": ["path"]}}}
{"type": "function", "function": {"name": "ls", "description": "List directory entries (dirs first).", "parameters": {"type": "object", "properties": {"path": {"type": "string", "description": "Directory path (default '.')"}, "depth": {"type": "integer", "description": "Depth 1..3 (default 1)"}}, "required": []}}}
{"type": "function", "function": {"name": "mkdir", "description": "Create a directory and any missing parent directories.", "parameters": {"type": "object", "properties": {"path": {"type": "string", "description": "Directory path"}}, "required": ["path"]}}}
{"type": "function", "function": {"name": "read_file", "description": "Read numbered lines from a file.", "parameters": {"type": "object", "properties": {"path": {"type": "string", "description": "File path"}, "start_line": {"type": "integer", "description": "1-based start line (default 1)"}, "end_line": {"type": "integer", "description": "1-based end line (0 = default span)"}}, "required": ["path"]}}}
{"type": "function", "function": {"name": "write_file", "description": "Write full content to a file (with undo snapshot).", "parameters": {"type": "object", "properties": {"path": {"type": "string", "description": "File path"}, "content": {"type": "string", "description": "File content"}}, "required": ["path", "content"]}}}
{"type": "function", "function": {"name": "edit_file", "description": "Replace one exact occurrence of old_text with new_text (with undo snapshot).", "parameters": {"type": "object", "properties": {"path": {"type": "string", "description": "File path"}, "old_text": {"type": "string", "description": "Exact unique text to replace"}, "new_text": {"type": "string", "description": "Replacement text"}}, "required": ["path", "old_text", "new_text"]}}}
{"type": "function", "function": {"name": "grep", "description": "Recursively search non-binary files for a substring.", "parameters": {"type": "object", "properties": {"pattern": {"type": "string", "description": "Substring to match"}, "path": {"type": "string", "description": "File or directory path (default '.')"}}, "required": ["pattern"]}}}
{"type": "function", "function": {"name": "glob", "description": "Find files matching a glob pattern (*, ?, **).", "parameters": {"type": "object", "properties": {"pattern": {"type": "string", "description": "Glob pattern"}, "path": {"type": "string", "description": "Root directory (default '.')"}}, "required": ["pattern"]}}}
{"type": "function", "function": {"name": "write_artifact", "description": "Save a persistent artifact file under larness artifacts.", "parameters": {"type": "object", "properties": {"name": {"type": "string", "description": "Artifact filename"}, "content": {"type": "string", "description": "Artifact content"}}, "required": ["name", "content"]}}}
{"type": "function", "function": {"name": "web_search", "description": "Search the web via DuckDuckGo.", "parameters": {"type": "object", "properties": {"query": {"type": "string", "description": "Search query"}}, "required": ["query"]}}}
{"type": "function", "function": {"name": "fetch_url", "description": "Fetch and extract readable text from an HTTP/HTTPS URL.", "parameters": {"type": "object", "properties": {"url": {"type": "string", "description": "HTTP or HTTPS URL"}}, "required": ["url"]}}}
{"type": "function", "function": {"name": "run_cmd", "description": "Execute a shell command in cwd (prompts user for approval).", "parameters": {"type": "object", "properties": {"cmd": {"type": "string", "description": "Shell command"}}, "required": ["cmd"]}}}
{"type": "function", "function": {"name": "spawn_subagent", "description": "Delegate a focused subtask to an isolated subagent. Subagent responds starting with [done] or [failure] (with reasons) plus touched files.", "parameters": {"type": "object", "properties": {"role": {"type": "string", "description": "Subagent role"}, "prompt": {"type": "string", "description": "Subagent prompt"}}, "required": ["role", "prompt"]}}}
</tools> Use the following pydantic model json schema for each tool call you will make: {"properties": {"arguments": {"title": "Arguments", "type": "object"}, "name": {"title": "Name", "type": "string"}}, "required": ["arguments", "name"], "title": "FunctionCall", "type": "object"} For each function call return a json object with function name and arguments within <tool_call></tool_call> XML tags as follows:
<tool_call>
{"arguments": <args-dict>, "name": <function-name>}
</tool_call>)TOOLS";

} // namespace detail

} // namespace tools

export namespace tools {

using SubagentFn = std::function_ref<
    std::expected<std::string, std::string>(std::string_view role, std::string_view prompt)>;

[[nodiscard]] std::string_view definitions_prompt() noexcept
    post(r: !r.empty())
{
    return detail::DEFINITIONS_PROMPT;
}

struct FrameTrace {
    std::vector<std::string> touched_files;
    std::vector<std::string> cmds;
    std::size_t tool_calls{0};

    [[nodiscard]] std::string format_footer() const {
        if (touched_files.empty() && cmds.empty()) {
            return {};
        }
        std::string out;
        if (!touched_files.empty()) {
            out += "touched: ";
            for (const auto [idx, f] : touched_files | std::views::enumerate) {
                if (idx > 0) {
                    out += ", ";
                }
                out += f;
            }
        }
        if (!cmds.empty()) {
            if (!out.empty()) {
                out += " | ";
            }
            out += "cmds: ";
            for (const auto [idx, c] : cmds | std::views::enumerate) {
                if (idx > 0) {
                    out += ", ";
                }
                out += c;
            }
        }
        return out;
    }
};

class Registry {
public:
    explicit Registry(undo::TurnJournal& undo, sh::ShellRunner& shell) noexcept
        : undo_(undo)
        , shell_(shell) {}

    void push_trace() {
        traces_.emplace_back();
    }

    [[nodiscard]] FrameTrace pop_trace() {
        if (traces_.empty()) {
            return {};
        }
        FrameTrace top = std::move(traces_.back());
        traces_.pop_back();
        return top;
    }

    [[nodiscard]] std::expected<std::string, std::string> execute(
        std::string_view name,
        const json::Value& args,
        SubagentFn subagent_fn,
        std::stop_token stoken = {})
    {
        if (name.empty()) {
            return std::unexpected("tool name must not be empty");
        }
        if (!args.is_object() && !args.is_null()) {
            return std::unexpected("tool arguments must be a JSON object");
        }

        const auto& cwd = shell_.cwd();
        auto bump_calls = [&]() {
            if (!traces_.empty()) {
                ++traces_.back().tool_calls;
            }
        };

        if (name == "pwd") {
            bump_calls();
            return cwd.string();
        }
        if (name == "cd") {
            bump_calls();
            auto path = detail::req_str(args, "path");
            if (!path) return std::unexpected(std::move(path.error()));
            auto res = shell_.change_dir(*path);
            if (!res) return std::unexpected(std::move(res.error()));
            return res->string();
        }
        if (name == "ls") {
            bump_calls();
            return detail::tool_ls(cwd, args);
        }
        if (name == "mkdir") {
            bump_calls();
            auto res = detail::tool_mkdir(cwd, args);
            if (res && !traces_.empty()) {
                if (auto p = args.get_str("path")) {
                    record_touched(detail::resolve_path(cwd, *p).string());
                }
            }
            return res;
        }
        if (name == "read_file") {
            bump_calls();
            return detail::tool_read_file(cwd, args);
        }
        if (name == "write_file") {
            bump_calls();
            auto res = detail::tool_write_file(cwd, undo_, args);
            if (res && !traces_.empty()) {
                if (auto p = args.get_str("path")) {
                    record_touched(detail::resolve_path(cwd, *p).string());
                }
            }
            return res;
        }
        if (name == "edit_file") {
            bump_calls();
            auto res = detail::tool_edit_file(cwd, undo_, args);
            if (res && !traces_.empty()) {
                if (auto p = args.get_str("path")) {
                    record_touched(detail::resolve_path(cwd, *p).string());
                }
            }
            return res;
        }
        if (name == "grep") {
            bump_calls();
            return detail::tool_grep(cwd, args);
        }
        if (name == "glob") {
            bump_calls();
            return detail::tool_glob(cwd, args);
        }
        if (name == "write_artifact") {
            bump_calls();
            auto res = detail::tool_write_artifact(args);
            if (res && !traces_.empty()) {
                record_touched(*res);
            }
            return res;
        }
        if (name == "web_search") {
            bump_calls();
            return detail::tool_web_search(args);
        }
        if (name == "fetch_url") {
            bump_calls();
            auto url = detail::req_str(args, "url");
            if (!url) return std::unexpected(std::move(url.error()));
            return search::fetch_url(*url);
        }
        if (name == "run_cmd") {
            bump_calls();
            auto cmd = detail::req_str(args, "cmd");
            if (!cmd) return std::unexpected(std::move(cmd.error()));
            auto res = shell_.run_approved(*cmd, std::move(stoken));
            if (!traces_.empty()) {
                record_cmd(*cmd, res);
            }
            return res;
        }
        if (name == "spawn_subagent") {
            bump_calls();
            auto role = detail::req_str(args, "role");
            if (!role) return std::unexpected(std::move(role.error()));
            auto prompt = detail::req_str(args, "prompt");
            if (!prompt) return std::unexpected(std::move(prompt.error()));
            return subagent_fn(*role, *prompt);
        }

        return std::unexpected(std::format(
            "unknown tool '{}'. Available tools: pwd, cd, ls, mkdir, read_file, write_file, edit_file, grep, glob, write_artifact, web_search, fetch_url, run_cmd, spawn_subagent",
            name));
    }

private:
    static constexpr std::size_t MAX_TRACE_CMDS = 12;
    static constexpr std::size_t MAX_TRACE_CMD_LEN = 60;

    void record_touched(std::string path) {
        if (traces_.empty() || path.empty()) {
            return;
        }
        auto& files = traces_.back().touched_files;
        if (!std::ranges::contains(files, path)) {
            files.push_back(std::move(path));
        }
    }

    void record_cmd(std::string_view cmd, const std::expected<std::string, std::string>& res) {
        if (traces_.empty()) {
            return;
        }
        auto& cmds = traces_.back().cmds;
        if (cmds.size() >= MAX_TRACE_CMDS) {
            return;
        }

        std::string short_cmd;
        short_cmd.reserve(std::min(cmd.size(), MAX_TRACE_CMD_LEN));
        for (char c : cmd) {
            if (short_cmd.size() >= MAX_TRACE_CMD_LEN) {
                break;
            }
            short_cmd.push_back((c == '\n' || c == '\r') ? ' ' : c);
        }
        if (cmd.size() > MAX_TRACE_CMD_LEN) {
            short_cmd.replace(MAX_TRACE_CMD_LEN - 3, 3, "...");
        }

        std::string status;
        if (res) {
            std::string_view first_line = *res;
            if (const auto nl = first_line.find('\n'); nl != std::string_view::npos) {
                first_line = first_line.substr(0, nl);
            }
            if (first_line.starts_with("exit_code=")) {
                status = std::format("exit {}", first_line.substr(10));
            } else if (first_line.starts_with("[exit ") && first_line.ends_with(']')) {
                status = std::string(first_line.substr(1, first_line.size() - 2));
            } else {
                status = "ok";
            }
        } else {
            const auto& err = res.error();
            if (err.find("denied") != std::string::npos ||
                err.find("disallowed") != std::string::npos) {
                status = "denied";
            } else {
                status = "err";
            }
        }

        cmds.push_back(std::format("{} ({})", short_cmd, status));
    }

    undo::TurnJournal& undo_;
    sh::ShellRunner& shell_;
    std::vector<FrameTrace> traces_;
};

} // namespace tools
