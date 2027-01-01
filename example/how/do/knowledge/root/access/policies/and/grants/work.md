---
status: green
revised_at: "2027-01-01T04:51:41+00:00"
---

## Agent policy

An agent's working directory selects candidate trees and the local alias. Every candidate, including the local tree, needs permission. Startup skips inaccessible orientations. The CLI, hooks and MCP must receive the same launcher binding.

With KT_ACTOR, the deepest matching actor root policy wins over its default. Without a matching actor policy, root policy applies. An actor never borrows a session grant. Root denial and forced privacy take precedence under ordinary enforcement. The permissions bypass cannot override forced privacy.

Without KT_ACTOR, standalone approvals follow the first nonempty KT_SESSION_ID, COINTOS_OPENCODE_SESSION, CODEX_THREAD_ID or OPENCODE_SESSION_ID for seven days across directories. MCP and hooks without a binding use root policy alone. The unbound human CLI retains implicit local access and legacy directory grants. Those grants do not identify agents and are never converted to agent approvals.

Root policies are allow, allow-on-demand, ask, deny and force-private. Allow-on-demand supports qualified reads and explicitly scoped searches without including the tree in default search. Ordinary restricted roots withhold content. Forced privacy also hides the root identity. Access refusal exits 3.

Only the user authorizes changes. CLI administration requires --confirm, for example:

```sh
kt actor worker allow --root shared --confirm
kt actor worker ask --root shared --confirm
kt access shared deny --scope all --confirm
```
