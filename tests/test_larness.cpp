#include <stdlib.h>
#include <unistd.h>

import std;
import config;
import sys;
import json;
import undo;
import search;
import memory;
import probe;
import shell;
import tools;

namespace fs = std::filesystem;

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

    template <typename T, typename E>
    bool check_ok(const std::expected<T, E>& res, std::string_view label,
                  std::source_location loc = std::source_location::current()) {
        if (!res.has_value()) {
            ++current_failures;
            std::println(std::cerr, "  FAIL ({}:{}): {} unexpected error: {}",
                         loc.file_name(), loc.line(), label, res.error());
            return false;
        }
        return true;
    }

    template <typename T, typename E>
    bool check_err(const std::expected<T, E>& res, std::string_view label,
                   std::source_location loc = std::source_location::current()) {
        if (res.has_value()) {
            ++current_failures;
            std::println(std::cerr, "  FAIL ({}:{}): {} expected error but succeeded",
                         loc.file_name(), loc.line(), label);
            return false;
        }
        return true;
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

struct TestEnvGuard {
    fs::path orig_cwd;
    std::optional<std::string> orig_home;
    fs::path root;
    fs::path home_dir;
    fs::path work_dir;

    TestEnvGuard() {
        std::error_code ec;
        orig_cwd = fs::current_path(ec);
        if (const char* h = ::getenv("HOME"); h != nullptr) {
            orig_home = std::string{h};
        }

        root = fs::path{std::format("/tmp/larness_test_{}", static_cast<long>(::getpid()))};
        home_dir = root / "home";
        work_dir = root / "work";

        fs::remove_all(root, ec);
        fs::create_directories(home_dir, ec);
        fs::create_directories(work_dir, ec);

        ::setenv("HOME", home_dir.c_str(), 1);
    }

    ~TestEnvGuard() {
        std::error_code ec;
        if (!orig_cwd.empty()) {
            fs::current_path(orig_cwd, ec);
        }
        if (orig_home.has_value()) {
            ::setenv("HOME", orig_home->c_str(), 1);
        } else {
            ::unsetenv("HOME");
        }
        fs::remove_all(root, ec);
    }

    TestEnvGuard(const TestEnvGuard&) = delete;
    TestEnvGuard& operator=(const TestEnvGuard&) = delete;
};

[[nodiscard]] std::expected<std::string, std::string> slurp_file(const fs::path& p) {
    std::ifstream in(p, std::ios::binary | std::ios::ate);
    if (!in) {
        return std::unexpected(std::format("failed to open {}", p.string()));
    }
    const auto sz = in.tellg();
    in.seekg(0, std::ios::beg);
    std::string out(static_cast<std::size_t>(sz), '\0');
    if (sz > 0 && !in.read(out.data(), sz)) {
        return std::unexpected(std::format("failed to read {}", p.string()));
    }
    return out;
}

void write_raw_file(const fs::path& p, std::string_view content) {
    std::error_code ec;
    if (p.has_parent_path()) {
        fs::create_directories(p.parent_path(), ec);
    }
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    out.flush();
}

void test_json(TestRunner& t) {
    // Primitives
    {
        auto v_null = json::parse("null");
        if (t.check_ok(v_null, "parse null")) {
            t.check(v_null->is_null(), "is_null");
        }

        auto v_true = json::parse(" true ");
        if (t.check_ok(v_true, "parse true")) {
            t.check(v_true->is_bool() && v_true->as_bool() == true, "as_bool true");
        }

        auto v_false = json::parse("\nfalse\t");
        if (t.check_ok(v_false, "parse false")) {
            t.check(v_false->is_bool() && v_false->as_bool() == false, "as_bool false");
        }

        auto v_int = json::parse("-9223372036854775808");
        if (t.check_ok(v_int, "parse min int64")) {
            t.check(v_int->is_int() && v_int->as_int() == std::numeric_limits<std::int64_t>::min(),
                    "min int64 value");
        }

        auto v_big_int = json::parse("9223372036854775807");
        if (t.check_ok(v_big_int, "parse max int64")) {
            t.check(v_big_int->is_int() && v_big_int->as_int() == std::numeric_limits<std::int64_t>::max(),
                    "max int64 value");
        }

        auto v_dbl = json::parse("1.25e-2");
        if (t.check_ok(v_dbl, "parse double")) {
            t.check(v_dbl->is_number() && !v_dbl->is_int(), "is double");
            t.check(v_dbl->as_double().has_value() && std::abs(*v_dbl->as_double() - 0.0125) < 1e-12,
                    "double value");
        }

        auto v_str = json::parse(R"("hello \"world\" \\ \/ \b\f\n\r\t")");
        if (t.check_ok(v_str, "parse escaped string")) {
            t.check(v_str->as_str() == "hello \"world\" \\ / \b\f\n\r\t", "escaped string value");
        }
    }

    // Arrays and nested objects
    {
        constexpr std::string_view input = R"({
            "arr": [1, true, null, {"nested": "ok"}],
            "dup": 10,
            "dup": 42,
            "flag": false,
            "empty_arr": [],
            "empty_obj": {}
        })";
        auto v = json::parse(input);
        if (t.check_ok(v, "parse nested object")) {
            t.check(v->is_object(), "root is object");
            t.check(v->get_int("dup") == 42, "duplicate key returns last value");
            t.check(v->get_bool("flag") == false, "get_bool flag");

            const auto* arr = v->get("arr") ? v->get("arr")->as_array() : nullptr;
            t.check(arr != nullptr && arr->size() == 4, "arr size == 4");
            if (arr && arr->size() == 4) {
                t.check((*arr)[0].as_int() == 1, "arr[0] == 1");
                t.check((*arr)[1].as_bool() == true, "arr[1] == true");
                t.check((*arr)[2].is_null(), "arr[2] is null");
                t.check((*arr)[3].get_str("nested") == "ok", "arr[3].nested == ok");
            }

            const auto* earr = v->get("empty_arr") ? v->get("empty_arr")->as_array() : nullptr;
            const auto* eobj = v->get("empty_obj") ? v->get("empty_obj")->as_object() : nullptr;
            t.check(earr != nullptr && earr->empty(), "empty_arr empty");
            t.check(eobj != nullptr && eobj->empty(), "empty_obj empty");
        }
    }

    // \uXXXX and UTF-16 surrogate pair decoding
    {
        auto u1 = json::parse(R"("\u0041\u00e9\u4e2d")");
        if (t.check_ok(u1, "parse BMP \\uXXXX")) {
            t.check(u1->as_str() == "A\xC3\xA9\xE4\xB8\xAD", "BMP UTF-8 bytes");
        }

        auto u2 = json::parse(R"("\uD83D\uDE00-\uD834\uDD1E")");
        if (t.check_ok(u2, "parse UTF-16 surrogate pairs")) {
            t.check(u2->as_str() == "\xF0\x9F\x98\x80-\xF0\x9D\x84\x9E",
                    "surrogate pair UTF-8 bytes (U+1F600 and U+1D11E)");
        }
    }

    // Invalid syntax and exact byte offsets
    {
        struct BadCase {
            std::string_view input;
            std::string_view expected_offset;
        };
        const std::array cases{
            BadCase{"", "at byte 0"},
            BadCase{"   ", "at byte 3"},
            BadCase{"123 abc", "at byte 4"},
            BadCase{"01", "at byte 1"},
            BadCase{"\"unterminated", "at byte 13"},
            BadCase{R"("\q")", "at byte 2"},
            BadCase{R"({"a" 1})", "at byte 5"},
            BadCase{"[1,]", "at byte 3"},
            BadCase{R"("\u12")", "at byte 3"},
            BadCase{R"("\u12g4")", "at byte 5"},
            BadCase{R"("\uD83D")", "at byte 1"},
            BadCase{R"("\uDC00")", "at byte 1"},
            BadCase{R"("\uD83D\u0041")", "at byte 9"},
        };
        for (const auto& c : cases) {
            auto r = json::parse(c.input);
            if (t.check_err(r, std::format("invalid json '{}'", c.input))) {
                t.check(r.error().contains(c.expected_offset),
                        std::format("error '{}' should contain '{}'", r.error(), c.expected_offset));
            }
        }

        std::string too_deep(json::MAX_DEPTH + 1, '[');
        too_deep.append(json::MAX_DEPTH + 1, ']');
        t.check_err(json::parse(too_deep), "exceeding MAX_DEPTH");
    }

    // dump and escape
    {
        const std::string esc = json::escape("a\"b\\c\n\r\t\b\f\x01");
        t.check(esc == R"("a\"b\\c\n\r\t\b\f\u0001")", "json::escape control & special chars");

        json::Object obj;
        obj.emplace_back("n", json::Value{nullptr});
        obj.emplace_back("b", json::Value{true});
        obj.emplace_back("i", json::Value{7});
        obj.emplace_back("d", json::Value{5.0});
        obj.emplace_back("s", json::Value{"hi\n"});
        json::Array arr;
        arr.emplace_back(1);
        arr.emplace_back("two");
        obj.emplace_back("a", json::Value{std::move(arr)});
        const json::Value root{std::move(obj)};

        const std::string compact = json::dump(root);
        t.check(compact == R"({"n":null,"b":true,"i":7,"d":5.0,"s":"hi\n","a":[1,"two"]})",
                "compact dump");

        const std::string pretty = json::dump(root, 2);
        t.check(pretty.contains('\n') && pretty.contains("  \"n\": null"), "pretty dump");

        auto reparsed = json::parse(pretty);
        if (t.check_ok(reparsed, "reparse pretty dump")) {
            t.check(*reparsed == root, "round-trip equality");
        }

        const std::string nan_dump = json::dump(json::Value{std::numeric_limits<double>::quiet_NaN()});
        t.check(nan_dump == "null", "non-finite double dumps as null");
    }
}

void test_undo(TestRunner& t, const fs::path& work_dir) {
    undo::TurnJournal journal;
    t.check(!journal.last_undoable_turn().has_value(), "no initial undoable turn");
    t.check_err(journal.undo_last_turn(), "undo_last_turn fails when empty");

    const fs::path existing = work_dir / "existing.bin";
    const fs::path created = work_dir / "sub" / "created.txt";
    const std::string orig_bytes = std::string("alpha\n") + '\0' + std::string("omega");
    write_raw_file(existing, orig_bytes);

    std::error_code ec;
    const auto orig_perms =
        fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec;
    fs::permissions(existing, orig_perms, fs::perm_options::replace, ec);
    t.check(!ec, "set initial permissions on existing file");

    t.check_ok(journal.begin_turn(1), "begin_turn(1)");
    t.check(journal.current_turn() == std::uint64_t{1}, "current_turn == 1");
    t.check(journal.touched_count() == std::size_t{0}, "touched_count == 0");

    t.check_ok(journal.snapshot_before_write(existing), "snapshot existing");
    t.check(journal.touched_count() == std::size_t{1}, "touched_count == 1");

    // Mutate file and permissions, then snapshot again in the same turn (must deduplicate).
    write_raw_file(existing, "mutated once");
    fs::permissions(existing, fs::perms::owner_read | fs::perms::owner_write,
                    fs::perm_options::replace, ec);
    t.check_ok(journal.snapshot_before_write(existing), "repeat snapshot existing in same turn");
    t.check(journal.touched_count() == std::size_t{1}, "deduplicated touched_count still 1");
    write_raw_file(existing, "mutated twice");

    // Snapshot a file that did not exist yet, then create it.
    t.check_ok(journal.snapshot_before_write(created), "snapshot non-existent file");
    t.check(journal.touched_count() == std::size_t{2}, "touched_count == 2");
    write_raw_file(created, "brand new content");
    t.check(fs::exists(created), "created file exists before undo");

    t.check(journal.last_undoable_turn() == std::uint64_t{1}, "last_undoable_turn == 1");

    // Undo via a fresh TurnJournal instance to verify on-disk manifest/blob persistence.
    undo::TurnJournal reloaded;
    t.check(reloaded.last_undoable_turn() == std::uint64_t{1}, "reloaded sees turn 1");
    auto undo_res = reloaded.undo_last_turn();
    if (t.check_ok(undo_res, "undo_last_turn")) {
        t.check(undo_res->contains("reverted turn 1"), "undo summary mentions turn 1");
    }

    t.check(!fs::exists(created), "newly created file removed on undo");
    auto restored = slurp_file(existing);
    if (t.check_ok(restored, "read restored existing file")) {
        t.check(*restored == orig_bytes, "original bytes restored exactly");
    }

    const auto restored_st = fs::status(existing, ec);
    t.check(!ec && (restored_st.permissions() & fs::perms::mask) == orig_perms,
            "original permissions restored");
    t.check(!reloaded.last_undoable_turn().has_value(), "no undoable turn after undo");
}

void test_memory(TestRunner& t) {
    {
        mem::RunStore store;
        t.check(store.size() == 0, "initial RunStore empty");
        t.check(store.query("cmake").empty(), "empty store query empty");
        t.check(store.format_context({}).empty(), "empty format_context empty");

        auto boost_empty = store.boost_last();
        if (t.check_ok(boost_empty, "boost_last on empty")) {
            t.check(*boost_empty == false, "boost_last returns false when empty");
        }
        auto rm_empty = store.remove_by_turn(1);
        if (t.check_ok(rm_empty, "remove_by_turn on empty")) {
            t.check(*rm_empty == false, "remove_by_turn returns false when empty");
        }

        t.check_ok(store.add(mem::RunRecord{
            .turn_id = 1,
            .timestamp = 1000,
            .rating = 1,
            .cwd = "/repo/alpha",
            .prompt = "fix cmake linker error in main.cpp",
            .summary = "linked stdc++exp in CMakeLists.txt",
            .tool_trace = "read_file CMakeLists.txt; edit_file CMakeLists.txt",
        }), "add turn 1");

        t.check_ok(store.add(mem::RunRecord{
            .turn_id = 2,
            .timestamp = 1001,
            .rating = 1,
            .cwd = "/repo/beta",
            .prompt = "configure neovim treesitter plugin",
            .summary = "updated lazy.nvim config in init.lua",
            .tool_trace = "read_file init.lua",
        }), "add turn 2");

        t.check_ok(store.add(mem::RunRecord{
            .turn_id = 3,
            .timestamp = 1002,
            .rating = 0,
            .cwd = "/repo/alpha",
            .prompt = "fix cmake linker error ignored",
            .summary = "rating zero must be ignored",
            .tool_trace = "",
        }), "add turn 3 (rating 0)");

        t.check_ok(store.add(mem::RunRecord{
            .turn_id = 4,
            .timestamp = 1003,
            .rating = 1,
            .cwd = "/repo/gamma",
            .prompt = "fix cmake linker error in main.cpp",
            .summary = "linked stdc++exp in CMakeLists.txt",
            .tool_trace = "read_file CMakeLists.txt; edit_file CMakeLists.txt",
        }), "add turn 4");

        t.check(store.size() == 4, "store size == 4");
    }

    // Reload from disk in new RunStore instance.
    mem::RunStore reloaded;
    t.check(reloaded.size() == 4, "reloaded size == 4");

    const auto matches = reloaded.query("cmake linker error", "/repo/alpha", 2, 0.0);
    t.check(matches.size() == 2, "query returns top 2 active matches");
    if (matches.size() == 2) {
        t.check(matches[0].record.turn_id == std::uint64_t{1}, "cwd match ranks turn 1 first");
        t.check(matches[1].record.turn_id == std::uint64_t{4}, "turn 4 ranks second");
        t.check(matches[0].score > matches[1].score, "cwd bonus increases score");
    }
    for (const auto& m : matches) {
        t.check(m.record.turn_id != std::uint64_t{3}, "rating <= 0 record excluded");
    }

    // Boost last (turn 4) by +3 -> rating becomes 4, outranking turn 1 even with cwd match on turn 1.
    auto boosted = reloaded.boost_last(3);
    if (t.check_ok(boosted, "boost_last(3)")) {
        t.check(*boosted == true, "boost_last returns true");
    }

    // Remove turn 2 and reload again to verify persistence.
    auto removed = reloaded.remove_by_turn(2);
    if (t.check_ok(removed, "remove_by_turn(2)")) {
        t.check(*removed == true, "remove_by_turn(2) returns true");
    }
    auto removed_missing = reloaded.remove_by_turn(999);
    if (t.check_ok(removed_missing, "remove_by_turn(999)")) {
        t.check(*removed_missing == false, "remove_by_turn(999) returns false");
    }

    mem::RunStore after_edit;
    t.check(after_edit.size() == 3, "reloaded size == 3 after remove_by_turn");

    const auto boosted_matches = after_edit.query("cmake linker error", "/repo/alpha", 2, 0.0);
    t.check(boosted_matches.size() == 2, "boosted query returns 2 matches");
    if (boosted_matches.size() == 2) {
        t.check(boosted_matches[0].record.turn_id == std::uint64_t{4} && boosted_matches[0].record.rating == 4,
                "boosted turn 4 (rating=4) now ranks first");
    }

    const std::string ctx = after_edit.format_context(boosted_matches);
    t.check(ctx.starts_with("<past_successful_runs>\n"), "format_context opening tag");
    t.check(ctx.ends_with("</past_successful_runs>\n"), "format_context closing tag");
    t.check(ctx.contains("Prompt:") && ctx.contains("Takeaway:") && ctx.contains("Tools:"),
            "format_context fields present");
}

void test_shell(TestRunner& t, const fs::path& work_dir) {
    // filter_build_output
    {
        const std::string short_in = "short output\n";
        t.check(sh::filter_build_output(short_in, 128) == short_in,
                "short output returned verbatim");

        std::string huge;
        for (int i = 0; i < 60; ++i) {
            huge += std::format("[{:3}%] Building CXX object CMakeFiles/app.dir/src/file_{}.cpp.o\n",
                                i, i);
            if (i == 5) {
                huge += "src/foo.cpp:12:5: error: expected ';' before '}' token\n";
            } else if (i == 20) {
                huge += "/usr/bin/ld: main.cpp:(.text+0x10): undefined reference to `bar()'\n";
            } else if (i == 35) {
                huge += "CMake Error at CMakeLists.txt:42 (target_link_libraries):\n";
            }
        }
        huge += "ninja: build stopped: subcommand failed.\n";

        constexpr std::size_t max_bytes = 600;
        const std::string filtered = sh::filter_build_output(huge, max_bytes);
        t.check(filtered.size() <= max_bytes, "filtered output stays within max_bytes");
        t.check(filtered.contains("error: expected ';'"), "preserves error: line");
        t.check(filtered.contains("undefined reference to `bar()'"),
                "preserves undefined reference line");
        t.check(filtered.contains("CMake Error at CMakeLists.txt:42"),
                "preserves CMake Error line");
        t.check(filtered.contains("[... truncated"), "contains truncation marker");
        t.check(filtered.contains("ninja: build stopped: subcommand failed."),
                "preserves tail line");
    }

    // ShellRunner cwd and change_dir
    {
        const fs::path sub = work_dir / "sh_sub";
        const fs::path regular_file = work_dir / "sh_file.txt";
        std::error_code ec;
        fs::create_directories(sub, ec);
        write_raw_file(regular_file, "x");

        sh::ShellRunner runner;
        t.check(!runner.cwd().empty(), "initial cwd non-empty");

        auto cd_work = runner.change_dir(work_dir.string());
        if (t.check_ok(cd_work, "change_dir to work_dir")) {
            t.check(runner.cwd() == fs::canonical(work_dir), "cwd updated to work_dir");
        }

        auto cd_sub = runner.change_dir("sh_sub");
        if (t.check_ok(cd_sub, "change_dir relative sh_sub")) {
            t.check(runner.cwd() == fs::canonical(sub), "cwd updated to sh_sub");
        }

        auto cd_up = runner.change_dir("..");
        if (t.check_ok(cd_up, "change_dir ..")) {
            t.check(runner.cwd() == fs::canonical(work_dir), "cwd returned to work_dir");
        }

        t.check_err(runner.change_dir(""), "change_dir empty path fails");
        t.check_err(runner.change_dir("does_not_exist_xyz"), "change_dir missing dir fails");
        t.check_err(runner.change_dir(regular_file.string()), "change_dir regular file fails");
    }
}

void test_search(TestRunner& t) {
    // url_encode
    t.check(search::url_encode("AZaz09-_.~") == "AZaz09-_.~",
            "url_encode preserves unreserved chars");
    t.check(search::url_encode("c++26 & std::expected?") == "c%2B%2B26%20%26%20std%3A%3Aexpected%3F",
            "url_encode encodes reserved/space chars");
    t.check(search::url_encode("").empty(), "url_encode empty string");

    // html_to_text
    constexpr std::string_view html =
        "<html><head><title>Ignored? No, text</title>"
        "<style>body { color: red; }</style>"
        "<SCRIPT type='text/javascript'>alert('x > y');</SCRIPT>"
        "<!-- secret comment --></head>"
        "<body><h1>Hello   &amp;   World</h1>"
        "<p>A &lt; B &gt; C &quot;q&quot; &apos;s&apos; &#65; &#x1F600; &ndash; &mdash; &hellip;</p>"
        "<p>Line1<br>Line2\n\n\t   collapsed</p>"
        "<pre>keep\nnewlines</pre>"
        "<svg><path d='M0 0'/>hidden</svg></body></html>";

    const std::string text = search::html_to_text(html);
    t.check(!text.contains("color: red"), "style stripped");
    t.check(!text.contains("alert("), "script stripped");
    t.check(!text.contains("secret comment"), "comment stripped");
    t.check(!text.contains("hidden"), "svg stripped");
    t.check(text.contains("Hello & World"), "entities & whitespace collapsed");
    t.check(text.contains("A < B > C \"q\" 's' A \xF0\x9F\x98\x80 - -- ..."),
            "named and numeric HTML entities decoded");
    t.check(text.contains("Line1\nLine2 collapsed"), "br newline and whitespace collapse");
    t.check(text.contains("keep\nnewlines"), "pre preserves newlines");

    const std::string capped = search::html_to_text("<p>0123456789abcdef</p>", 8);
    t.check(capped.size() <= 8 && capped == "01234567", "html_to_text respects max_chars");
}

void test_probe(TestRunner& t) {
    const auto info = probe::gather();
    t.check(!info.distro.empty(), "distro non-empty");
    t.check(!info.pkg_manager.empty(), "pkg_manager non-empty");
    t.check(!info.kernel.empty(), "kernel non-empty");
    t.check(!info.display.empty(), "display non-empty");
    t.check(!info.shell.empty(), "shell non-empty");
    t.check(!info.editor.empty(), "editor non-empty");
    t.check(!info.nvim_config.empty(), "nvim_config non-empty");
    t.check(!info.compilers.empty(), "compilers non-empty");
    t.check(!info.cwd.empty(), "cwd non-empty");

    const std::string block = probe::format_env_block(info);
    t.check(block.starts_with("<system_env>\n"), "starts with <system_env>");
    t.check(block.ends_with("\n</system_env>"), "ends with </system_env>");
    for (const std::string_view key : {
             "distro: ", "pkg: ", "kernel: ", "display: ",
             "shell: ", "editor: ", "nvim: ", "tools: ", "cwd: "}) {
        t.check(block.contains(key), std::format("env block contains '{}'", key));
    }

    const probe::SystemInfo synth{
        .distro = "Arch Linux",
        .pkg_manager = "pacman",
        .kernel = "Linux 6.12 x86_64",
        .display = "headless",
        .shell = "/bin/zsh",
        .editor = "nvim",
        .nvim_version = "NVIM v0.10.2",
        .nvim_config = "~/.config/nvim (init.lua, lazy.nvim)",
        .compilers = "g++ 16.2.1, cmake 4.0",
        .cwd = "/tmp/proj",
    };
    const std::string synth_block = probe::format_env_block(synth);
    t.check(synth_block.contains("nvim: NVIM v0.10.2 | ~/.config/nvim (init.lua, lazy.nvim)"),
            "synthetic nvim line formatted");
}

[[nodiscard]] json::Value make_json_obj(
    std::initializer_list<std::pair<std::string, json::Value>> kv) {
    json::Object o;
    for (const auto& [k, v] : kv) {
        o.emplace_back(k, v);
    }
    return json::Value{std::move(o)};
}

void test_tools(TestRunner& t, const fs::path& work_dir, const fs::path& home_dir) {
    const fs::path tools_dir = work_dir / "tools_ws";
    std::error_code ec;
    fs::create_directories(tools_dir / "src" / "sub", ec);
    fs::create_directories(tools_dir / "build", ec);
    fs::create_directories(tools_dir / "empty_dir", ec);
    write_raw_file(tools_dir / "build" / "ignored.cpp", "NEEDLE_IGNORED\n");
    write_raw_file(tools_dir / "src" / "binary.bin", std::string("NEEDLE\0BINARY", 13));

    undo::TurnJournal journal;
    t.check_ok(journal.begin_turn(10), "begin_turn(10) for tools");
    sh::ShellRunner shell;
    tools::Registry reg{journal, shell};

    auto noop_subagent = [](std::string_view, std::string_view)
        -> std::expected<std::string, std::string> {
        return std::string{"noop"};
    };

    const auto& make_obj = make_json_obj;

    t.check(tools::definitions_prompt().contains("<tools>"), "definitions_prompt has <tools>");
    t.check_err(reg.execute("", make_obj({}), noop_subagent), "empty tool name fails");
    t.check_err(reg.execute("nonexistent_tool", make_obj({}), noop_subagent), "unknown tool fails");
    t.check_err(reg.execute("pwd", json::Value{123}, noop_subagent), "non-object args fails");

    // cd & pwd
    if (auto r = reg.execute("cd", make_obj({{"path", tools_dir.string()}}), noop_subagent);
        t.check_ok(r, "cd to tools_dir")) {
        t.check(*r == fs::canonical(tools_dir).string(), "cd returned canonical path");
    }
    if (auto r = reg.execute("pwd", make_obj({}), noop_subagent); t.check_ok(r, "pwd")) {
        t.check(*r == fs::canonical(tools_dir).string(), "pwd matches tools_dir");
    }

    // write_file
    if (auto r = reg.execute("write_file",
                             make_obj({{"path", "src/sub/demo.cpp"},
                                       {"content", "line1 alpha\nline2 beta\nline3 alpha\nline4 gamma\n"}}),
                             noop_subagent);
        t.check_ok(r, "write_file src/sub/demo.cpp")) {
        t.check(r->contains("wrote "), "write_file reports byte count");
    }
    t.check_ok(reg.execute("write_file",
                           make_obj({{"path", "README.md"}, {"content", "hello alpha\n"}}),
                           noop_subagent),
               "write_file README.md");

    // ls
    if (auto r = reg.execute("ls", make_obj({{"path", "."}, {"depth", 2}}), noop_subagent);
        t.check_ok(r, "ls depth 2")) {
        t.check(r->contains("[dir]  src/"), "ls lists src/");
        t.check(r->contains("[file] README.md"), "ls lists README.md");
        t.check(!r->contains("build"), "ls skips build/");
    }
    if (auto r = reg.execute("ls", make_obj({{"path", "empty_dir"}}), noop_subagent);
        t.check_ok(r, "ls empty_dir")) {
        t.check(*r == "(empty directory)", "ls empty_dir message");
    }

    // read_file (full & slice)
    if (auto r = reg.execute("read_file",
                             make_obj({{"path", "src/sub/demo.cpp"}, {"start_line", 2}, {"end_line", 3}}),
                             noop_subagent);
        t.check_ok(r, "read_file slice 2..3")) {
        t.check(r->contains("2: line2 beta\n3: line3 alpha\n[lines 2-3 of 4"),
                "read_file numbered slice");
    }
    t.check_err(reg.execute("read_file",
                            make_obj({{"path", "src/sub/demo.cpp"}, {"start_line", 99}}),
                            noop_subagent),
                "read_file start_line out of range fails");

    // edit_file (0 matches, >1 matches, exact unique match)
    if (auto r = reg.execute("edit_file",
                             make_obj({{"path", "src/sub/demo.cpp"},
                                       {"old_text", "not_present"},
                                       {"new_text", "x"}}),
                             noop_subagent);
        t.check_err(r, "edit_file 0 matches fails")) {
        t.check(r.error().contains("not found"), "0 matches error message");
    }
    if (auto r = reg.execute("edit_file",
                             make_obj({{"path", "src/sub/demo.cpp"},
                                       {"old_text", "alpha"},
                                       {"new_text", "OMEGA"}}),
                             noop_subagent);
        t.check_err(r, "edit_file >1 matches fails")) {
        t.check(r.error().contains("matched 2 times"), ">1 matches error message");
    }
    if (auto r = reg.execute("edit_file",
                             make_obj({{"path", "src/sub/demo.cpp"},
                                       {"old_text", "line2 beta"},
                                       {"new_text", "line2 BETA_EDITED"}}),
                             noop_subagent);
        t.check_ok(r, "edit_file unique match succeeds")) {
        t.check(r->contains("replaced 1 occurrence"), "edit_file reports 1 replacement");
    }
    if (auto r = reg.execute("read_file", make_obj({{"path", "src/sub/demo.cpp"}}), noop_subagent);
        t.check_ok(r, "read_file after edit")) {
        t.check(r->contains("2: line2 BETA_EDITED\n") && r->contains("[4 lines total]"),
                "edited content verified");
    }

    // grep (skips build/ and binary files)
    if (auto r = reg.execute("grep", make_obj({{"pattern", "alpha"}}), noop_subagent);
        t.check_ok(r, "grep alpha")) {
        t.check(r->contains("README.md:1: hello alpha"), "grep finds README.md");
        t.check(r->contains("src/sub/demo.cpp:1: line1 alpha"), "grep finds demo.cpp line 1");
        t.check(r->contains("src/sub/demo.cpp:3: line3 alpha"), "grep finds demo.cpp line 3");
    }
    if (auto r = reg.execute("grep", make_obj({{"pattern", "NEEDLE"}}), noop_subagent);
        t.check_ok(r, "grep NEEDLE skips binary and build/")) {
        t.check(*r == "no matches found", "binary and build/ skipped by grep");
    }

    // glob
    if (auto r = reg.execute("glob", make_obj({{"pattern", "src/**/*.cpp"}}), noop_subagent);
        t.check_ok(r, "glob src/**/*.cpp")) {
        t.check(*r == "src/sub/demo.cpp", "glob matched src/sub/demo.cpp");
    }
    if (auto r = reg.execute("glob", make_obj({{"pattern", "*.md"}}), noop_subagent);
        t.check_ok(r, "glob *.md")) {
        t.check(*r == "README.md", "glob matched README.md");
    }

    // write_artifact & path traversal sanitization
    const fs::path expected_artifacts_root =
        fs::path{std::format("{}{}/{}", home_dir.string(), cfg::DATA_REL_DIR, cfg::ARTIFACTS_DIR_NAME)}
            .lexically_normal();

    if (auto r = reg.execute("write_artifact",
                             make_obj({{"name", "../../etc/./passwd"},
                                       {"content", "safe artifact payload"}}),
                             noop_subagent);
        t.check_ok(r, "write_artifact sanitizes traversal")) {
        const fs::path out_p{*r};
        const fs::path expected_p = expected_artifacts_root / "etc" / "passwd";
        t.check(out_p == expected_p,
                std::format("artifact path '{}' == '{}'", out_p.string(), expected_p.string()));
        auto got = slurp_file(out_p);
        t.check(got.has_value() && *got == "safe artifact payload", "artifact content written");
    }
    t.check_err(reg.execute("write_artifact",
                            make_obj({{"name", "../../.."}, {"content", "x"}}),
                            noop_subagent),
                "write_artifact with only traversal segments fails");

    // spawn_subagent callback invocation
    std::string seen_role;
    std::string seen_prompt;
    auto sub_cb = [&](std::string_view role, std::string_view prompt)
        -> std::expected<std::string, std::string> {
        seen_role = role;
        seen_prompt = prompt;
        if (role == "fail") {
            return std::unexpected("subagent failed deliberately");
        }
        return std::format("subagent({}): {}", role, prompt);
    };

    if (auto r = reg.execute("spawn_subagent",
                             make_obj({{"role", "reviewer"}, {"prompt", "check diff"}}),
                             sub_cb);
        t.check_ok(r, "spawn_subagent ok")) {
        t.check(seen_role == "reviewer" && seen_prompt == "check diff",
                "subagent received exact role & prompt");
        t.check(*r == "subagent(reviewer): check diff", "subagent return propagated");
    }
    t.check_err(reg.execute("spawn_subagent",
                            make_obj({{"role", "fail"}, {"prompt", "boom"}}),
                            sub_cb),
                "spawn_subagent propagates error");

    // mkdir + tilde expansion (~) across cd, mkdir, write_file
    if (auto r = reg.execute("mkdir", make_obj({{"path", "~/py_test/hallo"}}), noop_subagent);
        t.check_ok(r, "mkdir with ~/... expands HOME")) {
        t.check(fs::is_directory(home_dir / "py_test" / "hallo"), "mkdir created ~/py_test/hallo");
    }
    if (auto r = reg.execute("cd", make_obj({{"path", "~/py_test/hallo"}}), noop_subagent);
        t.check_ok(r, "cd with ~/... expands HOME")) {
        t.check(fs::path{*r} == fs::weakly_canonical(home_dir / "py_test" / "hallo"),
                "cd switched into ~/py_test/hallo");
    }
    if (auto r = reg.execute("write_file",
                             make_obj({{"path", "~/py_test/hallo/main.py"},
                                       {"content", "print(\"ok\")\n"}}),
                             noop_subagent);
        t.check_ok(r, "write_file with ~/... expands HOME")) {
        auto got = slurp_file(home_dir / "py_test" / "hallo" / "main.py");
        t.check(got.has_value() && *got == "print(\"ok\")\n", "tilde write_file content");
    }
    t.check_ok(reg.execute("cd", make_obj({{"path", work_dir.string()}}), noop_subagent),
               "cd back to work_dir");
}

void test_frame_trace(TestRunner& t, const fs::path& work_dir, const fs::path& home_dir) {
    // 1. Direct FrameTrace formatting (empty, touched-only, cmds-only including denied, both).
    {
        const tools::FrameTrace empty_trace;
        t.check(empty_trace.format_footer().empty(), "empty FrameTrace::format_footer() == \"\"");

        const tools::FrameTrace touched_only{
            .touched_files = {"src/a.cpp", "src/b.cpp"},
            .cmds = {},
        };
        t.check(touched_only.format_footer() == "touched: src/a.cpp, src/b.cpp",
                "touched-only FrameTrace footer");

        const tools::FrameTrace cmds_only{
            .touched_files = {},
            .cmds = {"cmake --build build (exit 0)", "rm -rf / (denied)"},
        };
        t.check(cmds_only.format_footer() ==
                    "cmds: cmake --build build (exit 0), rm -rf / (denied)",
                "cmds-only FrameTrace footer with denied status");

        const tools::FrameTrace both{
            .touched_files = {"src/a.cpp"},
            .cmds = {"ctest (exit 0)", "sudo reboot (denied)"},
        };
        t.check(both.format_footer() ==
                    "touched: src/a.cpp | cmds: ctest (exit 0), sudo reboot (denied)",
                "combined FrameTrace footer");
    }

    const fs::path trace_dir = work_dir / "trace_ws";
    std::error_code ec;
    fs::create_directories(trace_dir, ec);

    undo::TurnJournal journal;
    t.check_ok(journal.begin_turn(11), "begin_turn(11) for frame trace");
    sh::ShellRunner shell;
    tools::Registry reg{journal, shell};

    auto noop_subagent = [](std::string_view, std::string_view)
        -> std::expected<std::string, std::string> {
        return std::string{"noop"};
    };

    t.check_ok(reg.execute("cd", make_json_obj({{"path", trace_dir.string()}}), noop_subagent),
               "cd to trace_dir");
    const fs::path canon_dir = fs::canonical(trace_dir);
    const fs::path expected_artifacts_root =
        fs::path{std::format("{}{}/{}", home_dir.string(), cfg::DATA_REL_DIR, cfg::ARTIFACTS_DIR_NAME)}
            .lexically_normal();

    // 2. Popping when stack is empty returns an empty FrameTrace safely,
    //    and tool calls with no active trace do not create phantom frames.
    {
        const tools::FrameTrace empty_before = reg.pop_trace();
        t.check(empty_before.touched_files.empty() && empty_before.cmds.empty() &&
                    empty_before.format_footer().empty(),
                "pop_trace on empty stack returns empty FrameTrace");

        t.check_ok(reg.execute("write_file",
                               make_json_obj({{"path", "inner_target.txt"}, {"content", "v1\n"}}),
                               noop_subagent),
                   "seed inner_target.txt outside trace");

        const tools::FrameTrace still_empty = reg.pop_trace();
        t.check(still_empty.touched_files.empty() && still_empty.cmds.empty(),
                "tool calls without active trace leave stack empty");
    }

    // 3. Touched-only frame footer formatting via Registry.
    {
        reg.push_trace();
        t.check_ok(reg.execute("write_file",
                               make_json_obj({{"path", "touched_only.txt"}, {"content", "hi\n"}}),
                               noop_subagent),
                   "write_file in touched-only frame");
        const tools::FrameTrace f = reg.pop_trace();
        const std::string expected_p = (canon_dir / "touched_only.txt").lexically_normal().string();
        t.check(f.touched_files == std::vector<std::string>{expected_p},
                "touched-only frame recorded write_file path");
        t.check(f.cmds.empty(), "touched-only frame has no cmds");
        t.check(f.format_footer() == std::format("touched: {}", expected_p),
                "touched-only Registry footer formats cleanly");
    }

    // 4. Nested outer / inner (subagent) frame isolation across write_file, edit_file,
    //    write_artifact, and run_cmd.
    reg.push_trace();

    t.check_ok(reg.execute("write_file",
                           make_json_obj({{"path", "outer.txt"}, {"content", "outer1\n"}}),
                           noop_subagent),
               "outer write_file outer.txt");
    t.check_ok(reg.execute("write_file",
                           make_json_obj({{"path", "./outer.txt"}, {"content", "outer2\n"}}),
                           noop_subagent),
               "outer write_file ./outer.txt (dedup)");
    t.check_err(reg.execute("edit_file",
                            make_json_obj({{"path", "inner_target.txt"},
                                           {"old_text", "missing_text"},
                                           {"new_text", "x"}}),
                            noop_subagent),
                "failed outer edit_file not recorded");
    // Whitespace-only run_cmd fails deterministically in ShellRunner without opening /dev/tty.
    t.check_err(reg.execute("run_cmd", make_json_obj({{"cmd", "   "}}), noop_subagent),
                "outer run_cmd whitespace recorded as err");

    tools::FrameTrace inner_captured;
    auto subagent_with_trace = [&](std::string_view, std::string_view)
        -> std::expected<std::string, std::string> {
        reg.push_trace();

        t.check_ok(reg.execute("edit_file",
                               make_json_obj({{"path", "inner_target.txt"},
                                              {"old_text", "v1"},
                                              {"new_text", "v2"}}),
                               noop_subagent),
                   "inner edit_file v1->v2");
        t.check_ok(reg.execute("edit_file",
                               make_json_obj({{"path", "./inner_target.txt"},
                                              {"old_text", "v2"},
                                              {"new_text", "v3"}}),
                               noop_subagent),
                   "inner edit_file ./inner_target.txt v2->v3 (dedup)");
        t.check_err(reg.execute("edit_file",
                                make_json_obj({{"path", "outer.txt"},
                                               {"old_text", "missing_text"},
                                               {"new_text", "z"}}),
                                noop_subagent),
                    "failed inner edit_file not recorded");

        t.check_ok(reg.execute("write_artifact",
                               make_json_obj({{"name", "sub_report.md"}, {"content", "r1"}}),
                               noop_subagent),
                   "inner write_artifact sub_report.md");
        t.check_ok(reg.execute("write_artifact",
                               make_json_obj({{"name", "./sub_report.md"}, {"content", "r2"}}),
                               noop_subagent),
                   "inner write_artifact ./sub_report.md (dedup)");
        t.check_err(reg.execute("write_artifact",
                                make_json_obj({{"name", "../../.."}, {"content", "bad"}}),
                                noop_subagent),
                    "failed inner write_artifact not recorded");

        t.check_err(reg.execute("run_cmd", make_json_obj({{"cmd", "\t"}}), noop_subagent),
                    "inner run_cmd whitespace recorded as err");
        t.check_err(reg.execute("run_cmd", make_json_obj({}), noop_subagent),
                    "inner run_cmd missing cmd not recorded");

        inner_captured = reg.pop_trace();
        return std::string{"subagent ok"};
    };

    t.check_ok(reg.execute("spawn_subagent",
                           make_json_obj({{"role", "worker"}, {"prompt", "edit and report"}}),
                           subagent_with_trace),
               "spawn_subagent executes inner trace");

    const std::string outer_path = (canon_dir / "outer.txt").lexically_normal().string();
    const std::string inner_path = (canon_dir / "inner_target.txt").lexically_normal().string();
    const std::string artifact_path = (expected_artifacts_root / "sub_report.md").string();

    t.check(inner_captured.touched_files ==
                std::vector<std::string>{inner_path, artifact_path},
            "inner trace contains only deduplicated edit_file and artifact paths");
    t.check(inner_captured.cmds == std::vector<std::string>{"\t (err)"},
            "inner trace contains only inner run_cmd");
    t.check(inner_captured.format_footer() ==
                std::format("touched: {}, {} | cmds: \t (err)", inner_path, artifact_path),
            "inner trace footer formatted cleanly");

    const tools::FrameTrace outer_trace = reg.pop_trace();
    t.check(outer_trace.touched_files == std::vector<std::string>{outer_path},
            "outer trace keeps outer write_file path without inner pollution");
    t.check(outer_trace.cmds == std::vector<std::string>{"    (err)"},
            "outer trace keeps outer run_cmd without inner pollution");
    t.check(outer_trace.format_footer() ==
                std::format("touched: {} | cmds:     (err)", outer_path),
            "outer trace footer formatted cleanly");

    const tools::FrameTrace empty_after = reg.pop_trace();
    t.check(empty_after.touched_files.empty() && empty_after.cmds.empty() &&
                empty_after.format_footer().empty(),
            "pop_trace after all frames popped returns empty FrameTrace");
}

void test_sys_sentinel(TestRunner& t) {
    t.check(!sys::PROMPT_SENTINEL.empty() && sys::PROMPT_SENTINEL.contains("larness"),
            "PROMPT_SENTINEL is non-empty and branded");

    // 1. Multi-line prompt above sentinel, ignoring # comments above and all Markdown below.
    {
        const std::string buf = std::format(
            "# Turn 3 · qwen2.5\n"
            "  # indented comment above sentinel\n"
            "\n"
            "Inspect src/main.cpp\n"
            "# mid-prompt comment should be skipped\n"
            "and add unit tests.\n"
            "\n"
            "{}\n"
            "# Turn 2\n"
            "## User\n"
            "Previous non-hash line below sentinel must be ignored!\n"
            "Assistant reply without leading hash.\n",
            sys::PROMPT_SENTINEL);

        const std::string extracted = sys::extract_prompt_above_sentinel(buf);
        t.check(extracted == "Inspect src/main.cpp\nand add unit tests.",
                std::format("multi-line extraction above sentinel (got '{}')", extracted));
    }

    // 2. Preserves intentional blank lines inside multi-line prompt above sentinel.
    {
        const std::string buf = std::format(
            "Paragraph one.\n"
            "\n"
            "Paragraph two.\n"
            "{}\n"
            "Ignored trailing text.\n",
            sys::PROMPT_SENTINEL);
        t.check(sys::extract_prompt_above_sentinel(buf) == "Paragraph one.\n\nParagraph two.",
                "preserves blank line within multi-line prompt");
    }

    // 3. Empty or comment-only text above sentinel returns "".
    {
        t.check(sys::extract_prompt_above_sentinel("").empty(), "empty buffer returns empty");

        const std::string only_sentinel = std::format("\n{}\nNon-comment line below\n", sys::PROMPT_SENTINEL);
        t.check(sys::extract_prompt_above_sentinel(only_sentinel).empty(),
                "empty above sentinel ignores non-comment conversation below");

        const std::string comments_only = std::format(
            "# comment line 1\n"
            "   # indented comment 2\n"
            "   \t  \n"
            "{}\n"
            "Below sentinel plain text\n",
            sys::PROMPT_SENTINEL);
        t.check(sys::extract_prompt_above_sentinel(comments_only).empty(),
                "comment-only above sentinel returns empty");
    }

    // 4. Missing sentinel falls back to stripping # lines and trimming.
    {
        constexpr std::string_view no_sentinel =
            "\n# header comment\n"
            "  first line\n"
            "# skipped line\n"
            "second line  \n"
            "  # trailing comment\n\n";
        t.check(sys::extract_prompt_above_sentinel(no_sentinel) == "first line\nsecond line",
                "missing sentinel strips # lines and trims");

        t.check(sys::extract_prompt_above_sentinel("# only\n  # comments\n").empty(),
                "missing sentinel with only comments returns empty");
    }
}

} // namespace

int main() {
    TestEnvGuard env_guard;
    TestRunner runner;

    runner.section("json", [&](TestRunner& t) { test_json(t); });
    runner.section("undo", [&](TestRunner& t) { test_undo(t, env_guard.work_dir); });
    runner.section("memory", [&](TestRunner& t) { test_memory(t); });
    runner.section("shell", [&](TestRunner& t) { test_shell(t, env_guard.work_dir); });
    runner.section("search", [&](TestRunner& t) { test_search(t); });
    runner.section("probe", [&](TestRunner& t) { test_probe(t); });
    runner.section("tools", [&](TestRunner& t) {
        test_tools(t, env_guard.work_dir, env_guard.home_dir);
    });
    runner.section("trace", [&](TestRunner& t) {
        test_frame_trace(t, env_guard.work_dir, env_guard.home_dir);
    });
    runner.section("sys_sentinel", [&](TestRunner& t) { test_sys_sentinel(t); });

    std::println("Summary: {}/{} sections passed",
                 runner.total_sections - runner.failed_sections,
                 runner.total_sections);
    return runner.failed_sections == 0 ? 0 : 1;
}
