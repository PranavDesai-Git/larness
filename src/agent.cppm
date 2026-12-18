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

[[nodiscard]] std::string strip_think_blocks(std::string_view sv) {
    constexpr std::string_view open_tag = "<think>";
    constexpr std::string_view close_tag = "</think>";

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

class ThinkStreamPrinter {
public:
    ThinkStreamPrinter() = default;
    ThinkStreamPrinter(const ThinkStreamPrinter&) = delete;
    ThinkStreamPrinter& operator=(const ThinkStreamPrinter&) = delete;

    ~ThinkStreamPrinter() {
        finish();
    }

    void feed(std::string_view piece) {
        if (piece.empty()) {
            return;
        }
        pending_.append(piece);
        if (drain(false)) {
            std::cout.flush();
        }
    }

    void finish() {
        bool flushed = drain(true);
        if (in_think_) {
            std::print(std::cout, "\033[0m");
            in_think_ = false;
            printed_any_ = true;
            flushed = true;
        }
        if (flushed) {
            std::cout.flush();
        }
    }

    [[nodiscard]] bool printed_any() const noexcept {
        return printed_any_;
    }

private:
    static constexpr std::string_view OPEN_TAG = "<think>";
    static constexpr std::string_view CLOSE_TAG = "</think>";

    std::string pending_;
    bool in_think_ = false;
    bool printed_any_ = false;

    void emit(std::string_view sv) {
        if (!sv.empty()) {
            std::print(std::cout, "{}", sv);
            printed_any_ = true;
        }
    }

    bool drain(bool flush_all) {
        bool emitted = false;
        std::size_t pos = 0;
        while (pos < pending_.size()) {
            const std::string_view rem = std::string_view{pending_}.substr(pos);
            const std::size_t lt = rem.find('<');
            if (lt == std::string_view::npos) {
                emit(rem);
                emitted = true;
                pos = pending_.size();
                break;
            }
            if (lt > 0) {
                emit(rem.substr(0, lt));
                emitted = true;
                pos += lt;
                continue;
            }

            const std::string_view tag = in_think_ ? CLOSE_TAG : OPEN_TAG;
            if (rem.starts_with(tag)) {
                if (in_think_) {
                    emit(CLOSE_TAG);
                    emit("\033[0m");
                    in_think_ = false;
                } else {
                    emit("\033[2m");
                    emit(OPEN_TAG);
                    in_think_ = true;
                }
                emitted = true;
                pos += tag.size();
                continue;
            }

            if (!flush_all && tag.starts_with(rem)) {
                break;
            }

            emit("<");
            emitted = true;
            ++pos;
        }
        pending_.erase(0, pos);
        return emitted;
    }
};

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

        std::string tool_trace;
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
                    std::println(std::cerr, "[warn] failed to record run memory: {}", add_res.error());
                }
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
                auto exec_res = execute_tool_call(session_, tc, subagent_cb, "tool", stoken);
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
            llm::SessionFrame frame;
            bool trace_popped = false;

            StackFrameGuard(
                llm::Session& s,
                tools::Registry& t,
                std::size_t& d,
                llm::SessionFrame f) noexcept
                : session(s), tools(t), depth(d), frame(std::move(f)) {}

            StackFrameGuard(const StackFrameGuard&) = delete;
            StackFrameGuard& operator=(const StackFrameGuard&) = delete;

            [[nodiscard]] tools::FrameTrace pop_trace() {
                if (trace_popped) {
                    return {};
                }
                trace_popped = true;
                return tools.pop_trace();
            }

            ~StackFrameGuard() {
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
        StackFrameGuard frame_guard{session_, tools_, subagent_depth_, std::move(*frame_res)};

        const std::string_view depth_rule = (subagent_depth_ < cfg::MAX_SUBAGENT_DEPTH)
            ? "You may delegate focused subtasks with spawn_subagent if needed, or solve directly."
            : "Maximum subagent depth reached: do NOT call spawn_subagent.";

        session_.set_system_prompt(std::format(
            "You are a focused subagent acting as: {}.\n"
            "Complete ONLY the assigned subtask using the available tools.\n"
            "{}\n\n"
            "STRICT OUTPUT CONTRACT:\n"
            "- When finished, respond with NO tool calls.\n"
            "- Line 1 MUST be literally `[done]` or `[failure]`.\n"
            "- If `[done]`: add 1-2 concise sentences summarizing changes/findings.\n"
            "- If `[failure]`: list the exact reasons, errors seen, and what you tried.\n\n"
            "{}\n{}",
            role,
            depth_rule,
            probe::format_env_block(env_),
            tools::definitions_prompt()));
        session_.append_message("user", std::string{prompt});

        std::println(std::cout, "\n[subagent: {} (depth {})]", role, subagent_depth_);

        const std::string log_tag = std::format("subagent:{}", role);
        auto subagent_cb = [this, &stoken](std::string_view r, std::string_view p)
            -> std::expected<std::string, std::string> {
            return run_subagent(r, p, stoken);
        };

        for (std::size_t iter = 0; iter < cfg::SUBAGENT_MAX_ITERS; ++iter) {
            if (sys::sigint_requested() || stoken.stop_requested()) {
                return std::unexpected("Subagent interrupted");
            }

            auto reply_res = generate_streamed_reply(stoken);
            if (!reply_res) {
                if (sys::sigint_requested() || stoken.stop_requested()) {
                    return std::unexpected("Subagent interrupted");
                }
                return std::unexpected(std::move(reply_res.error()));
            }

            auto calls = extract_tool_calls(*reply_res);
            if (calls.empty()) {
                if (sys::sigint_requested() || stoken.stop_requested()) {
                    return std::unexpected("Subagent interrupted");
                }
                const auto trace = frame_guard.pop_trace();
                return normalize_subagent_result(*reply_res, false, false, trace.format_footer());
            }

            if (sys::sigint_requested() || stoken.stop_requested()) {
                return std::unexpected("Subagent interrupted");
            }

            for (const auto& tc : calls) {
                (void)execute_tool_call(session_, tc, subagent_cb, log_tag, stoken);
                if (sys::sigint_requested() || stoken.stop_requested()) {
                    return std::unexpected("Subagent interrupted");
                }
            }
        }

        const auto trace = frame_guard.pop_trace();
        return normalize_subagent_result("", true, false, trace.format_footer());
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
        std::expected<std::string, std::string> reply_res = std::unexpected(std::string{});
        bool printed_any = false;
        {
            ThinkStreamPrinter printer;
            reply_res = session_.generate_reply(
                [&printer](std::string_view tok) { printer.feed(tok); },
                cfg::MAX_GEN_TOKENS,
                stoken);
            printed_any = printer.printed_any();
            printer.finish();
        }
        if (printed_any) {
            std::println(std::cout, "");
        }
        return reply_res;
    }

    std::expected<std::string, std::string> execute_tool_call(
        llm::Session& session,
        const ParsedToolCall& tc,
        tools::SubagentFn subagent_fn,
        std::string_view log_tag,
        std::stop_token stoken)
    {
        auto exec_res = tools_.execute(tc.name, tc.args, subagent_fn, stoken);
        const std::size_t bytes = exec_res ? exec_res->size() : exec_res.error().size();
        std::println(std::cout, "[{}] {} -> {} ({} bytes)",
                     log_tag, tc.name, exec_res ? "ok" : "err", bytes);

        json::Object resp_obj;
        resp_obj.emplace_back("name", json::Value{tc.name});
        resp_obj.emplace_back(
            "result",
            json::Value{exec_res ? *exec_res : std::format("error: {}", exec_res.error())});

        session.append_message(
            "tool",
            std::format("<tool_response>{}</tool_response>",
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
};

} // namespace agent
