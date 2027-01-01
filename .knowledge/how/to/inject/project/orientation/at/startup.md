---
status: green
revised_at: "2027-01-01T04:57:58+00:00"
---

Claude Code and Codex SessionStart, OpenCode system-context startup, and Copilot CLI sessionStart run `kt --lean info --no-prove` in the exact working directory. When it fits, they inject the complete proof-free output: canonical global procedure, every accessible ancestor orientation from `~` down to the working directory in descending order, and dictionary. The launcher identity determines access; inaccessible trees, including the exact local tree, are skipped, and presenting an ancestor does not add it to lookup.

For a portable startup with compact tool hints, run `kt --lean info --no-prove --tool-args`. After the dictionary, kt lists each native MCP tool’s accepted keys on one line, marking optional keys with `?`. Default hooks do not request the extra section.

Startup does not require a separate agent-side proof sweep. Direct `kt info` already includes its proof result. Project proof commands never execute inside the startup hook. The hook itself remains bounded even when proofs are slow, interactive, or unsafe.

Keep the full procedure and orientation rather than trimming them to a fixed Claude budget. Accessible ancestor content varies by directory. A fresh CLI fixture produced 17,194 bytes and Claude Code 2.1.337 delivered the fallback instruction. Codex, Copilot CLI and OpenCode received the proof-free content through the dictionary.

Claude Code instead injects an instruction to call `knowledgetrees.info`, or run `kt info` without tools, when the context exceeds its roughly 10,000-character hook limit (9,500 bytes in the handler). Direct `kt info` includes its proof result. An exact local tree without `where/am/i.md` is noted; if no accessible ancestor orientation exists, startup falls back to the global orientation. A genuine information-loading failure is reported in context.
