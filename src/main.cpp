import std;
import config;
import sys;
import probe;
import undo;
import memory;
import llm;
import agent;

namespace {

void print_help() {
    std::println(
        "larness - minimal local C++26 agent harness\n"
        "Usage:\n"
        "  larness                  Interactive $EDITOR loop\n"
        "  larness -p \"<prompt>\"    Run a single prompt and exit\n"
        "  larness \"<prompt>\"       Run a single prompt and exit\n"
        "  larness --undo           Undo the most recent turn (fast, no model load)\n"
        "  larness --probe          Print detected <system_env> and exit\n"
        "  larness --help           Show this help\n\n"
        "Interactive $EDITOR slash commands:\n"
        "  /undo    Revert files touched in the last turn and drop from runs.bin\n"
        "  /good    Boost the last recorded run in memory\n"
        "  /reset   Clear conversation history & KV cache (keeps system prompt)\n"
        "  /status  Show model, KV usage, cwd, memory count, undo state\n"
        "  /quit    Exit larness (empty editor buffer also exits)"
    );
}

int run_fast_undo() {
    undo::TurnJournal journal;
    const auto last_turn = journal.last_undoable_turn();
    auto undo_res = journal.undo_last_turn();
    if (!undo_res) {
        std::println(std::cerr, "error: {}", undo_res.error());
        return 1;
    }
    if (last_turn) {
        mem::RunStore store;
        if (auto rm = store.remove_by_turn(*last_turn); !rm) {
            std::println(std::cerr, "warning: {}", rm.error());
        }
    }
    std::print("{}", *undo_res);
    return 0;
}

std::string_view trim_sv(std::string_view sv) noexcept {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' || sv.front() == '\n')) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r' || sv.back() == '\n')) {
        sv.remove_suffix(1);
    }
    return sv;
}

} // namespace

int main(int argc, char** argv) {
    sys::install_sigint_handler();

    std::optional<std::string> one_shot_prompt;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--help" || arg == "-h") {
            print_help();
            return 0;
        }
        if (arg == "--undo" || arg == "-u") {
            return run_fast_undo();
        }
        if (arg == "--probe") {
            const auto env = probe::gather();
            std::println("{}", probe::format_env_block(env));
            return 0;
        }
        if (arg == "-p" || arg == "--prompt") {
            if (i + 1 >= argc) {
                std::println(std::cerr, "error: {} requires an argument", arg);
                return 1;
            }
            one_shot_prompt = argv[++i];
            continue;
        }
        if (arg.starts_with('-')) {
            std::println(std::cerr, "error: unknown flag '{}'", arg);
            return 1;
        }
        if (!one_shot_prompt) {
            one_shot_prompt = std::string(arg);
        } else {
            *one_shot_prompt += ' ';
            *one_shot_prompt += arg;
        }
    }

    std::println(std::cerr, "loading model: {}", cfg::MODEL_PATH);
    auto engine_res = llm::Engine::load(cfg::MODEL_PATH, cfg::N_GPU_LAYERS);
    if (!engine_res) {
        std::println(std::cerr, "error: {}", engine_res.error());
        return 1;
    }

    auto agent_res = agent::Agent::create(*engine_res);
    if (!agent_res) {
        std::println(std::cerr, "error: {}", agent_res.error());
        return 1;
    }
    auto& ag = **agent_res;

    std::println(std::cerr, "{}", ag.status_line());

    if (one_shot_prompt) {
        sys::clear_sigint();
        auto reply = ag.run_turn(*one_shot_prompt);
        std::println();
        if (!reply) {
            std::println(std::cerr, "error: {}", reply.error());
            return 1;
        }
        return 0;
    }

    while (true) {
        const int next_turn = static_cast<int>(ag.turn_counter() + 1);
        auto input_res = sys::open_editor_for_prompt(next_turn, ag.status_line());
        if (!input_res) {
            std::println(std::cerr, "editor error: {}", input_res.error());
            return 1;
        }

        const std::string_view cmd = trim_sv(*input_res);
        if (cmd.empty() || cmd == "/quit" || cmd == "/exit") {
            std::println("bye.");
            break;
        }
        if (cmd == "/help") {
            print_help();
            continue;
        }
        if (cmd == "/status") {
            std::println("{}", ag.status_line());
            continue;
        }
        if (cmd == "/reset") {
            ag.reset_session();
            std::println("session reset (history & KV cache cleared).");
            continue;
        }
        if (cmd == "/good") {
            auto res = ag.mark_good();
            if (!res) {
                std::println(std::cerr, "error: {}", res.error());
            } else if (*res) {
                std::println("boosted last run in memory.");
            } else {
                std::println("no recorded runs in memory yet.");
            }
            continue;
        }
        if (cmd == "/undo") {
            auto res = ag.undo_last_turn();
            if (!res) {
                std::println(std::cerr, "undo error: {}", res.error());
            } else {
                std::print("{}", *res);
            }
            continue;
        }

        sys::clear_sigint();
        auto reply = ag.run_turn(cmd);
        std::println();
        if (!reply) {
            std::println(std::cerr, "error: {}", reply.error());
        }
    }

    return 0;
}
