---
status: green
revised_at: "2027-01-02T10:11:40+00:00"
---

A shared C11 core library (`src/kt_*.{h,c}`, built via `Makefile` with `gcc -std=c11 -Wall -Wextra -O2`) compiles into three native binaries—`tools/kt`, `tools/kt-mcp`, and `tools/kt-hooks`. Each binary links the core directly. MCP tool dispatch does not start a CLI process. A requested proof can still run its own commands.

## Core library layers (`src/`)

- `kt_util` and `kt_sqlite`: dynamic buffers, path canonicalization, atomic file writes, `flock` locking, self-contained SHA-256, ISO-8601 UTC/duration parsing, and a `dlopen("libsqlite3.so.0")` wrapper for `access.sqlite3`.
- `kt_json`: self-contained RFC 8259 JSON parser and serializer for `roots.json`, `--json` outputs, MCP JSON-RPC, and hook payloads.
- `kt_access`: root discovery, `roots.json` policy, station actors and standalone session bindings, `force-private`, grants, revocation, and registration. The CLI and MCP use the same access-view builder for root listings and queries. When session grants apply, the builder shares one read-only connection across roots and closes it before returning. Successful root and working-directory resolutions are memoised by expanded absolute spelling for one command or MCP request. Leaf paths and failures stay uncached by this memo, which is cleared before waiting for consent.
- `kt_leaf`: flat Markdown front-matter parsing and validation, lifecycle health (green/yellow/brown), `lean_leaf`, `audit` signals (`kt_audit_canonical`, >500 whitespace-separated words of stored Markdown `suspect`, ≥6 dates `quite-suspect`), proof extraction, `![[address]]` inline directives, `render_leaf` with provenance and inode cycle protection, `expand_references`, and `LeafSnapshot`.
- `kt_cache`: in-memory cache (`kt_cache_t`) of `RootAccessView`, per-root leaf inventories, parsed leaves, SHA-256 revisions, and lowercase bodies. The CLI uses temporary caches. MCP reuses inventories after draining Linux `inotify` events and checking root identity. Without full watch coverage it checks directory metadata instead. Leaf reuse requires matching file metadata. See [[why/is/kt/slow/on/a/miss.md]].
- `kt_query`: read-side operations (`info`, `lookup`, `find`, `grep`, `dict`, `status`, `audit`, `open_leaf`) backed by `kt_cache_t`. Scoped queries and absolute root-qualified reads include an explicitly authorized directory in query-local ownership and alias resolution even if discovery omitted it. MCP lookup reopens the full returned address, including spaces. Catalog decisions still govern nested roots. `tests/test-actors.py` checks this with a private descendant.
- `kt_mutate`: explicit absolute mutation addresses include authorized roots in command-local ownership checks without saving a registration. Handles write and proof operations (`add`, `rewrite` with a 500-word source limit, `renew`, `undo`, `rm`, `mv` with inline repair, `combine`, `init`, `prove`).

## Binaries and harness integration

- `tools/kt` (`src/kt_cli.c`): native CLI entrypoint with full subcommand, flag, exit-code (including exit 5 for oversize answers), and non-interactive policy changes requiring `--confirm`. When the first word exceeds the orientation preview budget, compact and pretty output clip it at a UTF-8 boundary (`tests/test-kt.py`).
- `tools/kt-mcp` (`src/kt_mcp.c`): newline-delimited JSON-RPC 2.0 stdio MCP server exposing all 23 unprefixed tools directly in-process over a persistent `kt_cache_t` (no CLI subprocess), including read-tracking for `renew` and identity-bound access elicitation with one-time continuation IDs.
- `tools/kt-hooks` (`src/kt_hooks.c`): native startup and rate-limited frontier-maintenance hooks for Claude Code, Codex, OpenCode, and Copilot CLI.

Regression suites (`tests/test-*.py`, `tests/test-opencode-hooks.mjs`, `tests/benchmark-kt.py`) invoke the native binaries directly and cover access, lookup, mutation, lifecycle, audit, proofs, hooks, MCP schemas/results/elicitation, installation, and OpenCode integration.
