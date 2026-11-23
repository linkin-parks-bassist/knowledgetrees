---
status: green
revised_at: "2026-11-23T12:47:11+11:00"
---

`install` targets OpenCode's native config. When `--home` is the real home and `XDG_CONFIG_HOME` is set, that base wins; otherwise an existing V2 document (one with `mcp.servers`, `plugins`, or `permissions` list) wins over `~/.config/opencode/opencode.json`, and V1 is the fallback when neither exists.

V2 receives `mcp.servers.knowledgetrees` with `disabled: false`, the plugin directory in `plugins`, `{action, resource, effect}` permission rules, and `~/.agents/skills` in `skills`; its plugin is `tools/kt-opencode2.mjs`, installed as `plugins/knowledgetrees/index.mjs`. V1 keeps `mcp.knowledgetrees` with `enabled: true`, the `permission` object, and `tools/kt-opencode.mjs` at `plugins/knowledgetrees.js`. Both preserve unrelated configuration and existing registrations.
