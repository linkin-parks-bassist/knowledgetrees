---
status: green
revised_at: "2027-01-02T03:12:20+00:00"
---

Knowledge-root access is enforced by the CLI semantic spine and inherited by MCP and hooks. Discovery uses only the exact current-directory tree, the global root, and explicitly registered roots; parent trees are not lookup roots. The presentation-only `kt info` ancestor walk may show accessible orientations without granting discovery access.

Canonical output identities are `local`, `global`, or an absolute root path. Explicit lookup, qualified reads and rewrites can use an authorized directory outside discovery. Each request checks access without registering the tree. Registration records a root under `ask`; it never grants access. First-use `add` includes the worktree root in ownership checks immediately, honoring actor grants and nested denials. Previews register only in memory. Re-registering a known path under a new name renames the registration and carries its stored policy to the new name; a name claimed by a different path is refused. Leaf paths and roots provide scope, so no scope field is stored in leaves.

## Policy and grants

Policies are `allow`, `allow-on-demand`, `ask`, `deny`, and `force-private`. For agents, working directories select discovery only. Every root, including the local tree, requires effective permission. Force-private hides roots even from a locally running agent and overrides bypass. `allow-on-demand` authorizes qualified reads, `kt find --root ROOT TERMS` and `kt grep --root ROOT PATTERN` while excluding the root from default searches.

Trusted launchers supply the same binding to CLI, hooks and MCP. KT_ACTOR selects the station identity in KT_CONFIG. Without an actor, a standalone session uses the first nonempty KT_SESSION_ID, COINTOS_OPENCODE_SESSION, CODEX_THREAD_ID or OPENCODE_SESSION_ID. Session approvals follow that session for seven days. Anonymous MCP and hooks receive only root policy. Legacy project grants and implicit local access apply only to unbound human CLI use.

CLI policy changes require user authorization and --confirm. Blocked access exits 3.

## Actor authority

A trusted launcher supplies `KT_ACTOR=identity-name`. Authorize an identity default with `kt actor NAME allow|allow-on-demand|ask|deny|reset --confirm`, or scope a grant to a specific root with `--root ROOT`; inspect with `kt actor NAME`. The private registry stores `actors` as either a default string or `{"default": ..., "roots": {"/abs/path": "allow"|"allow-on-demand"|"ask"|"deny"}}`. Deepest matching per-root actor policy wins over actor default; root `deny` and `force-private` remain stronger. Unconfigured identities and MCP client names grant nothing. Launcher identity is trusted, not a Unix sandbox.

## MCP flow

MCP access_status shows effective policy. access_request shows the canonical root, reason and launcher-bound identity. The only scope is actor for a station, session for standalone. Without either identity, a restricted request cannot be granted. Failed elicitation returns a single-use pending ID bound to root, identity and scope. A direct instruction to access the resolved root authorizes access_confirm; clarify ambiguity and respect refusal. access_revoke narrows the actor to ask or removes the session grant.

## Persistent bypass and safety

`kt --dangerously-skip-permissions --confirm` (reset with `kt permissions --reset --confirm`) is CLI-only, ignores ordinary ask/deny restrictions, and never overrides `force-private`. Registry updates are atomic and private; stale grants are pruned. Policies govern kt-mediated access, not arbitrary filesystem reads.
