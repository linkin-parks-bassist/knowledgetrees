/* kt_hooks.c - agent-harness startup and per-turn maintenance hooks.
 *
 * C port of tools/kt-hooks.  The handler is deliberately small and fail-open:
 * a broken reminder must never grant permissions, suppress a turn, or start an
 * agent loop.  Startup hooks only read `kt info --no-prove`; turn hooks keep
 * their bookkeeping in a private sqlite database and never edit the tree.
 */
#include "kt_hooks.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "kt_access.h"
#include "kt_sqlite.h"
#include "kt_util.h"

/* ------------------------------------------------------------------ */
/* Reminder texts and protocol constants                              */
/* ------------------------------------------------------------------ */

static const char FAILURE_MESSAGE[] =
    "Knowledge-tree failure reminder: check kt for a known explanation or fix before "
    "another speculative probe. Use the kt tools (knowledgetrees.lookup with a question prefix, knowledgetrees.read; "
    "the kt shell command only if you have no kt tools), read relevant leaves, "
    "and inspect/check eligible proofs before reliance; renew a yellow leaf only after verifying it. A kt miss is not proof of "
    "absence: check alternate terms and scoped paths. After understanding what went "
    "wrong, advance the owning answer with knowledgetrees.rewrite or establish a missing answer with knowledgetrees.add, "
    "owner), before unrelated work or completion. If unresolved, record the blocker "
    "and next check. Expected negative tests need no invented lesson or duplicate "
    "Respect scope, privacy, and permissions; never store passwords or raw logs.";

static const char MAINTAIN_MESSAGE[] =
    "Knowledge-tree maintenance before finishing: invoke the knowledgetrees-maintenance skill "
    "(or follow how/to/maintain/a/knowledge/tree.md) for each tree touched by the work, "
    "direction, or decisions since your last maintenance pass. Bring each affected tree to the frontier of "
    "relevant knowledge: recompute changed leaves as the best direct answers now, establish missing current "
    "answers (including user guidance, resolved kt misses, reusable discoveries, and decisions) at their owning "
    "scope with actual evidence, and remove superseded facts. Run knowledgetrees.audit on affected roots and classify its "
    "signals without rewriting mechanically; dates are legitimate in current machine state, schedules, queues, "
    "events, and protocol identifiers. After "
    "repository work, update the frontier in what/is/the/plan.md: remove completed steps and add "
    "newly planned ones. Rewrite "
    "answers at their owning paths. Each leaf owns one thing or one relationship. Split mixed subjects even below the hard limit of 500 source words. Link optional detail and inline required atomic leaves with standalone ![[address]] lines. Inlines can nest. Do not summarize the turn or append discoveries, and never duplicate an existing owner. "
    "The old body is material to reconsider, not a template to extend; Git owns chronology. If nothing "
    "leaf-worthy changed, say so in one line and finish. This reminder is rate-limited per "
    "session and grants no write permissions.";

/* Claude Code replaces hook context past ~10,000 characters with a file pointer
 * and a short preview, so oversized `kt info` output is never injected. */
#define CLAUDE_CONTEXT_LIMIT 9500

#define TRANSCRIPT_TAIL (4u * 1024u * 1024u)
#define FAILURE_SCAN_LIMIT (256u * 1024u)
#define STATE_RETENTION_SECONDS (7.0 * 86400.0)

static const char *g_program_path = NULL;

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */
/* ------------------------------------------------------------------ */

static void set_error(char **error, const char *fmt, ...)
{
    va_list ap;
    va_list copy;
    int needed;
    char *message;

    if (error == NULL || *error != NULL)
        return;
    va_start(ap, fmt);
    va_copy(copy, ap);
    needed = vsnprintf(NULL, 0, fmt, copy);
    va_end(copy);
    if (needed < 0) {
        va_end(ap);
        return;
    }
    message = malloc((size_t)needed + 1);
    if (message != NULL) {
        vsnprintf(message, (size_t)needed + 1, fmt, ap);
        *error = message;
    }
    va_end(ap);
}

static void set_out_of_memory(char **error)
{
    set_error(error, "out of memory");
}

static int ascii_lower(int c)
{
    if (c >= 'A' && c <= 'Z')
        return c - 'A' + 'a';
    return c;
}

static int is_word_ascii(int c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_';
}

/* Case-insensitive prefix check against an already-lowercase needle. */
static int ci_prefix(const char *s, size_t len, const char *lower)
{
    size_t i = 0;

    while (lower[i] != '\0') {
        if (i >= len)
            return 0;
        if (ascii_lower((unsigned char)s[i]) != (unsigned char)lower[i])
            return 0;
        i++;
    }
    return 1;
}

static int ci_suffix(const char *s, size_t len, const char *lower)
{
    size_t n = strlen(lower);

    if (len < n)
        return 0;
    return ci_prefix(s + len - n, n, lower);
}

/* First position at or after `from` where `lower` occurs, or NULL. */
static const char *ci_find(const char *s, size_t len, size_t from,
                           const char *lower)
{
    size_t n = strlen(lower);
    size_t i;

    if (n == 0 || from > len)
        return NULL;
    for (i = from; i + n <= len; i++) {
        if (ci_prefix(s + i, len - i, lower))
            return s + i;
    }
    return NULL;
}

static size_t skip_space(const char *s, size_t len, size_t pos)
{
    while (pos < len && isspace((unsigned char)s[pos]))
        pos++;
    return pos;
}

static int contains_bytes(const char *hay, size_t hay_len, const char *needle)
{
    size_t n = strlen(needle);
    size_t i;

    if (n == 0)
        return 1;
    if (n > hay_len)
        return 0;
    for (i = 0; i + n <= hay_len; i++) {
        if (memcmp(hay + i, needle, n) == 0)
            return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* JSON helpers                                                        */
/* ------------------------------------------------------------------ */

static kt_json_t *new_object(char **error)
{
    kt_json_t *object = kt_json_object();

    if (object == NULL)
        set_out_of_memory(error);
    return object;
}

static int object_set_value(kt_json_t *object, const char *key,
                            kt_json_t *value, char **error)
{
    if (value == NULL) {
        set_out_of_memory(error);
        return -1;
    }
    if (object == NULL || !kt_json_object_set(object, key, value)) {
        kt_json_free(value);
        set_out_of_memory(error);
        return -1;
    }
    return 0;
}

static int object_set_string(kt_json_t *object, const char *key,
                             const char *value, char **error)
{
    return object_set_value(object, key, kt_json_string(value), error);
}

/* Python truthiness for the value shapes harness payloads use.  Objects are
 * treated as truthy; the handler only tests optional flags and messages. */
static bool json_truthy(const kt_json_t *value)
{
    switch (kt_json_type(value)) {
    case KT_JSON_NULL:
        return false;
    case KT_JSON_BOOL:
        return kt_json_as_bool(value, false);
    case KT_JSON_NUMBER:
        return kt_json_as_double(value, 0.0) != 0.0;
    case KT_JSON_STRING:
        return kt_json_string_len(value) != 0;
    case KT_JSON_ARRAY:
        return kt_json_array_len(value) != 0;
    case KT_JSON_OBJECT:
        return true;
    }
    return false;
}

/* JSON integers keep their representation, so a stringified value without a
 * decimal point or exponent is an int (Python's isinstance(x, int) tests). */
static int json_is_integer(const kt_json_t *value)
{
    char *text;
    int result;

    if (kt_json_type(value) != KT_JSON_NUMBER)
        return 0;
    text = kt_json_stringify(value, false);
    if (text == NULL)
        return 0;
    result = strpbrk(text, ".eE") == NULL;
    free(text);
    return result;
}

/* str() of a JSON value, with the reference's `get(key, default)` semantics:
 * a missing key yields `absent_default`, a present null yields "None". */
static char *json_to_py_string(const kt_json_t *value, const char *absent_default)
{
    char *text;

    if (value == NULL)
        return kt_strdup(absent_default);
    switch (kt_json_type(value)) {
    case KT_JSON_NULL:
        return kt_strdup("None");
    case KT_JSON_BOOL:
        return kt_strdup(kt_json_as_bool(value, false) ? "True" : "False");
    case KT_JSON_NUMBER: {
        char buffer[64];
        if (json_is_integer(value)) {
            snprintf(buffer, sizeof(buffer), "%lld",
                     (long long)kt_json_as_int(value, 0));
        } else {
            snprintf(buffer, sizeof(buffer), "%.17g",
                     kt_json_as_double(value, 0.0));
        }
        return kt_strdup(buffer);
    }
    case KT_JSON_STRING:
        return kt_strdup(kt_json_as_string(value));
    case KT_JSON_ARRAY:
    case KT_JSON_OBJECT:
        text = kt_json_stringify(value, false);
        return text != NULL ? text : kt_strdup(absent_default);
    }
    return kt_strdup(absent_default);
}

static const kt_json_t *first_truthy(const kt_json_t *object,
                                     const char *const *keys, size_t count)
{
    size_t i;

    for (i = 0; i < count; i++) {
        const kt_json_t *value = kt_json_object_get(object, keys[i]);
        if (value != NULL && json_truthy(value))
            return value;
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Tool-failure heuristic                                              */
/* ------------------------------------------------------------------ */

/* Returns true when an exit-code diagnostic was found; *nonzero says whether
 * the last one was non-zero. */
static bool scan_exit_codes(const char *s, size_t len, bool *nonzero)
{
    static const char *const phrases[] = {
        "process exited with code",
        "command exited with code",
        "exit code:",
        "command failed with exit code",
    };
    bool found = false;
    bool non_zero = false;
    size_t line = 0;

    while (line <= len) {
        size_t pos = skip_space(s, len, line);
        size_t i;
        int matched = 0;

        for (i = 0; i < sizeof(phrases) / sizeof(phrases[0]); i++) {
            if (ci_prefix(s + pos, len - pos, phrases[i])) {
                pos += strlen(phrases[i]);
                matched = 1;
                break;
            }
        }
        if (matched && pos < len && isspace((unsigned char)s[pos])) {
            bool nz = false;
            size_t digits;

            pos = skip_space(s, len, pos);
            if (pos < len && s[pos] == '-')
                pos++;
            digits = pos;
            while (pos < len && isdigit((unsigned char)s[pos])) {
                if (s[pos] != '0')
                    nz = true;
                pos++;
            }
            if (pos > digits && (pos >= len ||
                                 !is_word_ascii((unsigned char)s[pos]))) {
                found = true;
                non_zero = nz;
            }
        }
        while (line < len && s[line] != '\n')
            line++;
        if (line >= len)
            break;
        line++;
    }
    if (nonzero != NULL)
        *nonzero = non_zero;
    return found;
}

static char *strip_ansi(const char *s, size_t len)
{
    char *out = malloc(len + 1);
    size_t i = 0;
    size_t j = 0;

    if (out == NULL)
        return NULL;
    while (i < len) {
        unsigned char c = (unsigned char)s[i];
        if (c == 0x1b && i + 1 < len && s[i + 1] == '[') {
            size_t k = i + 2;
            while (k < len && s[k] >= '0' && s[k] <= '?')
                k++;
            while (k < len && s[k] >= ' ' && s[k] <= '/')
                k++;
            if (k < len && s[k] >= '@' && s[k] <= '~') {
                i = k + 1;
                continue;
            }
        }
        out[j++] = s[i++];
    }
    out[j] = '\0';
    return out;
}

static bool line_matches_patterns(const char *line, size_t len)
{
    static const char *const start_keywords[] = {
        "fatal error:", "fatal:", "error:", "critical warning:",
    };
    static const char *const build_prefixes[] = {
        "npm err!", "npm error", "synth_build_fail:",
        "failed:", "fail:", "failures=", "failures:",
    };
    static const char *const tool_prefixes[] = {
        "ssh:", "scp:", "curl:", "wget:", "ls:", "cat:", "cp:", "mv:", "rm:",
    };
    static const char *const trouble_phrases[] = {
        "permission denied", "no such file", "could not resolve",
        "failed to connect", "connection refused", "connection timed out",
    };
    size_t i;
    size_t pos;

    /* error: / fatal error: / critical warning: followed by content. */
    pos = skip_space(line, len, 0);
    for (i = 0; i < sizeof(start_keywords) / sizeof(start_keywords[0]); i++) {
        size_t where = pos + strlen(start_keywords[i]);
        if (ci_prefix(line + pos, len - pos, start_keywords[i]) &&
            skip_space(line, len, where) < len)
            return true;
    }

    /* path:line:column: error: */
    for (i = 1; i < len; i++) {
        size_t j;
        if (line[i] != ':')
            continue;
        j = i + 1;
        if (j >= len || !isdigit((unsigned char)line[j]))
            continue;
        while (j < len && isdigit((unsigned char)line[j]))
            j++;
        if (j < len && line[j] == ':' && j + 1 < len &&
            isdigit((unsigned char)line[j + 1])) {
            j++;
            while (j < len && isdigit((unsigned char)line[j]))
                j++;
        }
        if (j >= len || line[j] != ':')
            continue;
        j = skip_space(line, len, j + 1);
        if (ci_prefix(line + j, len - j, "fatal "))
            j += 6;
        if (ci_prefix(line + j, len - j, "error:"))
            return true;
    }

    if (ci_prefix(line, len, "traceback (most recent call last):"))
        return true;

    /* ExceptionName: message */
    pos = skip_space(line, len, 0);
    if (pos < len && (isalpha((unsigned char)line[pos]) || line[pos] == '_')) {
        size_t start = pos;
        pos++;
        while (pos < len && (isalnum((unsigned char)line[pos]) ||
                             line[pos] == '_' || line[pos] == '.'))
            pos++;
        if ((ci_suffix(line + start, pos - start, "error") ||
             ci_suffix(line + start, pos - start, "exception")) &&
            pos < len && line[pos] == ':' &&
            skip_space(line, len, pos + 1) < len)
            return true;
    }

    /* Shell and build diagnostics. */
    {
        static const char *const shell_phrases[] = {
            "command not found", "syntax error", "permission denied",
            "no such file or directory",
        };
        static const char *const shells[] = { "bash:", "sh:", "zsh:" };
        size_t phrase_pos = SIZE_MAX;

        for (i = 0; i < sizeof(shell_phrases) / sizeof(shell_phrases[0]);
             i++) {
            const char *at = ci_find(line, len, 0, shell_phrases[i]);
            if (at != NULL) {
                size_t where = (size_t)(at - line);
                if (where < phrase_pos)
                    phrase_pos = where;
            }
        }
        if (phrase_pos != SIZE_MAX) {
            for (i = 0; i < sizeof(shells) / sizeof(shells[0]); i++) {
                const char *at = ci_find(line, len, 0, shells[i]);
                if (at != NULL && (size_t)(at - line) < phrase_pos)
                    return true;
            }
        }
        /* ssh/scp/curl/wget/ls/cat/cp/mv/rm failures. */
        pos = skip_space(line, len, 0);
        for (i = 0; i < sizeof(tool_prefixes) / sizeof(tool_prefixes[0]);
             i++) {
            size_t from;
            size_t k;
            if (!ci_prefix(line + pos, len - pos, tool_prefixes[i]))
                continue;
            from = pos + strlen(tool_prefixes[i]);
            for (k = 0; k < sizeof(trouble_phrases) /
                                sizeof(trouble_phrases[0]);
                 k++) {
                if (ci_find(line, len, from, trouble_phrases[k]) != NULL)
                    return true;
            }
        }
    }

    /* Package/build prefixes. */
    pos = skip_space(line, len, 0);
    for (i = 0; i < sizeof(build_prefixes) / sizeof(build_prefixes[0]); i++) {
        if (ci_prefix(line + pos, len - pos, build_prefixes[i]))
            return true;
    }

    /* make: *** [target] */
    if (ci_prefix(line, len, "make")) {
        size_t j = 4;
        int bracket_ok = 1;
        if (j < len && line[j] == '[') {
            size_t digits;
            j++;
            digits = j;
            while (j < len && isdigit((unsigned char)line[j]))
                j++;
            if (j == digits || j >= len || line[j] != ']')
                bracket_ok = 0;
            else
                j++;
        }
        if (bracket_ok && ci_prefix(line + j, len - j, ": ***"))
            return true;
    }

    /* Other build/runtime diagnostics. */
    pos = skip_space(line, len, 0);
    if (ci_prefix(line + pos, len - pos, "cmake error") ||
        ci_prefix(line + pos, len - pos, "ninja: error") ||
        ci_prefix(line + pos, len - pos, "ninja: build stopped") ||
        ci_prefix(line + pos, len - pos, "segmentation fault") ||
        ci_prefix(line + pos, len - pos, "aborted"))
        return true;

    return false;
}

static bool text_failed(const char *text, size_t len)
{
    bool nonzero = false;
    char *clean;
    size_t clean_len;
    size_t i;

    if (scan_exit_codes(text, len, &nonzero))
        return nonzero;

    if (len > FAILURE_SCAN_LIMIT)
        len = FAILURE_SCAN_LIMIT;
    clean = strip_ansi(text, len);
    if (clean == NULL)
        return false;
    clean_len = strlen(clean);
    for (i = 0; i < clean_len; i++)
        clean[i] = (char)ascii_lower((unsigned char)clean[i]);

    i = 0;
    while (i <= clean_len) {
        size_t end = i;
        while (end < clean_len && clean[end] != '\n')
            end++;
        if (line_matches_patterns(clean + i, end - i)) {
            free(clean);
            return true;
        }
        if (end >= clean_len)
            break;
        i = end + 1;
    }
    free(clean);
    return false;
}

bool kt_hooks_failed(const kt_json_t *value)
{
    static const char *const exit_keys[] = {
        "exit_code", "exitCode", "exit", "returncode",
    };
    static const char *const bool_keys[] = {
        "isError", "is_error", "timed_out", "timedOut", "timeout",
    };
    static const char *const recurse_keys[] = {
        "metadata", "result", "toolResult", "content", "text", "output",
        "textResultForLlm",
    };
    size_t i;

    if (value == NULL)
        return false;

    if (kt_json_type(value) == KT_JSON_STRING) {
        const char *text = kt_json_as_string(value);
        size_t len = kt_json_string_len(value);
        kt_json_t *decoded = kt_json_parse(text, len, NULL, 0);

        if (decoded != NULL) {
            bool result = kt_hooks_failed(decoded);
            kt_json_free(decoded);
            return result;
        }
        if (len >= 9 && memcmp(text, "kt: root ", 9) == 0 &&
            (contains_bytes(text, len, "requires approval") ||
             contains_bytes(text, len, "is denied")))
            return false;
        return text_failed(text, len);
    }

    if (kt_json_type(value) == KT_JSON_ARRAY) {
        size_t count = kt_json_array_len(value);
        for (i = 0; i < count; i++) {
            if (kt_hooks_failed(kt_json_array_get(value, i)))
                return true;
        }
        return false;
    }

    if (kt_json_type(value) != KT_JSON_OBJECT)
        return false;

    for (i = 0; i < sizeof(exit_keys) / sizeof(exit_keys[0]); i++) {
        const kt_json_t *entry = kt_json_object_get(value, exit_keys[i]);
        if (entry != NULL && json_is_integer(entry))
            return kt_json_as_int(entry, 0) != 0;
    }

    for (i = 0; i < sizeof(bool_keys) / sizeof(bool_keys[0]); i++) {
        const kt_json_t *entry = kt_json_object_get(value, bool_keys[i]);
        if (kt_json_type(entry) == KT_JSON_BOOL &&
            kt_json_as_bool(entry, false))
            return true;
    }

    {
        const char *status = kt_json_get_string(value, "status");
        if (status != NULL &&
            (strcmp(status, "error") == 0 || strcmp(status, "failed") == 0 ||
             strcmp(status, "failure") == 0 ||
             strcmp(status, "denied") == 0 ||
             strcmp(status, "timeout") == 0))
            return true;
    }

    {
        const char *result_type = kt_json_get_string(value, "resultType");
        if (result_type != NULL &&
            (strcmp(result_type, "failure") == 0 ||
             strcmp(result_type, "denied") == 0))
            return true;
    }

    {
        const kt_json_t *metadata = kt_json_object_get(value, "metadata");
        if (kt_json_type(metadata) == KT_JSON_OBJECT) {
            for (i = 0; i < sizeof(exit_keys) / sizeof(exit_keys[0]); i++) {
                const kt_json_t *entry =
                    kt_json_object_get(metadata, exit_keys[i]);
                if (entry != NULL && json_is_integer(entry))
                    return kt_hooks_failed(metadata);
            }
        }
    }

    for (i = 0; i < sizeof(recurse_keys) / sizeof(recurse_keys[0]); i++) {
        if (kt_hooks_failed(kt_json_object_get(value, recurse_keys[i])))
            return true;
    }
    return false;
}

/* ------------------------------------------------------------------ */
/* Transcript inspection                                               */
/* ------------------------------------------------------------------ */

typedef struct {
    char *name;
    char *text;
} kt_call;

typedef struct {
    kt_call *items;
    size_t len;
    size_t cap;
} kt_call_list;

static void calls_init(kt_call_list *list)
{
    list->items = NULL;
    list->len = 0;
    list->cap = 0;
}

static void calls_clear(kt_call_list *list)
{
    size_t i;

    for (i = 0; i < list->len; i++) {
        free(list->items[i].name);
        free(list->items[i].text);
    }
    list->len = 0;
}

static void calls_free(kt_call_list *list)
{
    calls_clear(list);
    free(list->items);
    list->items = NULL;
    list->cap = 0;
}

static int calls_push(kt_call_list *list, char *name, char *text)
{
    kt_call *grown;
    size_t cap;

    if (name == NULL || text == NULL) {
        free(name);
        free(text);
        return -1;
    }
    if (list->len == list->cap) {
        cap = list->cap != 0 ? list->cap * 2 : 8;
        grown = realloc(list->items, cap * sizeof(*grown));
        if (grown == NULL) {
            free(name);
            free(text);
            return -1;
        }
        list->items = grown;
        list->cap = cap;
    }
    list->items[list->len].name = name;
    list->items[list->len].text = text;
    list->len++;
    return 0;
}

static const kt_json_t *entry_content(const kt_json_t *entry)
{
    const kt_json_t *message = kt_json_object_get(entry, "message");

    if (message == NULL || !json_truthy(message) ||
        kt_json_type(message) != KT_JSON_OBJECT)
        return NULL;
    return kt_json_object_get(message, "content");
}

static bool entry_turn_start(const kt_json_t *entry)
{
    const char *type = kt_json_get_string(entry, "type");

    /* A resumed Copilot session can still show only the previous run on
     * disk. Discard its writes even before the next user message flushes. */
    if (type && (strcmp(type, "user.message") == 0 ||
                 strcmp(type, "session.shutdown") == 0))
        return true;

    if (type != NULL && strcmp(type, "user") == 0) {
        const kt_json_t *content;
        size_t i;

        if (json_truthy(kt_json_object_get(entry, "isSidechain")) ||
            json_truthy(kt_json_object_get(entry, "isMeta")))
            return false;
        content = entry_content(entry);
        if (kt_json_type(content) == KT_JSON_STRING)
            return true;
        if (kt_json_type(content) == KT_JSON_ARRAY) {
            size_t count = kt_json_array_len(content);
            for (i = 0; i < count; i++) {
                const kt_json_t *part = kt_json_array_get(content, i);
                if (kt_json_type(part) == KT_JSON_OBJECT) {
                    const char *part_type =
                        kt_json_get_string(part, "type");
                    if (part_type != NULL &&
                        strcmp(part_type, "tool_result") == 0)
                        return false;
                }
            }
            return true;
        }
        return false;
    }

    if (type != NULL && strcmp(type, "event_msg") == 0) {
        const kt_json_t *payload = kt_json_object_get(entry, "payload");
        if (kt_json_type(payload) == KT_JSON_OBJECT) {
            const char *payload_type =
                kt_json_get_string(payload, "type");
            return payload_type != NULL &&
                   strcmp(payload_type, "task_started") == 0;
        }
    }
    return false;
}

static int entry_calls(const kt_json_t *entry, kt_call_list *calls)
{
    const char *type = kt_json_get_string(entry, "type");

    if (type && strcmp(type, "tool.execution_start") == 0) {
        const kt_json_t *data = kt_json_object_get(entry, "data");
        const char *tool = kt_json_get_string(data, "toolName");
        if (!tool)
            return 0;
        return calls_push(calls, kt_strdup(tool),
                          json_to_py_string(kt_json_object_get(data, "arguments"), ""));
    }

    if (type != NULL && strcmp(type, "assistant") == 0) {
        const kt_json_t *content;

        if (json_truthy(kt_json_object_get(entry, "isSidechain")))
            return 0;
        content = entry_content(entry);
        if (kt_json_type(content) == KT_JSON_ARRAY) {
            size_t i;
            size_t count = kt_json_array_len(content);
            for (i = 0; i < count; i++) {
                const kt_json_t *part = kt_json_array_get(content, i);
                const kt_json_t *name_value;
                const kt_json_t *input_value;
                char *name;
                char *text;

                if (kt_json_type(part) != KT_JSON_OBJECT)
                    continue;
                {
                    const char *part_type = kt_json_get_string(part, "type");
                    if (part_type == NULL ||
                        strcmp(part_type, "tool_use") != 0)
                        continue;
                }
                name_value = kt_json_object_get(part, "name");
                input_value = kt_json_object_get(part, "input");
                name = json_to_py_string(name_value, "");
                if (input_value == NULL) {
                    kt_json_t *empty = kt_json_string("");
                    text = empty != NULL ? kt_json_stringify(empty, false)
                                         : NULL;
                    kt_json_free(empty);
                } else {
                    text = kt_json_stringify(input_value, false);
                }
                if (calls_push(calls, name, text) != 0)
                    return -1;
            }
        }
        return 0;
    }

    if (type != NULL && strcmp(type, "response_item") == 0) {
        const kt_json_t *payload = kt_json_object_get(entry, "payload");
        if (kt_json_type(payload) == KT_JSON_OBJECT) {
            const char *payload_type = kt_json_get_string(payload, "type");
            if (payload_type != NULL &&
                (strcmp(payload_type, "custom_tool_call") == 0 ||
                 strcmp(payload_type, "function_call") == 0)) {
                const kt_json_t *name_value =
                    kt_json_object_get(payload, "name");
                const kt_json_t *input_value =
                    kt_json_object_get(payload, "input");
                const kt_json_t *arguments_value;
                char *name;
                char *text;

                if (input_value == NULL) {
                    arguments_value = kt_json_object_get(payload, "arguments");
                    input_value = arguments_value;
                }
                const char *ns = kt_json_get_string(payload, "namespace");
                const char *tool = kt_json_get_string(payload, "name");
                if (ns && strcmp(ns, "mcp__knowledgetrees") == 0 && tool) {
                    size_t size = sizeof("knowledgetrees.") + strlen(tool);
                    name = malloc(size);
                    if (name)
                        snprintf(name, size, "knowledgetrees.%s", tool);
                } else {
                    name = json_to_py_string(name_value, "");
                }
                text = json_to_py_string(input_value, "");
                if (calls_push(calls, name, text) != 0)
                    return -1;
            }
        }
    }
    return 0;
}

/* Parse the bounded transcript tail.  *established stays false when the file
 * cannot be read or no turn start is present, mirroring calls=None. */
static int transcript_calls(const char *path, kt_call_list *calls,
                            bool *established, char **error)
{
    int fd;
    off_t size;
    off_t offset;
    size_t length;
    char *buffer;
    size_t got = 0;
    bool known = false;
    char *cursor;
    char *end;

    *established = false;
    fd = open(path, O_RDONLY);
    if (fd < 0)
        return 0;
    size = lseek(fd, 0, SEEK_END);
    if (size < 0 || lseek(fd, 0, SEEK_SET) < 0) {
        close(fd);
        return 0;
    }
    offset = size > (off_t)TRANSCRIPT_TAIL ? size - (off_t)TRANSCRIPT_TAIL : 0;
    if (offset > 0 && lseek(fd, offset, SEEK_SET) < 0) {
        close(fd);
        return 0;
    }
    length = (size_t)(size - offset);
    buffer = malloc(length + 1);
    if (buffer == NULL) {
        close(fd);
        set_out_of_memory(error);
        return -1;
    }
    while (got < length) {
        ssize_t n = read(fd, buffer + got, length - got);
        if (n > 0) {
            got += (size_t)n;
        } else if (n == 0) {
            break;
        } else if (errno == EINTR) {
            continue;
        } else {
            free(buffer);
            close(fd);
            return 0;
        }
    }
    close(fd);
    buffer[got] = '\0';
    cursor = buffer;
    end = buffer + got;

    if (offset > 0) {
        char *newline = memchr(cursor, '\n', (size_t)(end - cursor));
        if (newline == NULL) {
            free(buffer);
            return 0;
        }
        cursor = newline + 1;
    }

    while (cursor < end) {
        char *newline = memchr(cursor, '\n', (size_t)(end - cursor));
        char *line_end = newline != NULL ? newline : end;

        if (line_end > cursor) {
            kt_json_t *entry = kt_json_parse(cursor,
                                             (size_t)(line_end - cursor),
                                             NULL, 0);
            if (entry != NULL) {
                if (kt_json_type(entry) == KT_JSON_OBJECT) {
                    if (entry_turn_start(entry)) {
                        calls_clear(calls);
                        known = true;
                    } else if (known) {
                        if (entry_calls(entry, calls) != 0) {
                            kt_json_free(entry);
                            free(buffer);
                            set_out_of_memory(error);
                            return -1;
                        }
                    }
                }
                kt_json_free(entry);
            }
        }
        if (newline == NULL)
            break;
        cursor = newline + 1;
    }
    free(buffer);
    *established = known;
    return 0;
}

static int turn_calls(const kt_json_t *payload, kt_call_list *calls,
                      bool *established, char **error)
{
    const kt_json_t *tools = kt_json_object_get(payload, "tools");

    *established = false;
    if (kt_json_type(tools) == KT_JSON_ARRAY) {
        size_t i;
        size_t count = kt_json_array_len(tools);
        for (i = 0; i < count; i++) {
            const kt_json_t *tool = kt_json_array_get(tools, i);
            const kt_json_t *name_value;
            const kt_json_t *input_value;
            char *name;
            char *text;

            if (kt_json_type(tool) != KT_JSON_OBJECT)
                continue;
            name_value = kt_json_object_get(tool, "name");
            input_value = kt_json_object_get(tool, "input");
            name = json_to_py_string(name_value, "");
            if (input_value == NULL) {
                kt_json_t *empty = kt_json_string("");
                text = empty != NULL ? kt_json_stringify(empty, false) : NULL;
                kt_json_free(empty);
            } else {
                text = kt_json_stringify(input_value, false);
            }
            if (calls_push(calls, name, text) != 0) {
                set_out_of_memory(error);
                return -1;
            }
        }
        *established = true;
        return 0;
    }

    {
        static const char *const keys[] = {
            "transcript_path", "transcriptPath",
        };
        const kt_json_t *path_value =
            first_truthy(payload, keys, sizeof(keys) / sizeof(keys[0]));
        if (kt_json_type(path_value) != KT_JSON_STRING ||
            kt_json_string_len(path_value) == 0)
            return 0;
        return transcript_calls(kt_json_as_string(path_value), calls,
                                established, error);
    }
}

static bool name_is_code_edit(const char *name)
{
    static const char *const edits[] = {
        "edit", "write", "multiedit", "notebookedit", "patch", "apply_patch",
    };
    const char *suffix = name;
    const char *scan = name;
    size_t i;
    size_t len;

    /* rsplit("__", 1)[-1] */
    while ((scan = strstr(scan, "__")) != NULL) {
        suffix = scan + 2;
        scan += 2;
    }
    len = strlen(suffix);
    for (i = 0; i < sizeof(edits) / sizeof(edits[0]); i++) {
        if (strlen(edits[i]) == len && ci_prefix(suffix, len, edits[i]))
            return true;
    }
    return false;
}

/* \bapply_patch\b  or  "*** Begin Patch" */
static bool text_is_patch(const char *text)
{
    const char *at = text;

    if (strstr(text, "*** Begin Patch") != NULL)
        return true;
    while ((at = strstr(at, "apply_patch")) != NULL) {
        int before_ok = at == text ||
                        !is_word_ascii((unsigned char)at[-1]);
        const char *after = at + strlen("apply_patch");
        int after_ok = !is_word_ascii((unsigned char)*after);
        if (before_ok && after_ok)
            return true;
        at += strlen("apply_patch");
    }
    return false;
}

static bool text_has_tree_write(const char *text)
{
    static const char *const ops[] = {
        "rewrite", "add", "rm", "mv", "combine", "renew", "undo",
    };
    const char *at = text;

    /* knowledgetrees(__|[_.-])<mutation> */
    while ((at = strstr(at, "knowledgetrees")) != NULL) {
        const char *rest = NULL;
        size_t i;
        if (at == text || !isalnum((unsigned char)at[-1])) {
            const char *after = at + strlen("knowledgetrees");
            if (after[0] == '_' && after[1] == '_')
                rest = after + 2;
            else if (after[0] == '_' || after[0] == '.' || after[0] == '-')
                rest = after + 1;
        }
        if (rest != NULL) {
            for (i = 0; i < sizeof(ops) / sizeof(ops[0]); i++) {
                size_t len = strlen(ops[i]);
                if (strncmp(rest, ops[i], len) == 0 &&
                    !is_word_ascii((unsigned char)rest[len]))
                    return true;
            }
        }
        at += strlen("knowledgetrees");
    }

    /* kt <mutation> */
    at = text;
    while ((at = strstr(at, "kt")) != NULL) {
        int before_ok = at == text ||
                        !(is_word_ascii((unsigned char)at[-1]) ||
                          at[-1] == '.' || at[-1] == '-');
        if (before_ok) {
            const char *after = at + 2;
            if (isspace((unsigned char)*after)) {
                size_t i;
                while (*after != '\0' && isspace((unsigned char)*after))
                    after++;
                for (i = 0; i < sizeof(ops) / sizeof(ops[0]); i++) {
                    size_t len = strlen(ops[i]);
                    if (strncmp(after, ops[i], len) == 0 &&
                        !is_word_ascii((unsigned char)after[len]))
                        return true;
                }
            }
        }
        at += 2;
    }
    return false;
}

/* Only execution wrappers carry commands in their arguments. Other tools
 * routinely quote commands in search patterns, leaf bodies and filenames. */
static bool runs_commands(const char *name)
{
    static const char *const wrappers[] = {
        "bash", "shell", "shell_command", "exec", "exec_command", "execute",
    };
    size_t i;
    for (i = 0; i < sizeof(wrappers) / sizeof(wrappers[0]); i++)
        if (strcasecmp(name, wrappers[i]) == 0)
            return true;
    return false;
}

static bool calls_maintained(const kt_call_list *calls)
{
    size_t i;
    bool wrote = false;

    for (i = 0; i < calls->len; i++) {
        const kt_call *call = &calls->items[i];
        if (name_is_code_edit(call->name)) {
            wrote = false;
        } else if (text_has_tree_write(call->name)) {
            kt_json_t *args = kt_json_parse(call->text, strlen(call->text), NULL, 0);
            if (!kt_json_get_bool(args, "dry_run", false))
                wrote = true;
            kt_json_free(args);
        } else if (runs_commands(call->name)) {
            kt_json_t *args = kt_json_parse(call->text, strlen(call->text), NULL, 0);
            const kt_json_t *params = kt_json_object_get(args, "params");
            const char *nested = kt_json_get_string(params, "name");
            const char *command = kt_json_get_string(args, "command");
            if (!command)
                command = kt_json_get_string(args, "cmd");
            if (!command)
                command = call->text;
            if (nested && text_has_tree_write(nested)) {
                if (!kt_json_get_bool(kt_json_object_get(params, "arguments"),
                                      "dry_run", false))
                    wrote = true;
            } else if (text_is_patch(command)) {
                wrote = false;
            } else if (text_has_tree_write(command) &&
                       strstr(command, "--dry-run") == NULL) {
                wrote = true;
            }
            kt_json_free(args);
        }
    }
    return wrote;
}

/* ------------------------------------------------------------------ */
/* State database                                                      */
/* ------------------------------------------------------------------ */

static char *state_database(char **error)
{
    const char *explicit_dir = getenv("KT_HOOK_STATE_DIR");
    char *directory = NULL;
    char *database;

    if (explicit_dir != NULL) {
        directory = kt_strdup(explicit_dir);
    } else {
        const char *xdg = getenv("XDG_STATE_HOME");
        if (xdg != NULL) {
            directory = kt_path_join(xdg, "knowledgetrees");
        } else {
            char *home = kt_home_directory();
            if (home != NULL) {
                char *base = kt_path_join(home, ".local/state");
                free(home);
                if (base != NULL) {
                    directory = kt_path_join(base, "knowledgetrees");
                    free(base);
                }
            }
        }
    }
    if (directory == NULL) {
        set_out_of_memory(error);
        return NULL;
    }
    if (directory[0] == '\0') {
        free(directory);
        directory = kt_strdup(".");
        if (directory == NULL) {
            set_out_of_memory(error);
            return NULL;
        }
    }
    if (kt_mkdir_p(directory, 0700) != 0) {
        set_error(error, "cannot create state directory %s: %s", directory,
                  strerror(errno));
        free(directory);
        return NULL;
    }
    database = kt_path_join(directory, "hooks.sqlite3");
    free(directory);
    if (database == NULL) {
        set_out_of_memory(error);
        return NULL;
    }
    {
        int fd = open(database, O_CREAT | O_WRONLY, 0600);
        if (fd < 0) {
            set_error(error, "cannot open %s: %s", database, strerror(errno));
            free(database);
            return NULL;
        }
        close(fd);
    }
    if (chmod(database, 0600) != 0) {
        set_error(error, "cannot chmod %s: %s", database, strerror(errno));
        free(database);
        return NULL;
    }
    return database;
}

static int sql_exec(kt_sqlite *db, const char *sql, char **error)
{
    char message[256];

    message[0] = '\0';
    if (kt_sqlite_exec(db, sql, message, sizeof(message)) != KT_SQLITE_OK) {
        set_error(error, "sqlite error: %s",
                  message[0] != '\0' ? message : "unknown error");
        return -1;
    }
    return 0;
}

static int sql_prepare(kt_sqlite *db, const char *sql, kt_sqlite_stmt **stmt,
                       char **error)
{
    char message[256];

    message[0] = '\0';
    if (kt_sqlite_prepare(db, sql, stmt, message, sizeof(message)) !=
        KT_SQLITE_OK) {
        set_error(error, "sqlite error: %s",
                  message[0] != '\0' ? message : "unknown error");
        return -1;
    }
    return 0;
}

static int sql_step_done(kt_sqlite_stmt *stmt, char **error)
{
    if (kt_sqlite_step(stmt) != KT_SQLITE_DONE) {
        set_error(error, "sqlite error: statement failed");
        return -1;
    }
    return 0;
}

static int open_database(const char *path, kt_sqlite **db, char **error)
{
    if (kt_sqlite_open(path, 0, db) != 0) {
        const char *message = kt_sqlite_load_error();
        set_error(error, "sqlite error: %s",
                  message != NULL ? message : "cannot open database");
        return -1;
    }
    kt_sqlite_busy_timeout(*db, 3000);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Session identity                                                    */
/* ------------------------------------------------------------------ */

static int session_key(const char *harness, const kt_json_t *payload,
                       char **output, char **error)
{
    static const char *const keys[] = {
        "session_id", "sessionId", "sessionID",
    };
    const char *session = NULL;
    size_t i;
    kt_strbuf joined;
    char hex[65];

    memset(&joined, 0, sizeof(joined));
    for (i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        const kt_json_t *value = kt_json_object_get(payload, keys[i]);
        if (value == NULL || !json_truthy(value))
            continue;
        if (kt_json_type(value) != KT_JSON_STRING) {
            set_error(error, "hook payload lacks a session id; refusing to "
                             "mix sessions");
            return -1;
        }
        session = kt_json_as_string(value);
        break;
    }
    if (session == NULL) {
        set_error(error, "hook payload lacks a session id; refusing to mix "
                         "sessions");
        return -1;
    }
    if (kt_strbuf_appendf(&joined, "%s:%s", harness, session) != 0) {
        kt_strbuf_free(&joined);
        set_out_of_memory(error);
        return -1;
    }
    kt_sha256_hex((const uint8_t *)joined.data, joined.len, hex);
    kt_strbuf_free(&joined);
    *output = kt_strdup(hex);
    if (*output == NULL) {
        set_out_of_memory(error);
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Environment parsing                                                 */
/* ------------------------------------------------------------------ */

static int env_int(const char *name, long long fallback, long long *out,
                   char **error)
{
    const char *text = getenv(name);
    char *end = NULL;
    long long value;

    if (text == NULL) {
        *out = fallback;
        return 0;
    }
    errno = 0;
    value = strtoll(text, &end, 10);
    if (end == text || errno == ERANGE) {
        set_error(error, "invalid literal for int(): '%s'", text);
        return -1;
    }
    while (*end != '\0' && isspace((unsigned char)*end))
        end++;
    if (*end != '\0') {
        set_error(error, "invalid literal for int(): '%s'", text);
        return -1;
    }
    *out = value;
    return 0;
}

static int env_double(const char *name, double fallback, double *out,
                      char **error)
{
    const char *text = getenv(name);
    char *end = NULL;
    double value;

    if (text == NULL) {
        *out = fallback;
        return 0;
    }
    errno = 0;
    value = strtod(text, &end);
    if (end == text) {
        set_error(error, "could not convert string to float: '%s'", text);
        return -1;
    }
    while (*end != '\0' && isspace((unsigned char)*end))
        end++;
    if (*end != '\0') {
        set_error(error, "could not convert string to float: '%s'", text);
        return -1;
    }
    *out = value;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Startup context: run `kt --lean info --no-prove`                    */
/* ------------------------------------------------------------------ */

static char *executable_path(void)
{
    char buffer[PATH_MAX];
    ssize_t length = readlink("/proc/self/exe", buffer, sizeof(buffer) - 1);

    if (length > 0) {
        buffer[length] = '\0';
        return kt_strdup(buffer);
    }
    if (g_program_path != NULL) {
        char *resolved = kt_path_realpath(g_program_path);
        if (resolved != NULL)
            return resolved;
        return kt_strdup(g_program_path);
    }
    return NULL;
}

static char *info_cli_path(char **error)
{
    const char *configured = getenv("KT_INFO_CLI");
    char *executable;
    char *directory;
    char *cli;

    if (configured != NULL)
        return kt_strdup(configured[0] != '\0' ? configured : ".");
    executable = executable_path();
    if (executable == NULL) {
        set_out_of_memory(error);
        return NULL;
    }
    directory = kt_path_dirname(executable);
    free(executable);
    if (directory == NULL) {
        set_out_of_memory(error);
        return NULL;
    }
    cli = kt_path_join(directory, "kt");
    free(directory);
    if (cli == NULL)
        set_out_of_memory(error);
    return cli;
}

static int drain_stream(int fd, kt_strbuf *buffer)
{
    char chunk[65536];

    for (;;) {
        ssize_t n = read(fd, chunk, sizeof(chunk));
        if (n > 0) {
            if (kt_strbuf_append_len(buffer, chunk, (size_t)n) != 0)
                return -1;
        } else if (n == 0) {
            return 1;
        } else if (errno == EINTR) {
            continue;
        } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return 0;
        } else {
            return -1;
        }
    }
}

static int set_nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL);

    if (flags < 0)
        return -1;
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static int run_kt_info(const char *cli, const char *cwd, char **out_stdout,
                       char **out_stderr, int *out_status, char **error)
{
    int output_pipe[2] = { -1, -1 };
    int error_pipe[2] = { -1, -1 };
    int status_pipe[2] = { -1, -1 };
    kt_strbuf output;
    kt_strbuf errors;
    pid_t child = -1;
    bool reaped = false;
    bool output_done = false;
    bool error_done = false;
    int status = 0;
    int result = -1;

    memset(&output, 0, sizeof(output));
    memset(&errors, 0, sizeof(errors));

    if (pipe(output_pipe) != 0 || pipe(error_pipe) != 0 ||
        pipe(status_pipe) != 0) {
        set_error(error, "cannot create pipe: %s", strerror(errno));
        goto done;
    }
    child = fork();
    if (child < 0) {
        set_error(error, "cannot fork: %s", strerror(errno));
        goto done;
    }
    if (child == 0) {
        char *direct_argv[5];
        char *python_argv[6];
        int flags;
        int child_error;

        close(output_pipe[0]);
        close(error_pipe[0]);
        close(status_pipe[0]);
        flags = fcntl(status_pipe[1], F_GETFD);
        if (flags >= 0)
            fcntl(status_pipe[1], F_SETFD, flags | FD_CLOEXEC);
        if (cwd != NULL && chdir(cwd) != 0) {
            child_error = errno;
            (void)!write(status_pipe[1], &child_error, sizeof(child_error));
            _exit(127);
        }
        if (dup2(output_pipe[1], STDOUT_FILENO) < 0 ||
            dup2(error_pipe[1], STDERR_FILENO) < 0) {
            child_error = errno;
            (void)!write(status_pipe[1], &child_error, sizeof(child_error));
            _exit(127);
        }
        close(output_pipe[1]);
        close(error_pipe[1]);

        if (setenv("KT_AGENT_PROCESS", "hook", 1) != 0)
            _exit(127);
        direct_argv[0] = (char *)cli;
        direct_argv[1] = (char *)"--lean";
        direct_argv[2] = (char *)"info";
        direct_argv[3] = (char *)"--no-prove";
        direct_argv[4] = NULL;
        execv(cli, direct_argv);
        child_error = errno;

        python_argv[0] = (char *)"python3";
        python_argv[1] = (char *)cli;
        python_argv[2] = (char *)"--lean";
        python_argv[3] = (char *)"info";
        python_argv[4] = (char *)"--no-prove";
        python_argv[5] = NULL;
        execvp("python3", python_argv);
        (void)!write(status_pipe[1], &child_error, sizeof(child_error));
        _exit(127);
    }

    close(output_pipe[1]);
    output_pipe[1] = -1;
    close(error_pipe[1]);
    error_pipe[1] = -1;
    close(status_pipe[1]);
    status_pipe[1] = -1;
    {
        int child_error = 0;
        size_t received = 0;
        ssize_t got;

        while (received < sizeof(child_error)) {
            got = read(status_pipe[0], (char *)&child_error + received,
                       sizeof(child_error) - received);
            if (got > 0) {
                received += (size_t)got;
            } else if (got == 0) {
                break;
            } else if (errno == EINTR) {
                continue;
            } else {
                set_error(error, "cannot start kt: %s", strerror(errno));
                goto done;
            }
        }
        close(status_pipe[0]);
        status_pipe[0] = -1;
        if (received != 0) {
            set_error(error, "cannot run %s: %s", cli,
                      strerror(received == sizeof(child_error)
                                   ? child_error
                                   : EIO));
            goto done;
        }
    }
    if (set_nonblocking(output_pipe[0]) != 0 ||
        set_nonblocking(error_pipe[0]) != 0) {
        set_error(error, "cannot configure pipe: %s", strerror(errno));
        goto done;
    }

    while (!output_done || !error_done) {
        struct pollfd poll_fds[2];
        nfds_t count = 0;
        int index_output = -1;
        int index_error = -1;
        int ready;

        if (!output_done) {
            index_output = (int)count;
            poll_fds[count].fd = output_pipe[0];
            poll_fds[count].events = POLLIN;
            poll_fds[count].revents = 0;
            count++;
        }
        if (!error_done) {
            index_error = (int)count;
            poll_fds[count].fd = error_pipe[0];
            poll_fds[count].events = POLLIN;
            poll_fds[count].revents = 0;
            count++;
        }
        ready = poll(poll_fds, count, -1);
        if (ready < 0) {
            if (errno == EINTR)
                continue;
            set_error(error, "poll failed: %s", strerror(errno));
            goto done;
        }
        if (index_output >= 0 &&
            (poll_fds[index_output].revents &
             (POLLIN | POLLHUP | POLLERR | POLLNVAL))) {
            int drained = drain_stream(output_pipe[0], &output);
            if (drained < 0) {
                set_error(error, "cannot read kt output");
                goto done;
            }
            if (drained == 1)
                output_done = true;
        }
        if (index_error >= 0 &&
            (poll_fds[index_error].revents &
             (POLLIN | POLLHUP | POLLERR | POLLNVAL))) {
            int drained = drain_stream(error_pipe[0], &errors);
            if (drained < 0) {
                set_error(error, "cannot read kt output");
                goto done;
            }
            if (drained == 1)
                error_done = true;
        }
    }

    for (;;) {
        pid_t waited = waitpid(child, &status, 0);
        if (waited == child) {
            reaped = true;
            break;
        }
        if (waited < 0 && errno == EINTR)
            continue;
        set_error(error, "cannot wait for kt: %s", strerror(errno));
        goto done;
    }

    *out_status = WIFEXITED(status) ? WEXITSTATUS(status)
                  : WIFSIGNALED(status) ? -WTERMSIG(status)
                                        : 0;
    *out_stdout = kt_strbuf_detach(&output);
    *out_stderr = kt_strbuf_detach(&errors);
    if (*out_stdout == NULL || *out_stderr == NULL) {
        free(*out_stdout);
        free(*out_stderr);
        *out_stdout = NULL;
        *out_stderr = NULL;
        set_out_of_memory(error);
        goto done;
    }
    result = 0;

done:
    if (output_pipe[0] >= 0)
        close(output_pipe[0]);
    if (output_pipe[1] >= 0)
        close(output_pipe[1]);
    if (error_pipe[0] >= 0)
        close(error_pipe[0]);
    if (error_pipe[1] >= 0)
        close(error_pipe[1]);
    if (status_pipe[0] >= 0)
        close(status_pipe[0]);
    if (status_pipe[1] >= 0)
        close(status_pipe[1]);
    if (child > 0 && !reaped) {
        kill(child, SIGKILL);
        while (waitpid(child, &status, 0) < 0 && errno == EINTR)
            ;
    }
    kt_strbuf_free(&output);
    kt_strbuf_free(&errors);
    return result;
}

static char *current_directory(const kt_json_t *payload)
{
    const kt_json_t *value = kt_json_object_get(payload, "cwd");
    char *cwd;

    if (kt_json_type(value) == KT_JSON_STRING &&
        kt_json_string_len(value) != 0)
        return kt_strdup(kt_json_as_string(value));
    cwd = getcwd(NULL, 0);
    if (cwd == NULL) {
        /* Fall back to a conventional value; kt will report the real error. */
        cwd = kt_strdup(".");
    }
    return cwd;
}

static int startup_context(const char *harness, const kt_json_t *payload,
                           bool has_limit, long long limit, char **out,
                           char **error)
{
    char *cli;
    char *cwd;
    char *stdout_text = NULL;
    char *stderr_text = NULL;
    int status = 0;
    kt_strbuf context;
    size_t output_length;
    int rc = -1;

    memset(&context, 0, sizeof(context));

    cwd = current_directory(payload);
    if (cwd == NULL) {
        set_out_of_memory(error);
        return -1;
    }
    cli = info_cli_path(error);
    if (cli == NULL) {
        free(cwd);
        return -1;
    }
    if (run_kt_info(cli, cwd, &stdout_text, &stderr_text, &status, error) !=
        0) {
        free(cli);
        free(cwd);
        return -1;
    }
    free(cli);
    free(cwd);

    output_length = strlen(stdout_text) + strlen(stderr_text);
    if (kt_strbuf_append(&context,
                         "Knowledge-tree startup: proof-free `kt info "
                         "--no-prove` output follows (leaf metadata omitted; "
                         "a notice marks any already non-green leaf). Consume "
                         "it completely.\n") != 0)
        goto out_of_memory;
    if (strcmp(harness, "codex") == 0) {
        if (kt_strbuf_append(
                &context,
                "Codex tool names may be prefixed `mcp__knowledgetrees__` "
                "(for example `mcp__knowledgetrees__lookup`); check the full "
                "tool registry before treating knowledge-tree MCP tools as "
                "unavailable or falling back to the `kt` shell.\n") != 0)
            goto out_of_memory;
    }
    if (status != 0) {
        if (kt_strbuf_appendf(&context,
                              "kt info failed (exit %d); diagnose before "
                              "relying on this tree.\n",
                              status) != 0)
            goto out_of_memory;
    }

    if (has_limit && (long long)context.len + (long long)output_length > limit) {
        kt_strbuf_clear(&context);
        if (kt_strbuf_appendf(
                &context,
                "Knowledge-tree startup: `kt info` produced %zu bytes, more "
                "than this harness will inject from a hook (about %lld).",
                output_length, limit) != 0)
            goto out_of_memory;
        if (status != 0) {
            if (kt_strbuf_appendf(&context, " It exited %d.", status) != 0)
                goto out_of_memory;
        }
        if (kt_strbuf_appendf(
                &context,
                " Call the %s tool now (or run `kt info` in the shell if you "
                "have no kt tools), unfiltered and untruncated, and consume "
                "its complete output through the final proof summary before "
                "other work.",
                strcmp(harness, "codex") == 0
                    ? "mcp__knowledgetrees__info"
                    : "knowledgetrees.info") != 0)
            goto out_of_memory;
    } else {
        if (kt_strbuf_append(&context, stdout_text) != 0 ||
            kt_strbuf_append(&context, stderr_text) != 0)
            goto out_of_memory;
    }

    *out = kt_strbuf_detach(&context);
    if (*out == NULL) {
        set_out_of_memory(error);
        goto done;
    }
    rc = 0;
    goto done;

out_of_memory:
    set_out_of_memory(error);
done:
    kt_strbuf_free(&context);
    free(stdout_text);
    free(stderr_text);
    return rc;
}

/* ------------------------------------------------------------------ */
/* Maintenance stop hook                                               */
/* ------------------------------------------------------------------ */

static int maintenance_hook(const char *harness, const kt_json_t *payload,
                            kt_json_t **out, char **error)
{
    const kt_json_t *active = kt_json_object_get(payload, "stop_hook_active");
    bool active_none = active == NULL ||
                       kt_json_type(active) == KT_JSON_NULL;
    bool active_true = kt_json_type(active) == KT_JSON_BOOL &&
                       kt_json_as_bool(active, false);
    char *key = NULL;
    double interval = 300.0;
    kt_call_list calls;
    bool have_calls = false;
    double now;
    char *database_path = NULL;
    kt_sqlite *db = NULL;
    bool began = false;
    int pending = 0;
    double last = 0.0;
    bool remind = false;
    int rc = -1;

    if (active_true) {
        *out = new_object(error);
        return *out != NULL ? 0 : -1;
    }
    if (session_key(harness, payload, &key, error) != 0)
        return -1;
    if (env_double("KT_HOOK_MAINTENANCE_INTERVAL", 300.0, &interval, error) !=
        0) {
        free(key);
        return -1;
    }

    calls_init(&calls);
    if (turn_calls(payload, &calls, &have_calls, error) != 0) {
        calls_free(&calls);
        free(key);
        return -1;
    }
    now = (double)time(NULL);
    database_path = state_database(error);
    if (database_path == NULL)
        goto done;
    if (open_database(database_path, &db, error) != 0)
        goto done;
    if (sql_exec(db, "DROP TABLE IF EXISTS maintenance", error) != 0 ||
        sql_exec(db,
                 "CREATE TABLE IF NOT EXISTS maintenance_turns "
                 "(key TEXT PRIMARY KEY, pending INTEGER, last REAL, "
                 "touched REAL)",
                 error) != 0)
        goto done;
    if (sql_exec(db, "BEGIN IMMEDIATE", error) != 0)
        goto done;
    began = true;
    {
        char sql[256];
        snprintf(sql, sizeof(sql),
                 "DELETE FROM maintenance_turns WHERE touched < %.17g",
                 now - STATE_RETENTION_SECONDS);
        if (sql_exec(db, sql, error) != 0)
            goto done;
    }
    {
        kt_sqlite_stmt *stmt = NULL;
        int step;

        if (sql_prepare(db,
                        "SELECT pending, CAST(last AS TEXT) FROM "
                        "maintenance_turns WHERE key = ?",
                        &stmt, error) != 0)
            goto done;
        if (kt_sqlite_bind_text(stmt, 1, key) != KT_SQLITE_OK) {
            kt_sqlite_finalize(stmt);
            set_error(error, "sqlite error: cannot bind session key");
            goto done;
        }
        step = kt_sqlite_step(stmt);
        if (step == KT_SQLITE_ROW) {
            const char *last_text;
            pending = (int)kt_sqlite_column_int64(stmt, 0);
            last_text = kt_sqlite_column_text(stmt, 1);
            last = last_text != NULL ? strtod(last_text, NULL) : 0.0;
        } else if (step != KT_SQLITE_DONE) {
            kt_sqlite_finalize(stmt);
            set_error(error, "sqlite error: cannot read maintenance state");
            goto done;
        }
        kt_sqlite_finalize(stmt);
    }

    if (active_none && pending != 0) {
        pending = 0;
    } else if (have_calls && calls.len != 0 && calls_maintained(&calls)) {
        last = now;
    } else if (now - last >= interval) {
        remind = true;
        last = now;
        pending = active_none ? 1 : 0;
    }

    {
        char sql[512];
        kt_sqlite_stmt *stmt = NULL;

        snprintf(sql, sizeof(sql),
                 "INSERT OR REPLACE INTO maintenance_turns VALUES "
                 "(?, %d, %.17g, %.17g)",
                 pending, last, now);
        if (sql_prepare(db, sql, &stmt, error) != 0)
            goto done;
        if (kt_sqlite_bind_text(stmt, 1, key) != KT_SQLITE_OK) {
            kt_sqlite_finalize(stmt);
            set_error(error, "sqlite error: cannot bind session key");
            goto done;
        }
        if (sql_step_done(stmt, error) != 0) {
            kt_sqlite_finalize(stmt);
            goto done;
        }
        kt_sqlite_finalize(stmt);
    }
    if (sql_exec(db, "COMMIT", error) != 0)
        goto done;
    began = false;

    *out = kt_json_object();
    if (*out == NULL) {
        set_out_of_memory(error);
        goto done;
    }
    if (remind) {
        if (object_set_string(*out, "decision", "block", error) != 0 ||
            object_set_string(*out, "reason", MAINTAIN_MESSAGE, error) != 0) {
            kt_json_free(*out);
            *out = NULL;
            goto done;
        }
    }
    rc = 0;

done:
    if (db != NULL && began)
        kt_sqlite_exec(db, "ROLLBACK", NULL, 0);
    if (db != NULL)
        kt_sqlite_close(db);
    free(database_path);
    calls_free(&calls);
    free(key);
    return rc;
}

/* ------------------------------------------------------------------ */
/* Per-call session bookkeeping                                        */
/* ------------------------------------------------------------------ */

static const kt_json_t *decoded_response(const kt_json_t *payload,
                                         kt_json_t **owned)
{
    static const char *const keys[] = {
        "tool_response", "toolResult", "result",
    };
    const kt_json_t *value = NULL;
    size_t i;

    *owned = NULL;
    for (i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        value = kt_json_object_get(payload, keys[i]);
        if (value != NULL)
            break;
    }
    if (value == NULL)
        return NULL;
    if (kt_json_type(value) == KT_JSON_STRING) {
        kt_json_t *parsed =
            kt_json_parse(kt_json_as_string(value),
                          kt_json_string_len(value), NULL, 0);
        if (parsed != NULL) {
            *owned = parsed;
            return parsed;
        }
    }
    return value;
}

static bool response_is_running(const kt_json_t *response)
{
    const kt_json_t *exit_value;
    const kt_json_t *session_value;

    if (kt_json_type(response) != KT_JSON_OBJECT)
        return false;
    exit_value = kt_json_object_get(response, "exit_code");
    session_value = kt_json_object_get(response, "session_id");
    return exit_value != NULL && kt_json_type(exit_value) == KT_JSON_NULL &&
           session_value != NULL &&
           kt_json_type(session_value) != KT_JSON_NULL;
}

static int build_reminder(const char *harness, const char *event,
                          bool claude_notice, kt_json_t **out, int *code,
                          char **error)
{
    kt_json_t *root = new_object(error);
    kt_json_t *hook;

    if (root == NULL)
        return -1;
    if (claude_notice) {
        hook = kt_json_object();
        if (hook == NULL) {
            kt_json_free(root);
            set_out_of_memory(error);
            return -1;
        }
        if (object_set_string(hook, "hookEventName", "PostToolUseFailure",
                              error) != 0 ||
            object_set_string(hook, "additionalContext", FAILURE_MESSAGE,
                              error) != 0) {
            kt_json_free(hook);
            kt_json_free(root);
            return -1;
        }
        if (object_set_value(root, "hookSpecificOutput", hook, error) != 0) {
            kt_json_free(root);
            return -1;
        }
        *code = 0;
    } else if (strcmp(harness, "codex") == 0) {
        hook = kt_json_object();
        if (hook == NULL) {
            kt_json_free(root);
            set_out_of_memory(error);
            return -1;
        }
        if (object_set_string(hook, "hookEventName", "PostToolUse", error) !=
                0 ||
            object_set_string(hook, "additionalContext", FAILURE_MESSAGE,
                              error) != 0) {
            kt_json_free(hook);
            kt_json_free(root);
            return -1;
        }
        if (object_set_value(root, "hookSpecificOutput", hook, error) != 0) {
            kt_json_free(root);
            return -1;
        }
        *code = 0;
    } else {
        if (object_set_string(root, "additionalContext", FAILURE_MESSAGE,
                              error) != 0) {
            kt_json_free(root);
            return -1;
        }
        *code = strcmp(harness, "copilot") == 0 &&
                        strcmp(event, "failed") == 0
                    ? 2
                    : 0;
    }
    *out = root;
    return 0;
}

static int session_event(const char *harness, const char *event,
                         const kt_json_t *payload, kt_json_t **out,
                         int *exit_code, char **error)
{
    char *key = NULL;
    char *database_path = NULL;
    kt_sqlite *db = NULL;
    bool began = false;
    double now;
    int64_t calls = 0;
    int64_t failures = 0;
    int64_t reviewing = 0;
    bool message = false;
    int rc = -1;

    if (session_key(harness, payload, &key, error) != 0)
        return -1;
    now = (double)time(NULL);
    database_path = state_database(error);
    if (database_path == NULL)
        goto done;
    if (open_database(database_path, &db, error) != 0)
        goto done;
    if (sql_exec(db,
                 "CREATE TABLE IF NOT EXISTS sessions (key TEXT PRIMARY KEY, "
                 "calls INTEGER, failures INTEGER, reviewing INTEGER, "
                 "touched REAL)",
                 error) != 0 ||
        sql_exec(db,
                 "CREATE TABLE IF NOT EXISTS events (session TEXT, "
                 "receipt TEXT, touched REAL, PRIMARY KEY(session, receipt))",
                 error) != 0)
        goto done;
    if (sql_exec(db, "BEGIN IMMEDIATE", error) != 0)
        goto done;
    began = true;
    {
        char sql[256];
        snprintf(sql, sizeof(sql),
                 "DELETE FROM sessions WHERE touched < %.17g",
                 now - STATE_RETENTION_SECONDS);
        if (sql_exec(db, sql, error) != 0)
            goto done;
        snprintf(sql, sizeof(sql),
                 "DELETE FROM events WHERE touched < %.17g",
                 now - STATE_RETENTION_SECONDS);
        if (sql_exec(db, sql, error) != 0)
            goto done;
    }
    {
        char sql[256];
        kt_sqlite_stmt *stmt = NULL;

        snprintf(sql, sizeof(sql),
                 "INSERT OR IGNORE INTO sessions VALUES (?, 0, 0, 0, %.17g)",
                 now);
        if (sql_prepare(db, sql, &stmt, error) != 0)
            goto done;
        if (kt_sqlite_bind_text(stmt, 1, key) != KT_SQLITE_OK) {
            kt_sqlite_finalize(stmt);
            set_error(error, "sqlite error: cannot bind session key");
            goto done;
        }
        if (sql_step_done(stmt, error) != 0) {
            kt_sqlite_finalize(stmt);
            goto done;
        }
        kt_sqlite_finalize(stmt);
    }
    {
        kt_sqlite_stmt *stmt = NULL;
        int step;

        if (sql_prepare(db,
                        "SELECT calls, failures, reviewing FROM sessions "
                        "WHERE key = ?",
                        &stmt, error) != 0)
            goto done;
        if (kt_sqlite_bind_text(stmt, 1, key) != KT_SQLITE_OK) {
            kt_sqlite_finalize(stmt);
            set_error(error, "sqlite error: cannot bind session key");
            goto done;
        }
        step = kt_sqlite_step(stmt);
        if (step != KT_SQLITE_ROW) {
            kt_sqlite_finalize(stmt);
            set_error(error, "sqlite error: session row missing");
            goto done;
        }
        calls = kt_sqlite_column_int64(stmt, 0);
        failures = kt_sqlite_column_int64(stmt, 1);
        reviewing = kt_sqlite_column_int64(stmt, 2);
        kt_sqlite_finalize(stmt);
    }

    if (strcmp(event, "prompt") == 0) {
        const kt_json_t *synthetic =
            kt_json_object_get(payload, "synthetic");
        const kt_json_t *prompt_value =
            kt_json_object_get(payload, "prompt");
        char *prompt = json_to_py_string(prompt_value, "");

        if (prompt == NULL) {
            set_out_of_memory(error);
            goto done;
        }
        if (!json_truthy(synthetic) &&
            !kt_str_starts_with(prompt,
                                "Knowledge-tree frontier review:")) {
            reviewing = 0;
            calls = 0;
            failures = 0;
        }
        free(prompt);
    } else if (strcmp(event, "after") == 0 ||
               strcmp(event, "failed") == 0) {
        kt_json_t *owned_response = NULL;
        const kt_json_t *response = decoded_response(payload,
                                                     &owned_response);

        if (!response_is_running(response)) {
            static const char *const call_keys[] = {
                "tool_use_id", "toolCallId", "callID",
            };
            const kt_json_t *call_value =
                first_truthy(payload, call_keys,
                             sizeof(call_keys) / sizeof(call_keys[0]));
            char *receipt_input = NULL;
            char hex[65];
            char sql[256];
            kt_sqlite_stmt *stmt = NULL;
            int inserted;

            if (call_value != NULL)
                receipt_input = json_to_py_string(call_value, "");
            if (receipt_input == NULL)
                receipt_input = kt_json_stringify(payload, false);
            if (receipt_input == NULL) {
                kt_json_free(owned_response);
                set_out_of_memory(error);
                goto done;
            }
            kt_sha256_hex((const uint8_t *)receipt_input,
                          strlen(receipt_input), hex);
            free(receipt_input);

            snprintf(sql, sizeof(sql),
                     "INSERT OR IGNORE INTO events VALUES (?, ?, %.17g)",
                     now);
            if (sql_prepare(db, sql, &stmt, error) != 0) {
                kt_json_free(owned_response);
                goto done;
            }
            if (kt_sqlite_bind_text(stmt, 1, key) != KT_SQLITE_OK ||
                kt_sqlite_bind_text(stmt, 2, hex) != KT_SQLITE_OK) {
                kt_sqlite_finalize(stmt);
                kt_json_free(owned_response);
                set_error(error, "sqlite error: cannot bind event");
                goto done;
            }
            if (sql_step_done(stmt, error) != 0) {
                kt_sqlite_finalize(stmt);
                kt_json_free(owned_response);
                goto done;
            }
            inserted = kt_sqlite_changes(db);
            kt_sqlite_finalize(stmt);

            if (inserted > 0) {
                bool broken;

                calls += 1;
                if (strcmp(harness, "claude") == 0) {
                    broken = strcmp(event, "failed") == 0 &&
                             !json_truthy(
                                 kt_json_object_get(payload,
                                                    "is_interrupt"));
                } else {
                    broken = strcmp(event, "failed") == 0 ||
                             kt_hooks_failed(response);
                }
                if (broken) {
                    failures += 1;
                    message = true;
                }
            }
        }
        kt_json_free(owned_response);
    }

    {
        char sql[512];
        kt_sqlite_stmt *stmt = NULL;

        snprintf(sql, sizeof(sql),
                 "UPDATE sessions SET calls = ?, failures = ?, "
                 "reviewing = ?, touched = %.17g WHERE key = ?",
                 now);
        if (sql_prepare(db, sql, &stmt, error) != 0)
            goto done;
        if (kt_sqlite_bind_int64(stmt, 1, calls) != KT_SQLITE_OK ||
            kt_sqlite_bind_int64(stmt, 2, failures) != KT_SQLITE_OK ||
            kt_sqlite_bind_int64(stmt, 3, reviewing) != KT_SQLITE_OK ||
            kt_sqlite_bind_text(stmt, 4, key) != KT_SQLITE_OK) {
            kt_sqlite_finalize(stmt);
            set_error(error, "sqlite error: cannot bind session update");
            goto done;
        }
        if (sql_step_done(stmt, error) != 0) {
            kt_sqlite_finalize(stmt);
            goto done;
        }
        kt_sqlite_finalize(stmt);
    }
    if (sql_exec(db, "COMMIT", error) != 0)
        goto done;
    began = false;

    if (!message) {
        *out = new_object(error);
        if (*out == NULL)
            goto done;
        *exit_code = 0;
        rc = 0;
        goto done;
    }
    rc = build_reminder(harness, event,
                        strcmp(harness, "claude") == 0, out, exit_code,
                        error);

done:
    if (db != NULL && began)
        kt_sqlite_exec(db, "ROLLBACK", NULL, 0);
    if (db != NULL)
        kt_sqlite_close(db);
    free(database_path);
    free(key);
    return rc;
}

/* ------------------------------------------------------------------ */
/* Hook dispatch                                                       */
/* ------------------------------------------------------------------ */

static int is_start_source(const char *source)
{
    return source != NULL &&
           (strcmp(source, "startup") == 0 ||
            strcmp(source, "resume") == 0 || strcmp(source, "new") == 0 ||
            strcmp(source, "clear") == 0 || strcmp(source, "compact") == 0);
}

static int handle_start(const char *harness, const kt_json_t *payload,
                        kt_json_t **out, char **error)
{
    const char *source = kt_json_get_string(payload, "source");
    bool has_limit = false;
    long long limit = 0;
    char *context = NULL;
    kt_json_t *root;
    int rc;

    if (!is_start_source(source)) {
        *out = new_object(error);
        return *out != NULL ? 0 : -1;
    }
    if (strcmp(harness, "claude") == 0) {
        if (env_int("KT_HOOK_CONTEXT_LIMIT", CLAUDE_CONTEXT_LIMIT, &limit,
                    error) != 0)
            return -1;
        has_limit = true;
    }
    if (startup_context(harness, payload, has_limit, limit, &context,
                        error) != 0)
        return -1;

    root = new_object(error);
    if (root == NULL) {
        free(context);
        return -1;
    }
    if (strcmp(harness, "opencode") == 0 ||
        strcmp(harness, "copilot") == 0) {
        rc = object_set_string(root, "additionalContext", context, error);
    } else {
        kt_json_t *hook = kt_json_object();
        if (hook == NULL) {
            set_out_of_memory(error);
            rc = -1;
        } else if (object_set_string(hook, "hookEventName", "SessionStart",
                                     error) != 0 ||
                   object_set_string(hook, "additionalContext", context,
                                     error) != 0) {
            kt_json_free(hook);
            rc = -1;
        } else {
            rc = object_set_value(root, "hookSpecificOutput", hook, error);
        }
    }
    free(context);
    if (rc != 0) {
        kt_json_free(root);
        return -1;
    }
    *out = root;
    return 0;
}

static int handle_stop(const char *harness, const kt_json_t *payload,
                       kt_json_t **out, char **error)
{
    kt_json_t *result = NULL;

    if (maintenance_hook(harness, payload, &result, error) != 0)
        return -1;
    if (strcmp(harness, "claude") == 0) {
        const char *reason = kt_json_get_string(result, "reason");
        if (reason != NULL) {
            kt_json_t *root = new_object(error);
            kt_json_t *hook;
            if (root == NULL) {
                kt_json_free(result);
                return -1;
            }
            hook = kt_json_object();
            if (hook == NULL) {
                kt_json_free(root);
                kt_json_free(result);
                set_out_of_memory(error);
                return -1;
            }
            if (object_set_string(hook, "hookEventName", "Stop", error) !=
                    0 ||
                object_set_string(hook, "additionalContext", reason, error) !=
                    0) {
                kt_json_free(hook);
                kt_json_free(root);
                kt_json_free(result);
                return -1;
            }
            kt_json_free(result);
            if (object_set_value(root, "hookSpecificOutput", hook, error) !=
                0) {
                kt_json_free(root);
                return -1;
            }
            *out = root;
            return 0;
        }
    }
    *out = result;
    return 0;
}

int kt_hooks_handle(const char *harness, const char *event,
                    const kt_json_t *payload, kt_json_t **output,
                    int *exit_code, char **error)
{
    if (output != NULL)
        *output = NULL;
    if (exit_code != NULL)
        *exit_code = 0;
    if (harness == NULL || event == NULL || payload == NULL || output == NULL ||
        kt_json_type(payload) != KT_JSON_OBJECT) {
        set_error(error, "expected a JSON object");
        return -1;
    }
    if (strcmp(event, "start") == 0)
        return handle_start(harness, payload, output, error);
    if (strcmp(event, "before") == 0) {
        *output = new_object(error);
        return *output != NULL ? 0 : -1;
    }
    if (strcmp(event, "stop") == 0)
        return handle_stop(harness, payload, output, error);
    return session_event(harness, event, payload, output, exit_code, error);
}

/* ------------------------------------------------------------------ */
/* Command-line entry point                                            */
/* ------------------------------------------------------------------ */

static int valid_harness(const char *value)
{
    return strcmp(value, "claude") == 0 || strcmp(value, "codex") == 0 ||
           strcmp(value, "copilot") == 0 || strcmp(value, "opencode") == 0;
}

static int valid_event(const char *value)
{
    return strcmp(value, "start") == 0 || strcmp(value, "prompt") == 0 ||
           strcmp(value, "before") == 0 || strcmp(value, "after") == 0 ||
           strcmp(value, "failed") == 0 || strcmp(value, "stop") == 0;
}

static int read_stdin(kt_strbuf *buffer)
{
    char chunk[65536];

    for (;;) {
        size_t n = fread(chunk, 1, sizeof(chunk), stdin);
        if (n > 0) {
            if (kt_strbuf_append_len(buffer, chunk, n) != 0)
                return -1;
        }
        if (n < sizeof(chunk)) {
            if (ferror(stdin))
                return -1;
            if (feof(stdin))
                return 0;
        }
    }
}

int kt_hooks_main(int argc, char **argv)
{
    kt_strbuf input;
    kt_json_t *payload = NULL;
    kt_json_t *output = NULL;
    char *error = NULL;
    int code = 0;
    int i;

    g_program_path = argc > 0 ? argv[0] : NULL;
    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            fputs("usage: kt-hooks [-h] "
                  "{claude,codex,copilot,opencode} "
                  "{start,prompt,before,after,failed,stop}\n\n"
                  "Startup context and per-turn maintenance reminders for "
                  "agent harness hooks.\n",
                  stdout);
            return 0;
        }
    }
    if (argc != 3 || !valid_harness(argv[1]) || !valid_event(argv[2])) {
        fprintf(stderr,
                "usage: kt-hooks {claude,codex,copilot,opencode} "
                "{start,prompt,before,after,failed,stop}\n");
        return 2;
    }

    memset(&input, 0, sizeof(input));
    if (read_stdin(&input) != 0) {
        fprintf(stderr, "kt-hooks: reminder unavailable: cannot read stdin\n");
        fputs("{}\n", stdout);
        kt_strbuf_free(&input);
        return 0;
    }
    {
        char message[256];
        message[0] = '\0';
        payload = kt_json_parse(input.data != NULL ? input.data : "",
                                input.len, message, sizeof(message));
    }
    kt_strbuf_free(&input);
    if (payload == NULL || kt_json_type(payload) != KT_JSON_OBJECT) {
        fprintf(stderr, "kt-hooks: reminder unavailable: expected a JSON object\n");
        fputs("{}\n", stdout);
        kt_json_free(payload);
        return 0;
    }

    if (kt_hooks_handle(argv[1], argv[2], payload, &output, &code, &error) !=
        0) {
        fprintf(stderr, "kt-hooks: reminder unavailable: %s\n",
                error != NULL ? error : "unknown error");
        free(error);
        output = NULL;
        code = 0;
    }
    if (output != NULL) {
        char *text = kt_json_stringify(output, false);
        if (text != NULL) {
            fputs(text, stdout);
            fputc('\n', stdout);
            free(text);
        } else {
            fputs("{}\n", stdout);
        }
        kt_json_free(output);
    } else {
        fputs("{}\n", stdout);
    }
    kt_json_free(payload);
    return code;
}
