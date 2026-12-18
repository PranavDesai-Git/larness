import std;
import config;
import sys;
import probe;
import undo;
import memory;
import llm;
import agent;
import tui;

namespace {

void print_help() {
    std::println(
        "larness - minimal local C++26 agent harness\n"
        "Usage:\n"
        "  larness                  Interactive idle-bar + $EDITOR loop\n"
        "  larness -p \"<prompt>\"    Run a single prompt and exit\n"
        "  larness \"<prompt>\"       Run a single prompt and exit\n"
        "  larness --undo           Undo the most recent turn (fast, no model load)\n"
        "  larness --clear-memory   Clear saved run memory (runs.bin)\n"
        "  larness --probe          Print detected <system_env> and exit\n"
        "  larness --help           Show this help\n\n"
        "Idle bar keys:\n"
        "  Enter    Open $EDITOR to compose a prompt (empty/:cq cancels)\n"
        "  u        Revert files touched in the last turn and drop from runs.bin\n"
        "  g        Boost the last recorded run in memory\n"
        "  r        Clear conversation history & KV cache (keeps system prompt)\n"
        "  t        Toggle <think> reasoning display\n"
        "  s        Show status banner\n"
        "  ? / h    Show keybindings\n"
        "  q        Exit larness\n\n"
        "Interactive $EDITOR slash commands:\n"
        "  /undo /good /reset /status /help /quit"
    );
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

int run_fast_undo() {
    undo::TurnJournal journal;
    const auto last_turn = journal.last_undoable_turn();
    auto undo_res = journal.undo_last_turn();
    if (!undo_res) {
        tui::print_error(undo_res.error());
        return 1;
    }
    if (last_turn) {
        mem::RunStore store;
        if (auto rm = store.remove_by_turn(*last_turn); !rm) {
            tui::print_warn(rm.error());
        }
    }
    tui::print_info(trim_sv(*undo_res));
    return 0;
}

std::optional<tui::Action> parse_slash_command(std::string_view cmd) noexcept {
    if (cmd == "/quit" || cmd == "/exit") return tui::Action::Quit;
    if (cmd == "/help") return tui::Action::Help;
    if (cmd == "/status") return tui::Action::Status;
    if (cmd == "/reset") return tui::Action::Reset;
    if (cmd == "/good") return tui::Action::MarkGood;
    if (cmd == "/undo") return tui::Action::Undo;
    return std::nullopt;
}

// Returns false when the interactive loop should exit.
bool run_non_editor_action(tui::Action act, agent::Agent& ag) {
    switch (act) {
    case tui::Action::Undo:
        if (auto res = ag.undo_last_turn(); !res) {
            tui::print_error(res.error());
        } else {
            tui::print_info(trim_sv(*res));
        }
        return true;
    case tui::Action::MarkGood:
        if (auto res = ag.mark_good(); !res) {
            tui::print_error(res.error());
        } else if (*res) {
            tui::print_info("boosted last run in memory");
        } else {
            tui::print_info("no recorded runs in memory yet");
        }
        return true;
    case tui::Action::Reset:
        ag.reset_session();
        tui::print_info("session reset (history & KV cache cleared)");
        return true;
    case tui::Action::ToggleThink:
        ag.set_show_think(!ag.show_think());
        tui::print_info(ag.show_think() ? "thinking display: on" : "thinking display: off");
        return true;
    case tui::Action::Status:
        ag.print_banner();
        return true;
    case tui::Action::Help:
        tui::print_help_bar();
        return true;
    case tui::Action::Quit:
        tui::print_info("bye.");
        return false;
    case tui::Action::OpenEditor:
        return true;
    }
    return true;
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
        if (arg == "--clear-memory") {
            const std::filesystem::path db_path =
                std::format("{}{}/{}", sys::home_dir(), cfg::DATA_REL_DIR, cfg::RUNS_DB_NAME);
            std::error_code ec;
            const bool removed = std::filesystem::remove(db_path, ec);
            if (ec) {
                tui::print_error(std::format("failed to clear {}: {}", db_path.string(), ec.message()));
                return 1;
            }
            tui::print_info(removed
                ? std::format("cleared {}", db_path.string())
                : std::format("nothing to clear ({} does not exist)", db_path.string()));
            return 0;
        }
        if (arg == "--probe") {
            const auto env = probe::gather();
            std::println("{}", probe::format_env_block(env));
            return 0;
        }
        if (arg == "-p" || arg == "--prompt") {
            if (i + 1 >= argc) {
                tui::print_error(std::format("{} requires an argument", arg));
                return 1;
            }
            one_shot_prompt = argv[++i];
            continue;
        }
        if (arg.starts_with('-')) {
            tui::print_error(std::format("unknown flag '{}'", arg));
            return 1;
        }
        if (!one_shot_prompt) {
            one_shot_prompt = std::string(arg);
        } else {
            *one_shot_prompt += ' ';
            *one_shot_prompt += arg;
        }
    }

    tui::Spinner spin("loading local 8B model...");
    auto engine_res = llm::Engine::load(cfg::MODEL_PATH, cfg::N_GPU_LAYERS);
    if (!engine_res) {
        spin.stop();
        tui::print_error(engine_res.error());
        return 1;
    }

    auto agent_res = agent::Agent::create(*engine_res);
    if (!agent_res) {
        spin.stop();
        tui::print_error(agent_res.error());
        return 1;
    }
    spin.stop();
    auto& ag = **agent_res;

    ag.print_banner();

    if (one_shot_prompt) {
        sys::clear_sigint();
        if (auto reply = ag.run_turn(*one_shot_prompt); !reply) {
            tui::print_error(reply.error());
            return 1;
        }
        return 0;
    }

    while (true) {
        const tui::Action act = tui::wait_idle_action(
            ag.show_think(), ag.has_undo(), ag.has_runs());
        if (act != tui::Action::OpenEditor) {
            if (!run_non_editor_action(act, ag)) {
                break;
            }
            continue;
        }

        auto input_res = sys::open_editor_for_prompt(
            static_cast<int>(ag.turn_counter() + 1),
            ag.status_line(),
            ag.format_convo_markdown());
        if (!input_res) {
            tui::print_error(input_res.error());
            continue;
        }

        const std::string_view cmd = trim_sv(*input_res);
        if (cmd.empty()) {
            tui::print_info("cancelled");
            continue;
        }
        if (const auto slash = parse_slash_command(cmd)) {
            if (!run_non_editor_action(*slash, ag)) {
                break;
            }
            continue;
        }

        sys::clear_sigint();
        if (auto reply = ag.run_turn(cmd); !reply) {
            tui::print_error(reply.error());
        }
    }

    return 0;
}
