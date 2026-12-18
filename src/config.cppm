export module config;

import std;

export namespace cfg {

// Model path (swap and recompile, suckless style).
// Default points to Ollama's Hermes 3 Llama-3.1 8B Q4_K_M blob (~4.58 GiB, native <tool_call>).
// Alternative already on disk: The-Omega-Directive-M-8B Q3_K_M (~3.74 GiB):
// "/home/host0/.ollama/models/blobs/sha256-850d07d06d94c42391f299a25ee9b115b741391505c4fdaf8d3dd32f03caac58"
inline constexpr std::string_view MODEL_PATH =
    "/home/host0/.ollama/models/blobs/sha256-182813732df61bb7bf8ad480ae651ee05c223c197638f89a2845fac3883bb373";

// Context & CPU tuning for 11 GiB RAM + Intel i3-1215U (2 P-cores + 4 E-cores).
inline constexpr std::uint32_t N_CTX = 8192;
inline constexpr std::size_t MAX_SUBAGENT_DEPTH = 3;
inline constexpr std::uint32_t N_BATCH = 512;
inline constexpr std::int32_t N_THREADS = 4;
inline constexpr std::int32_t N_THREADS_BATCH = 4;
inline constexpr std::int32_t N_GPU_LAYERS = 0;

// Sampling parameters.
inline constexpr float TEMP = 0.25f;
inline constexpr float MIN_P = 0.05f;
inline constexpr std::int32_t TOP_K = 40;
inline constexpr float REPEAT_PENALTY = 1.05f;
inline constexpr std::int32_t MAX_GEN_TOKENS = 1536;

// Loop & safety limits.
inline constexpr std::size_t MAX_TOOL_ITERS = 16;
inline constexpr std::size_t SUBAGENT_MAX_ITERS = 8;
inline constexpr std::size_t READ_DEFAULT_LINES = 200;
inline constexpr std::size_t READ_MAX_LINES = 400;
inline constexpr std::size_t LS_MAX_ENTRIES = 200;
inline constexpr std::size_t GREP_MAX_HITS = 80;
inline constexpr std::size_t CMD_CONTEXT_MAX_BYTES = 6144;
inline constexpr int CMD_IDLE_TIMEOUT_SEC = 120;
inline constexpr std::size_t HTTP_MAX_BYTES = 131072;
inline constexpr std::size_t FETCH_MAX_CHARS = 12000;
inline constexpr std::size_t MEMORY_TOP_K = 2;
inline constexpr double MEMORY_MIN_SCORE = 1.25;

// Storage locations relative to $HOME.
inline constexpr std::string_view DATA_REL_DIR = "/.local/share/larness";
inline constexpr std::string_view UNDO_DIR_NAME = "undo";
inline constexpr std::string_view ARTIFACTS_DIR_NAME = "artifacts";
inline constexpr std::string_view RUNS_DB_NAME = "runs.bin";

// Commands that can never be cached with [a] ("allow for session")—always prompt [y/n].
inline constexpr std::array ALWAYS_PROMPT_BINS = {
    std::string_view{"sudo"},
    std::string_view{"su"},
    std::string_view{"doas"},
    std::string_view{"rm"},
    std::string_view{"rmdir"},
    std::string_view{"dd"},
    std::string_view{"mkfs"},
    std::string_view{"fdisk"},
    std::string_view{"parted"},
    std::string_view{"chmod"},
    std::string_view{"chown"},
    std::string_view{"mv"},
    std::string_view{"systemctl"},
    std::string_view{"pacman"},
    std::string_view{"apt"},
    std::string_view{"apt-get"},
    std::string_view{"dnf"},
    std::string_view{"yay"},
    std::string_view{"paru"},
};

inline constexpr std::string_view SYSTEM_PROMPT =
    "You are larness, a concise local Linux systems & C++ engineering agent.\n"
    "Primary job: fix Linux configs (especially Neovim/dotfiles), resolve package/build issues, and compile C/C++ projects from source.\n"
    "Rules:\n"
    "1. Prefer native tools (pwd, cd, ls, mkdir, read_file, edit_file, write_file, grep, glob, web_search, fetch_url, write_artifact, spawn_subagent) before run_cmd.\n"
    "2. Never guess file paths, compiler flags, or Neovim APIs—inspect files or use web_search/fetch_url first.\n"
    "3. Keep edits minimal using edit_file whenever possible.\n"
    "4. Only invoke run_cmd for builds, tests, package queries, or system checks not covered by native tools.\n"
    "5. Actually execute requested file/directory edits using tools—never reply with manual shell instructions unless run_cmd was denied.\n"
    "6. When spawning subagents, split work into concrete small subtasks and verify each subagent's [done] and `touched:` lines.\n"
    "7. Never invent file paths or claim files were created unless write_file/edit_file or a subagent's `touched:` output explicitly reported those paths.\n";

} // namespace cfg
