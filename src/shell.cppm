export module shell;

import std;
import config;
import sys;

namespace {

inline constexpr std::array ERROR_INDICATORS = {
    std::string_view{"error:"},
    std::string_view{"fatal error:"},
    std::string_view{"undefined reference"},
    std::string_view{"CMake Error"},
    std::string_view{"FAILED:"},
    std::string_view{"ninja: error:"},
    std::string_view{"Error:"},
    std::string_view{"lua:"},
    std::string_view{"E5113"},
    std::string_view{"collect2:"},
};

inline constexpr std::string_view SHELL_META_CHARS = "|;&><`$\n()";

inline constexpr std::array INTERACTIVE_BINS = {
    std::string_view{"sudo"},
    std::string_view{"su"},
    std::string_view{"doas"},
    std::string_view{"pacman"},
    std::string_view{"apt"},
    std::string_view{"apt-get"},
    std::string_view{"dnf"},
    std::string_view{"yay"},
    std::string_view{"paru"},
};

[[nodiscard]] bool is_error_line(std::string_view line) noexcept {
    return std::ranges::any_of(ERROR_INDICATORS, [line](std::string_view marker) {
        return line.contains(marker);
    });
}

[[nodiscard]] bool is_var_assignment(std::string_view tok) noexcept {
    const auto eq = tok.find('=');
    if (eq == std::string_view::npos || eq == 0) {
        return false;
    }
    const auto name = tok.substr(0, eq);
    const auto is_ident_start = [](char c) noexcept {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
    };
    const auto is_ident_char = [&](char c) noexcept {
        return is_ident_start(c) || (c >= '0' && c <= '9');
    };
    if (!is_ident_start(name.front())) {
        return false;
    }
    return std::ranges::all_of(name.substr(1), is_ident_char);
}

[[nodiscard]] std::string extract_base_binary(std::string_view cmd) {
    constexpr std::string_view ws = " \t\r\n";
    std::size_t pos = 0;
    while (pos < cmd.size()) {
        pos = cmd.find_first_not_of(ws, pos);
        if (pos == std::string_view::npos) {
            break;
        }
        const auto end = cmd.find_first_of(ws, pos);
        auto tok = (end == std::string_view::npos)
            ? cmd.substr(pos)
            : cmd.substr(pos, end - pos);
        pos = (end == std::string_view::npos) ? cmd.size() : end;

        if (tok == "env" || is_var_assignment(tok)) {
            continue;
        }
        if (tok.size() >= 2 && ((tok.front() == '\'' && tok.back() == '\'') ||
                                (tok.front() == '"' && tok.back() == '"'))) {
            tok = tok.substr(1, tok.size() - 2);
        }
        if (const auto slash = tok.rfind('/'); slash != std::string_view::npos) {
            tok = tok.substr(slash + 1);
        }
        return std::string(tok);
    }
    return {};
}

} // namespace

export namespace sh {

[[nodiscard]] std::string filter_build_output(const std::string_view raw,
                                              const std::size_t max_bytes = cfg::CMD_CONTEXT_MAX_BYTES)
    post(r: raw.size() > max_bytes || r == raw)
{
    if (raw.size() <= max_bytes) {
        return std::string(raw);
    }

    std::vector<std::string_view> lines;
    for (std::size_t pos = 0; pos < raw.size();) {
        const auto nl = raw.find('\n', pos);
        if (nl == std::string_view::npos) {
            lines.push_back(raw.substr(pos));
            break;
        }
        lines.push_back(raw.substr(pos, nl - pos));
        pos = nl + 1;
    }

    if (lines.empty()) {
        return std::format("[... truncated {} bytes ...]", raw.size());
    }

    struct LineSlice {
        std::size_t index;
        std::string_view text;
    };

    const std::size_t error_budget = max_bytes / 2;
    std::vector<LineSlice> err_items;
    std::size_t err_bytes = 0;

    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (!is_error_line(lines[i])) {
            continue;
        }
        const std::size_t sep = err_items.empty() ? 0 : 1;
        if (err_bytes + sep + lines[i].size() <= error_budget) {
            err_items.push_back({i, lines[i]});
            err_bytes += sep + lines[i].size();
        } else {
            if (err_items.empty() && error_budget > 0) {
                err_items.push_back({i, lines[i].substr(0, error_budget)});
                err_bytes = error_budget;
            }
            break;
        }
    }

    constexpr std::size_t marker_reserve = 40;
    const std::size_t after_err = (max_bytes > err_bytes) ? (max_bytes - err_bytes) : 0;
    const std::size_t tail_budget =
        (after_err > marker_reserve) ? (after_err - marker_reserve) : after_err;

    std::size_t tail_start = lines.size();
    std::size_t tail_bytes = 0;
    for (std::size_t i = lines.size(); i-- > 0;) {
        const std::size_t sep = (tail_start < lines.size()) ? 1 : 0;
        if (tail_bytes + sep + lines[i].size() > tail_budget) {
            break;
        }
        tail_bytes += sep + lines[i].size();
        tail_start = i;
    }

    std::string_view tail_partial;
    if (tail_start == lines.size() && tail_budget > 0) {
        const auto last = lines.back();
        const auto take = std::min(last.size(), tail_budget);
        tail_partial = last.substr(last.size() - take);
        tail_bytes = tail_partial.size();
    }

    // Avoid repeating error lines that are already present in the contiguous tail.
    if (tail_start < lines.size()) {
        std::erase_if(err_items, [tail_start](const LineSlice& item) {
            return item.index >= tail_start;
        });
        err_bytes = 0;
        for (std::size_t k = 0; k < err_items.size(); ++k) {
            err_bytes += (k > 0 ? 1 : 0) + err_items[k].text.size();
        }
    }

    const std::size_t kept_bytes = err_bytes + tail_bytes;
    const std::size_t truncated_bytes = (raw.size() > kept_bytes) ? (raw.size() - kept_bytes) : 0;

    std::string out;
    out.reserve(std::min(max_bytes + 64, raw.size()));

    for (std::size_t k = 0; k < err_items.size(); ++k) {
        if (k > 0) {
            out.push_back('\n');
        }
        out.append(err_items[k].text);
    }

    if (truncated_bytes > 0) {
        if (!out.empty()) {
            out.push_back('\n');
        }
        out.append(std::format("[... truncated {} bytes ...]", truncated_bytes));
    }

    if (!tail_partial.empty()) {
        if (!out.empty()) {
            out.push_back('\n');
        }
        out.append(tail_partial);
    } else {
        for (std::size_t i = tail_start; i < lines.size(); ++i) {
            if (!out.empty()) {
                out.push_back('\n');
            }
            out.append(lines[i]);
        }
    }

    return out;
}

class ShellRunner {
public:
    ShellRunner() = default;

    [[nodiscard]] const std::filesystem::path& cwd() const noexcept
        post(r: !r.empty())
    {
        return cwd_;
    }

    [[nodiscard]] std::expected<std::filesystem::path, std::string> change_dir(std::string_view target)
        post(r: !r || (*r == cwd_))
    {
        if (target.empty()) {
            return std::unexpected("Target directory path is empty.");
        }

        const std::string expanded = sys::expand_tilde(target);
        const std::filesystem::path p(expanded);
        const std::filesystem::path candidate = p.is_absolute() ? p : (cwd_ / p);

        std::error_code ec;
        if (!std::filesystem::exists(candidate, ec) || ec) {
            return std::unexpected(std::format("Directory does not exist: {}", candidate.string()));
        }
        if (!std::filesystem::is_directory(candidate, ec) || ec) {
            return std::unexpected(std::format("Not a directory: {}", candidate.string()));
        }

        auto resolved = std::filesystem::canonical(candidate, ec);
        if (ec) {
            resolved = candidate.lexically_normal();
            ec.clear();
        }
        const bool resolved_is_dir = std::filesystem::is_directory(resolved, ec) && !ec;
        contract_assert(resolved_is_dir);

        std::filesystem::current_path(resolved, ec);
        if (ec) {
            return std::unexpected(std::format("Failed to change directory to {}: {}",
                                               resolved.string(), ec.message()));
        }

        cwd_ = std::move(resolved);
        return cwd_;
    }

    [[nodiscard]] std::expected<std::string, std::string> run_approved(std::string_view cmd,
                                                                       std::stop_token stoken = {})
    {
        if (cmd.find_first_not_of(" \t\r\n") == std::string_view::npos) {
            return std::unexpected("Command is empty.");
        }

        const std::string cmd_str(cmd);
        const std::string bin = extract_base_binary(cmd);
        const bool has_meta = cmd.find_first_of(SHELL_META_CHARS) != std::string_view::npos;
        const bool is_always_prompt = std::ranges::contains(cfg::ALWAYS_PROMPT_BINS, bin);
        const bool allow_session_cache = !has_meta && !is_always_prompt && !bin.empty();

        if (denied_exact_.contains(cmd_str) ||
            (!has_meta && !bin.empty() && denied_bins_.contains(bin))) {
            return std::unexpected("Command disallowed for this session by user.");
        }

        const bool auto_approved =
            allowed_exact_.contains(cmd_str) ||
            (allow_session_cache && allowed_bins_.contains(bin));

        if (!auto_approved) {
            const auto approval = sys::prompt_tty_approval(cmd, allow_session_cache);
            if (!approval) {
                return std::unexpected(approval.error());
            }
            switch (*approval) {
                case sys::Approval::Once:
                    break;
                case sys::Approval::Deny:
                    return std::unexpected("Command denied by user.");
                case sys::Approval::AllowSession:
                    if (allow_session_cache) {
                        allowed_bins_.insert(bin);
                    } else {
                        allowed_exact_.insert(cmd_str);
                    }
                    break;
                case sys::Approval::DenySession:
                    if (!has_meta && !bin.empty()) {
                        denied_bins_.insert(bin);
                    } else {
                        denied_exact_.insert(cmd_str);
                    }
                    return std::unexpected("Command disallowed for this session by user.");
            }
        }

        const bool inherit_tty_stdin = std::ranges::contains(INTERACTIVE_BINS, bin);
        auto unwrap = [](auto&& r) -> std::expected<sys::CmdResult, std::string> {
            if constexpr (requires { r.has_value(); r.error(); *r; }) {
                if (!r) {
                    return std::unexpected(r.error());
                }
                return std::move(*r);
            } else {
                return std::forward<decltype(r)>(r);
            }
        };

        auto res_exp = unwrap(sys::run_shell_captured(
            cmd,
            cwd_.string(),
            true,
            cfg::CMD_IDLE_TIMEOUT_SEC,
            262144,
            inherit_tty_stdin,
            stoken));
        if (!res_exp) {
            return std::unexpected(res_exp.error());
        }
        const sys::CmdResult& res = *res_exp;

        std::string status = std::format("exit_code={}", res.exit_code);
        if (res.timed_out) {
            status += " [timed_out]";
        }
        if (res.interrupted) {
            status += " [interrupted]";
        }

        std::string filtered = filter_build_output(res.output);
        if (filtered.empty()) {
            return status;
        }
        return std::format("{}\n{}", status, filtered);
    }

private:
    std::filesystem::path cwd_ = std::filesystem::current_path();
    std::unordered_set<std::string> allowed_bins_;
    std::unordered_set<std::string> denied_bins_;
    std::unordered_set<std::string> allowed_exact_;
    std::unordered_set<std::string> denied_exact_;
};

} // namespace sh
