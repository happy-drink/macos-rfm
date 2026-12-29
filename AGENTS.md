# Workspace Rules

## Avoid Stream Idle Timeout on Large Tool Calls

In this environment, SSE streaming connections drop with `stream reading error: unexpected EOF` if no chunk is emitted for ~48 seconds (which happens while the server buffers a single huge `write_file` tool-call argument).

- **Do NOT write large files (`> ~200 lines` or `> ~8 KB`) in a single `write_file` call.**
- Instead, always split large implementations:
  1. Split multi-stage or complex code into smaller modular files (e.g., `common.h`, `stage0.c`, `stage1.c`, each `< 200` lines / `< 8 KB`), **or**
  2. Create a concise initial skeleton with `write_file`, then add remaining sections incrementally using `write_file(..., Append=true)` or small `edit_file` calls (`< 150` lines per call).
- When writing plans (e.g., `exit_plan_mode`), explicitly specify incremental / multi-file writes rather than a single monolithic source file.
