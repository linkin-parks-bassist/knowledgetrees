---
status: green
revised_at: "2027-01-01T04:51:41+00:00"
---

## Actor authority

A trusted launcher supplies `KT_ACTOR=bot-name`. Set its default with `kt actor bot-name allow|allow-on-demand|ask|deny|reset --confirm`, or append `--root ROOT` for a per-root policy. Inspect with `kt actor bot-name`. The private registry accepts an actor default string or an object with `default` and `roots` policies. The deepest matching per-root policy overrides the actor default. Supply the station registry through KT_CONFIG and the same binding to every adapter. Root deny and force-private remain stronger. Unconfigured identities and MCP client names grant nothing. Only the trusted launcher selects the identity. This policy is not a Unix sandbox. Discovery remains local/global/registered.
