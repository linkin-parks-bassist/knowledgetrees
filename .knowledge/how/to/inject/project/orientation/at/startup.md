---
status: green
revised_at: "2026-11-21T01:03:39+11:00"
---

Claude Code and Codex SessionStart, OpenCode system-context startup, and Copilot CLI sessionStart run `kt --lean info --no-prove` in the exact working directory. They inject the complete proof-free output: canonical global procedure, every accessible ancestor orientation from `~` down to the working directory in descending order, and dictionary. Access is evaluated from the working directory; inaccessible ancestor trees are skipped, and presenting an ancestor does not add it to lookup.

Startup does not require a separate agent-side proof sweep. Direct `kt info` already includes its proof result. Project proof commands never execute inside the startup hook. The hook itself remains bounded even when proofs are slow, interactive, or unsafe.

Claude Code instead injects an instruction to call `knowledgetrees.info`, or run `kt info` without tools, when the context exceeds its roughly 10,000-character hook limit (9,500 bytes in the handler). Direct `kt info` includes its proof result. An exact local tree without `where/am/i.md` is noted; if no accessible ancestor orientation exists, startup falls back to the global orientation. A genuine information-loading failure is reported in context.
