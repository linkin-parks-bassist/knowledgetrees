---
status: green
revised_at: "2026-11-14T16:35:16+11:00"
---

Planned steps, next first. Remove a step when it is done; implementation procedure lives in `how/to/work/on/this/repository.md`.

1. Start a fresh harness against a controlled brown-root fixture and confirm proof-free startup context causes an explicit agent-side `kt_prove` call whose brown result produces a prominent priority-one incident report rather than a readiness message. Confirm no project proof command executes inside the startup hook and a proof taking longer than five seconds cannot time out startup.
2. Restart Codex, Claude Code, OpenCode, and Copilot CLI so they load the installed 23-tool MCP server and proof-free startup hook. Exercise bounded long-leaf growth bounces and shorter-answer acceptance, chained `kt_rewrite` revisions, lifecycle metadata changes, structured read/access results, actor identity across working directories and an unclaimed client in the same directory, `kt_audit`, `kt_register`, guarded combine, session/project access and revocation, normal elicitation, and the one-time continuation after an unavailable prompt. Confirm that a direct, unambiguous instruction to access a resolved root, including “grant yourself access,” permits the least-sufficient project-scoped continuation without redundant clarification. Confirm audit remains read-only and that current scheduler/queue/event leaves are classified without mechanical rewrites. Confirm every knowledge-tree skill appears once from `~/.agents/skills/`. Codex's unexplained `action=decline` without a visible prompt remains a client-side open issue; the continuation must prevent a forced shell workflow.
3. Observe the turn-end maintenance hook live in Codex, Copilot CLI, and OpenCode: the frontier reminder arrives, the rate limit holds, and already-maintained turns are skipped. OpenCode validation is blocked by the adapter's five-second stop-handler timeout: `tests/test-opencode-hooks.mjs` receives no first reminder with both the current handler and the unchanged HEAD handler. Next check: time the handler's state-store operations in isolation and rerun the adapter fixture; the cause remains unresolved.
4. Decide whether to slim `kt info --no-prove` below Claude Code's hook-context cap.

Deferred, not scheduled: event-triggered expiry in `what/is/the/proposed/event/triggered/expiry/feature.md`.
