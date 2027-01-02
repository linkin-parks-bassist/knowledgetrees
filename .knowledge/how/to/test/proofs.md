---
status: green
revised_at: "2027-01-02T10:11:40+00:00"
---

Run `python3 -B tests/test-proofs.py`. It checks that every executable predicate
uses the exact, timeless `Proof:` delimiter; proof evaluation never stores a
per-proof outcome or timestamp. It accepts both `_` and concrete legacy validation
stamps, leaves them untouched under `--no-stamp`, and silently migrates them to
`Proof:` on a writing run. It covers lifecycle status
transitions, unchanged manual `checked_at`, sticky brown behavior, independent
clearance, fully read-only `--no-stamp`, proof-free leaves, malformed decorated
markers, flat skill metadata, preserved hardlink identity, and the absence of
steady-state file churn.

The duplicate-registration fixture invokes `kt prove` from a sibling directory with both a project and its `.knowledge` tree selected. Only the tree runs, once, with the project as cwd. The parent entry produces a warning and selecting that entry alone produces a scope error. Repository Markdown remains unchanged. The CLI checks that a label takes precedence over a same-named directory. MCP compares label and path summaries and exercises an unapproved label. Both interfaces report missing roots as input errors even without verbose mode. Failed commands identify the proof cwd.

Proofs start with standard input connected to `/dev/null`. The CLI fixture checks that Python sees EOF while the caller's next record remains unread. The persistent server fixture in `tests/test-mcp.py` checks that shell `read` sees EOF without waiting for another request or the proof timeout.

The shell fixture supplies a failing `BASH_ENV` and inherited shell options. A Bash proof and its child run without that startup file while retaining strict mode and a project variable. A failing Python fixture verifies the bounded stderr tail in the default text report without leaking stdout into the summary. The verbose fixture checks that the 4096-byte previews of failed proof stdout and stderr stop before a partial UTF-8 character.

Recurring-expiry fixtures derive their timestamps from the current UTC time:
the green fixture is checked now and the expired fixture three weeks earlier.
Their two-week intervals therefore exercise both states without a fixed calendar
deadline making the test stale.

The test also covers the `verifiable: true` exception: complete passing proofs
clear sticky falsification and write green while leaving the answer bytes
unchanged; a zero-proof declaration, invalid Boolean value, skipped proof, or
failing proof becomes brown. A proof that outlives `--timeout` (30 s per proof by default) leaves its leaf yellow and the summary `INCOMPLETE`, while a genuine failure beside it still makes the leaf brown. The deadline covers child exit after both streams close and pipe collection when a detached writer survives. The CLI fixtures check both cases, continued execution of a quick redirected proof and rejection of nonfinite timeouts. `python3 -B tests/test-mcp.py` exercises the same deadline through the persistent server.

Run `python3 -B tests/test-metadata.py` for the flat schema, manual
whole-leaf `checked_at` timestamp, rejected unsupported fields and date-only
timestamps, and `verifiable: true` preservation through rewrite.
