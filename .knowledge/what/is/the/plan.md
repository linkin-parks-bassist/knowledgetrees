---
status: green
revised_at: "2026-11-23T12:32:33+11:00"
---

Planned steps, next first. Remove a step when it is done; implementation procedure lives in `how/to/work/on/this/repository.md`.

1. Restart Codex, Claude Code, OpenCode, and Copilot CLI so they load the installed 23-tool MCP server and proof-free startup hook without a mandatory agent-side proof sweep. Confirm each harness lists the unprefixed tool names under its own server prefix (Copilot CLI's form is unobserved) and that turn-end hooks still detect tree writes under it; exercise `knowledgetrees.read` with `refs` and a tight `refs_budget`. Exercise bounded long-leaf growth bounces and shorter-answer acceptance, chained `knowledgetrees.rewrite` revisions, lifecycle metadata changes, structured read/access results, actor identity across working directories and an unclaimed client in the same directory, `knowledgetrees.audit`, inline rendering/source reads and rename repair, `knowledgetrees.register`, guarded combine, session/project access and revocation, normal elicitation, and the one-time continuation after an unavailable prompt. Confirm that a direct, unambiguous instruction to access a resolved root, including “grant yourself access,” permits the least-sufficient project-scoped continuation without redundant clarification. Confirm audit remains read-only, exempts the documented core operating-instruction paths, and classifies current scheduler/queue/event leaves without mechanical rewrites. Confirm every knowledge-tree skill appears once from `~/.agents/skills/`. Codex's unexplained `action=decline` without a visible prompt remains a client-side open issue; the continuation must prevent a forced shell workflow.
2. Port the installer's OpenCode integration from the V1 layout (`~/.config/opencode/opencode.json`, `mcp.<name>`, `plugin`, `permission`) to V2's native config and plugin API: `mcp.servers.<name>`, `plugins`, `permissions`, and `skills` under `$XDG_CONFIG_HOME/opencode` (currently `~/.config/opencode2/opencode`). The live V2 registration and plugin are hand-maintained and work, but installer changes do not reach them.
3. Observe the turn-end maintenance hook live in Codex, Copilot CLI, and OpenCode: the frontier reminder arrives, the rate limit holds, and already-maintained turns are skipped.
4. Decide whether to slim `kt info --no-prove` below Claude Code's hook-context cap.

Deferred, not scheduled: event-triggered expiry in `what/is/the/proposed/event/triggered/expiry/feature.md`.
