# Knowledgetrees

Knowledgetrees give agents a maintained filesystem of current answers. Store
knowledge in paths that read as questions, retrieve the answers needed for the
work, and advance those answers as implementation, requirements, decisions, and
facts change.

**The tree remembers what is true, not what happened.**

A leaf contains the best direct answer now. Rewrites reconsider the whole answer
and remove superseded material; Git owns chronology. The tree is the sole
maintained knowledge source for its scope. Code and external documents supply
evidence, while READMEs, manuals, and other presentations can be derived from it.

Knowledge trees cover every scale: function contracts and rationale, typedefs,
include order, dependencies, build procedures, architecture, policy, complete
specifications, and plans. No useful answer is too fine-grained. A fresh agent can
retrieve that knowledge without reconstructing it from previous conversations.

This repository ships a native C11 CLI, a 23-tool MCP server, startup
and maintenance adapters for **Claude Code, Codex, OpenCode, and Copilot CLI**, an
installer, regression tests, and reusable guidance in [`example/`](example/).

## Install and start a tree

Installation requires Linux, Python 3 for the installer, and the SQLite 3 shared
library (`libsqlite3.so.0`) for native state storage. The bundled executables are
Linux x86-64 binaries. To rebuild them, install GCC and Make, then run `make`;
`make check` checks C syntax. Rebuild on your target Linux system when the bundled
binaries are incompatible.

From a complete clone, preview installation and then install:

```bash
./install --dry-run
./install
```

The installer merges reusable guidance into `~/.knowledge`, installs the CLI and
MCP server under `~/.knowledge/.tools/`, and links `kt` into `~/.local/bin`. Add
`~/.local/bin` to your `PATH` if needed. It installs startup and turn-end hooks and
registers the MCP server with all four harnesses. If the Claude CLI is absent, it
prints the manual registration command.

Existing orientations, unrelated configuration, other MCP servers, and existing
`knowledgetrees` registrations are preserved, except managed legacy `python3`
launch commands are migrated to invoke the native executables directly. The
example's illustrative spec and plan are excluded. Differing managed files require explicit `--force`; inspect
the differences first. Even with `--force`, an existing orientation is preserved.
The installer removes its legacy managed `~/AGENTS.md` block and preserves any
other contents.

Before changing OpenCode permissions, the installer asks for informed `[n/Y]`
consent. It discloses automatic reads of `~/.knowledge/**` and `~/.agents/**`,
automatic writes to `~/.knowledge/**`, and possible exposure of retrieved content
to the configured model provider. Edits to `~/.agents/**` remain approval-gated.
Declining or EOF cancels before installation changes.

OpenCode registration follows the client's native layout: an existing V2 document
(`mcp.servers`, `plugins`, `permissions`, `skills`) wins over a V1 leftover, and an
active `XDG_CONFIG_HOME` wins for the real home. V2 gets `mcp.servers.knowledgetrees`,
its plugin directory in `plugins`, list-form permissions, and `~/.agents/skills`;
V1 keeps `mcp.knowledgetrees` and its `permission` object. Both preserve unrelated
configuration and existing registrations.

| Option | Effect |
| --- | --- |
| `--dry-run` | Preview targets and conflicts without writing |
| `--force` | Replace differing managed files, preserving orientation |
| `--hooks-only` | Refresh CLI, hooks, and MCP infrastructure in an existing installation without replacing leaves or skills |
| `--no-hooks` | Skip hook installation; existing hooks remain |
| `--no-mcp` | Skip MCP deployment and registration |
| `--home PATH` | Select a target home directory |

Restart your harness after installation or upgrades so it loads the new tools,
hooks, and skill catalog. See [installation details](example/how/to/install/knowledgetrees.md).

In the directory whose knowledge you want to maintain:

```bash
kt init
# Alternatively, for a repository with a spec and remaining-work plan:
# kt init --project
```

Choose one form. Both create `.knowledge/` with empty `how/`, `what/`, `where/`,
`why/`, `does/`, and `is/` branches plus `where/am/i.md`. The project form also
creates empty `what/is/the/spec.md` and `what/is/the/plan.md`. An optional
`ORIENTATION` argument becomes the literal orientation contents. Initialization
refuses an existing tree and registers the new root under `ask`, without granting
cross-project access.

Fill the orientation with the scope, purpose, topology, boundaries, and actual
semantic routes of your environment. Describe what each branch holds. Keep the
specification as the acceptance contract and the plan as **remaining steps, next
first**; remove completed steps immediately. Add verified answers as work exposes
a need for them, and attach proofs where a fact is cheap and safe to check.

## Questions become paths

A tree's paths express what an agent is asking:

```text
.knowledge/
├── where/am/i.md
├── what/is/the/spec.md
├── what/is/the/plan.md
├── how/to/build/the/project.md
├── when/to/ask/clarification.md
├── why/does/the/parser/reject/empty/input.md
├── does/the/installer/preserve/configuration.md
└── is/the/cache/shared.md
```

The last five paths illustrate answers you might establish in your own tree.
Each leaf directly answers its question, with evidence, qualifications, and links
where useful. A pointer such as “the answer is in a large internal document” does
not replace the answer.

| Question | Branch |
| --- | --- |
| Where is …? | `where/is/` |
| What is …? | `what/is/` |
| How to …? | `how/to/` |
| When to …? | `when/to/` |
| Why does/is …? | `why/does/` or `why/is/` |
| Does …? / Is …? | `does/` or `is/`, with a qualified yes/no answer |

Exact question paths return whole answers. Otherwise, `kt` consumes matching
path words, ranks remaining keywords within that branch, and widens one parent
at a time when matches are weak. Retrieval is lexical, not a semantic model; the
default threshold is 80% meaningful-keyword coverage. A successful match is a
candidate, not a correctness certificate. A miss does not establish absence.

Agents use **new question → kt first**, unless adequately checked knowledge is
already loaded. On a miss, they retry useful terms and inspect plausible paths to
find an existing owner. They then read or repair that owner, or investigate and
establish an absent answer before unrelated work. A blocked answer records its
blocker and next check. This prevents duplicate owners and repeated rediscovery.

Leaves can be short or substantial. Choose boundaries by how answers are used,
owned, and reviewed; orientation, spec, and plan deliberately aggregate related
knowledge. General procedure, project policy, local facts, and rationale can be
retrieved separately and composed for the task.

## Tools for agents

When MCP tools are available, agents use them in preference to the shell. The
CLI and server call the same C core in-process, keeping access, revisions,
lifecycle, and proofs consistent. Each command or MCP request memoises successful
root path resolutions until it finishes or waits for client approval. The server
reuses root views, inventories, and parsed leaves across calls, checking filesystem
notifications and metadata for changes. Tool names are plain (`read`, `rewrite`); each
harness adds its own server prefix, such as `mcp__knowledgetrees__read` or
`knowledgetrees_read`, so this guide writes them `knowledgetrees.read`.

| Job | Tools |
| --- | --- |
| Find | `knowledgetrees.lookup`, `knowledgetrees.find`, `knowledgetrees.grep`, `knowledgetrees.dict`, `knowledgetrees.roots` |
| Read | `knowledgetrees.read`, `knowledgetrees.info` |
| Change | `knowledgetrees.add`, `knowledgetrees.rewrite`, `knowledgetrees.undo`, `knowledgetrees.rm`, `knowledgetrees.mv`, `knowledgetrees.combine`, `knowledgetrees.init`, `knowledgetrees.register` |
| Check | `knowledgetrees.renew`, `knowledgetrees.prove`, `knowledgetrees.status`, `knowledgetrees.audit` |
| Access | `knowledgetrees.access_status`, `knowledgetrees.access_request`, `knowledgetrees.access_confirm`, `knowledgetrees.access_revoke` |

`knowledgetrees.add`, `knowledgetrees.prove`, `knowledgetrees.status`, and `knowledgetrees.audit` can target an approved root
directly. For an actor-authorized worktree, pass the absolute `.knowledge`
directory as `add`'s `root`. The first call can create the leaf without a
separate registration step. A dry run changes neither registry nor tree.
`knowledgetrees.lookup` walks a question that starts with `how`, `where`,
`when`, `what`, `why`, `who`, `which`, `does`, or `is`; any other phrase is ranked
keyword search, like `knowledgetrees.find`, and says so. Like `find` and `grep`,
`lookup` takes `scope` or `root` to search one approved tree. Leaves are addressed by the
root-qualified `address` that kt returns, not by filesystem path, and calls are
checked against the advertised schema so unknown or missing argument names are
named back. Useful discovery, inspection, and access results include structured
content. Four MCP prompts—`frontier_review`, `garden`, `verify_leaf`, and
`revoke_access`—appear as slash commands where supported.

A whole-leaf MCP read returns the complete answer and `Revision: HASH`, hiding
front matter and timestamps. Yellow or brown owners and imports carry notices.
There are no partial reads, ranges, paging, or truncation. Search excerpts select
candidates; they are not reads and supply no rewrite hash.
Ranked search shows context around a matching keyword even when it appears
late in a long paragraph. Compact text, JSON and MCP previews use at most
160 UTF-8 bytes. If only the path matches, the preview shows the opening text.

Use distinctive terms and scope the query first. `find` and ranked lookup show
up to three results by default, with adequate hits before weak suggestions.
For ranks 4–6, use `kt find --local --offset 3 "release date"`.
Use the next offset shown to continue. `knowledgetrees.find` takes `offset`
and up to 100 results per page. CLI JSON and MCP structured results report
`offset`, `found` (including weak hits), `adequate` (across all matches), and
`printed`. `truncated` means more rows follow. Ranked MCP lookups report the
same counts. For `find`, continue while `offset + printed < found`.
Keep the same terms and scope, and start over if the tree changes.

`kt grep` and `knowledgetrees.grep` match the entire stored line before
selecting an excerpt around its first match. When the output shows `next offset: 50`,
repeat the search with `--offset 50` (MCP: `offset: 50`). The default page holds
50 matching lines, or 50 files with `-l`. MCP accepts up to 500 per page.
Context lines don't count toward the limit. Overlapping context windows mark
each hit on the page once, even when adjacent lines match. For `--json`, advance
by `printed` while `offset + printed < found`. Each call searches the current
tree, so restart from zero if the tree changes.

To keep unrelated trees from using up the result limit, scope the search before
walking, ranking, or counting matches. For example, `kt find --local "release date"`
ranks only project answers, while `kt grep --global "release date"` looks for
that exact phrase in your global tree. A question lookup takes the same selectors:
`kt how to release the version --global` walks only the global tree, so its miss
says nothing about the project tree. All three accept
`--root LABEL_OR_ABSOLUTE_PATH`.
In MCP, pass `scope: "local"` or `scope: "global"`, or use `root` for a label
or absolute path. An explicit selection never falls back to other trees.

A canonical `ROOT:PATH` address
also works when the same accessible root is displayed as `local` or `global`.

If you mistype a path, `kt open` and `knowledgetrees.read` can suggest up to three
accessible addresses. For example, `kt open local:where/am/ii.md` can suggest
`local:where/am/i.md`. The read still fails, so retry with the address you meant.

Compose direct answers from focused owning leaves with inlining. Shared knowledge
stays in one canonical owner, composing source leaves stay short, and each read
shows the imported owners and revisions for provenance. A standalone directive
inserts another leaf when read:

```markdown
![[how/to/check/knowledgetree/proofs.md]]
```

Inserts have visible source/revision boundaries and circular-reference protection.
Ordinary Markdown links and `[[address]]` references stay unexpanded unless a
reader asks for them: `knowledgetrees.read(refs=1)` or `kt open --refs 1` appends
each referenced leaf whole after the answer, nearest first and once each, until a
byte budget (default 200 KiB) is spent, then lists the remaining addresses. See
[reading with references](example/how/to/read/a/leaf/with/its/references.md). Tool reads
also return structured `source` for editing; `knowledgetrees.read(raw=true)` or `kt open --raw`
skips expansion. The owner's revision hashes stored bytes. Checks, proofs, audits,
word counts and search inspect stored source without following references.

Moves repair incoming inlines in accessible roots and preserve outgoing meaning.
Remove and combine guard against dangling inline targets. Inaccessible referrers
need separate repair. See [syntax and move guarantees](example/how/to/inline/knowledge/leaves.md).

**One leaf owns one thing or one relationship between things.** Split mixed answers even below 500 words. The hard ceiling is 500 whitespace-separated words of stored Markdown per leaf. Preserve facts and evidence by creating or reusing atomic owners. Link optional detail. Inline required answers with `![[address]]` on its own line. Relationships can themselves be atomic owners, so nest inlines as needed. Split the subject instead of squeezing the wording.

The CLI rejects oversized answers with exit 5. MCP returns a tool error.
Retries cannot override the limit. Previews, additions, rewrites, undo,
combined answers and init orientations use the same check. Generated metadata
and expanded inlines are excluded. See [how to split a leaf](example/what/determines/the/right/size/of/a/knowledge/leaf.md).

`knowledgetrees.rewrite` replaces the complete answer using the SHA-256 revision from a whole
read or successful rewrite. It can also set or clear expiry and verifiability
metadata. The old answer is material to reconsider, not a template to extend.
Stale revisions fail under the write lock. Successful rewrites return a diff and
committed `Revision: HASH`, including no-ops; reuse it for the next rewrite
without rereading. A conflict requires a fresh read and merge. Dry runs return
only a preview.

`knowledgetrees.renew` attests that the **whole answer** was checked against current evidence
and reruns its proofs. It requires a whole read or successful rewrite in that MCP
session, with no intervening change. A known hash alone is not that attestation.
See [MCP design and limits](example/how/to/expose/structured/knowledge-tree/edits/across/local/agent/harnesses.md).

## Verification and maintenance

Executable proofs connect concrete claims to current evidence:

````markdown
The repository has a local orientation leaf.

Proof:

```bash
test -f .knowledge/where/am/i.md
```
````

Use the exact timeless `Proof:` marker and a small, bounded, read-only predicate
that returns zero exactly when the preceding claim is true. Proofs are for
concrete assertions, not policy, plans, instructions, or opinions. Repository
behavior can be backed by focused regression tests. Proof execution does not
certify unproved prose, agreement between leaves, or adequate coverage.

Use `kt prove --root docs` or `knowledgetrees.prove(root="docs")` to check
one approved tree. A root label wins over a same-named directory, so use
`./docs` or an absolute path to select the directory explicitly.

Proofs read EOF from standard input so they cannot consume CLI input or MCP
requests. Supply any required input explicitly, for example with a here-document.

`kt prove --timeout 5` gives each proof five seconds (default: 30). The
deadline covers both process exit and output collection, even when a command
redirects both streams or a background process inherits a pipe. A timeout
counts as `INCOMPLETE`, so check the summary even when the exit code is zero.

| State | Meaning and required action |
| --- | --- |
| Green | No current lifecycle warning; check evidence and scope before reliance. Proof-free leaves can be green. |
| Yellow | Review is due; verify the whole answer, repair if needed, and renew before use. |
| Brown | A falsification, failed or malformed proof, or invalid metadata requires a priority-one incident response. |

**Brown stops unrelated work, including at startup.** The agent first prominently
reports the affected leaf, then diagnoses the mismatch, chooses the safest
remediation, repairs the answer or proof, independently reviews the whole answer,
renews when required, and rechecks. If safe remediation cannot be established, it
asks the user for guidance. Only explicit permission to ignore that specific
brown status permits other work; it does not validate or green the leaf.

Nonempty leaves use flat Markdown front matter. `revised_at` records content
changes; `checked_at` records manual whole-answer review. Optional `expires_at`
or `expires_every` sets a review boundary for volatile claims. Do not add arbitrary
expiry to durable architecture, rationale, specifications, or plans. Supply answer
bodies to add/rewrite; the tools manage metadata.

A normal CLI proof run stamps lifecycle status and only lowers it. MCP
`knowledgetrees.prove` is read-only unless `stamp: true`; CLI `--no-stamp` also preserves
bytes. Manual renewal is the way back up, with one reviewed exception:
`verifiable: true` asserts that the leaf contains only concrete facts and every
claim is covered by its proofs. Such a leaf needs at least one proof; all proofs
running and passing auto-green it, including sticky falsification. Missing,
malformed, skipped, or failed proofs make it brown. The author must verify
coverage; the engine cannot detect an uncovered sentence.

`kt status` lists non-green leaves without executing proofs. An accessible empty
tree returns zero counts; an unknown label is a selector error. `kt audit` skips the
core kt operating-instruction paths listed in the CLI reference and separately
flags bodies over 500 whitespace-separated words of stored Markdown as
`suspect`. Six or more date-shaped strings take precedence as `quite-suspect`.
The count excludes front matter and counts a standalone `![[path/to/leaf.md]]`
as one word without reading its target. Audit is read-only: these are review signals, not diagnoses or
lifecycle states. Dates in current schedules, queues, events, machine state, and
protocol identifiers may be legitimate.

Maintenance happens alongside ordinary work. If checked evidence contradicts a
leaf, repair its owner and affected guidance before relying on it. After a
behavior change, inventory narrow and broad owners, specifications, plans,
orientation, public examples, README/help, hooks, and generated or installed
copies. Search for both the new behavior and superseded claims, read relevant
hits, and reconcile them. Tests, green proofs, and matching installed bytes
support this semantic review; none substitutes for it.

## Startup and turn-end hooks

Startup hooks inject **proof-free** `kt --lean info --no-prove` output: the
canonical procedure, accessible ancestor orientations from `~` down to the
working directory, and the path dictionary. Startup does not require a separate
agent-side proof sweep. Project proof commands run through agent tooling, never
inside the startup hook. Direct `kt info` still includes the proof result; consume its
complete output. A startup adapter can opt into a one-line-per-tool argument
reference with `kt --lean info --no-prove --tool-args`. It uses the native MCP
schemas, marks optional keys with `?`, and needs no running MCP client. Default
startup hooks omit it.

| Harness | Startup | Maintenance |
| --- | --- | --- |
| Claude Code | `SessionStart` | `Stop` |
| Codex | `SessionStart` | `Stop` |
| OpenCode | System-context plugin | `session.idle` |
| Copilot CLI | `sessionStart` | `agentStop` |

Resume, clear, and compaction refresh startup context where supported. Above
9,500 bytes, Claude Code receives an instruction to call `knowledgetrees.info` directly
instead of oversized injected context; `KT_HOOK_CONTEXT_LIMIT` tunes that
threshold. Accessible ancestor orientations provide context without adding those
trees as lookup roots or widening access.

The turn-end hook asks for one frontier-maintenance pass, at most once per five
minutes per session (`KT_HOOK_MAINTENANCE_INTERVAL`, default 300 seconds). Where
transcript support exists, it skips turns that already maintained the tree after
the last edit. Direct MCP previews (`dry_run: true`) and searches that quote
write commands do not count as maintenance. Copilot CLI supplies tool executions
through its session transcript. If the transcript has not flushed by `agentStop`,
the rate limit still applies and a fast write can receive an extra reminder.
The continuation asks the agent
to reconcile affected answers, establish missing owners, review status and audit
signals, and remove completed plan steps. It never edits knowledge itself, grants
no authority, prevents reminder loops, and fails open on hook errors.

Fresh CLI sessions with a local scripted inference endpoint verified startup,
MCP writes, reminder delivery and same-session rate limiting in all four clients.
Scripted responses cannot establish how a model reacts to a brown notice.
See [hook contracts and limits](example/how/to/use/knowledgetree/hooks.md).

### Why skills appear after installation

The installer creates a bootstrap `knowledgetrees` skill and four focused skills:
`knowledgetrees-lookup`, `knowledgetrees-reconcile`,
`knowledgetrees-maintenance`, and `knowledgetrees-ingestion`. Their `SKILL.md`
files in `~/.agents/skills/` and `~/.claude/skills/` are hard links to canonical
procedure leaves in the global tree. There is one maintained body, with skill
entries for discovery and fallback when hooks are unavailable. Hard links require
the destinations to share a filesystem.

Codex discovers the shared `.agents` catalog. The installer removes redundant
legacy `.codex` copies/config entries and the retired `knowledgetrees-capture`
skill. Restart clients to refresh discovery after an upgrade.

## Root privacy and access

Trusted bot launchers can supply `KT_ACTOR=bot-name`. A user-authorized
`kt actor bot-name allow --confirm` grants that actor access across working directories,
including newly registered roots. It grants nothing to other clients in the same
folder. Inspect with `kt actor bot-name`; revoke with `kt actor bot-name reset --confirm`.
Append `--root ROOT` to set or reset a per-root actor policy. The deepest matching
per-root policy overrides the actor default. Actor
policies support `allow`, `allow-on-demand`, `ask`, and `deny`.
Identity alone or an MCP client name grants nothing. Actor policy is stored in
`actors` in the private root registry; ordinary root denial and force-private still
win. This is a trusted-launcher policy, not an OS sandbox against the same Unix user.

Lookup and mutation discover the exact current-directory `.knowledge/`, the
global root, and explicitly registered roots. Parent trees are not implicitly
lookup roots. Trees can live at repository or subsystem scope; register broader
roots and obtain access when needed. `kt info` alone presents accessible ancestor
orientations.

For an authorized tree outside discovery, use its absolute directory in
`lookup(root=...)` and read the returned `/absolute/root:relative/path.md`
address. Reuse that address and revision for a preview or rewrite without
changing directories. This does not register the tree, invent a short label, or add it to
`roots()` or default searches. Each request rechecks access.

Use returned root-qualified addresses: `local:PATH`, `global:PATH`, or a full
canonical root directory followed by `:PATH`. `project:` and registered names
remain input aliases. Registration does not grant access; registering a known
path under a new name renames its registration and keeps its policy.
`allow-on-demand`
permits qualified reads and scoped `find` and `grep` while excluding that root from default
lookup, find, dictionary, and grep results. Wider roots default to
`ask`; ordinary restricted roots withhold leaf content. `force-private` also
hides the root from agents even when local and overrides grants and bypass.

The working directory selects candidate trees, never an agent's permissions.
Supply the same `KT_ACTOR` and `KT_CONFIG` to the station's CLI, startup hooks
and MCP server. Each child uses its own launcher binding. The station actor
never inherits grants from a session or directory. Without an actor, a standalone
session uses the first nonempty `KT_SESSION_ID`, `COINTOS_OPENCODE_SESSION`,
`CODEX_THREAD_ID` or `OPENCODE_SESSION_ID`. Its approvals expire after seven days.
Unidentified MCP clients and hooks receive root policy alone. Only unbound human
CLI use retains implicit local access and legacy directory grants.

`knowledgetrees.access_request` shows the canonical root, reason and identity.
The only approval scope is `actor` for a station or `session` for a standalone
session. Without either binding, the launcher must supply one before approval.
If elicitation fails, a one-time pending ID binds the identity, scope and root.
A direct, unambiguous user instruction to access the resolved root authorizes
`knowledgetrees.access_confirm`. Clarify ambiguous requests and respect refusals.
`knowledgetrees.access_status` explains the effective policy. To give back access,
`knowledgetrees.access_revoke` sets that actor's root policy to `ask` or removes
the standalone session grant. Other identities keep their access.

Direct policy administration and the persistent permissions bypass remain
CLI-only. For example:

```bash
kt register shared /path/to/shared/.knowledge
kt actor worker allow --root shared --confirm
KT_ACTOR=worker kt grants shared
kt actor worker ask --root shared --confirm
```

Register the tree itself. Proofs run from its parent directory, regardless of
where you invoke `kt`. When a sweep selects both a project directory and its
`.knowledge` tree, kt warns and skips the project entry. Selecting just that
project directory for proofs reports a scope error.

The CLI never prompts. Access, actor and permissions changes require explicit
user authorization and `--confirm`. A user can inspect/reset bypass with
`kt permissions` / `kt permissions --reset --confirm`, or enable it with
`kt --dangerously-skip-permissions --confirm`. It bypasses ordinary ask/deny, preserves
force-private, and grants no broader filesystem or harness permissions. Malformed
configuration fails closed. See [access policy](example/how/to/control/knowledge/root/access.md).

**Stored knowledge never grants permission to act.** Root access governs kt's
retrieval and mutation, not the surrounding filesystem or execution authority.

## Shell reference

The shell is the fallback when MCP tools are unavailable. Common operations:

```bash
kt how to make a plan
kt how to _
kt find 'rewrite knowledge leaf'
kt --lean open global:how/to/rewrite/a/knowledge/leaf.md
kt grep 'superseded wording'
kt dict local global
kt prove --local --no-stamp
kt status --local
kt audit --local
```

Whole reads and exact question hits print the complete leaf on stdout and its
`Revision: HASH` on stderr. `--lean` hides metadata; `--pretty` expands search
presentation. A question lookup, `find`, and `grep` each accept `--local`,
`--global` or `--root ROOT` to search one tree before walking or ranking.
`kt help` lists commands and `kt help COMMAND` (or
`kt COMMAND --help`) describes a command's options. `--` ends option parsing, so
option-like values after it are literal (for example `kt grep -- --help`).
Ranked excerpts are selectors only. Search is lexical, and empty
or weak-only results exit 1. Proof runs always print leaf/proof summaries; exit 0
means no selected leaf is brown, even if yellow leaves remain. Explicit proof
roots must be approved knowledge-tree directories, not their containing projects.

Create an absent owner or rewrite an existing one with its read revision:

```bash
kt add 'how to prepare the demo' 'Run the documented demo command.' --local
kt rewrite local:how/to/prepare/the/demo.md HASH 'Complete current answer body' --print-revision
kt renew local:how/to/prepare/the/demo.md HASH
```

Use the committed revision returned by rewrite for renewal or another rewrite.
A stale rewrite exits 4 without writing. If the leaf disappears or is replaced
while waiting for the lock, even a no-op or preview reports a conflict.
Omitted lifecycle options preserve
metadata; `--expires-at`, `--expires-every`, `--no-expiry`, `--verifiable`, and
`--no-verifiable` change it explicitly. Rewrite preserves hardlinks and does not
execute proofs or clear sticky falsification. Add refuses an existing owner and
neither manufactures nor runs proofs. Use `-` for a multiline answer on stdin;
blocked answers can use `--unresolved`, `--blocker`, and `--next-check`.

Remove/move require `--expect HASH`. Combine joins ordered answer bodies and
removes sources after saving; an existing destination also requires its revision.
Cleanup across multiple files is not transactional, so inspect partial completion
before retrying. Review scope, links, orientation, plan, and proofs after changes.

Successful CLI mutations are normally silent; check their exit status.
`--print-revision`, dry-run previews, reads, searches, proof summaries, policy
inspection, and policy disclosures deliberately return output. Commands
that accept `--json` emit exactly one parseable JSON document on stdout on
success, including dry-run previews and mutation results with committed
revisions. MCP rewrite returns its diff and committed revision. See the complete
[CLI reference](example/how/to/use/kt.md).

## Repository layout and checks

| Path | Role |
| --- | --- |
| [`src/`](src/), [`Makefile`](Makefile) | Shared C11 core and build rules for the three native executables |
| [`tools/kt`](tools/kt) | Native CLI for root/access, retrieval, mutation, lifecycle, audit, and proofs |
| [`tools/kt-mcp`](tools/kt-mcp) | Native stdio MCP adapter over the shared core with a session cache |
| [`tools/kt-hooks`](tools/kt-hooks), [`tools/kt-opencode.mjs`](tools/kt-opencode.mjs) | Harness startup and maintenance adapters |
| [`install`](install) | Knowledge-first deployment and configuration merge |
| [`example/`](example/) | Public reusable methodology and illustrative planning/specification leaves |
| `.knowledge/` | Operational project requirements, remaining plan, and repository procedures |
| [`tests/`](tests/) | Isolated regression suites |

The operational tree and public example have distinct scopes. Repository state
belongs in `.knowledge/`; reusable distributable guidance belongs in `example/`.
The public [`example/where/am/i.md`](example/where/am/i.md) is deliberately empty
for adopters and is not this project's orientation.

Rebuild the executables, then run all regression suites from the checkout.
The standalone fixtures need their own synthetic identities, so isolate the
test subprocesses from the launcher's session identifiers:

```bash
make
for suite in tests/test-*.py; do
    env -u OPENCODE_SESSION_ID -u CODEX_THREAD_ID -u COINTOS_OPENCODE_SESSION \
        -u KT_SESSION_ID -u KT_ACTOR -u KT_AGENT_PROCESS python3 -B "$suite" || exit
done
node tests/test-opencode-hooks.mjs
```

Measure CLI latency on isolated synthetic trees with
`python3 tests/benchmark-kt.py --baseline /path/to/old-kt --repeats 5`.
It checks identical output and exit status while reporting median subprocess wall
times for lookup, search, grep, dictionary, and status. Omit `--baseline` to time
only the current CLI; use `--leaves` and `--roots` to scale the corpus. Timings
have no pass threshold and are separate from the regression suites.

The suites cover retrieval, access and privacy, grants and bypass, CLI JSON
outputs, rewrite and other leaf mutations, metadata and lifecycle, proof
evaluation, structural audit, MCP schemas/results/elicitation, hooks, and
isolated-home installation. Installer
checks cover preservation, idempotence, conflict refusal, hardlink identity, and
configuration merges. Use `knowledgetrees.prove` for approved local/example roots and inspect
audit signals as part of semantic review. Code and its owning project knowledge
change together; green tests alone do not establish a current tree.

## Common questions

**Is this RAG with folders?** The primary artifact is the maintained answer, with
the question path participating in retrieval. It does not require a vector
database, graph store, or persistent index. Large-scale retrieval effectiveness
still needs testing.

**Must all ordinary documentation disappear?** External governing documents,
evidence, published manuals, and human deliverables can remain. The tree owns the
maintained internal answers; presentations can be generated from them.

**Does it replace task management?** It provides knowledge continuity. Work still
needs objectives, ownership, authority, acceptance criteria, and a runtime
lifecycle. The plan represents the remaining frontier, not a task history.

## Methodology provenance

The public corpus is adapted from a working global knowledgetree, excluding host
paths, personal facts, private state, and local experiment history. Planning,
specification, update, and clarification guidance distills useful ideas from the
MIT-licensed [Superpowers](https://github.com/obra/superpowers) 6.3.0 methodology.
It does not impose its skill-era process or mandatory approval gates.
