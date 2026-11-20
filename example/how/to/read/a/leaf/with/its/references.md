---
status: green
revised_at: "2026-11-21T01:04:34+11:00"
---

Inlining is the author's choice of what an answer needs. A reader that wants the referenced detail too can ask for it: `knowledgetrees.read(refs=N)` or `kt open --refs N` appends, after the answer, every accessible leaf the assembled answer names, out to N hops, nearest first.

References are Markdown link targets, `[[address]]`, and backticked or bare `.md` paths, outside code blocks, comments and `![[address]]` directives. Unqualified paths resolve in the naming leaf's root, as inline targets do. Tokens that do not resolve to an accessible leaf are ignored, so restricted roots disclose nothing. References in inlined owners count as the answer's own.

Each referenced leaf appears once, whole, in a marked region giving its address, revision and depth; the read leaf and its inlined owners are not repeated. `refs` is 0–8 (0 means none) and cannot be combined with raw reads.

A byte budget (`refs_budget` / `--refs-budget`, default 200 KiB, maximum 1 MiB) bounds the appendix. When the next leaf would exceed it, nothing further is added and the remaining addresses are listed for separate reads; no leaf is cut short. `kt open --json` adds `references` and `omitted`. Dense trees reach most of their leaves within two or three hops, so start with `refs=1`.

The final Revision is still the read leaf's own. Reference expansion grants no rewrite or renewal entitlement for the appended leaves: read each one directly first. Like inlining, it happens only at the read boundary; generated regions are rejected on rewrite, and checks, proofs, audits and search never follow references.
