---
status: green
revised_at: "2026-12-29T15:40:29+00:00"
---

Options belong to individual commands. Sentence-prefix lookup, `find` and `grep` all accept `--local`, `--global` or `--root ROOT` (label or absolute path), and selection happens before any walking, ranking, or counting, so a scoped miss says nothing about the trees it did not search. `find` and `grep` support `--limit` and `--offset`; following the next offset avoids reprinting earlier results or masking a failed search in a pipeline. Lookup accepts `--limit` and `--min-coverage` but has no `--offset`, `--json`, or `--browse`; `kt help lookup` lists its options.

Use the returned root-qualified address with `open`. Local and global qualified reads never fall back. For `prove --root`, use the knowledge-tree directory, normally `PROJECT/.knowledge`, rather than the project directory. Check each exit status and consult `kt COMMAND --help` for the command's options.
