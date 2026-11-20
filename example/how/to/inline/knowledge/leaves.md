---
status: green
revised_at: "2026-11-21T01:04:34+11:00"
---

Compose answers by inlining focused canonical owners. Short stored sources reuse current answers with visible owner/revision provenance; ordinary links suit optional detail.

Place a standalone `![[address]]` line in a leaf's answer to insert another answer when read. For example:

```markdown
Shared procedure:
![[how/to/check/knowledgetree/proofs.md]]
```

The address must end in `.md`. An unqualified path is relative to the containing knowledge root. `local:` and `project:` also mean that containing root, including inside a leaf read from another tree. `global:` selects the global root; registered root names and canonical root-directory qualifiers select other roots. Root escape (`..`), absolute leaf paths, fragments and title aliases are unsupported. Access checks apply at every hop; expansion never grants access or searches another root for a missing target.

Ordinary Markdown links and plain `[[address]]` references remain unexpanded unless a reader asks for them: `how/to/read/a/leaf/with/its/references.md`. Inline directives embedded in prose, fenced code examples, indented code and HTML comments remain literal.

## Reading and editing

`knowledgetrees.read`, exact `knowledgetrees.lookup`, `kt open`, and startup presentations expand directives recursively. Each inserted region visibly identifies its source and revision between begin/end markers, retaining the original directive. Imported verification notices belong to the imported leaf. A recursion stack checks file identity, including hardlink aliases: a circular edge receives a clear stopped-reference marker while repeated sibling references expand normally. Missing, unreadable or inaccessible targets receive an unavailable marker without disclosing their contents. Invalid targets receive an invalid-address marker.

`knowledgetrees.read` returns structured `source`, `rendered`, `revision`, `address` and `inlines`; `source` is the editable unexpanded answer. Use `knowledgetrees.read(raw=true)` or `kt open --raw` to read without expansion. `kt open --json` supplies the same structured fields. The final owner revision hashes stored bytes, independent of imported revisions. Rewrite and undo use source; generated inline-region markers are rejected on creation/rewrite. Renewal attests only to the owning source. Inline targets require their own reads and verification.

Expansion fails explicitly beyond 32 nested edges, 128 directives, or a 4 MiB expansion budget; it never silently truncates. A raw whole read remains available.

Checks, proof execution, lifecycle status, structural audit, growth guards, grep and ranked search inspect stored source only. They neither follow nor validate inline dependencies.

## Moves and removal

`kt mv` repairs accessible incoming inline directives and preserves outgoing root-relative meaning across roots. Referenced non-global roots must be registered before cross-root moves. Preview with `--dry-run`. It snapshots and locks the readable inventory, rejects stale/busy inputs and conflicting hardlink repairs, creates the destination exclusively, writes repairs, and removes the source last. Same-filesystem moves retain inode identity. Caught failures attempt guarded rollback; interruption can leave both source and destination, which require inspection before retrying.

Referrers in inaccessible or unregistered roots cannot be discovered or repaired; grant appropriate access or repair them separately. Concurrent non-locking writers and new files are outside a multi-file atomicity guarantee. Ordinary links remain unchanged.

`kt rm` refuses incoming inline references from other accessible leaves. `kt combine` refuses incoming references to removed sources and any source containing active inline directives; repair or resolve those directives first. These guards also apply to dry runs.
