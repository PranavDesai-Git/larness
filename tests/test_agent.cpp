import std;
import agent;
import json;

namespace {

struct TestRunner {
    int total_sections = 0;
    int failed_sections = 0;
    int current_failures = 0;

    void check(bool cond, std::string_view msg,
               std::source_location loc = std::source_location::current()) {
        if (!cond) {
            ++current_failures;
            std::println(std::cerr, "  FAIL ({}:{}): {}", loc.file_name(), loc.line(), msg);
        }
    }

    template <typename T, typename U>
    void check_eq(const T& actual, const U& expected, std::string_view label,
                  std::source_location loc = std::source_location::current()) {
        if (!(actual == expected)) {
            ++current_failures;
            std::println(std::cerr, "  FAIL ({}:{}): {} (got '{}', expected '{}')",
                         loc.file_name(), loc.line(), label, actual, expected);
        }
    }

    template <typename Fn>
    void section(std::string_view name, Fn&& fn) {
        ++total_sections;
        current_failures = 0;
        fn(*this);
        if (current_failures == 0) {
            std::println("[PASS] {}", name);
        } else {
            ++failed_sections;
            std::println("[FAIL] {} ({} assertion{} failed)",
                         name, current_failures, current_failures == 1 ? "" : "s");
        }
    }
};

void test_extract_single_tool_call(TestRunner& t) {
    const auto calls = agent::extract_tool_calls(R"(<tool_call>{"name":"pwd","arguments":{}}</tool_call>)");
    t.check_eq(calls.size(), std::size_t{1}, "single tool_call count");
    if (calls.size() == 1) {
        t.check_eq(calls[0].name, std::string_view{"pwd"}, "single tool_call name");
        t.check(calls[0].args.is_object(), "single tool_call args is object");
        if (const auto* obj = calls[0].args.as_object()) {
            t.check(obj->empty(), "single tool_call args object is empty");
        }
    }
}

void test_extract_multiple_tool_calls(TestRunner& t) {
    constexpr std::string_view reply =
        "Let me check both.\n"
        "<tool_call>{\"name\":\"read_file\",\"arguments\":{\"path\":\"src/main.cpp\",\"limit\":20}}</tool_call>\n"
        "And current directory:\n"
        "<tool_call>{\"name\":\"pwd\",\"arguments\":{}}</tool_call>\n";

    const auto calls = agent::extract_tool_calls(reply);
    t.check_eq(calls.size(), std::size_t{2}, "multiple tool_call count");
    if (calls.size() == 2) {
        t.check_eq(calls[0].name, std::string_view{"read_file"}, "first call name");
        t.check(calls[0].args.get_str("path") == std::optional<std::string_view>{"src/main.cpp"}, "first call path");
        t.check(calls[0].args.get_int("limit") == std::optional<std::int64_t>{20}, "first call limit");

        t.check_eq(calls[1].name, std::string_view{"pwd"}, "second call name");
        t.check(calls[1].args.is_object(), "second call args is object");
    }
}

void test_extract_markdown_fenced_tool_call(TestRunner& t) {
    constexpr std::string_view reply =
        "<tool_call>\n"
        "```json\n"
        "{\"name\":\"glob\",\"arguments\":{\"pattern\":\"src/*.cppm\"}}\n"
        "```\n"
        "</tool_call>";

    const auto calls = agent::extract_tool_calls(reply);
    t.check_eq(calls.size(), std::size_t{1}, "fenced tool_call count");
    if (calls.size() == 1) {
        t.check_eq(calls[0].name, std::string_view{"glob"}, "fenced tool_call name");
        t.check(calls[0].args.get_str("pattern") == std::optional<std::string_view>{"src/*.cppm"},
                "fenced tool_call pattern");
    }

    constexpr std::string_view bare_fence_reply =
        "<tool_call>```\n{\"name\":\"pwd\",\"arguments\":{}}\n```</tool_call>";
    const auto bare_calls = agent::extract_tool_calls(bare_fence_reply);
    t.check_eq(bare_calls.size(), std::size_t{1}, "bare fenced tool_call count");
    if (bare_calls.size() == 1) {
        t.check_eq(bare_calls[0].name, std::string_view{"pwd"}, "bare fenced tool_call name");
    }
}

void test_extract_unclosed_tool_call_eof(TestRunner& t) {
    constexpr std::string_view complete_unclosed =
        "Running now:\n<tool_call>{\"name\":\"pwd\",\"arguments\":{\"verbose\":true}}";
    const auto calls = agent::extract_tool_calls(complete_unclosed);
    t.check_eq(calls.size(), std::size_t{1}, "unclosed complete tool_call count");
    if (calls.size() == 1) {
        t.check_eq(calls[0].name, std::string_view{"pwd"}, "unclosed complete tool_call name");
        t.check(calls[0].args.get_bool("verbose") == std::optional<bool>{true},
                "unclosed complete tool_call arg");
    }

    constexpr std::string_view truncated_unclosed =
        "<tool_call>{\"name\":\"pwd\",\"arguments\":{";
    const auto empty_calls = agent::extract_tool_calls(truncated_unclosed);
    t.check(empty_calls.empty(), "unclosed truncated JSON produces no calls");
}

void test_extract_stringified_arguments(TestRunner& t) {
    constexpr std::string_view reply =
        R"(<tool_call>{"name":"list_dir","arguments":"{\"path\": \".\"}"}</tool_call>)";

    const auto calls = agent::extract_tool_calls(reply);
    t.check_eq(calls.size(), std::size_t{1}, "stringified args count");
    if (calls.size() == 1) {
        t.check_eq(calls[0].name, std::string_view{"list_dir"}, "stringified args name");
        t.check(calls[0].args.is_object(), "stringified args parsed to object");
        t.check(calls[0].args.get_str("path") == std::optional<std::string_view>{"."},
                "stringified args path");
    }

    constexpr std::string_view whitespace_args =
        R"(<tool_call>{"name":"pwd","arguments":"   "}</tool_call>)";
    const auto ws_calls = agent::extract_tool_calls(whitespace_args);
    t.check_eq(ws_calls.size(), std::size_t{1}, "whitespace stringified args count");
    if (ws_calls.size() == 1) {
        t.check(ws_calls[0].args.is_object(), "whitespace stringified args yields empty object");
        if (const auto* obj = ws_calls[0].args.as_object()) {
            t.check(obj->empty(), "whitespace stringified args object is empty");
        }
    }
}

void test_extract_fallback_bare_json_ignores_think(TestRunner& t) {
    constexpr std::string_view reply =
        "<think>\n"
        "Maybe I should call {\"name\":\"think_only\",\"arguments\":{\"x\":1}}.\n"
        "</think>\n"
        "Non-tool object {\"name\":\"missing_args\"} should be skipped.\n"
        "Actual call: {\"name\":\"read_file\",\"arguments\":{\"path\":\"CMakeLists.txt\",\"note\":\"brace } inside\"}}";

    const auto calls = agent::extract_tool_calls(reply);
    t.check_eq(calls.size(), std::size_t{1}, "fallback bare JSON count");
    if (calls.size() == 1) {
        t.check_eq(calls[0].name, std::string_view{"read_file"}, "fallback bare JSON name");
        t.check(calls[0].args.get_str("path") == std::optional<std::string_view>{"CMakeLists.txt"},
                "fallback bare JSON path");
        t.check(calls[0].args.get_str("note") == std::optional<std::string_view>{"brace } inside"},
                "fallback bare JSON handles brace inside string");
    }

    // When <tool_call> tags exist, fallback bare JSON outside tags is not parsed.
    constexpr std::string_view tagged_plus_bare =
        "<tool_call>{\"name\":\"pwd\",\"arguments\":{}}</tool_call>\n"
        "{\"name\":\"should_ignore\",\"arguments\":{}}";
    const auto tagged_calls = agent::extract_tool_calls(tagged_plus_bare);
    t.check_eq(tagged_calls.size(), std::size_t{1}, "tagged reply does not trigger bare JSON fallback");
    if (tagged_calls.size() == 1) {
        t.check_eq(tagged_calls[0].name, std::string_view{"pwd"}, "tagged reply keeps only tagged call");
    }
}

void test_normalize_done_and_failure_tags(TestRunner& t) {
    t.check_eq(
        agent::normalize_subagent_result("[DONE] finished", false, false, ""),
        std::string_view{"[done] finished"},
        "normalize [DONE] without footer");

    t.check_eq(
        agent::normalize_subagent_result("[DONE] finished", false, false, "[trace] pwd({}) -> ok"),
        std::string_view{"[done] finished\n[trace] pwd({}) -> ok"},
        "normalize [DONE] with footer");

    t.check_eq(
        agent::normalize_subagent_result("[Failure]\nmissing header", false, false, "[trace] read_file -> err"),
        std::string_view{"[failure]\nmissing header\n[trace] read_file -> err"},
        "normalize [Failure] with footer");
}

void test_normalize_strips_think_blocks(TestRunner& t) {
    constexpr std::string_view raw = "<think>internal noise</think>\n[done]\nfixed init.lua";
    t.check_eq(
        agent::normalize_subagent_result(raw, false, false, ""),
        std::string_view{"[done]\nfixed init.lua"},
        "normalize strips <think> block");

    constexpr std::string_view raw_with_footer =
        "  <think>step 1\nstep 2</think>\n\n[DONE]\nupdated config  ";
    t.check_eq(
        agent::normalize_subagent_result(raw_with_footer, false, false, "trace: 1 step"),
        std::string_view{"[done]\nupdated config\ntrace: 1 step"},
        "normalize strips <think>, normalizes tag, appends footer");
}

void test_normalize_untagged_and_empty(TestRunner& t) {
    t.check_eq(
        agent::normalize_subagent_result("fixed config", false, false, ""),
        std::string_view{"[done]\nfixed config"},
        "normalize untagged reply prepends [done]");

    t.check_eq(
        agent::normalize_subagent_result("fixed config", false, false, "footer"),
        std::string_view{"[done]\nfixed config\nfooter"},
        "normalize untagged reply with footer");

    t.check_eq(
        agent::normalize_subagent_result("", false, false, ""),
        std::string_view{"[failure]\nSubagent returned an empty response."},
        "normalize empty string");

    t.check_eq(
        agent::normalize_subagent_result("   \n\t  ", false, false, ""),
        std::string_view{"[failure]\nSubagent returned an empty response."},
        "normalize whitespace-only string");

    t.check_eq(
        agent::normalize_subagent_result("<think>only internal reasoning</think>", false, false, ""),
        std::string_view{"[failure]\nSubagent returned an empty response."},
        "normalize think-only reply as empty");
}

void test_normalize_hit_limit(TestRunner& t) {
    t.check_eq(
        agent::normalize_subagent_result("[done]\npartial changes", true, false, "trace: limit"),
        std::string_view{"[failure]\n[done]\npartial changes\ntrace: limit"},
        "hit_limit forces [failure] prefix");

    t.check_eq(
        agent::normalize_subagent_result("[Failure]\nalready tagged", true, false, "trace: limit"),
        std::string_view{"[failure]\nalready tagged\ntrace: limit"},
        "hit_limit deduplicates existing [failure] prefix");

    t.check_eq(
        agent::normalize_subagent_result("", true, false, "trace: limit"),
        std::string_view{"[failure]\nSubagent reached max tool iterations without finishing.\ntrace: limit"},
        "hit_limit with empty reply uses fallback message");
}

void test_normalize_interrupted(TestRunner& t) {
    t.check_eq(
        agent::normalize_subagent_result("", false, true, "trace: abort"),
        std::string_view{"[failure]\nSubagent interrupted.\ntrace: abort"},
        "interrupted empty reply");

    t.check_eq(
        agent::normalize_subagent_result("partial output", false, true, "trace: abort"),
        std::string_view{"[failure]\nSubagent interrupted.\npartial output\ntrace: abort"},
        "interrupted non-empty reply");

    t.check_eq(
        agent::normalize_subagent_result("partial output", true, true, "trace: abort"),
        std::string_view{"[failure]\nSubagent interrupted.\npartial output\ntrace: abort"},
        "interrupted takes precedence over hit_limit");
}

} // namespace

int main() {
    TestRunner runner;

    runner.section("extract_tool_calls: single block", test_extract_single_tool_call);
    runner.section("extract_tool_calls: multiple blocks", test_extract_multiple_tool_calls);
    runner.section("extract_tool_calls: markdown fenced block", test_extract_markdown_fenced_tool_call);
    runner.section("extract_tool_calls: unclosed block at EOF", test_extract_unclosed_tool_call_eof);
    runner.section("extract_tool_calls: stringified arguments", test_extract_stringified_arguments);
    runner.section("extract_tool_calls: fallback bare JSON ignores think", test_extract_fallback_bare_json_ignores_think);

    runner.section("normalize_subagent_result: [DONE] and [Failure] tags", test_normalize_done_and_failure_tags);
    runner.section("normalize_subagent_result: strips <think> blocks", test_normalize_strips_think_blocks);
    runner.section("normalize_subagent_result: untagged and empty", test_normalize_untagged_and_empty);
    runner.section("normalize_subagent_result: hit_limit forces failure", test_normalize_hit_limit);
    runner.section("normalize_subagent_result: interrupted forces failure", test_normalize_interrupted);

    std::println("Summary: {}/{} sections passed",
                 runner.total_sections - runner.failed_sections,
                 runner.total_sections);
    return runner.failed_sections == 0 ? 0 : 1;
}
