---
status: green
revised_at: "2026-12-27T00:39:19+00:00"
---

Run `python3 tests/benchmark-kt.py --baseline /path/to/old-kt --repeats 5` from the checkout. Save the old CLI before editing; the baseline must be a standalone compatible `kt` executable. Omit `--baseline` for current timings only. `--leaves` and `--roots` control corpus size and registered-root count.

The benchmark creates temporary knowledge trees, HOME, policy configuration, and state. It removes inherited KT/session identity variables, so it neither searches personal trees nor prunes real approvals. It measures complete subprocess wall time for a widening miss, ranked search, grep, dictionary, status, and an exact read. Each version is warmed once; measured calls are interleaved, and the reported value is the median. It compares stdout, stderr, and exit status for every run and fails if they differ. There is no timing pass threshold, and the script is outside the `test-*.py` regression glob.

For native profiling, compare `kt roots`, an exact read and `kt find --global TERM`. On Linux, `strace -c` shows path walks (`readlink`), directory scans (`getdents64`) and watch operations. Use untraced runs for timing. Report process CPU separately from elapsed time. Warm synthetic results do not establish cold disk performance or a universal speedup.

To check MCP reuse, send the same newline-delimited JSON-RPC `tools/call` search several times to **one** `tools/kt-mcp` process. Compare the first call with later calls, excluding server startup and shutdown. `strace -f -e trace=process` distinguishes server startup from a child process per call. With full watch coverage an unchanged root should not require another directory walk. `python3 -B tests/test-mcp-cache.py` checks reuse and freshness without a timing threshold.
