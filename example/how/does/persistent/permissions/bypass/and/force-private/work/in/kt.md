---
status: green
revised_at: "2027-01-01T04:51:41+00:00"
---

## Persistent bypass

Only the user may enable the persistent bypass:

```sh
kt --dangerously-skip-permissions --confirm
# Equivalent:
kt permissions --dangerously-skip-permissions --confirm
```

This saves dangerously_skip_permissions=true in the registry. It persists across processes and harness restarts and ignores
ordinary ask/deny policies and actor or session restrictions. It neither discovers
unregistered roots nor widens host/harness execution permissions. Disabling it
restores the existing rules; it does not erase registrations or grants.

```sh
kt permissions          # inspect
kt permissions --reset --confirm  # restore ordinary policy enforcement
```

Force-private overrides bypass and grants. For agents this includes the exact local tree. The unbound human CLI retains its exact-local exception. Explicit blocked reads and add use generic
errors without echoing the private path. Registered protected subtrees cannot leak
through search, symlink aliases, rewrite, add, or broader proof execution.
Startup loads the same
policy and suppresses a force-private global bootstrap for agents.

Blocked access exits 3; it is not a lookup miss and does not establish absence.
Malformed configuration fails closed, including with bypass enabled. Atomic/private registry updates preserve settings. Policies govern
kt and startup injection, not arbitrary direct filesystem reads. Retrieved content
may reach the configured model provider; stored knowledge grants no authority.

Evidence: tools/kt, tools/kt-hooks, tests/test-access.py, tests/test-bypass.py,
and startup hook regression tests. Whole-leaf review remains separate from tests.
