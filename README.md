# larness

Minimal, suckless local C++26 agent harness powered by statically linked `llama.cpp`.

## Planned Design
- **Language & Build:** Pure C++26 with C++ modules (`.cppm` only, zero project header files), `import std;`, CMake + Ninja, statically linked `llama.cpp` (Vulkan / CPU).
- **Input:** `$EDITOR`-driven prompt workflow (no heavy TUI).
- **Native C++ Tools:** `pwd`, `cd`, `ls`, `read_file`, `write_file`, `edit_file`, `grep`/`glob`, `write_artifact`, `web_search` + `fetch_url` (`libcurl`).
- **Approve-Only Shell:** Arbitrary Linux commands (`run_cmd`) require explicit `[y/n/a/d]` approval with live build output and error-filtered context.
- **System-Aware & Reversible:** Startup distro/toolchain/Neovim probe and turn-level file journal undo (`~/.local/share/harness/undo/`).
- **Memory & Subagents:** In-process subagents sharing loaded model weights, plus a global binary run store (`~/.local/share/harness/runs.bin`) for retrieving past fixes.
