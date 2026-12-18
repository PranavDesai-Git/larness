import std;
import tui;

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

class CoutRedirectGuard {
public:
    CoutRedirectGuard() : orig_(std::cout.rdbuf(oss_.rdbuf())) {}

    CoutRedirectGuard(const CoutRedirectGuard&) = delete;
    CoutRedirectGuard& operator=(const CoutRedirectGuard&) = delete;

    ~CoutRedirectGuard() {
        std::cout.rdbuf(orig_);
    }

    [[nodiscard]] std::string str() const {
        return oss_.str();
    }

private:
    std::ostringstream oss_;
    std::streambuf* orig_ = nullptr;
};

template <typename Fn>
std::string capture_cout(Fn&& fn) {
    CoutRedirectGuard guard;
    fn();
    std::cout.flush();
    return guard.str();
}

void test_query_term(TestRunner& t) {
    const tui::TermInfo term = tui::query_term();
    t.check(term.cols >= 1 && term.rows >= 1, "query_term returns cols >= 1 && rows >= 1");
}

void test_assistant_renderer_suppresses_tool_call_chunked(TestRunner& t) {
    const std::string out = capture_cout([] {
        tui::AssistantRenderer renderer{false, 0};
        constexpr std::string_view payload =
            R"(<tool_call>{"name":"pwd","arguments":{}}</tool_call>)";
        for (std::size_t i = 0; i < payload.size(); i += 2) {
            const std::size_t len = std::min<std::size_t>(2, payload.size() - i);
            renderer.feed(payload.substr(i, len));
        }
        renderer.finish();
    });

    t.check(out.empty(), "chunked <tool_call> produces completely empty stdout");
    t.check(!out.contains("pwd"), "suppressed tool_call does not leak tool name");
    t.check(!out.contains("tool_call"), "suppressed tool_call does not leak tag");
}

void test_assistant_renderer_hides_think(TestRunner& t) {
    const std::string out = capture_cout([] {
        tui::AssistantRenderer renderer{false, 0};
        renderer.feed("<think>secret chain of thought</think>visible answer");
        renderer.finish();
    });

    t.check(!out.contains("secret chain of thought"),
            "show_think=false suppresses chain of thought");
    t.check(out.contains("◆ larness"), "show_think=false emits larness header");
    t.check(out.contains("visible answer"), "show_think=false emits visible answer");
}

void test_assistant_renderer_shows_think(TestRunner& t) {
    const std::string out = capture_cout([] {
        tui::AssistantRenderer renderer{true, 0};
        renderer.feed("<think>visible thought</think>answer");
        renderer.finish();
    });

    t.check(out.contains("visible thought"), "show_think=true preserves thought text");
    t.check(out.contains("◆ larness"), "show_think=true emits larness header");
    t.check(out.contains("answer"), "show_think=true emits answer");
}

void test_assistant_renderer_strips_stop_tokens(TestRunner& t) {
    const std::string im_end_out = capture_cout([] {
        tui::AssistantRenderer renderer{false, 0};
        constexpr std::string_view payload = "first reply<|im_end|>";
        for (std::size_t i = 0; i < payload.size(); i += 3) {
            const std::size_t len = std::min<std::size_t>(3, payload.size() - i);
            renderer.feed(payload.substr(i, len));
        }
        renderer.finish();
    });

    t.check(im_end_out.contains("first reply"), "text before <|im_end|> is emitted");
    t.check(!im_end_out.contains("<|im_end|>") && !im_end_out.contains("im_end"),
            "<|im_end|> trailing token is stripped");

    const std::string eot_out = capture_cout([] {
        tui::AssistantRenderer renderer{false, 0};
        renderer.feed("second reply<|eot_");
        renderer.feed("id|>");
        renderer.finish();
    });

    t.check(eot_out.contains("second reply"), "text before <|eot_id|> is emitted");
    t.check(!eot_out.contains("<|eot_id|>") && !eot_out.contains("eot_id"),
            "<|eot_id|> trailing token is stripped across chunks");
}

void test_print_helpers(TestRunner& t) {
    // print_banner
    {
        const std::string out = capture_cout([] {
            tui::print_banner(
                "qwen2.5-coder",
                "7B Q4",
                "Arch Linux",
                "pacman",
                "nvim 0.10",
                "/tmp/proj",
                1024,
                4096,
                3,
                std::uint64_t{2});
        });
        t.check(out.contains("larness"), "print_banner contains larness");
        t.check(out.contains("qwen2.5-coder"), "print_banner contains model_name");
        t.check(out.contains("7B Q4"), "print_banner contains model_size");
        t.check(out.contains("Arch Linux"), "print_banner contains distro");
        t.check(out.contains("25%"), "print_banner contains ctx percentage");
        t.check(out.contains("mem 3 runs"), "print_banner contains mem runs");
        t.check(out.contains("undo turn 2"), "print_banner contains undo turn");
    }

    // print_user_prompt
    {
        const std::string out = capture_cout([] {
            tui::print_user_prompt("inspect main.cpp\nand fix bug");
        });
        t.check(out.contains("┃"), "print_user_prompt contains bar marker");
        t.check(out.contains("inspect main.cpp"), "print_user_prompt contains first line");
        t.check(out.contains("and fix bug"), "print_user_prompt contains second line");
    }

    // print_tool_call
    {
        const std::string ok_out = capture_cout([] {
            tui::print_tool_call("read_file", "src/main.cpp", true, "42 lines");
        });
        t.check(ok_out.contains("⚙ read_file"), "print_tool_call contains tool name");
        t.check(ok_out.contains("src/main.cpp"), "print_tool_call contains args");
        t.check(ok_out.contains("✓"), "print_tool_call ok contains checkmark");
        t.check(ok_out.contains("42 lines"), "print_tool_call contains result");

        const std::string err_out = capture_cout([] {
            tui::print_tool_call("run_cmd", "false", false, "exit 1", 1);
        });
        t.check(err_out.contains("│ "), "print_tool_call indented contains vertical bar");
        t.check(err_out.contains("⚙ run_cmd"), "print_tool_call err contains tool name");
        t.check(err_out.contains("✗"), "print_tool_call err contains cross");
        t.check(err_out.contains("exit 1"), "print_tool_call err contains result");
    }

    // print_diff_preview
    {
        const std::string diff_out = capture_cout([] {
            tui::print_diff_preview("keep\nold line\nend", "keep\nnew line\nend");
        });
        t.check(diff_out.contains("- old line"), "print_diff_preview shows deleted line");
        t.check(diff_out.contains("+ new line"), "print_diff_preview shows added line");
        t.check(!diff_out.contains("keep"), "print_diff_preview omits unchanged head");

        const std::string same_out = capture_cout([] {
            tui::print_diff_preview("identical\n", "identical\n");
        });
        t.check(same_out.empty(), "print_diff_preview with equal inputs emits nothing");
    }

    // print_subagent_start and print_subagent_end
    {
        const std::string start_out = capture_cout([] {
            tui::print_subagent_start("reviewer", 1);
        });
        t.check(start_out.contains("╭─"), "print_subagent_start contains box corner");
        t.check(start_out.contains("subagent"), "print_subagent_start contains subagent");
        t.check(start_out.contains("reviewer"), "print_subagent_start contains role");
        t.check(start_out.contains("(depth 1)"), "print_subagent_start contains depth");

        const std::string end_done_out = capture_cout([] {
            tui::print_subagent_end("reviewer", 1, "[done]\nlooked good");
        });
        t.check(end_done_out.contains("╰─"), "print_subagent_end contains closing corner");
        t.check(end_done_out.contains("✓"), "print_subagent_end done contains checkmark");
        t.check(end_done_out.contains("[done]"), "print_subagent_end contains [done]");
        t.check(end_done_out.contains("reviewer"), "print_subagent_end contains role");
        t.check(end_done_out.contains("looked good"), "print_subagent_end contains summary");

        const std::string end_fail_out = capture_cout([] {
            tui::print_subagent_end("tester", 2, "[failure]\ntest failed");
        });
        t.check(end_fail_out.contains("✗"), "print_subagent_end failure contains cross");
        t.check(end_fail_out.contains("[failure]"), "print_subagent_end contains [failure]");
        t.check(end_fail_out.contains("test failed"), "print_subagent_end failure contains summary");
    }

    // print_turn_footer
    {
        const std::string out = capture_cout([] {
            tui::print_turn_footer(2048, 4096, 42.5, 1, std::uint64_t{7});
        });
        t.check(out.contains("ctx"), "print_turn_footer contains ctx");
        t.check(out.contains("50%"), "print_turn_footer contains ctx percentage");
        t.check(out.contains("42.5 tok/s"), "print_turn_footer contains tok/s");
        t.check(out.contains("1 file"), "print_turn_footer contains singular file count");
        t.check(out.contains("undo turn 7"), "print_turn_footer contains undo turn");
    }
}

} // namespace

int main() {
    TestRunner runner;

    runner.section("tui::query_term", test_query_term);
    runner.section("tui::AssistantRenderer suppresses chunked <tool_call>",
                   test_assistant_renderer_suppresses_tool_call_chunked);
    runner.section("tui::AssistantRenderer hides <think> when show_think=false",
                   test_assistant_renderer_hides_think);
    runner.section("tui::AssistantRenderer shows <think> when show_think=true",
                   test_assistant_renderer_shows_think);
    runner.section("tui::AssistantRenderer strips stop tokens",
                   test_assistant_renderer_strips_stop_tokens);
    runner.section("tui print helpers", test_print_helpers);

    std::println("Summary: {}/{} sections passed",
                 runner.total_sections - runner.failed_sections,
                 runner.total_sections);
    return runner.failed_sections == 0 ? 0 : 1;
}
