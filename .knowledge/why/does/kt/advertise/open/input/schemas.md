---
status: green
revised_at: "2026-11-23T12:47:11+11:00"
---

Because OpenCode 2's `execute` bridge validates a call against the tool schema and, with `additionalProperties: false`, drops undeclared keys before dispatch. A caller that used `path` for `address` then saw `Arguments provided: {}`; the error hid the evidence needed to correct it.

kt advertises an open object and keeps enforcement in the server, which rejects unknown or missing names and returns the accepted list. Other clients forward the call and receive the same server error, so the openness costs nothing there.
