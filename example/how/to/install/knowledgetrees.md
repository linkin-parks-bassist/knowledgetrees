---
status: green
revised_at: "2026-12-02T09:39:45+00:00"
---

Run `./install` from a complete checkout using Python 3. Native C11 binaries require Linux and SQLite 3 (`libsqlite3.so.0`). Rebuild with `make` using GCC and Make when bundled binaries are incompatible. Preview the targets without
writing with `./install --dry-run`. The installer merges reusable example leaves
into `~/.knowledge` without installing the example's illustrative spine, preserves
an existing `where/am/i.md`, installs the unified CLI at
`~/.knowledge/.tools/kt` (including `kt prove`), installs startup and turn-end maintenance hooks for Claude Code, Codex, OpenCode, and Copilot CLI (see `how/to/use/knowledgetree/hooks.md`), and deploys a local MCP server registered with all four (skip it with `--no-mcp`). The installer removes its legacy managed block from `~/AGENTS.md`; if that was the whole file, it deletes the file. Other contents are preserved.

For a new root, it seeds truthful generic navigation in `where/am/i.md`; add
verified local environment facts. Before any writes, OpenCode configuration changes
require informed `[n/Y]` consent: reads of `~/.knowledge/**` and `~/.agents/**`,
writes to `~/.knowledge/**`, and possible model-provider exposure are disclosed.
Edits to `.agents/**` remain approval-gated. Declining or EOF cancels without changes.
Read `how/to/allow/knowledge-tree/access/in/opencode.md` for permission semantics.

Startup hooks inject proof-free `kt info --no-prove` output once for a fresh
session without requiring a separate agent-side proof sweep. Project proof commands never execute inside the hook. Claude Code, which
drops hook context past roughly 10,000 characters, instead receives an instruction
to run `knowledgetrees.info` directly when the output is larger. The loaded procedure remains
active across messages, turns, and tasks; it is not reloaded for each task.
Compatibility skills remain available if a hook is unavailable.

The installer retains a skill-shaped entry point for compatibility and explicit fallback. It creates
`~/.agents/skills/knowledgetrees/SKILL.md`,
`~/.claude/skills/knowledgetrees/SKILL.md` as hard links to the canonical installed
leaf at `~/.knowledge/how/to/use/knowledgetrees.md`. Codex discovers the shared
`.agents` catalog, so the installer removes redundant legacy `.codex/skills`
copies and every matching explicit `skills.config` entry. The remaining paths
share one inode, so editing the canonical leaf cannot leave a wrapper stale.

Four procedure skills are also installed in both directories:
`knowledgetrees-lookup`, `knowledgetrees-reconcile`, `knowledgetrees-maintenance`,
and `knowledgetrees-ingestion`. Each hardlinks to the respective retrieval,
reconciliation, maintenance, or ingestion leaf, with discovery metadata in that canonical
leaf. The shared copies are discovered by Codex; all five names are enabled in OpenCode permissions.
Quit and restart clients after installation or updates to refresh hooks and catalogs.

The installer also deploys the MCP server `~/.knowledge/.tools/kt-mcp` and registers it: Codex in `~/.codex/config.toml`, OpenCode's native config (V2 `mcp.servers.knowledgetrees`; V1 `mcp.knowledgetrees`; an existing V2 config wins over a V1 leftover), Copilot CLI in `~/.copilot/mcp-config.json`, and Claude Code through `claude mcp add --scope user` (printed as a manual command when the `claude` CLI is absent). Managed legacy `python3` launch commands migrate to native invocation; other registrations are preserved. The OpenCode entry is added without a separate prompt, under the write access the `[n/Y]` consent already discloses. `--hooks-only` refreshes it too. See `how/to/expose/structured/knowledge-tree/edits/across/local/agent/harnesses.md`.

Installation is idempotent when installed content is unchanged. Differing existing
leaves or bootstrap skill bodies cause a preflight failure; inspect the differences
before using `--force`. The orientation leaf is preserved even with `--force`.
Hard links require the relevant destinations to be on the same filesystem.
