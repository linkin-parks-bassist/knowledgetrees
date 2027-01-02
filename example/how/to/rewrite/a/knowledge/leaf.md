---
status: green
revised_at: "2027-01-02T03:12:09+00:00"
---

Read the whole leaf with `knowledgetrees.read(raw=true)` or an exact lookup. Use the returned stored `source` and its SHA-256 `Revision`. Search excerpts cannot authorize an edit. Keep inline directives intact because rendered regions are rejected. Pass the address, hash and complete replacement body to `knowledgetrees.rewrite`. A conflict requires a fresh read and merge.

**One leaf owns one thing or one relationship between things.** Split mixed answers even below 500 words. The hard ceiling is 500 whitespace-separated words of stored Markdown per leaf. Preserve facts and evidence by creating or reusing atomic owners. Link optional detail. Inline required answers with `![[address]]` on its own line. Relationships can themselves be atomic owners, so nest inlines as needed. Split the subject instead of squeezing the wording.

The CLI exits 5 on oversize input. MCP reports a tool error. The leaf, revision and undo history stay unchanged. This applies even to previews, unchanged answers, metadata edits, shorter replacements and undo. Generated front matter and expanded inlines are excluded. Split an oversized legacy owner before replacing it.

Keep the full `/absolute/root:relative/path.md` address for an authorized tree outside discovery. Both previews and writes check access anew without changing the root registry.

MCP returns a diff and the committed revision even for unchanged answers. Reuse the hash without rereading your own write. Previews return no committed revision. MCP remembers the whole answer for renewal and undo. Verify it independently before renewal. `knowledgetrees.undo` restores the last body only while the committed revision still matches.

```sh
kt rewrite ROOT:PATH HASH 'Markdown body' --print-revision
kt undo ROOT:PATH --before FILE --revision HASH
```

In the shell, a whole read prints the revision to stderr and the content to stdout with a presentation newline if needed. Supply just the Markdown body, including timeless proof markers. Use `--` before positional values beginning with a dash. Undo accepts `-` for stdin. A successful rewrite is silent unless `--print-revision` requests the committed hash under lock. `--dry-run` previews the diff.

The exclusive lock protects previews and no-ops too. A stale revision or path replacement while waiting gives exit 4. In-place writes preserve hardlinks. Symlink aliases are refused. Direct file writes and power loss can defeat locking.

Body or metadata changes refresh `revised_at` while retaining status and `checked_at`. Omitted expiry, verifiability and skill fields persist. Use `--expires-at`, `--expires-every` or `--no-expiry` to change expiry. Setting a duration starts its clock on the edit. An unchanged answer with unchanged options is a no-op. Rewriting executes no proofs. Review changed proofs and run them. Yellow or brown requires whole-answer review and renewal unless complete eligible proofs clear a verifiable leaf.

`tests/test-rewrite.py` covers concurrency and preservation. `tests/test-mcp.py` exercises the same limit through MCP.
