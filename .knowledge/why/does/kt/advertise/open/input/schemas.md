---
status: green
revised_at: "2026-11-30T14:25:00+11:00"
---

Because OpenCode 2's `execute` bridge validates a call against the tool schema and, with `additionalProperties: false`, drops undeclared keys before dispatch. A caller that used `path` for `address` then saw `Arguments provided: {}`; the error hid the evidence needed to correct it.

kt advertises an open object and keeps enforcement in the server, which rejects unknown or missing names with the accepted list and signature. Because OpenCode 2's Code Mode also hides most MCP tool schemas behind `search(...)`, `tools/kt-mcp` appends compact parameter signatures generated from `TOOLS` to its initialization `instructions`, and `example/how/to/use/knowledgetrees.md` lists the same signatures in `## Commands` so callers have exact object keys on turn 1 without a schema-search round-trip. Other clients forward the call and receive the same server error, so the openness costs nothing there.
