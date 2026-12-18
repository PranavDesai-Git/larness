# larness

Minimal, suckless local C++26 agent harness powered by statically linked `llama.cpp` (`libllama.a` + `libggml.a`), with zero header files in the codebase (`.cppm` modules only).

## Architecture
- **C++26 Modules (`src/*.cppm`):** `config`, `sys`, `tui`, `json`, `llama_wrap`, `undo`, `search`, `memory`, `probe`, `shell`, `llm`, `tools`, `agent`, and `src/main.cpp`.
- **Ergonomic TUI (`tui.cppm` & `sys.cppm`):** Native scrollback ANSI/termios UI (`╭─ larness`, collapsed `<think>` spinner, suppressed `<tool_call>` XML with clean `⚙` pills & mini diffs, indented subagent frames) with a single-key idle bar (`Enter` opens `$EDITOR` with full syntax-highlighted conversation history below a sentinel divider; `:cq` or empty cancels cleanly).
- **In-process Inference:** Statically linked `llama.cpp` built with `-DGGML_NATIVE=ON` (`AVX2` / `AVX_VNNI`), Flash Attention, and `Q8_0` KV cache. Model path and parameters are compile-time constants in [src/config.cppm](src/config.cppm) (defaults to your local Ollama `hermes3:8b-llama3.1-q4_K_M` GGUF blob; edit `MODEL_PATH` and recompile to switch models, e.g. to `Qwen3-8B`).
- **Native C++ Tools (`tools.cppm`):** `pwd`, `cd`, `ls`, `read_file`, `write_file`, `edit_file`, `grep`, `glob`, `write_artifact`, `web_search`, `fetch_url`, `spawn_subagent`, and `run_cmd`.
- **Approve-Only `run_cmd` (`shell.cppm`):** Prompts `/dev/tty` `[y/n/a/d]`, blocks shell-chaining/destructive binaries (`sudo`, `rm`, `pacman`, etc.) from `[a]` session caching, and filters massive compiler output down to errors + tail.
- **Global Undo & Memory:** Turn-level file journal under `~/.local/share/larness/undo/` (`/undo` reverts modified files anywhere on disk and drops the turn from `~/.local/share/larness/runs.bin`) plus BM25 retrieval over past successful runs (`/good` boosts the last run).
- **Call-Stack Subagents (`agent.cppm`):** Single-context call stack using `llama_state_seq_save_file` / `load_file` (`MAX_SUBAGENT_DEPTH = 3`) and the `[done]` / `[failure]` response protocol with ground-truth `touched:` / `cmds:` footers.
- **Startup Probe (`probe.cppm`):** Detects distro, package manager, kernel, display server, `$SHELL`, `$EDITOR`, Neovim version/config (`lazy.nvim`), and installed compilers.

## Build & Test
Requires GCC 16+ (`-std=c++26 -fcontracts`, `import std;`), CMake 4+, Ninja, and `libcurl`.

```sh
cmake -G Ninja -B build -DCMAKE_CXX_COMPILER=g++ -DCMAKE_C_COMPILER=gcc
cmake --build build -j4
ctest --test-dir build --output-on-failure
```

## Usage
```sh
./build/larness                    # interactive $EDITOR prompt loop
./build/larness -p "fix my nvim"   # single-shot prompt
./build/larness --undo             # undo last turn without loading the model
./build/larness --probe            # print detected <system_env>
```

Interactive slash commands inside `$EDITOR`: `/undo`, `/good`, `/reset`, `/status`, `/help`, `/quit`.
