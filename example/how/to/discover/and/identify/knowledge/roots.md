---
status: green
revised_at: "2027-01-02T03:12:09+00:00"
---

Root discovery uses only the exact current-directory tree, the known global
root, and explicitly registered roots. `kt init` registers the tree it creates
under `ask` without granting access elsewhere. Lookup and mutation never search
parent directories. The presentation-only `kt info` walk is the exception: it
checks `.knowledge/where/am/i.md` from `~` down to the working directory and prints
only ancestor orientations whose roots are accessible to the launcher identity;
it does not add those roots to discovery.

`roots()` lists discovered roots, not every directory an actor may access.
For a permitted tree outside that list, supply the absolute root directory
to `lookup` and use its returned `/absolute/root:relative/path.md` address
with `read` and `rewrite`. Each request checks permission independently. This neither
registers the directory nor creates a short name for it.

The private registry is ~/.knowledge/.tools/roots.json; KT_CONFIG overrides it.
Registration saves root metadata, not approval or leaf content.
`kt register NAME PATH` records the path under NAME as an input alias. If the
path is already registered under another name — such as the automatic hash name
`kt init` assigns — the registration is renamed to NAME and its stored policy
moves with it; a name claimed by a different path is refused.

## Root identities

Output and default add scope use `local` for the exact cwd/.knowledge (or cwd
itself when named .knowledge), `global` for the user-global tree, and the full
canonical root directory path for any other root. Local takes precedence when the
global tree is also local. Canonical paths avoid folder-name collisions.
Use `knowledgetrees.read` (shell: `kt open`) with `local:PATH`, `global:PATH`, or
`/full/root/directory:PATH`. Quote arguments containing spaces.
`project:` and registered names remain input aliases. New answers use --local
(--project is an alias), --global, or --root PATH. A supplied --scope overrides
the target root. Existing leaves are not automatically relabeled.
