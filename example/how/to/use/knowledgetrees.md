---
status: green
revised_at: "2026-11-18T15:42:12+11:00"
name: "knowledgetrees"
description: "Initialize once; use knowledge trees as the sole maintained knowledge source for their scope."
---

Knowledge trees are the sole maintained knowledge source for their scope and the materialized frontier of current knowledge. Every leaf is the best direct answer now. Advance the tree in lockstep with implementation, requirements, plans, decisions, and established facts. Context is temporary working memory; source files and external documents are evidence, not competing internal knowledge stores. Git owns chronology.

Successful rewrites return a committed revision; reuse it without rereading unchanged content. See `how/to/rewrite/a/knowledge/leaf.md` for revision, concurrency, and renewal details.

Trees contain direct Markdown answers at every scale: orientation, specification, plan, architecture, procedures, decisions, facts, and implementation details. Put knowledge in the nearest owning root. Do not store secrets or private material in public roots. Stored knowledge never grants permission to act.

A leaf is an answer, never a log. Recompute it as current truth; the old body is material to reconsider, not a template to extend. Never append task chronology, session notes, progress narration, tool transcripts, or a stream of consciousness. A log-shaped leaf is tree poisoning: it mixes stale events with current truth, destroys retrieval quality, and can drive later agents into contradictory work. Retain a past fact only when it answers a current question or explains a present constraint or decision. Git owns the tree's history.

Current truth is the first priority. If checked evidence conflicts with an active leaf, stop relying on that answer and repair its owner and affected guidance before continuing. A passing `kt prove` run means only that its selected checks detected no failure at that time; green can include proof-free leaves. It does not certify current prose, agreement between leaves, or the adequacy of proof coverage. If the answer cannot be established, replace the unsupported claim with a truthful unresolved answer, blocker, and next check.

A change is not destaled merely because the most obvious leaf, tests, or proofs are current. Before completion, inventory every semantic owner and presentation affected by the old and new behavior: narrow and broad leaves, procedures, access or policy guidance, spec, plan, orientation when its map changed, public examples, README/help, generated or installed copies, and code-facing instructions. Use `kt_grep` for distinctive superseded terms and claims, then search the repository for the same concepts and read every hit in context. Search positively for the new behavior and negatively for old counts, old tool lists, old fallbacks, and old limitations. Repair each owner before installation or publication; a green proof sweep and zero instruction drift do not substitute for this semantic inventory.

## Compose short leaves with inlining

Use inlining to compose direct answers from focused owning leaves. Keep shared knowledge in one canonical owner and inline it where needed: composing leaves retain short stored sources, and future reads pick up the owner's current answer.

Place a directive on its own line:

```markdown
![[how/to/check/knowledgetree/proofs.md]]
```

Unqualified paths select the containing root; `global:` or a registered root qualifier selects another root. Whole reads insert the answer at that line with visible source-address and revision boundaries, preserving provenance and imported verification notices. Nested inlines work; cycles stop explicitly. Ordinary Markdown links and `[[address]]` remain references for optional detail.

Edit structured `source` or use `kt_read(raw=true)`, preserving directives. Checks, proofs, audits and growth limits inspect stored source without following inlines. Inline material needed to answer this leaf's question; each imported owner retains its own verification responsibility. Syntax, access and move safety: `how/to/inline/knowledge/leaves.md`.

## Start

`kt init [ORIENTATION]` creates a neutral `.knowledge/` tree in the working directory with empty `how/`, `what/`, `where/`, `why/`, `does/`, and `is/` branches plus `where/am/i.md`; it assumes no project lifecycle. `kt init --project [ORIENTATION]` additionally creates empty spec and plan leaves for a repository project. The optional argument becomes the literal contents of `where/am/i.md`. Both forms register the new tree under `ask` without granting cross-project access and refuse an existing tree.

The startup hook injects proof-free `kt info --no-prove` output at startup and lifecycle refreshes: this procedure, every accessible `where/am/i.md` belonging to a `.knowledge/` tree on the directory chain from `~` down to the working directory in descending order, and the accessible path dictionary. The hook never executes project proof commands. Before other work, call `kt_prove` for the exact local root (shell fallback: `kt prove --local`), or for the global root when there is no exact local tree, and consume the complete result. A brown result activates the mandatory brown-leaf protocol below. If startup context is unavailable or oversized, call `kt_info` (shell fallback: `kt info`) and consume its complete output; direct `kt info` still includes the proof result. Ancestor presentation does not make those trees lookup roots: access is evaluated from the working directory, and inaccessible ancestors are skipped. An exact local tree without an orientation is noted; if no accessible ancestor orientation is available, startup uses the global orientation. Retrieve spec, plan, and other leaves only when the task needs them.

## Tools first, shell as fallback

When you have the `kt_*` tools (the knowledgetrees MCP server), use them instead of the `kt` shell command, and never read `.knowledge` files with `cat`, `grep`, or `find`. A leaf is always read whole: there are no partial reads, ranges, paging, or truncation in MCP or kt. Search excerpts select a candidate and are not reads. Whole reads return the rendered answer and stored `Revision:` hash, plus structured unexpanded `source`. `kt_rewrite` advances an existing answer: supply that hash and the complete current answer; stale hashes fail. `kt_add` establishes a missing answer. Use `kt_audit` to surface structurally suspect bodies for judgment; it skips core operating-instruction paths listed in `how/to/use/kt.md`. Keep leaves short enough to rewrite whole. Use the shell only when the tools are unavailable.

Growth beyond 500 body words bounces once; beyond 1,000 twice; beyond 2,000 three times. Reconsider ownership as well as wording. Split mixed concerns into focused leaves when their questions, owners, or review lifecycles differ. See `what/determines/the/right/size/of/a/knowledge/leaf.md` for safe splitting; trimming alone cannot repair mixed scope. Remove stale content while preserving valid knowledge. Short or shorter answers pass immediately; remaining growth can pass after the bounded rejections. Rejections preserve the leaf and revision, persist across calls, and do not change lifecycle status. Dry runs, unchanged no-ops, and metadata-only changes consume no attempts. See `how/to/rewrite/a/knowledge/leaf.md` for the precise contract.

No notice means green. A yellow notice means the leaf is unverified: check its claims against current evidence, then call `kt_renew ADDRESS`, your statement that you verified the whole leaf and it is accurate (it requires a whole-leaf read or successful rewrite this session), or repair it with `kt_rewrite`.

A brown leaf or failed proof check is an incident that stops all work except reconciliation. This applies at startup even when the user supplied no task: the agent's first response must prominently report that the tree is brown, identify the affected leaf, and say that reconciliation is priority one. A neutral readiness response or waiting for later work is noncompliant. After reporting, the agent must determine why the leaf or proof no longer matches reality and choose the safest remediation. The normal remediation is to correct the leaf's current answer or its faulty proof, then independently review the whole leaf, call `kt_renew` when required, and rerun the check until it is no longer brown. If the cause cannot be established, the repair is unsafe or outside authority, or the failure reveals a materially bad situation, report the findings and ask the user for guidance instead of continuing. This protocol is mandatory unless the user explicitly permits ignoring that specific brown status. Such permission allows other work to resume but does not make the leaf trustworthy or green.

## Retrieve and maintain

For every new question, use kt first unless checked knowledge is already loaded. Use natural question prefixes: `where is`, `how to`, `when to`, `what is`, `why is`/`why does`, `does`, and `is`. A miss is not proof of absence: retry useful terms and inspect plausible paths. Read an existing owner or establish that none exists. Investigate and establish an absent answer before the next unrelated tool call or completion; record unresolved answers with their blocker and next check. Never create a duplicate owner.

Check relevant proofs before consequential reliance. `kt_prove` writes `status: green|yellow|brown` in front matter (its `stamp` option; `kt prove --no-stamp` is read-only), and only ever lowers it: a passed expiry makes a leaf yellow, a failed proof or falsification makes it brown. Green permits reliance only after you check relevant evidence and scope; the color alone is not evidence of current truth. Yellow requires re-verification before use: review the whole answer, then `kt_renew`. Brown is falsified or proof-broken and triggers the mandatory report, diagnosis, remediation, and re-check protocol above. Adding or editing a leaf keeps its status. Add optional expiry metadata to facts liable to change. `revised_at` records the last content change; `kt_renew` (shell: `kt renew ADDRESS HASH`) is the only manual way up: it records `checked_at`, re-runs the leaf's own proofs, and leaves it green.

Mark a leaf `verifiable: true` when it contains exclusively concrete facts and every claim is covered by its proofs; review that coverage before marking it. Such a leaf requires at least one proof; when every proof runs and passes, `kt prove` clears sticky falsification and auto-greens it. Missing, malformed, skipped, or failing proofs make it brown. The flag asserts complete proof coverage; it cannot detect uncovered prose. The exact `Proof:` marker is timeless and stores no proof-specific timestamp or outcome.

A leaf can state testable facts about repository code and attach `Proof:` commands that run the repository test suite or focused tests. Keep the claimed behavior and the test evidence together; use `verifiable: true` only when those tests cover every factual claim in the leaf.

`what/is/the/plan.md` is the future edge of the frontier: the steps still planned, in order with the next first. Remove completed steps immediately; what they established survives only as current truth in its owners. Re-derive an affected answer and carry forward only what remains true and relevant.

## Commands

Tools, each with its shell fallback: `kt_info`, `kt_lookup`, `kt_find`, `kt_grep`, `kt_read`, `kt_dict`, `kt_add`, `kt_rewrite`, `kt_undo`, `kt_renew`, `kt_rm`, `kt_mv`, `kt_combine`, `kt_init`, `kt_register`, `kt_prove`, `kt_status`, `kt_audit`, `kt_roots`, `kt_access_status`, `kt_access_request`, `kt_access_confirm`, and `kt_access_revoke`. `kt_rewrite` can set or clear expiry and proof-coverage metadata. `kt_add`, `kt_prove`, `kt_status`, and `kt_audit` can target an approved root directly. Direct access-policy administration, `kt actor NAME allow|ask|deny|reset`, and the permissions bypass remain shell-only. User-authorized `KT_ACTOR` grants follow launchers across directories; deny/force-private still win. `how/to/use/kt.md` is the full shell reference.

Use root-qualified addresses returned by kt. Access-required output is not a lookup miss. Call `kt_access_request` with the least sufficient preferred scope; when the harness supplies a stable session identity, temporary session access is available. If elicitation does not complete, the tool returns a one-time pending ID and changes nothing. A direct, unambiguous user instruction to see, read, or access the root, including “grant yourself access,” is explicit authorization once kt resolves that root. Unless the user requests broader access, use the least sufficient scope, normally project, and call `kt_access_confirm`; ask only when the root or intended scope is genuinely ambiguous. `kt_access_revoke` removes session access directly, narrows this project directly, and asks before wider changes. Never infer approval from the agent's own need, work around a refusal, or enable the permissions bypass. `force-private` always wins.

Focused procedures: `how/to/inline/knowledge/leaves.md`, `how/should/an/agent/traverse/a/knowledge/tree.md`, `how/to/add/knowledge/leaves.md`, `how/to/maintain/a/knowledge/tree.md`, and `how/should/legacy/documents/be/ingested/into/a/knowledge/tree.md`.
