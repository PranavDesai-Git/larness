export module agent;

import std;
import config;
import sys;
import json;
import probe;
import undo;
import memory;
import shell;
import llm;
import tools;
import tui;

export namespace agent {

struct ParsedToolCall {
    std::string name;
    json::Value args;
};

[[nodiscard]] std::vector<ParsedToolCall> extract_tool_calls(std::string_view text);

[[nodiscard]] std::string normalize_subagent_result(
    std::string_view raw_reply,
    bool hit_limit,
    bool interrupted,
    std::string_view trace_footer);

} // namespace agent

namespace {

[[nodiscard]] constexpr char ascii_lower(char c) noexcept {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

[[nodiscard]] constexpr bool starts_with_ci(std::string_view sv, std::string_view prefix) noexcept {
    if (sv.size() < prefix.size()) {
        return false;
    }
    for (std::size_t i = 0; i < prefix.size(); ++i) {
        if (ascii_lower(sv[i]) != ascii_lower(prefix[i])) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] constexpr std::string_view trim_ws(std::string_view sv) noexcept {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' || sv.front() == '\n')) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r' || sv.back() == '\n')) {
        sv.remove_suffix(1);
    }
    return sv;
}

[[nodiscard]] std::string_view strip_markdown_fences(std::string_view sv) noexcept {
    sv = trim_ws(sv);
    if (sv.starts_with("```")) {
        const std::size_t nl = sv.find('\n');
        if (nl != std::string_view::npos) {
            sv.remove_prefix(nl + 1);
            sv = trim_ws(sv);
        }
    }
    if (sv.ends_with("```")) {
        sv.remove_suffix(3);
        sv = trim_ws(sv);
    }
    return sv;
}

[[nodiscard]] std::size_t find_balanced_json_object_end(std::string_view sv, std::size_t start) noexcept {
    if (start >= sv.size() || sv[start] != '{') {
        return std::string_view::npos;
    }
    int depth = 0;
    bool in_string = false;
    bool escaped = false;
    for (std::size_t i = start; i < sv.size(); ++i) {
        const char ch = sv[i];
        if (in_string) {
            if (escaped) {
                escaped = false;
            } else if (ch == '\\') {
                escaped = true;
            } else if (ch == '"') {
                in_string = false;
            }
            continue;
        }
        if (ch == '"') {
            in_string = true;
        } else if (ch == '{') {
            ++depth;
        } else if (ch == '}') {
            --depth;
            if (depth == 0) {
                return i + 1;
            }
        }
    }
    return std::string_view::npos;
}

[[nodiscard]] std::optional<agent::ParsedToolCall> parse_tool_call_value(
    const json::Value& v,
    bool require_arguments)
{
    if (!v.is_object()) {
        return std::nullopt;
    }
    const auto name_sv = v.get_str("name");
    if (!name_sv || name_sv->empty()) {
        return std::nullopt;
    }

    const json::Value* args_ptr = v.get("arguments");
    if (require_arguments && args_ptr == nullptr) {
        return std::nullopt;
    }

    json::Value args{json::Object{}};
    if (args_ptr != nullptr && !args_ptr->is_null()) {
        if (args_ptr->is_object()) {
            args = *args_ptr;
        } else if (const auto args_str = args_ptr->as_str()) {
            const std::string_view trimmed = trim_ws(*args_str);
            if (!trimmed.empty()) {
                auto parsed_args = json::parse(trimmed);
                if (!parsed_args || !parsed_args->is_object()) {
                    return std::nullopt;
                }
                args = std::move(*parsed_args);
            }
        } else {
            return std::nullopt;
        }
    }

    return agent::ParsedToolCall{
        .name = std::string{*name_sv},
        .args = std::move(args),
    };
}

[[nodiscard]] std::optional<agent::ParsedToolCall> parse_tool_call_block(std::string_view raw) {
    const std::string_view cleaned = strip_markdown_fences(raw);
    if (cleaned.empty()) {
        return std::nullopt;
    }

    if (auto parsed = json::parse(cleaned)) {
        return parse_tool_call_value(*parsed, false);
    }

    for (std::size_t i = 0; i < cleaned.size(); ++i) {
        if (cleaned[i] != '{') {
            continue;
        }
        const std::size_t end = find_balanced_json_object_end(cleaned, i);
        if (end == std::string_view::npos) {
            continue;
        }
        if (auto parsed = json::parse(cleaned.substr(i, end - i))) {
            if (auto tc = parse_tool_call_value(*parsed, false)) {
                return tc;
            }
        }
    }
    return std::nullopt;
}

[[nodiscard]] std::string strip_tag_blocks(
    std::string_view sv,
    std::string_view open_tag,
    std::string_view close_tag)
{
    std::string out;
    out.reserve(sv.size());
    std::size_t pos = 0;
    while (pos < sv.size()) {
        const std::size_t open_pos = sv.find(open_tag, pos);
        if (open_pos == std::string_view::npos) {
            out.append(sv.substr(pos));
            break;
        }
        out.append(sv.substr(pos, open_pos - pos));
        const std::size_t close_pos = sv.find(close_tag, open_pos + open_tag.size());
        if (close_pos == std::string_view::npos) {
            break;
        }
        pos = close_pos + close_tag.size();
    }
    return out;
}

[[nodiscard]] std::string strip_think_blocks(std::string_view sv) {
    return strip_tag_blocks(sv, "<think>", "</think>");
}

[[nodiscard]] std::string_view strip_past_runs_prefix(std::string_view sv) noexcept {
    constexpr std::string_view open_tag = "<past_successful_runs>";
    constexpr std::string_view close_tag = "</past_successful_runs>";
    sv = trim_ws(sv);
    if (sv.starts_with(open_tag)) {
        if (const std::size_t close_pos = sv.find(close_tag, open_tag.size());
            close_pos != std::string_view::npos)
        {
            sv.remove_prefix(close_pos + close_tag.size());
            sv = trim_ws(sv);
        }
    }
    return sv;
}

[[nodiscard]] std::string truncate_utf8(std::string_view sv, std::size_t max_bytes) {
    if (sv.size() <= max_bytes) {
        return std::string{sv};
    }
    if (max_bytes <= 3) {
        return std::string{sv.substr(0, max_bytes)};
    }
    std::size_t cut = max_bytes - 3;
    while (cut > 0 && (static_cast<unsigned char>(sv[cut]) & 0xC0u) == 0x80u) {
        --cut;
    }
    std::string out{sv.substr(0, cut)};
    out.append("...");
    return out;
}

[[nodiscard]] std::string make_run_summary(std::string_view reply) {
    std::string stripped = strip_think_blocks(reply);
    std::string_view sv = trim_ws(stripped);
    if (sv.empty()) {
        sv = trim_ws(reply);
    }
    return truncate_utf8(sv, 600);
}

[[nodiscard]] std::string format_trace_entry(const agent::ParsedToolCall& tc, bool ok) {
    return std::format("{}({}) -> {}", tc.name, truncate_utf8(json::dump(tc.args), 80), ok ? "ok" : "err");
}

[[nodiscard]] std::string summarize_tool_args(const json::Value& args) {
    if (!args.is_object()) {
        return {};
    }
    constexpr std::array<std::string_view, 7> priority_keys{
        "pattern", "query", "url", "cmd", "role", "name", "path"
    };
    std::string raw;
    for (std::string_view key : priority_keys) {
        if (const auto val = args.get_str(key); val && !val->empty()) {
            raw = std::string{*val};
            break;
        }
    }
    if (raw.empty()) {
        if (const auto* obj = args.as_object(); obj && !obj->empty()) {
            raw = json::dump(args);
        } else {
            return {};
        }
    }
    std::string collapsed;
    collapsed.reserve(raw.size());
    bool prev_ws = false;
    for (char c : raw) {
        if (c == '\r' || c == '\n' || c == '\t' || c == ' ') {
            if (!collapsed.empty() && !prev_ws) {
                collapsed.push_back(' ');
            }
            prev_ws = true;
        } else {
            collapsed.push_back(c);
            prev_ws = false;
        }
    }
    while (!collapsed.empty() && collapsed.back() == ' ') {
        collapsed.pop_back();
    }
    return truncate_utf8(collapsed, 60);
}

[[nodiscard]] std::string format_bytes_concise(std::size_t n) {
    if (n < 1024) {
        return std::format("{} bytes", n);
    }
    if (n < 1024ULL * 1024ULL) {
        return std::format("{:.1f} KB", static_cast<double>(n) / 1024.0);
    }
    return std::format("{:.1f} MB", static_cast<double>(n) / (1024.0 * 1024.0));
}

[[nodiscard]] std::string extract_nvim_short(std::string_view nvim_ver) {
    nvim_ver = trim_ws(nvim_ver);
    if (nvim_ver.empty()) {
        return {};
    }
    for (std::size_t i = 0; i < nvim_ver.size(); ++i) {
        if (nvim_ver[i] >= '0' && nvim_ver[i] <= '9') {
            std::size_t j = i;
            int dots = 0;
            while (j < nvim_ver.size()) {
                const char c = nvim_ver[j];
                if (c >= '0' && c <= '9') {
                    ++j;
                } else if (c == '.' && dots == 0) {
                    ++dots;
                    ++j;
                } else {
                    break;
                }
            }
            if (j > i && nvim_ver[j - 1] != '.') {
                return std::format("nvim {}", nvim_ver.substr(i, j - i));
            }
            break;
        }
    }
    return "nvim";
}

[[nodiscard]] std::optional<std::pair<std::string, std::string>> parse_tool_response_payload(
    std::string_view raw)
{
    constexpr std::string_view open_tag = "<tool_response>";
    constexpr std::string_view close_tag = "</tool_response>";
    std::string_view sv = trim_ws(raw);
    if (sv.starts_with(open_tag)) {
        sv.remove_prefix(open_tag.size());
        if (const std::size_t close_pos = sv.rfind(close_tag); close_pos != std::string_view::npos) {
            sv = sv.substr(0, close_pos);
        }
    }
    sv = trim_ws(sv);
    auto parsed = json::parse(sv);
    if (!parsed || !parsed->is_object()) {
        return std::nullopt;
    }
    std::string name = std::string{parsed->get_str("name").value_or("tool")};
    std::string result;
    if (const auto res_str = parsed->get_str("result")) {
        result = std::string{*res_str};
    } else if (const auto* res_val = parsed->get("result")) {
        result = json::dump(*res_val);
    }
    return std::pair{std::move(name), std::move(result)};
}

} // namespace

namespace agent {

std::vector<ParsedToolCall> extract_tool_calls(std::string_view text) {
    constexpr std::string_view open_tag = "<tool_call>";
    constexpr std::string_view close_tag = "</tool_call>";

    std::vector<ParsedToolCall> calls;
    std::size_t pos = 0;
    bool found_tag = false;

    while (pos < text.size()) {
        const std::size_t open_pos = text.find(open_tag, pos);
        if (open_pos == std::string_view::npos) {
            break;
        }
        found_tag = true;
        const std::size_t body_start = open_pos + open_tag.size();
        const std::size_t close_pos = text.find(close_tag, body_start);

        const std::string_view body = (close_pos == std::string_view::npos)
            ? text.substr(body_start)
            : text.substr(body_start, close_pos - body_start);

        if (auto tc = parse_tool_call_block(body)) {
            calls.push_back(std::move(*tc));
        }

        if (close_pos == std::string_view::npos) {
            break;
        }
        pos = close_pos + close_tag.size();
    }

    if (found_tag) {
        return calls;
    }

    // Fallback when no <tool_call> tags exist: scan for standalone {"name": ..., "arguments": ...}.
    const std::string visible_owned = strip_think_blocks(text);
    const std::string_view visible = visible_owned;
    for (std::size_t i = 0; i < visible.size();) {
        if (visible[i] != '{') {
            ++i;
            continue;
        }
        const std::size_t end = find_balanced_json_object_end(visible, i);
        if (end == std::string_view::npos) {
            ++i;
            continue;
        }
        if (auto parsed = json::parse(visible.substr(i, end - i))) {
            if (auto tc = parse_tool_call_value(*parsed, true)) {
                calls.push_back(std::move(*tc));
            }
            i = end;
        } else {
            ++i;
        }
    }

    return calls;
}

std::string normalize_subagent_result(
    std::string_view raw_reply,
    bool hit_limit,
    bool interrupted,
    std::string_view trace_footer)
{
    const std::string stripped = strip_think_blocks(raw_reply);
    std::string_view body = trim_ws(stripped);

    std::string out;
    if (interrupted) {
        out = "[failure]\nSubagent interrupted.";
        if (!body.empty()) {
            out.push_back('\n');
            out.append(body);
        }
    } else if (hit_limit) {
        constexpr std::string_view fail_tag = "[failure]";
        if (starts_with_ci(body, fail_tag)) {
            body = trim_ws(body.substr(fail_tag.size()));
        }
        out = "[failure]\n";
        out.append(body.empty() ? "Subagent reached max tool iterations without finishing." : body);
    } else {
        constexpr std::string_view done_tag = "[done]";
        constexpr std::string_view fail_tag = "[failure]";
        if (starts_with_ci(body, done_tag)) {
            out = "[done]";
            out.append(body.substr(done_tag.size()));
        } else if (starts_with_ci(body, fail_tag)) {
            out = "[failure]";
            out.append(body.substr(fail_tag.size()));
        } else if (body.empty()) {
            out = "[failure]\nSubagent returned an empty response.";
        } else {
            out = "[done]\n";
            out.append(body);
        }
    }

    if (!trace_footer.empty()) {
        out.push_back('\n');
        out.append(trace_footer);
    }
    return out;
}

[[nodiscard]] bool contains_ci(std::string_view hay, std::string_view needle) noexcept {
    if (needle.empty() || hay.size() < needle.size()) {
        return false;
    }
    for (std::size_t i = 0; i + needle.size() <= hay.size(); ++i) {
        if (starts_with_ci(hay.substr(i), needle)) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool is_plan_only_prompt(std::string_view p) noexcept {
    return contains_ci(p, "just plan") || contains_ci(p, "dont do any work") ||
           contains_ci(p, "don't do any work") || contains_ci(p, "only plan") ||
           contains_ci(p, "do not execute");
}

[[nodiscard]] bool should_nudge_parent_tool_call(
    std::string_view user_prompt,
    std::string_view reply) noexcept
{
    if (is_plan_only_prompt(user_prompt)) {
        return false;
    }
    const bool deferred_reply =
        contains_ci(reply, "i will proceed") ||
        contains_ci(reply, "i will now") ||
        contains_ci(reply, "i'll now") ||
        contains_ci(reply, "proceed with spawning") ||
        contains_ci(reply, "here's a high-level overview") ||
        contains_ci(reply, "let me know when") ||
        contains_ci(reply, "i will keep you updated");
    const bool action_prompt =
        contains_ci(user_prompt, "go ahead") ||
        contains_ci(user_prompt, "start spawning") ||
        contains_ci(user_prompt, "spawn ") ||
        contains_ci(user_prompt, "write ") ||
        contains_ci(user_prompt, "edit ") ||
        contains_ci(user_prompt, "create ") ||
        contains_ci(user_prompt, "build ") ||
        contains_ci(user_prompt, "fix ");
    return deferred_reply || action_prompt;
}

} // namespace agent

export namespace agent {

class Agent {
public:
    Agent(const Agent&) = delete;
    Agent& operator=(const Agent&) = delete;
    Agent(Agent&&) = delete;
    Agent& operator=(Agent&&) = delete;

    static std::expected<std::unique_ptr<Agent>, std::string> create(llm::Engine& engine) {
        auto session_res = llm::Session::create(engine, cfg::N_CTX);
        if (!session_res) {
            return std::unexpected(std::move(session_res.error()));
        }

        auto env = probe::gather();
        auto ptr = std::unique_ptr<Agent>(new Agent(engine, std::move(*session_res), std::move(env)));
        ptr->set_system_prompt();
        return ptr;
    }

    void set_system_prompt() {
        session_.set_system_prompt(std::format(
            "{}\n{}\n{}",
            cfg::SYSTEM_PROMPT,
            probe::format_env_block(env_),
            tools::definitions_prompt()));
    }

    [[nodiscard]] std::expected<std::string, std::string> run_turn(
        std::string_view user_prompt,
        std::stop_token stoken = {})
    {
        if (trim_ws(user_prompt).empty()) {
            return std::unexpected("prompt must not be empty");
        }

        turn_counter_ = std::max(turn_counter_ + 1, undo_.last_undoable_turn().value_or(0) + 1);
        if (auto res = undo_.begin_turn(turn_counter_); !res) {
            return std::unexpected(std::move(res.error()));
        }

        const auto matches = memory_.query(user_prompt, shell_.cwd().string());
        std::string user_msg;
        if (!matches.empty()) {
            user_msg = std::format("{}\n{}", memory_.format_context(matches), user_prompt);
        } else {
            user_msg = std::string{user_prompt};
        }
        session_.append_message("user", std::move(user_msg));
        tui::print_user_prompt(user_prompt);

        std::string tool_trace;
        bool nudged_action = false;
        for (std::size_t iter = 0; iter < cfg::MAX_TOOL_ITERS; ++iter) {
            if (sys::sigint_requested() || stoken.stop_requested()) {
                return std::unexpected("Generation interrupted");
            }

            auto reply_res = generate_streamed_reply(stoken);
            if (!reply_res) {
                return std::unexpected(std::move(reply_res.error()));
            }

            auto calls = extract_tool_calls(*reply_res);
            if (calls.empty()) {
                if (sys::sigint_requested() || stoken.stop_requested()) {
                    return *reply_res;
                }
                if (!nudged_action && tool_trace.empty() && iter + 1 < cfg::MAX_TOOL_ITERS &&
                    should_nudge_parent_tool_call(user_prompt, *reply_res))
                {
                    nudged_action = true;
                    tui::print_warn("model described action without calling a tool; nudging...");
                    session_.append_message(
                        "user",
                        "You responded in prose without calling any tool. Do NOT describe what you will do—"
                        "emit a <tool_call>{\"name\": ..., \"arguments\": {...}}</tool_call> right now to execute the first concrete step.");
                    continue;
                }
                // Only auto-record runs that actually exercised tools so zero-tool chat/hallucinations
                // never pollute ~/.local/share/larness/runs.bin.
                if (!tool_trace.empty()) {
                    mem::RunRecord rec{
                        .turn_id = turn_counter_,
                        .timestamp = std::chrono::duration_cast<std::chrono::seconds>(
                                         std::chrono::system_clock::now().time_since_epoch())
                                         .count(),
                        .rating = 1,
                        .cwd = shell_.cwd().string(),
                        .prompt = std::string{user_prompt},
                        .summary = make_run_summary(*reply_res),
                        .tool_trace = std::move(tool_trace),
                    };
                    if (auto add_res = memory_.add(std::move(rec))) {
                        last_recorded_turn_ = turn_counter_;
                    } else {
                        tui::print_warn(std::format("failed to record run memory: {}", add_res.error()));
                    }
                }
                using kv_t = decltype(session_.kv_used());
                tui::print_turn_footer(
                    static_cast<std::uint32_t>(std::max<kv_t>(0, session_.kv_used())),
                    session_.n_ctx(),
                    session_.last_tok_per_sec(),
                    undo_.touched_count(),
                    undo_.last_undoable_turn());
                return *reply_res;
            }

            if (sys::sigint_requested() || stoken.stop_requested()) {
                return std::unexpected("Turn interrupted");
            }

            auto subagent_cb = [this, &stoken](std::string_view role, std::string_view prompt)
                -> std::expected<std::string, std::string> {
                return run_subagent(role, prompt, stoken);
            };

            for (const auto& tc : calls) {
                auto exec_res = execute_tool_call(session_, tc, subagent_cb, stoken);
                if (!tool_trace.empty()) {
                    tool_trace.append("; ");
                }
                tool_trace.append(format_trace_entry(tc, exec_res.has_value()));
                if (sys::sigint_requested() || stoken.stop_requested()) {
                    return std::unexpected("Turn interrupted");
                }
            }
        }

        return std::format(
            "[Reached maximum tool iteration limit ({}) without a final response. Tools: {}]",
            cfg::MAX_TOOL_ITERS,
            tool_trace.empty() ? "none" : tool_trace);
    }

    [[nodiscard]] std::expected<std::string, std::string> run_subagent(
        std::string_view role,
        std::string_view prompt,
        std::stop_token stoken = {})
    {
        if (trim_ws(role).empty() || trim_ws(prompt).empty()) {
            return std::unexpected("subagent role and prompt must not be empty");
        }
        if (subagent_depth_ >= cfg::MAX_SUBAGENT_DEPTH) {
            return std::string{"[failure]\nMaximum subagent call depth reached."};
        }

        std::error_code tmp_ec;
        auto tmp_dir = std::filesystem::temp_directory_path(tmp_ec);
        if (tmp_ec || tmp_dir.empty()) {
            tmp_dir = "/tmp";
        }
        const std::filesystem::path kv_path = tmp_dir / std::format(
            "larness_frame_{:x}_d{}_t{}.kv",
            frame_nonce_,
            subagent_depth_ + 1,
            ++frame_seq_);

        auto frame_res = session_.push_frame(kv_path);
        if (!frame_res) {
            return std::unexpected(std::move(frame_res.error()));
        }

        struct StackFrameGuard {
            llm::Session& session;
            tools::Registry& tools;
            std::size_t& depth;
            std::string_view role;
            llm::SessionFrame frame;
            bool trace_popped = false;
            bool end_printed = true;

            StackFrameGuard(
                llm::Session& s,
                tools::Registry& t,
                std::size_t& d,
                std::string_view r,
                llm::SessionFrame f) noexcept
                : session(s), tools(t), depth(d), role(r), frame(std::move(f)) {}

            StackFrameGuard(const StackFrameGuard&) = delete;
            StackFrameGuard& operator=(const StackFrameGuard&) = delete;

            void mark_started() noexcept {
                end_printed = false;
            }

            void print_end(std::string_view result) {
                if (!end_printed) {
                    end_printed = true;
                    tui::print_subagent_end(role, depth, result);
                }
            }

            [[nodiscard]] tools::FrameTrace pop_trace() {
                if (trace_popped) {
                    return {};
                }
                trace_popped = true;
                return tools.pop_trace();
            }

            ~StackFrameGuard() {
                if (!end_printed) {
                    tui::print_subagent_end(role, depth, "[failure]\nSubagent interrupted.");
                    end_printed = true;
                }
                if (!trace_popped) {
                    (void)tools.pop_trace();
                    trace_popped = true;
                }
                if (depth > 0) {
                    --depth;
                }
                session.pop_frame(std::move(frame));
            }
        };

        tools_.push_trace();
        ++subagent_depth_;
        StackFrameGuard frame_guard{session_, tools_, subagent_depth_, role, std::move(*frame_res)};

        const std::string_view depth_rule = (subagent_depth_ < cfg::MAX_SUBAGENT_DEPTH)
            ? "You may delegate focused subtasks with spawn_subagent if needed, or solve directly."
            : "Maximum subagent depth reached: do NOT call spawn_subagent.";

        session_.set_system_prompt(std::format(
            "You are a focused subagent acting as: {}.\n"
            "Current working directory: {}\n"
            "Complete ONLY the assigned subtask using the available tools.\n"
            "{}\n\n"
            "STRICT OUTPUT CONTRACT:\n"
            "- Actually perform edits/checks with tools (write_file, edit_file, mkdir, read_file, run_cmd); never claim [done] from imagination.\n"
            "- When finished, respond with NO tool calls.\n"
            "- Line 1 MUST be literally `[done]` or `[failure]`.\n"
            "- If `[done]`: add 1-2 concise sentences summarizing verified changes/findings.\n"
            "- If `[failure]`: list the exact reasons, errors seen, and what you tried.\n\n"
            "{}\n{}",
            role,
            shell_.cwd().string(),
            depth_rule,
            probe::format_env_block(env_),
            tools::definitions_prompt()));
        session_.append_message("user", std::string{prompt});

        tui::print_subagent_start(role, subagent_depth_);
        frame_guard.mark_started();

        auto subagent_cb = [this, &stoken](std::string_view r, std::string_view p)
            -> std::expected<std::string, std::string> {
            return run_subagent(r, p, stoken);
        };

        std::size_t sub_tool_calls = 0;
        bool nudged_zero_tools = false;
        for (std::size_t iter = 0; iter < cfg::SUBAGENT_MAX_ITERS; ++iter) {
            if (sys::sigint_requested() || stoken.stop_requested()) {
                return std::unexpected("Subagent interrupted");
            }

            auto reply_res = generate_streamed_reply(stoken);
            if (!reply_res) {
                if (sys::sigint_requested() || stoken.stop_requested()) {
                    return std::unexpected("Subagent interrupted");
                }
                frame_guard.print_end(std::format("[failure]\n{}", reply_res.error()));
                return std::unexpected(std::move(reply_res.error()));
            }

            auto calls = extract_tool_calls(*reply_res);
            if (calls.empty()) {
                if (sys::sigint_requested() || stoken.stop_requested()) {
                    return std::unexpected("Subagent interrupted");
                }
                if (sub_tool_calls == 0) {
                    if (!nudged_zero_tools && iter + 1 < cfg::SUBAGENT_MAX_ITERS) {
                        nudged_zero_tools = true;
                        tui::print_warn("subagent made 0 tool calls; nudging to execute tools");
                        session_.append_message(
                            "user",
                            "You made 0 tool calls. Do NOT pretend work is done from memory. "
                            "Execute the subtask using tools (write_file, edit_file, mkdir, read_file, run_cmd, etc.) "
                            "or respond with [failure] explaining why.");
                        continue;
                    }
                    const auto trace = frame_guard.pop_trace();
                    const std::string footer = trace.format_footer().empty()
                        ? std::string{"touched: none | cmds: none"}
                        : trace.format_footer();
                    const std::string out = std::format(
                        "[failure]\nSubagent exited without calling any tools (0 tool calls, 0 files touched).\n{}",
                        footer);
                    frame_guard.print_end(out);
                    return out;
                }

                const auto trace = frame_guard.pop_trace();
                const std::string footer = trace.format_footer().empty()
                    ? std::string{"touched: none | cmds: none"}
                    : trace.format_footer();
                std::string out = normalize_subagent_result(*reply_res, false, false, footer);
                frame_guard.print_end(out);
                return out;
            }

            if (sys::sigint_requested() || stoken.stop_requested()) {
                return std::unexpected("Subagent interrupted");
            }

            for (const auto& tc : calls) {
                ++sub_tool_calls;
                (void)execute_tool_call(session_, tc, subagent_cb, stoken);
                if (sys::sigint_requested() || stoken.stop_requested()) {
                    return std::unexpected("Subagent interrupted");
                }
            }
        }

        const auto trace = frame_guard.pop_trace();
        const std::string footer = trace.format_footer().empty()
            ? std::string{"touched: none | cmds: none"}
            : trace.format_footer();
        std::string out = normalize_subagent_result("", true, false, footer);
        frame_guard.print_end(out);
        return out;
    }

    [[nodiscard]] std::expected<std::string, std::string> undo_last_turn() {
        const auto last_turn = undo_.last_undoable_turn();
        auto res = undo_.undo_last_turn();
        if (!res) {
            return res;
        }
        if (last_turn) {
            if (auto rm_res = memory_.remove_by_turn(*last_turn); !rm_res) {
                *res += std::format("warning: failed to purge memory for turn {}: {}\n",
                                    *last_turn, rm_res.error());
            }
            if (last_recorded_turn_ && *last_recorded_turn_ == *last_turn) {
                last_recorded_turn_.reset();
            }
        }
        return res;
    }

    [[nodiscard]] std::expected<bool, std::string> mark_good() {
        return memory_.boost_last(2);
    }

    void reset_session() {
        session_.clear_history_keep_system();
    }

    [[nodiscard]] std::string status_line() const {
        const auto last_undo = undo_.last_undoable_turn();
        const std::string undo_str = last_undo ? std::format("turn {}", *last_undo) : "none";
        return std::format(
            "model: {} | ctx: {}/{} | cwd: {} | memory: {} runs | undo: {}",
            engine_.model_info(),
            session_.kv_used(),
            session_.n_ctx(),
            shell_.cwd().string(),
            memory_.size(),
            undo_str);
    }

    void set_show_think(bool v) noexcept {
        show_think_ = v;
    }

    [[nodiscard]] bool show_think() const noexcept {
        return show_think_;
    }

    void print_banner() const {
        const std::string info = engine_.model_info();
        std::string_view model_name = info;
        std::string_view model_size;
        if (const std::size_t lp = info.rfind(" ("); lp != std::string::npos && info.ends_with(')')) {
            model_name = std::string_view{info}.substr(0, lp);
            model_size = std::string_view{info}.substr(lp + 2, info.size() - lp - 3);
        }

        const std::string nvim_short = extract_nvim_short(env_.nvim_version);
        using kv_t = decltype(session_.kv_used());
        tui::print_banner(
            model_name,
            model_size,
            env_.distro,
            env_.pkg_manager,
            nvim_short,
            shell_.cwd().string(),
            static_cast<std::uint32_t>(std::max<kv_t>(0, session_.kv_used())),
            session_.n_ctx(),
            memory_.size(),
            undo_.last_undoable_turn());
    }

    [[nodiscard]] bool has_undo() const noexcept {
        return undo_.last_undoable_turn().has_value();
    }

    [[nodiscard]] bool has_runs() const noexcept {
        return memory_.size() > 0;
    }

    [[nodiscard]] std::string format_convo_markdown() const {
        std::string out;
        auto append_section = [&](std::string_view header, std::string_view body) {
            if (!out.empty()) {
                out.push_back('\n');
            }
            out.append(header);
            out.append("\n\n");
            out.append(body);
            out.push_back('\n');
        };

        for (const auto& msg : session_.history()) {
            if (msg.role == "system") {
                continue;
            }
            if (msg.role == "user") {
                const std::string_view trimmed = trim_ws(msg.content);
                if (trimmed.starts_with("<tool_response>")) {
                    std::string tool_name = "tool";
                    std::string result_text;
                    if (const auto parsed = parse_tool_response_payload(msg.content)) {
                        tool_name = parsed->first;
                        result_text = parsed->second;
                    } else {
                        result_text = std::string{trimmed};
                    }
                    const std::string truncated = truncate_utf8(trim_ws(result_text), 600);
                    const std::string_view fence = truncated.contains("```") ? "~~~~" : "```";
                    const std::string header = std::format("### tool: {}", tool_name);
                    const std::string body = std::format("{}text\n{}\n{}", fence, truncated, fence);
                    append_section(header, body);
                    continue;
                }
                const std::string_view body = strip_past_runs_prefix(msg.content);
                if (!body.empty()) {
                    append_section("## you", body);
                }
                continue;
            }
            if (msg.role == "assistant") {
                std::string cleaned = show_think_
                    ? std::string{msg.content}
                    : strip_think_blocks(msg.content);
                cleaned = strip_tag_blocks(cleaned, "<tool_call>", "</tool_call>");
                const std::string_view body = trim_ws(cleaned);
                if (!body.empty()) {
                    append_section("## larness", body);
                }
                continue;
            }
            if (msg.role == "tool") {
                std::string tool_name = "tool";
                std::string result_text;
                if (const auto parsed = parse_tool_response_payload(msg.content)) {
                    tool_name = parsed->first;
                    result_text = parsed->second;
                } else {
                    result_text = std::string{trim_ws(msg.content)};
                }
                const std::string truncated = truncate_utf8(trim_ws(result_text), 600);
                const std::string_view fence = truncated.contains("```") ? "~~~~" : "```";
                const std::string header = std::format("### tool: {}", tool_name);
                const std::string body = std::format("{}text\n{}\n{}", fence, truncated, fence);
                append_section(header, body);
            }
        }
        return out;
    }

    [[nodiscard]] const probe::SystemInfo& env() const noexcept {
        return env_;
    }

    [[nodiscard]] std::uint64_t turn_counter() const noexcept {
        return turn_counter_;
    }

private:
    Agent(llm::Engine& engine, llm::Session session, probe::SystemInfo env)
        : engine_(engine)
        , session_(std::move(session))
        , env_(std::move(env))
        , undo_()
        , shell_()
        , memory_()
        , tools_(undo_, shell_)
        , turn_counter_(undo_.current_turn())
        , frame_nonce_(static_cast<std::uint64_t>(
              std::chrono::steady_clock::now().time_since_epoch().count())) {}

    [[nodiscard]] std::expected<std::string, std::string> generate_streamed_reply(
        std::stop_token stoken)
    {
        tui::AssistantRenderer renderer(show_think_, subagent_depth_);
        auto reply_res = session_.generate_reply(
            [&renderer](std::string_view tok) { renderer.feed(tok); },
            cfg::MAX_GEN_TOKENS,
            stoken);
        renderer.finish();
        return reply_res;
    }

    std::expected<std::string, std::string> execute_tool_call(
        llm::Session& session,
        const ParsedToolCall& tc,
        tools::SubagentFn subagent_fn,
        std::stop_token stoken)
    {
        auto exec_res = tools_.execute(tc.name, tc.args, subagent_fn, stoken);
        const std::string arg_summary = summarize_tool_args(tc.args);
        const std::string res_summary = exec_res
            ? format_bytes_concise(exec_res->size())
            : exec_res.error();
        tui::print_tool_call(tc.name, arg_summary, exec_res.has_value(), res_summary, subagent_depth_);
        if (tc.name == "edit_file" && exec_res.has_value()) {
            const auto old_s = tc.args.get_str("old_text");
            const auto new_s = tc.args.get_str("new_text");
            if (old_s && new_s) {
                tui::print_diff_preview(*old_s, *new_s, 8, subagent_depth_);
            }
        }

        json::Object resp_obj;
        resp_obj.emplace_back("name", json::Value{tc.name});
        resp_obj.emplace_back(
            "result",
            json::Value{exec_res ? *exec_res : std::format("error: {}", exec_res.error())});

        session.append_message(
            "user",
            std::format("<tool_response>\n{}\n</tool_response>",
                        json::dump(json::Value{std::move(resp_obj)})));

        return exec_res;
    }

    llm::Engine& engine_;
    llm::Session session_;
    probe::SystemInfo env_;
    undo::TurnJournal undo_;
    sh::ShellRunner shell_;
    mem::RunStore memory_;
    tools::Registry tools_;
    std::uint64_t turn_counter_{0};
    std::optional<std::uint64_t> last_recorded_turn_;
    std::size_t subagent_depth_{0};
    std::uint64_t frame_seq_{0};
    std::uint64_t frame_nonce_{0};
    bool show_think_{false};
};

} // namespace agent
