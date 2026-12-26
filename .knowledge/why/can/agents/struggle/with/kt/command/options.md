---
status: green
revised_at: "2026-12-26T02:04:02+00:00"
---

Options belong to individual commands. Sentence-prefix lookup walks default search roots. To search one tree, use `find` or `grep` with `--local`, `--global` or `--root ROOT` (label or absolute path). Both support `--limit` and `--offset`; following the next offset avoids reprinting earlier results or masking a failed search in a pipeline.

Use the returned root-qualified address with `open`. Local and global qualified reads never fall back. For `prove --root`, use the knowledge-tree directory, normally `PROJECT/.knowledge`, rather than the project directory. Check each exit status and consult `kt COMMAND --help` for the command's options.
