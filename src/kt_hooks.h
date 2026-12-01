/* kt_hooks.h - agent-harness startup and per-turn maintenance hooks.
 *
 * C port of tools/kt-hooks.  The module owns the hook protocol only: it reads a
 * harness JSON payload, performs the rate-limited bookkeeping, and returns the
 * JSON object the harness should receive.  It never edits knowledge itself.
 */
#ifndef KT_HOOKS_H
#define KT_HOOKS_H

#include <stdbool.h>

#include "kt_json.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Handle one hook invocation.
 *
 * harness is one of "claude", "codex", "copilot", "opencode"; event is one of
 * "start", "prompt", "before", "after", "failed", "stop".  payload must be a
 * JSON object (the parsed stdin payload).  On success returns 0, stores an
 * owned JSON object in *output and the process exit status in *exit_code.
 *
 * The reference handler treats malformed payloads, missing session ids and
 * storage failures as a fail-open condition: the caller prints a diagnostic and
 * emits an empty object with exit status 0.  That case returns -1 with an owned
 * message in *error.  Allocation failures use the same path.
 */
int kt_hooks_handle(const char *harness, const char *event,
                    const kt_json_t *payload, kt_json_t **output,
                    int *exit_code, char **error);

/* The shared tool-failure heuristic used to decide whether a completed call
 * deserves the failure reminder.  Exposed for tests and for the MCP adapter. */
bool kt_hooks_failed(const kt_json_t *value);

/* Full command-line entry point (`kt-hooks <harness> <event>` reading JSON on
 * stdin).  Returns the process exit status.  A future kt_hooks_main.c can be a
 * thin wrapper around this. */
int kt_hooks_main(int argc, char **argv);

#ifdef __cplusplus
}
#endif

#endif /* KT_HOOKS_H */
