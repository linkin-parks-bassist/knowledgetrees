---
status: green
revised_at: "2026-12-26T06:06:20+00:00"
---

The implementation has one semantic spine: a self-contained C11 core library (`src/kt_*.{h,c}`, built via `Makefile` with `gcc -std=c11 -Wall -Wextra -O2`) that compiles into three native binaries—`tools/kt`, `tools/kt-mcp`, and `tools/kt-hooks`. All three link the core library directly in-process so there is no Python startup overhead and no per-call subprocess spawning.

## Core library layers (`src/`)

- `kt_util` and `kt_sqlite`: dynamic buffers, path canonicalization, atomic file writes, `flock` locking, self-contained SHA-256, ISO-8601 UTC/duration parsing, and a `dlopen("libsqlite3.so.0")` wrapper for `access.sqlite3` and `rewrite-bounces.sqlite3`.
- `kt_json`: self-contained RFC 8259 JSON parser and serializer for `.access.json`, `--json` outputs, MCP JSON-RPC, and hook payloads.
- `kt_access`: root discovery, `.access.json` policy, `KT_ACTOR`, `KT_SESSION`, `force-private`, `KT_PERMISSIONS_BYPASS`, `RootAccessView`, grants, revocation, and registration.
- `kt_leaf`: flat Markdown front-matter parsing and validation, lifecycle health (green/yellow/brown), `lean_leaf`, `audit` signals (`AUDIT_CANONICAL_LEAVES`, >1,000 words `suspect`, ≥6 dates `quite-suspect`), proof extraction, `![[address]]` inline directives, `render_leaf` with provenance and inode cycle protection, `expand_references`, and `LeafSnapshot`.
- `kt_cache`: in-memory cache (`kt_cache_t`) of `RootAccessView`, per-root leaf inventories, parsed leaves, SHA-256 revisions, and tokenized word sets, validated via Linux `inotify` and `stat()` metadata with immediate invalidation on in-process mutations.
- `kt_query`: read-side operations (`info`, `lookup`, `find`, `grep`, `dict`, `status`, `audit`, `open_leaf`) backed by `kt_cache_t`.
- `kt_mutate`: write and proof operations (`add`, `rewrite` with SQLite growth guard, `renew`, `undo`, `rm`, `mv` with inline repair, `combine`, `init`, `prove`).

## Binaries and harness integration

- `tools/kt` (`src/kt_cli.c`): native CLI entrypoint with full subcommand, flag, exit-code (including exit 5 for length bounces), and non-interactive policy changes requiring `--confirm`.
- `tools/kt-mcp` (`src/kt_mcp.c`): newline-delimited JSON-RPC 2.0 stdio MCP server exposing all 23 unprefixed tools directly in-process over a persistent `kt_cache_t` (zero `fork`/`exec` per tool call), including read-tracking for `renew` and access elicitation with one-time continuation IDs.
- `tools/kt-hooks` (`src/kt_hooks.c`): native startup and rate-limited frontier-maintenance hooks for Claude Code, Codex, OpenCode, and Copilot CLI.

Regression suites (`tests/test-*.py`, `tests/test-opencode-hooks.mjs`, `tests/benchmark-kt.py`) invoke the native binaries directly and cover access, lookup, mutation, lifecycle, audit, proofs, hooks, MCP schemas/results/elicitation, installation, and OpenCode integration.
