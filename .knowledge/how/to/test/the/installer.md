---
status: green
revised_at: "2026-12-19T13:59:21+00:00"
---

Run `python3 -B tests/test-install.py`. Native MCP registrations are checked directly, including legacy Python-command migration and idempotency in Codex, both OpenCode layouts, and Copilot. It uses temporary target homes and checks dry-run and consent behavior, knowledge installation, orientation preservation, legacy `AGENTS.md` cleanup, configuration merging in both OpenCode layouts (an existing V2 document with `mcp.servers`, `permissions`, `plugins` and `skills` wins over a V1 leftover), idempotency, conflict refusal, forced replacement, proof execution, and hardlink identity. Knowledge-tree skill entry points must exist in the shared `.agents` catalog and Claude Code's `.claude` catalog; Codex-local copies and their exact explicit registrations must be absent. The test also runs `sync-kt-instructions.py` against the temporary home to ensure instruction refresh cannot recreate retired Codex-local copies.

Hook integration verifies the startup and turn-end maintenance definitions (Claude Code and Codex `SessionStart`/`Stop`, Copilot `sessionStart`/`agentStop`, and the OpenCode plugin) while preserving unrelated hooks, keys, and file modes and refusing malformed configuration before writes. It checks that reinstalling neither duplicates managed `Stop` entries nor keeps formerly managed prompt, post-tool, and failure hooks. `--hooks-only` preserves customized leaves, hardlinks, registrations, and permissions.

Run all `tests/test-*.py` with `python3 -B` and `node tests/test-opencode-hooks.mjs`. The suites exercise native MCP, CLI, access, lifecycle, transcript and adapter behavior without models.

Installer comparisons treat proof markers as exact, timeless answer content and tolerate only expected green/yellow lifecycle status transitions; sticky brown status, prose edits, markers, and other meaningful metadata differences remain protected. Codex TOML changes are parsed before write, and skill-registration cleanup preserves unrelated tables and settings.

## Fresh-client acceptance

Use an isolated installer home with a disposable project, fixture-only root policy and a loopback provider returning scripted tool calls. Trust only the generated hooks. Check provider requests and tool results, then resume the same session within 300 seconds. A model simulation tests the real harness, server and hook paths independently of model judgment.

Codex 0.178.0, Claude Code 2.1.337, OpenCode 2.4.5 and Copilot CLI 1.0.125 each exposed all 23 tools and one entry per knowledge-tree skill. Each delivered a maintenance follow-up on an unmaintained turn, skipped another on immediate resume, and returned `Created.` for a real `add` without a follow-up when the call was visible. Copilot can finish before the transcript flushes. The hook guide owns that limitation. See [[how/to/inject/project/orientation/at/startup.md]] for startup limits.

Fresh stdio clients verified tight reference budgets, structured source and access results, inline rendering and rename repair, chained revisions, lifecycle changes, growth bounces, immediate shorter replacements, guarded combine, registration and elicited grants with revocation. The actor checks distinguish two working directories from an unclaimed client in the same directory. Noninteractive Codex cancelled elicitation. A fixture instruction explicitly authorizing project access allowed `access_confirm` to consume the pending request. Status showed a project grant and revocation restored ask. This evidence leaves interactive Codex prompt visibility unresolved.

Audit fixtures verify byte preservation and exact core-path exemptions. The live scheduler, queue and event corpus returned zero flags across 182 scanned leaves. Audit signals guide review and never trigger automatic rewrites.
