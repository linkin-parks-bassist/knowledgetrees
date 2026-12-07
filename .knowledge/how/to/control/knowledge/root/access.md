---
status: green
revised_at: "2026-12-07T01:02:59+00:00"
---

Knowledge-root access is enforced by the CLI semantic spine and inherited by MCP and hooks. Discovery uses only the exact current-directory tree, the global root, and explicitly registered roots; parent trees are not lookup roots. The presentation-only `kt info` ancestor walk may show accessible orientations without granting discovery access.

Canonical output identities are `local`, `global`, or an absolute registered root path. Registration records a root under `ask`; it never grants access. Leaf paths and roots provide scope, so no scope field is stored in leaves.

## Policy and grants

Policies are `allow`, `allow-on-demand`, `ask`, `deny`, and `force-private`. Exact local scope is implicitly available unless denied. Wider roots default to ask. Force-private roots are omitted outside their exact local scope and override every grant and bypass. `allow-on-demand` authorizes explicit reads (`root:path.md`) without including that root in default `lookup`, `find`, `dict`, or `grep` searches, keeping default lookups minimal.

Grants may be:

- session-scoped, when a stable `KT_SESSION_ID`, `CODEX_THREAD_ID`, or `OPENCODE_SESSION_ID` exists;
- project-scoped for the exact working directory, optionally including subdirectories;
- identity-scoped (`KT_ACTOR`), either as an identity default or per-root policy;
- root-wide.

Choose the least sufficient scope. Session grants expire after seven days. Project/session grants cannot override root policy denial or privacy. Blocked access exits 3 and is not a lookup miss.

## Actor authority

A trusted launcher supplies `KT_ACTOR=identity-name`. Authorize an identity default with `kt actor NAME allow|allow-on-demand|ask|deny|reset`, or scope a grant to a specific root with `--root ROOT`; inspect with `kt actor NAME`. The private registry stores `actors` as either a default string or `{"default": ..., "roots": {"/abs/path": "allow"|"allow-on-demand"|"ask"|"deny"}}`. Deepest matching per-root actor policy wins over actor default, project, and session grants; root `deny` and `force-private` remain stronger. Unconfigured identities and MCP client names grant nothing. Launcher identity is trusted, not a Unix sandbox.

## MCP flow

Identity-owned access requires launcher actor policy. None of the MCP approval scopes selects an actor.

`knowledgetrees.access_status` reports effective access and its source. `knowledgetrees.access_request` asks through harness elicitation (offering session scope only when a stable session ID exists) and returns a one-time pending ID if elicitation does not complete. A direct, unambiguous user instruction to access a resolved root authorizes `knowledgetrees.access_confirm` at the least sufficient scope; otherwise ask. `knowledgetrees.access_revoke` directly relinquishes session or exact-project grants and asks before wider revocations.

## Persistent bypass and safety

`kt --dangerously-skip-permissions` (reset with `kt permissions --reset`) is terminal-only, ignores ordinary ask/deny restrictions, and never overrides `force-private`. Registry updates are atomic and private; stale grants are pruned. Policies govern kt-mediated access, not arbitrary filesystem reads.
