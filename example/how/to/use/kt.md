---
status: green
revised_at: "2026-12-29T15:43:39+00:00"
---

This is the shell reference for `kt`; prefer the `knowledgetrees.*` tools when available. Whole-leaf MCP reads return the complete answer, an optional non-green notice, and the revision hash required by `knowledgetrees.rewrite`; structured `source` is the unexpanded editable answer. Partial leaf reads are unsupported; ranked excerpts are selectors, not reads. Use the shell only when tools are unavailable. See `how/to/rewrite/a/knowledge/leaf.md` for revision reuse after rewrite.

## Success output policy

Successful mutations are silent by default. Successful init/add/rewrite/remove/move/combine/register operations and
identical no-ops emit no stdout or stderr unless `--json` asks for the result; otherwise check exit 0. Access/permissions changes
require explicit user authorization and `--confirm`, as do actor changes. The CLI never prompts.
Reads, searches, help, policy inspection, dry-run previews and explicitly verbose
proof checks return the requested information. Commands that accept `--json` emit
exactly one JSON document on stdout on success, including dry-run previews,
instead of their human layout; mutation results include the committed `revision`
and command-specific state such as `repaired` inline referrers, `removed` source
counts, or a dry-run `diff` or `content`. Every non-empty stdout or stderr
stream ends with a newline, so prompts do not attach to output.
Failures keep diagnostics and nonzero exit statuses; silence alone is
insufficient without checking status.
Accuracy and preservation remain agent obligations; turn-end hooks only remind.

## Command and address quick reference

- Create: `kt init [ORIENTATION]` creates a neutral `.knowledge/` tree in the current directory with empty canonical branches and `where/am/i.md`; it creates no project spine. `kt init --project [ORIENTATION]` additionally creates empty spec and plan leaves. The argument, if given, is written literally. Both forms register the new tree under `ask` without a cross-project grant. Existing trees are preserved. `--json` emits the created root's structured result.

- Initialize: `kt info` prints the canonical global procedure, then every accessible
  ancestor orientation from `~` down to the working directory in descending order,
  then the accessible dictionary, then the proof result. Access is evaluated from
  the working directory and inaccessible ancestor trees are skipped; this
  presentation does not add them to lookup. With no exact local tree it runs
  `kt prove --global`; an exact local tree without `where/am/i.md` is noted and still
  proved. If no accessible ancestor orientation is available, it falls back to the
  global orientation. It fails only when the global
  procedure is unreachable, access needs approval, or the final proof check is brown. Prefer the `knowledgetrees.info` tool; from the shell, run it directly and consume all output;
  never pipe it through `head`, `tail`, a pager, a filter, or any command that
  truncates or partially captures it. Direct initialization is incomplete unless
  the final proof summary is displayed. `kt info --no-prove` omits proof execution for startup-context
  adapters. Add `--tool-args` for one MCP signature per tool (`?` marks optional
  keys); the default output and startup hooks omit this section.
  Startup requires no separate agent-side proof sweep; consume an existing
  `kt info` proof result without repeating it.
- Dictionary: `kt dict` prints every useful segment occurring in the final two positions of leaf paths across all
  accessible roots on one sorted, comma-separated line. It reads path names, not
  leaf bodies, and never prints complete paths. Repeated segments appear once;
  segments of at most two characters, purely numeric segments, and broad
  grammatical/relational/generic/container stop words are omitted. `kt dict local global`
  restricts output to the named configured roots; canonical configured root paths
  are also accepted. Restricted and force-private material remains excluded.
- Lookup: `kt how to rewrite a knowledge leaf` or `kt find "rewrite knowledge leaf"`.
  Both search permitted active roots, and both accept `--local`, `--global` or
  `--root ROOT` (label or absolute path); selection happens before any walking, so
  a scoped lookup never reads another tree and its miss says nothing about other
  roots. Use `--limit 5`
  to bound search output without piping away the command exit status. A first word
  that is neither a command nor a question word (`how`, `where`, `when`, `what`,
  `why`, `who`, `which`, `does`, `is`) is searched as words with a note, matching
  `kt find`, rather than failing with usage output. `kt help lookup` lists the options.
- Exact text: `kt grep PATTERN` searches complete stored lines in default search roots, front matter included. To search just one tree, use `--local`, `--global`, or `--root ROOT` (label or absolute path). Selection precedes counting and `--limit`. It prints `ADDRESS:LINE: excerpt` around the first match per line (exit 1 on no match). Matching is literal and case-sensitive by default. `-E`/`--regex` uses POSIX extended regex, `-i` ignores case, `-l` lists only addresses, `-C N` adds context, and `--limit N` caps matching lines or files (default 50). Continue with `--offset N` using the next offset shown. Context does not count toward the limit; overlapping windows mark each selected hit once. Use `--` before a pattern that starts with `-`.
- Access: `kt grants [ROOT]` lists each root's effective access and why (local tree, project grant, allowed everywhere, session grant, bypass, denied, or none), marking roots whose tree is gone. `kt access ROOT revoke [--scope project|all] --confirm` gives access back. Approvals whose tree no longer exists are dropped automatically.
- Actor identity: `KT_ACTOR=bot-name` selects a trusted launcher. `kt actor bot-name allow|allow-on-demand|ask|deny|reset [--root ROOT] --confirm` sets a default or per-root policy; deepest root match wins. Inspect with `kt actor bot-name`. `allow-on-demand` permits qualified reads and scoped `find`/`grep` without default-search inclusion. Root deny/force-private win; unconfigured identities grant nothing.
- Non-green leaves: `kt status [--local|--global|--root ROOT]` lists yellow and brown leaves (brown first) with reasons and counts, without running proofs or writing anything. An accessible root with no readable nonempty leaves returns zero counts. If a label is unknown, check `kt roots` in the same registry.
- Undo: `kt undo ADDRESS --before FILE` restores a saved answer body without front matter. Use `--before -` for stdin, `--revision HASH` to guard against later edits, and `--dry-run` to preview. `knowledgetrees.undo` uses the MCP server's own session history instead.
- Structural audit: `kt audit [--local|--global|--root ROOT]` scans answer bodies without writing, excluding the core operating-instruction paths listed below. More than 1,000 words is `suspect`; six or more ISO or written date-shaped strings are `quite-suspect`. These labels request classification and never change lifecycle state or diagnose poisoning. Dates are legitimate in current machine state, schedules, queues, event records, and protocol/version identifiers; do not rewrite those merely because they are reported.
  The exact root-relative audit exemptions are:

  - `how/to/use/knowledgetrees.md`
  - `how/should/an/agent/traverse/a/knowledge/tree.md`
  - `how/to/add/knowledge/leaves.md`
  - `how/to/maintain/a/knowledge/tree.md`
  - `how/should/legacy/documents/be/ingested/into/a/knowledge/tree.md`
  - `how/to/use/kt.md`
  - `how/to/check/knowledgetree/proofs.md`
  - `how/to/use/knowledgetree/hooks.md`
  - `how/to/expose/structured/knowledge-tree/edits/across/local/agent/harnesses.md`

  These paths are skipped in every root and excluded from `scanned`. Other paths,
  including similarly named leaves, remain eligible. `kt status` and `kt prove`
  still inspect exempt leaves normally.

- Inlining: standalone `![[address]]` lines expand in marked regions, with access checks and cycle protection. `knowledgetrees.read(raw=true)` or `kt open --raw` reads source. `kt open --json` returns source, rendering, owner revision and imported revisions; `--refs N` appends referenced leaves (`how/to/read/a/leaf/with/its/references.md`). Rewrite source and preserve directives. Checks, proofs, audits, growth and search never expand references. Syntax, limits and move safety: `how/to/inline/knowledge/leaves.md`.
- Read: copy a returned address exactly into `kt open ADDRESS` (add `--lean`, as in `kt --lean open ADDRESS`, for the tools' output: answer body only, with a notice leading yellow or brown leaves; `--lean` also works on question lookups, `find`, and `info`). `local:PATH`
  selects only the current project; `global:PATH` selects only global knowledge.
  A qualified read never falls back to another root. On a path typo, `kt open`
  and `knowledgetrees.read` can suggest up to three accessible addresses within
  the search scope. Retry with the intended address to get the answer and revision.
  General kt procedures normally
  live globally: `kt open global:how/to/rewrite/a/knowledge/leaf.md`.
  An external `ROOT:PATH` uses a configured canonical root identity from `kt roots`;
  the same absolute root qualifier works when the tree is displayed as `local`
  or `global`. It cannot substitute for registration/access. An absolute leaf filename has no colon.
- Proofs and leaf state: bare `kt prove` checks every accessible root. `kt prove --local` checks
  only the exact current-directory `.knowledge`; `kt prove --global` checks only
  global knowledge; `--root ROOT` selects an accessible tree by label or directory.
  Labels take precedence, so use `./NAME` to specify a same-named directory. Exit 0
  means no selected leaf is brown; `--verbose` supplies diagnostics. Optional filters are separate
  semantic components, e.g. `kt prove --root .knowledge --no-stamp how to use`;
  the default report shows state totals, brown addresses, proof cwd and a bounded stderr tail for each failing command.
  Select the `.knowledge` tree directly. A sweep that selects both it and its containing project warns and skips the project entry.
  Normal evaluation writes only leaf lifecycle `status` in front matter; proof
  markers remain exactly `Proof:` and carry no outcome or timestamp. A writing run
  silently migrates legacy `(verified|falsified at …)` markers to `Proof:` without
  interpreting their timestamp text; `--no-stamp` accepts them but preserves bytes.
  `kt renew` writes `checked_at`. Evaluation only lowers a status: an expired leaf
  becomes yellow and needs manual review (`kt renew`), a failed proof or remaining
  falsification makes it brown, which fails the command and requires diagnosis and
  repair. A `verifiable: true` leaf whose proofs all pass is green.
  slash-containing leaf paths are not filters. Multiple tokens are disjunctive.
- Create: `kt add "what is the result" "Checked answer" --local`.
  Creation supports `--local`, `--global`, or `--root ROOT`; it refuses existing leaves.
  Add `--expires-at`, `--expires-every`, or `--verifiable` when justified.
- Rewrite inline: `kt rewrite ADDRESS HASH "Complete answer body"`.
  Use `--expires-at`, `--expires-every`, `--no-expiry`, `--verifiable`, or
  `--no-verifiable` to change optional metadata. Omitted options preserve it, and the leaf keeps its status and `checked_at`.
  HASH is a required positional revision supplied automatically on stderr by full
  leaf reads. --dry-run previews the diff. Successful writes
  produce no stdout or stderr by default (exit 0), without echoing either body. No-ops are
  also silent by default; `--print-revision` returns their committed hash on stdout. Dry-run shows the diff and failures report diagnostics. Accuracy and
  preservation remain agent obligations.
  Growth beyond 500 body words exits 5 once; beyond 1,000 twice; beyond 2,000 three times. Rejections preserve the answer and hash; where possible, move atomic portions into referenced new leaves; see `what/determines/the/right/size/of/a/knowledge/leaf.md`. A short or shorter answer passes immediately; otherwise next changed answer may pass after the bounded rejections. Counters persist across calls; previews and no-ops consume no bounces. `--force` skips these rejections for scripts copying generated leaves from a source of truth; it is CLI-only. See `how/to/rewrite/a/knowledge/leaf.md` for storage and counting details.
- Renew: `kt renew ADDRESS HASH` (tool `knowledgetrees.renew`) records `checked_at` for the complete
  answer read at HASH, clears any brown, then re-runs that leaf's own proofs and leaves it green; exit 1 means a proof failed and it is brown. It is the only manual way to raise a status.
- Help: `kt help` prints the command list; `kt help COMMAND` and
  `kt COMMAND --help` describe options for that command. Options do not
  automatically transfer between commands, and `--` ends option parsing so
  `-h`/`--help` or other option-like positional values after it are literal
  (for example `kt grep -- -h`). `kt open` takes an address, not `--root`.

Preserve exit status when diagnosing failures: use `--limit` for searches instead
of `| head`; a pipeline normally returns the final command's status. In a batch,
check each kt command rather than letting a later successful command hide failure.

Use `kt where is vivado` or `kt how to make a plan` for branch-directed lookup.
Words are consumed as directories one at a time. At the first unmatched word,
the remaining words are ranked only among leaves beneath the matched prefix.
If no candidate meets the default 80% meaningful-keyword coverage threshold,
search widens to the parent,
one level at a time. This transparent lexical-coverage heuristic is not confidence
or semantic similarity. `kt where is _` lists location leaves without a query.
Exact question-path hits return full rendered contents on stdout and their SHA-256 revision
on stderr, frontmatter included; they do not
run proofs or establish correctness. Use `kt open` to read fallback list results.

Conventions: `does/` and `is/` answer yes/no questions; `where/is/` answers locations, `how/to/` procedures, `when/to/`
decision triggers, `what/is/` definitions/state, and `why/does/` or `why/is/`
rationale. Other complete question prefixes can be navigated under these starters.

Scope `kt find` or a question lookup before ranking with `--local`, `--global`, or `--root ROOT` (label or absolute path); `grep` takes the same selectors. Matching ignores case;
question-shaped paths receive higher scores than body matches. Scores measure lexical relevance, not correctness.
Use distinctive terms. Ranked lookup and find default to three results. Use `--limit N` and the displayed `--offset N` to continue through ranked results or `--browse` listings. With `--json`, advance by `printed` while `truncated` is true (`offset + printed < found`). `found` includes weak hits; `adequate` counts all qualifying hits. Ranked MCP lookups report the same counts. Restart from zero if the tree changes.
A no-match result exits 1 but does not establish that knowledge is absent.
When `kt` fails to find needed information, you MUST determine whether a leaf
exists: retry distinctive terms/synonyms and inspect plausible paths in the applicable
roots. If it exists, read or rewrite it; if absent, investigate and add the scoped
leaf. Preserve the established answer before the next unrelated tool call or
completion. Add a truthful unresolved record if blocked; forbidden writes require
a scoped handoff. Do not silently move on or create a duplicate from a lexical miss.

`kt register NAME PATH` registers an existing knowledge-root directory as a private (`ask`) root under a lowercase-hyphen name; it does not grant access. `kt init` registers its new tree automatically under a generated hash name, so separate registration is for already-existing trees; registering an already-registered path under a new name renames that registration and carries its policy to the new name, while a name held by a different path is refused. `--json` emits the actual registered name, path, policy, and created flag.

`kt roots` labels the exact current-directory tree local, the user-global tree global,
and other roots by full canonical root directory path. It lists the local/global trees
and registered roots without duplicates. Wider roots default to private; use
`kt access` for user-approved sharing. `KT_GLOBAL_ROOT` can override the global
root. Root discovery never walks parent directories. Ordinary restricted roots expose
no leaf paths/snippets; force-private roots expose no generated root identity either.

`kt open global:how/to/add/knowledge/leaves.md` selects a global leaf explicitly;
`local:` selects the exact local tree; `project:` is a compatibility alias. An unqualified relative path tries project
then global. Absolute Markdown leaf paths also work. Complete rendered content and frontmatter are returned on stdout; `--raw` skips expansion. When the stored bytes lack
a final newline, the CLI appends one for presentation only. Full reads also print
Revision: HASH on stderr, hashing the stored bytes. Relative paths cannot escape the selected root.

`kt prove --no-stamp leaves` checks exact semantic-component tokens across all
accessible roots. Narrow with `--local`, `--global`, or `--root ROOT`; explicit
ROOT is the exact knowledge-tree directory from `kt roots`. Proof markers remain the exact, timeless delimiter `Proof:`; evaluation stores no
per-proof outcome or timestamp. Lookup and open do not run proofs.

Default output is compact plain text for agents. Non-exact searches print one
summary (`matches=shown/total`, adequate count, selected branch where applicable,
and `coverage=lexical`), then one tab-separated line per result: root-qualified
leaf address, keyword coverage with `weak` when below threshold, current leaf
status, and an excerpt of at most 160 UTF-8 bytes. Compact text, JSON and MCP
show context around the first keyword in the paragraph matching the most
query terms. As with coverage, grammatical words count only if the query has
no other terms. Path-only hits show the opening text. Coverage measures word
matches rather than confidence. Excerpts help select a leaf and are not
complete answers. Open the chosen leaf before relying on it.

Use `kt --pretty find leaves`, `kt find leaves --pretty`, or
`kt where is vivado --pretty` for the expanded human layout. Pretty mode retains
scores, longer excerpts, spacing and reminders. Both layouts use plain text without colors, progress displays or pagers.
Both modes preserve the complete content of exact question hits and `kt open`,
including frontmatter and marked inline expansions. `open --raw` preserves source; output gains a final newline when needed. Search modes share ordering, limits, access checks, and exit statuses.
Empty or weak-only keyword matches exit 1; blocked root access exits 3.
Results show the current leaf status. Manual whole-leaf review time is stored in
`checked_at`; proofs have no separate timestamp. Check relevant proofs before reliance.
The installer puts the script in the global `.tools/kt` and links `~/.local/bin/kt`.

## MCP tools

When a harness has the knowledgetrees MCP server, use its 23 tools in preference to this shell reference. `knowledgetrees.read` and exact `knowledgetrees.lookup` hits return the whole answer and revision. `knowledgetrees.rewrite` recomputes a complete current answer, requires a read or successful-rewrite hash, and has parity with CLI expiry and verifiability options. `knowledgetrees.audit` exposes the read-only structural audit. Revision-guarded destructive operations, initialization, registration, proof, status, and access retain CLI semantics. `add`, `prove`, `status`, `audit`, `lookup`, `find` and `grep` accept approved roots. Access requests can prefer the least sufficient scope and offer temporary session grants when the harness supplies a stable identity; failed elicitation returns a one-time continuation. A direct, unambiguous instruction to access the resolved root, including “grant yourself access,” supplies explicit authorization; use actor policy for identity-owned access. Otherwise confirm the least sufficient authorized scope. Direct policy changes and the permissions bypass remain CLI-only. Design and limits: `how/to/expose/structured/knowledge-tree/edits/across/local/agent/harnesses.md`.

## Persistent access settings

`kt --dangerously-skip-permissions --confirm` (or `kt permissions --dangerously-skip-permissions --confirm`)
saves a persistent bypass. Inspect with
`kt permissions`; disable with `kt permissions --reset --confirm`. Bypass ignores ordinary
ask/deny and grants, but not force-private. Set a root-wide private exception with
`kt access /path/to/root force-private --confirm`; it is hidden/unavailable outside exact local
scope. See [root access](../control/knowledge/root/access.md) for precedence and aliases.

Lookup loads root access once and lazily reuses leaf text only within that lookup.
No persistent cache/index is created, and private roots are never indexed. Every
new invocation sees current configuration and filesystem changes.

## Remove, move, and coalesce leaves

Read a source revision with `kt open local:what/is/old.md`.
Use the hash printed on stderr for destructive single-leaf changes:

```sh
kt rm local:what/is/old.md --expect HASH --dry-run
kt mv local:what/is/old.md local:what/is/new.md --expect HASH
kt combine local:what/is/first.md local:what/is/second.md -o local:what/is/cohesive.md
```

Combine coalesces destructively: Markdown bodies are concatenated in input order
under one destination header, then source names are removed only after a successful
save. If output is an existing leaf, supply its --expect revision. An input that is
the destination is retained; other inputs are removed. `--dry-run` writes/removes
nothing. Sources are revision/inode checked before saving and removal; detected
concurrent changes are retained. Cleanup across multiple files is not transactional:
interruption or a conflict can leave sources beside the saved destination. Inspect
that state before retrying so content is not duplicated. Source answers retain unresolved blockers and next checks.
A brown source keeps the combined leaf brown. Manual check time is reset for
review; exact, timeless `Proof:` markers remain part of the combined answer.

Move refuses existing destinations, repairs accessible incoming inlines, and preserves outgoing meaning across roots. Remove refuses incoming inlines; combine additionally refuses active source directives. See `how/to/inline/knowledge/leaves.md`. Same-filesystem moves
preserve hardlink identity; cross-filesystem moves copy exclusively before removing
the source. Removing a name leaves other hardlinks intact. No command prunes empty
canonical branches; ordinary links need manual review. Review scope, links,
orientation, spine leaves, and affected proofs after maintenance.
All operations enforce source/destination access and force-private boundaries.
