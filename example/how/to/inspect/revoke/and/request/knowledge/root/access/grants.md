---
status: green
revised_at: "2027-01-01T04:51:41+00:00"
---

Use `kt grants [ROOT]` or `knowledgetrees.access_status` to inspect effective policy and its source.

Call `knowledgetrees.access_request(root, reason)` for a restricted root. The prompt identifies the canonical root and launcher-bound principal. The scope is actor for a station or session for a standalone session. Without either binding, MCP cannot issue approvals. An accepted prompt updates only this identity. Denial and forced privacy cannot be overridden through MCP.

If elicitation fails, the one-time pending request binds the root, identity and scope. A direct, unambiguous instruction to access the resolved root authorizes `knowledgetrees.access_confirm(request_id, scope)`. Clarify ambiguity and never work around a refusal.

`knowledgetrees.access_revoke` sets the actor's per-root policy to ask or removes the standalone session grant. Other identities keep their policies. Use CLI administration for root-wide policy changes. Missing registrations can be removed with `kt access ROOT revoke --scope all --confirm`.
