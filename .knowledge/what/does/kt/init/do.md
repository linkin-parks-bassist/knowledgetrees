---
status: green
revised_at: "2027-01-01T04:51:10+00:00"
---

`kt init [ORIENTATION]` creates a neutral `.knowledge/` tree in the current working directory. It creates empty `how/`, `what/`, `where/`, `why/`, `does/`, and `is/` branches plus `where/am/i.md`. It does not create spec or plan leaves and therefore does not assume that every tree belongs to an ongoing linear project.

Use `kt init --project [ORIENTATION]` for a repository project. It creates the same neutral baseline and additionally creates empty `what/is/the/spec.md` and `what/is/the/plan.md`.

In either form, the optional orientation argument is written verbatim to `where/am/i.md`; without it the file is empty. Initialization registers the new root under `ask` without granting cross-project access and refuses to overwrite an existing root. `--json` reports the created root's registered name, local label, absolute path, `ask` policy, project flag, canonical branches, and orientation path.

`kt info` prints fresh-session knowledge in order: global procedure, every accessible ancestor orientation from `~` down to the working directory, dictionary, and proof result. Without an accessible exact local tree it proves the global root; an accessible exact local tree without an orientation is noted and still proved. `kt info --no-prove` omits proof execution for bounded startup adapters; startup does not require a separate agent-side proof sweep, and direct `kt info` already includes its proof result. Access for agents follows the launcher binding and presentation does not add lookup roots. If no accessible ancestor orientation exists, it prints a note and uses the global orientation.
