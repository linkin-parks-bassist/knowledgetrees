---
status: green
revised_at: "2026-12-27T00:39:19+00:00"
---

A lookup miss can widen through semantic ancestors and rank leaves across all eligible roots. The cost depends on how much of the tree must be walked and which data the caller can reuse.

For the native CLI, root listings build one policy view. A cold search also enumerates directories and loads leaves. Each load checks UTF-8, parses front matter, computes a revision and prepares a lowercase body. Search uses substring matching. It needs neither a separate set of body tokens nor the word and date counts that audit computes on demand.

A persistent MCP session can reuse parsed leaves and directory inventories. A warm search still checks leaf metadata, enforces root boundaries and scores candidates. An edit, a directory notification or an overflow can require refresh. Overlapping roots or unavailable watches can require directory metadata checks. Each MCP request starts a fresh root-path memo even though the server retains its validated caches.

Use [[how/to/benchmark/kt.md]] to separate root enumeration, cold tree loading and warm calls. [[how/is/kt/structured.md]] maps the code.
