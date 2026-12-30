/*
 * kt_mcp.c - local stdio MCP server for the knowledge-tree toolchain.
 *
 * This is the in-process C11 replacement for tools/kt-mcp.  It speaks the same
 * newline-delimited JSON-RPC 2.0 protocol, exposes the same 23 unprefixed
 * tools and 4 prompts, keeps the same read/renew/undo bookkeeping, and drives
 * the access-elicitation flow through the client.  Every operation is answered
 * by calling the libkt modules (kt_cache, kt_query, kt_mutate, kt_access,
 * kt_leaf) directly; no sibling kt process is spawned.
 *
 * One kt_cache_t lives for the whole session so unchanged roots, directory
 * inventories, parsed leaves and lowercase bodies are reused.  Mutations that
 * can change cached state invalidate the cache; the access view additionally
 * reloads itself when the registry or session-grant store changes.
 */

#include "kt_access.h"
#include "kt_cache.h"
#include "kt_json.h"
#include "kt_leaf.h"
#include "kt_mutate.h"
#include "kt_query.h"
#include "kt_tool_reference.h"
#include "kt_util.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define KT_MCP_PROTOCOL "2025-06-18"
#define KT_MCP_MAX_TEXT 1048576u
#define KT_MCP_UNDO_DEPTH 20
#define KT_MCP_MAX_ACCESS_REQUESTS 50

/* ------------------------------------------------------------------ */
/* Error helper                                                        */
/* ------------------------------------------------------------------ */

static int fail(char **error, const char *format, ...)
    __attribute__((format(printf, 2, 3)));

static int fail(char **error, const char *format, ...)
{
    va_list ap;
    va_list copy;
    int needed;
    char *message;

    if (error == NULL)
        return -1;
    va_start(ap, format);
    va_copy(copy, ap);
    needed = vsnprintf(NULL, 0, format, ap);
    va_end(ap);
    if (needed < 0) {
        va_end(copy);
        return -1;
    }
    message = malloc((size_t)needed + 1);
    if (message == NULL) {
        va_end(copy);
        return -1;
    }
    vsnprintf(message, (size_t)needed + 1, format, copy);
    va_end(copy);
    free(*error);
    *error = message;
    return -1;
}

static char *strip_copy(const char *text)
{
    const char *start = text != NULL ? text : "";
    const char *end;

    while (*start != '\0' && isspace((unsigned char)*start))
        start++;
    end = start + strlen(start);
    while (end > start && isspace((unsigned char)end[-1]))
        end--;
    return kt_strndup(start, (size_t)(end - start));
}

/* ------------------------------------------------------------------ */
/* JSON helpers                                                        */
/* ------------------------------------------------------------------ */

static kt_json_t *json_clone(const kt_json_t *value)
{
    char *text;
    kt_json_t *copy;

    if (value == NULL)
        return NULL;
    text = kt_json_stringify(value, false);
    if (text == NULL)
        return NULL;
    copy = kt_json_parse(text, strlen(text), NULL, 0);
    free(text);
    return copy;
}

static int set_string(kt_json_t *object, const char *key, const char *value)
{
    kt_json_t *node = value != NULL ? kt_json_string(value) : kt_json_null();

    if (node == NULL)
        return -1;
    if (!kt_json_object_set(object, key, node)) {
        kt_json_free(node);
        return -1;
    }
    return 0;
}

static int set_int(kt_json_t *object, const char *key, int64_t value)
{
    kt_json_t *node = kt_json_int(value);

    if (node == NULL)
        return -1;
    if (!kt_json_object_set(object, key, node)) {
        kt_json_free(node);
        return -1;
    }
    return 0;
}

static int set_bool(kt_json_t *object, const char *key, bool value)
{
    kt_json_t *node = kt_json_bool(value);

    if (node == NULL)
        return -1;
    if (!kt_json_object_set(object, key, node)) {
        kt_json_free(node);
        return -1;
    }
    return 0;
}

static int set_double(kt_json_t *object, const char *key, double value)
{
    kt_json_t *node = kt_json_double(value);

    if (node == NULL)
        return -1;
    if (!kt_json_object_set(object, key, node)) {
        kt_json_free(node);
        return -1;
    }
    return 0;
}

static int array_push_string(kt_json_t *array, const char *value)
{
    kt_json_t *node = kt_json_string(value);

    if (node == NULL)
        return -1;
    if (!kt_json_array_push(array, node)) {
        kt_json_free(node);
        return -1;
    }
    return 0;
}

/*
 * kt_json exposes no object iterator, so collect top-level keys from the
 * compact serialization.  The serializer is the authority on escaping, which
 * keeps this scanner small and correct for arbitrary member names.
 */

static const char *skip_space(const char *cursor)
{
    while (*cursor != '\0' && isspace((unsigned char)*cursor))
        cursor++;
    return cursor;
}

static const char *skip_string(const char *cursor)
{
    cursor++; /* opening quote */
    while (*cursor != '\0') {
        if (*cursor == '\\') {
            cursor++;
            if (*cursor != '\0')
                cursor++;
        } else if (*cursor == '"') {
            return cursor + 1;
        } else {
            cursor++;
        }
    }
    return cursor;
}

static const char *skip_value(const char *cursor);

static const char *skip_container(const char *cursor, char open, char close)
{
    cursor++; /* opening delimiter */
    for (;;) {
        cursor = skip_space(cursor);
        if (*cursor == close || *cursor == '\0')
            return *cursor == close ? cursor + 1 : cursor;
        if (open == '{') {
            if (*cursor != '"')
                return cursor;
            cursor = skip_string(cursor);
            cursor = skip_space(cursor);
            if (*cursor == ':')
                cursor++;
        }
        cursor = skip_value(cursor);
        cursor = skip_space(cursor);
        if (*cursor == ',') {
            cursor++;
            continue;
        }
        if (*cursor == close)
            return cursor + 1;
        return cursor;
    }
}

static const char *skip_value(const char *cursor)
{
    cursor = skip_space(cursor);
    if (*cursor == '"')
        return skip_string(cursor);
    if (*cursor == '{')
        return skip_container(cursor, '{', '}');
    if (*cursor == '[')
        return skip_container(cursor, '[', ']');
    while (*cursor != '\0' && *cursor != ',' && *cursor != '}' &&
           *cursor != ']' && !isspace((unsigned char)*cursor))
        cursor++;
    return cursor;
}

static int append_unicode_escape(kt_strbuf *buffer, unsigned int codepoint)
{
    if (codepoint <= 0x7F)
        return kt_strbuf_append_char(buffer, (char)codepoint);
    if (codepoint <= 0x7FF)
        return kt_strbuf_append_char(buffer, (char)(0xC0 | (codepoint >> 6))) == 0
            && kt_strbuf_append_char(buffer, (char)(0x80 | (codepoint & 0x3F))) == 0
            ? 0 : -1;
    return kt_strbuf_append_char(buffer, (char)(0xE0 | (codepoint >> 12))) == 0
        && kt_strbuf_append_char(buffer, (char)(0x80 | ((codepoint >> 6) & 0x3F))) == 0
        && kt_strbuf_append_char(buffer, (char)(0x80 | (codepoint & 0x3F))) == 0
        ? 0 : -1;
}

static int unescape_string(kt_strbuf *buffer, const char **cursor)
{
    const char *text = *cursor;

    if (*text != '"')
        return -1;
    text++;
    while (*text != '\0' && *text != '"') {
        if (*text == '\\') {
            text++;
            switch (*text) {
            case '"': kt_strbuf_append_char(buffer, '"'); break;
            case '\\': kt_strbuf_append_char(buffer, '\\'); break;
            case '/': kt_strbuf_append_char(buffer, '/'); break;
            case 'b': kt_strbuf_append_char(buffer, '\b'); break;
            case 'f': kt_strbuf_append_char(buffer, '\f'); break;
            case 'n': kt_strbuf_append_char(buffer, '\n'); break;
            case 'r': kt_strbuf_append_char(buffer, '\r'); break;
            case 't': kt_strbuf_append_char(buffer, '\t'); break;
            case 'u': {
                unsigned int codepoint = 0;
                int index;
                for (index = 0; index < 4; index++) {
                    char digit = text[1 + index];
                    codepoint <<= 4;
                    if (digit >= '0' && digit <= '9')
                        codepoint |= (unsigned int)(digit - '0');
                    else if (digit >= 'a' && digit <= 'f')
                        codepoint |= (unsigned int)(digit - 'a' + 10);
                    else if (digit >= 'A' && digit <= 'F')
                        codepoint |= (unsigned int)(digit - 'A' + 10);
                }
                append_unicode_escape(buffer, codepoint);
                text += 4;
                break;
            }
            default:
                if (*text != '\0')
                    kt_strbuf_append_char(buffer, *text);
                break;
            }
            if (*text != '\0')
                text++;
        } else {
            kt_strbuf_append_char(buffer, *text);
            text++;
        }
    }
    if (*text == '"')
        text++;
    *cursor = text;
    return 0;
}

static int json_object_keys(const kt_json_t *value, kt_strvec *keys)
{
    char *text;
    const char *cursor;
    int result = 0;

    if (kt_json_type(value) != KT_JSON_OBJECT)
        return 0;
    text = kt_json_stringify(value, false);
    if (text == NULL)
        return -1;
    cursor = skip_space(text);
    if (*cursor == '{')
        cursor++;
    for (;;) {
        kt_strbuf key = KT_STRBUF_INIT;
        char *owned;

        cursor = skip_space(cursor);
        if (*cursor == '}' || *cursor == '\0')
            break;
        if (*cursor != '"') {
            result = -1;
            break;
        }
        if (unescape_string(&key, &cursor) != 0) {
            kt_strbuf_free(&key);
            result = -1;
            break;
        }
        owned = kt_strbuf_detach(&key);
        if (owned == NULL) {
            result = -1;
            break;
        }
        if (kt_strvec_push_owned(keys, owned) != 0) {
            result = -1;
            break;
        }
        cursor = skip_space(cursor);
        if (*cursor == ':')
            cursor++;
        cursor = skip_value(cursor);
        cursor = skip_space(cursor);
        if (*cursor == ',') {
            cursor++;
            continue;
        }
        break;
    }
    free(text);
    return result;
}

static int key_in_vector(const kt_strvec *keys, const char *name)
{
    size_t index;

    for (index = 0; index < keys->len; index++) {
        if (strcmp(keys->items[index], name) == 0)
            return 1;
    }
    return 0;
}

static int compare_strings(const void *left, const void *right)
{
    const char *const *first = left;
    const char *const *second = right;
    return strcmp(*first, *second);
}

/* ------------------------------------------------------------------ */
/* Argument validation                                                 */
/* ------------------------------------------------------------------ */

static int json_is_null(const kt_json_t *value)
{
    return value == NULL || kt_json_type(value) == KT_JSON_NULL;
}

static int json_is_true(const kt_json_t *value)
{
    return value != NULL && kt_json_type(value) == KT_JSON_BOOL &&
           kt_json_as_bool(value, false);
}

static int json_is_false(const kt_json_t *value)
{
    return value != NULL && kt_json_type(value) == KT_JSON_BOOL &&
           !kt_json_as_bool(value, true);
}

/* Python's `value in (None, False)`: booleans compare by identity, but the
 * numbers 0 and 0.0 equal False. */
static int json_is_falsey(const kt_json_t *value)
{
    if (json_is_null(value) || json_is_false(value))
        return 1;
    if (kt_json_type(value) == KT_JSON_NUMBER &&
            kt_json_as_double(value, 1.0) == 0.0)
        return 1;
    return 0;
}

/* Python: value not in (None, False). */
static int json_nonfalse(const kt_json_t *value)
{
    return !json_is_falsey(value);
}

static int text_arg(kt_json_t *arguments, const char *name, int required,
                    size_t limit, char **out, char **error)
{
    kt_json_t *value = kt_json_object_get(arguments, name);

    *out = NULL;
    if (json_is_null(value)) {
        if (!required)
            return 0;
        return fail(error, "%s must be a string", name);
    }
    if (kt_json_type(value) != KT_JSON_STRING)
        return fail(error, "%s must be a string", name);
    if (kt_json_string_len(value) > limit)
        return fail(error, "%s is too long", name);
    {
        const char *text = kt_json_as_string(value);
        *out = kt_strdup(text != NULL ? text : "");
        if (*out == NULL)
            return fail(error, "out of memory");
    }
    return 0;
}

static int int_arg(kt_json_t *arguments, const char *name, int64_t minimum,
                   int64_t maximum, int64_t *out, int *present, char **error)
{
    kt_json_t *value = kt_json_object_get(arguments, name);
    double number;
    int64_t integer;

    *present = 0;
    if (json_is_null(value))
        return 0;
    if (kt_json_type(value) != KT_JSON_NUMBER)
        return fail(error, "%s must be an integer from %lld to %lld", name,
                    (long long)minimum, (long long)maximum);
    number = kt_json_as_double(value, 0.0);
    if (!isfinite(number) || floor(number) != number ||
            number < (double)INT64_MIN || number > (double)INT64_MAX)
        return fail(error, "%s must be an integer from %lld to %lld", name,
                    (long long)minimum, (long long)maximum);
    integer = (int64_t)number;
    if (integer < minimum || integer > maximum)
        return fail(error, "%s must be an integer from %lld to %lld", name,
                    (long long)minimum, (long long)maximum);
    *out = integer;
    *present = 1;
    return 0;
}

static int number_arg(kt_json_t *arguments, const char *name, int has_minimum,
                      double minimum, int has_maximum, double maximum,
                      double *out, int *present, char **error)
{
    kt_json_t *value = kt_json_object_get(arguments, name);
    double number;

    *present = 0;
    if (json_is_null(value))
        return 0;
    if (kt_json_type(value) != KT_JSON_NUMBER)
        return fail(error, "%s must be a number", name);
    number = kt_json_as_double(value, 0.0);
    if (!isfinite(number))
        return fail(error, "%s must be a number", name);
    if (has_minimum && number <= minimum)
        return fail(error, "%s must be greater than %g", name, minimum);
    if (has_maximum && number > maximum)
        return fail(error, "%s must be at most %g", name, maximum);
    *out = number;
    *present = 1;
    return 0;
}

static int words_arg(kt_json_t *arguments, const char *name, kt_strvec *out,
                     char **error)
{
    char *text = NULL;
    size_t position;

    if (text_arg(arguments, name, 1, 4096, &text, error) != 0) {
        kt_strvec_free(out);
        return -1;
    }
    position = 0;
    while (text[position] != '\0') {
        size_t start;
        while (text[position] != '\0' &&
               isspace((unsigned char)text[position]))
            position++;
        start = position;
        while (text[position] != '\0' &&
               !isspace((unsigned char)text[position]))
            position++;
        if (position > start) {
            char *piece = kt_strndup(text + start, position - start);
            if (piece == NULL || kt_strvec_push_owned(out, piece) != 0) {
                free(text);
                kt_strvec_free(out);
                return fail(error, "out of memory");
            }
        }
    }
    free(text);
    if (out->len == 0) {
        kt_strvec_free(out);
        return fail(error, "%s must not be empty", name);
    }
    {
        size_t index;
        for (index = 0; index < out->len; index++) {
            if (out->items[index][0] == '-') {
                kt_strvec_free(out);
                return fail(error, "%s words must not start with '-'", name);
            }
        }
    }
    return 0;
}

static int strings_arg(kt_json_t *arguments, const char *name, kt_strvec *out,
                       char **error)
{
    kt_json_t *value = kt_json_object_get(arguments, name);
    size_t index;

    if (value == NULL)
        return 0;
    if (kt_json_type(value) != KT_JSON_ARRAY)
        return fail(error,
                    "%s must be a list of nonempty strings not starting with '-'",
                    name);
    for (index = 0; index < kt_json_array_len(value); index++) {
        kt_json_t *item = kt_json_array_get(value, index);
        const char *text;
        if (item == NULL || kt_json_type(item) != KT_JSON_STRING)
            return fail(error,
                        "%s must be a list of nonempty strings not starting with '-'",
                        name);
        text = kt_json_as_string(item);
        if (text == NULL || text[0] == '\0' || text[0] == '-')
            return fail(error,
                        "%s must be a list of nonempty strings not starting with '-'",
                        name);
        if (kt_strvec_push(out, text) != 0)
            return fail(error, "out of memory");
    }
    return 0;
}

static int scope_arg(kt_json_t *arguments, const char **out, char **error)
{
    kt_json_t *value = kt_json_object_get(arguments, "scope");
    const char *text;

    *out = NULL;
    if (json_is_null(value))
        return 0;
    text = kt_json_as_string(value);
    if (text == NULL ||
            (strcmp(text, "local") != 0 && strcmp(text, "global") != 0))
        return fail(error, "scope must be local or global");
    *out = text;
    return 0;
}

/* Returns the root selector: *scope is "local"/"global" or NULL; *root is
 * owned or NULL.  Mirrors root_scope_flags(). */
static int root_scope_arg(kt_json_t *arguments, const char **scope,
                          char **root, char **error)
{
    kt_json_t *value = kt_json_object_get(arguments, "root");

    *root = NULL;
    if (scope_arg(arguments, scope, error) != 0)
        return -1;
    if (json_is_null(value))
        return 0;
    if (*scope != NULL)
        return fail(error, "give either scope or root, not both");
    if (text_arg(arguments, "root", 1, 4096, root, error) != 0)
        return -1;
    if ((*root)[0] == '\0' || (*root)[0] == '-') {
        free(*root);
        *root = NULL;
        return fail(error, "root must be nonempty and not start with '-'");
    }
    return 0;
}

static int is_hex64_lower(const char *value)
{
    size_t index;

    if (value == NULL || strlen(value) != 64)
        return 0;
    for (index = 0; index < 64; index++) {
        char character = value[index];
        if (!((character >= '0' && character <= '9') ||
              (character >= 'a' && character <= 'f')))
            return 0;
    }
    return 1;
}

static int revision_arg(kt_json_t *arguments, char **out, char **error)
{
    if (text_arg(arguments, "revision", 1, 64, out, error) != 0)
        return -1;
    if (!is_hex64_lower(*out)) {
        free(*out);
        *out = NULL;
        return fail(error,
                    "revision must be the 64-character lowercase SHA-256 hash from a whole-leaf read or successful rewrite");
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Session state                                                       */
/* ------------------------------------------------------------------ */

static kt_cache_t *g_cache;
static kt_json_t *g_tools;
static char *g_instructions;
static int g_client_elicitation;
static unsigned long g_elicitation_counter;

typedef struct {
    kt_json_t **items;
    size_t length;
    size_t capacity;
} message_queue;

static message_queue g_pending;

typedef struct {
    char *key;
    char *body;
} read_entry;

static read_entry *g_reads;
static size_t g_reads_length;
static size_t g_reads_capacity;

typedef struct {
    char *address;
    char *before;
    char *after;
} undo_entry;

static undo_entry *g_history;
static size_t g_history_length;

typedef struct {
    char *id;
    char *kind;
    char *root;
    char *project;
    char *scope;
} access_request_entry;

static access_request_entry *g_requests;
static size_t g_requests_length;

typedef struct {
    char *name;
    char *signature;
} signature_entry;

static signature_entry *g_signatures;
static size_t g_signatures_length;

static kt_strvec g_current;

static void message_queue_push(message_queue *queue, kt_json_t *message)
{
    if (queue->length == queue->capacity) {
        size_t next = queue->capacity == 0 ? 8 : queue->capacity * 2;
        kt_json_t **grown = realloc(queue->items, next * sizeof(*grown));
        if (grown == NULL)
            return; /* dropped message is the only loss under OOM */
        queue->items = grown;
        queue->capacity = next;
    }
    queue->items[queue->length++] = message;
}

static kt_json_t *message_queue_pop(message_queue *queue)
{
    kt_json_t *message;
    size_t index;

    if (queue->length == 0)
        return NULL;
    message = queue->items[0];
    for (index = 1; index < queue->length; index++)
        queue->items[index - 1] = queue->items[index];
    queue->length--;
    return message;
}

static char *leaf_key(const char *address)
{
    size_t length;

    if (address == NULL)
        return NULL;
    length = strlen(address);
    if (length >= 3 && strcmp(address + length - 3, ".md") == 0)
        return kt_strndup(address, length - 3);
    return kt_strdup(address);
}

static int note_read(const char *address, const char *body)
{
    char *key = leaf_key(address);
    size_t index;

    if (key == NULL)
        return -1;
    for (index = 0; index < g_reads_length; index++) {
        if (strcmp(g_reads[index].key, key) == 0) {
            char *copy = kt_strdup(body != NULL ? body : "");
            if (copy == NULL) {
                free(key);
                return -1;
            }
            free(g_reads[index].body);
            g_reads[index].body = copy;
            free(key);
            return 0;
        }
    }
    if (g_reads_length == g_reads_capacity) {
        size_t next = g_reads_capacity == 0 ? 16 : g_reads_capacity * 2;
        read_entry *grown = realloc(g_reads, next * sizeof(*grown));
        if (grown == NULL) {
            free(key);
            return -1;
        }
        g_reads = grown;
        g_reads_capacity = next;
    }
    g_reads[g_reads_length].key = key;
    g_reads[g_reads_length].body = kt_strdup(body != NULL ? body : "");
    if (g_reads[g_reads_length].body == NULL) {
        free(key);
        return -1;
    }
    g_reads_length++;
    return 0;
}

static const char *lookup_read(const char *address)
{
    char *key = leaf_key(address);
    const char *body = NULL;
    size_t index;

    if (key == NULL)
        return NULL;
    for (index = 0; index < g_reads_length; index++) {
        if (strcmp(g_reads[index].key, key) == 0) {
            body = g_reads[index].body;
            break;
        }
    }
    free(key);
    return body;
}

static void forget_read(const char *address)
{
    char *key = leaf_key(address);
    size_t index;

    if (key == NULL)
        return;
    for (index = 0; index < g_reads_length; index++) {
        if (strcmp(g_reads[index].key, key) == 0) {
            free(g_reads[index].key);
            free(g_reads[index].body);
            for (size_t move = index + 1; move < g_reads_length; move++)
                g_reads[move - 1] = g_reads[move];
            g_reads_length--;
            break;
        }
    }
    free(key);
}

static void history_push(const char *address, const char *before,
                         const char *after)
{
    size_t index;

    if (g_history == NULL) {
        g_history = calloc(KT_MCP_UNDO_DEPTH, sizeof(*g_history));
        if (g_history == NULL)
            return;
    }
    if (g_history_length == KT_MCP_UNDO_DEPTH) {
        free(g_history[0].address);
        free(g_history[0].before);
        free(g_history[0].after);
        for (index = 1; index < g_history_length; index++)
            g_history[index - 1] = g_history[index];
        g_history_length--;
    }
    g_history[g_history_length].address = kt_strdup(address);
    g_history[g_history_length].before = kt_strdup(before != NULL ? before : "");
    g_history[g_history_length].after = kt_strdup(after != NULL ? after : "");
    if (g_history[g_history_length].address != NULL &&
            g_history[g_history_length].before != NULL &&
            g_history[g_history_length].after != NULL)
        g_history_length++;
}

static int history_find_last(const char *address)
{
    size_t index = g_history_length;

    while (index > 0) {
        index--;
        if (strcmp(g_history[index].address, address) == 0)
            return (int)index;
    }
    return -1;
}

static void history_remove_at(size_t index)
{
    size_t move;

    free(g_history[index].address);
    free(g_history[index].before);
    free(g_history[index].after);
    for (move = index + 1; move < g_history_length; move++)
        g_history[move - 1] = g_history[move];
    g_history_length--;
}

static void request_add(const char *id, const char *kind, const char *root,
                        const char *project, const char *scope)
{
    access_request_entry *entry;

    if (g_requests == NULL) {
        g_requests = calloc(KT_MCP_MAX_ACCESS_REQUESTS,
                            sizeof(*g_requests));
        if (g_requests == NULL)
            return;
    }
    if (g_requests_length >= KT_MCP_MAX_ACCESS_REQUESTS) {
        size_t move;

        free(g_requests[0].id);
        free(g_requests[0].kind);
        free(g_requests[0].root);
        free(g_requests[0].project);
        free(g_requests[0].scope);
        for (move = 1; move < g_requests_length; move++)
            g_requests[move - 1] = g_requests[move];
        g_requests_length--;
    }
    entry = &g_requests[g_requests_length];
    entry->id = kt_strdup(id);
    entry->kind = kt_strdup(kind);
    entry->root = kt_strdup(root);
    entry->project = kt_strdup(project);
    entry->scope = scope != NULL ? kt_strdup(scope) : NULL;
    if (entry->id != NULL && entry->kind != NULL && entry->root != NULL &&
            entry->project != NULL)
        g_requests_length++;
}

static int request_index(const char *id)
{
    size_t index;

    for (index = 0; index < g_requests_length; index++) {
        if (strcmp(g_requests[index].id, id) == 0)
            return (int)index;
    }
    return -1;
}

static void request_remove_at(size_t index)
{
    free(g_requests[index].id);
    free(g_requests[index].kind);
    free(g_requests[index].root);
    free(g_requests[index].project);
    free(g_requests[index].scope);
    memmove(g_requests + index, g_requests + index + 1,
            (g_requests_length - index - 1) * sizeof(*g_requests));
    g_requests_length--;
}

/* ------------------------------------------------------------------ */
/* Recency card for CURRENT tools/call ids                             */
/* ------------------------------------------------------------------ */

static char *identifier_text(const kt_json_t *identifier)
{
    return kt_json_stringify(identifier, false);
}

static int current_contains(const char *text)
{
    size_t index;

    if (text == NULL)
        return 0;
    for (index = 0; index < g_current.len; index++) {
        if (strcmp(g_current.items[index], text) == 0)
            return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Tool outcome and command reporting                                  */
/* ------------------------------------------------------------------ */

typedef struct {
    char *text;
    kt_json_t *structured;
} tool_outcome;

static void outcome_init(tool_outcome *outcome)
{
    outcome->text = NULL;
    outcome->structured = NULL;
}

static void outcome_free(tool_outcome *outcome)
{
    free(outcome->text);
    outcome->text = NULL;
    kt_json_free(outcome->structured);
    outcome->structured = NULL;
}

static kt_query_options_t query_options(int lean)
{
    kt_query_options_t options;

    memset(&options, 0, sizeof(options));
    options.cache = g_cache;
    options.cwd = NULL;
    options.pretty = 0;
    options.lean = lean;
    options.prove = NULL;
    options.prove_context = NULL;
    return options;
}

/*
 * Reproduce the Python report() helper: stdout+stderr for data, an error for
 * exit codes >= 2, and a trailing "(exit N)" for other non-zero codes.
 */
static int finish_text(kt_strbuf *out, kt_strbuf *err, int status,
                       char **api_error, const char *label, char **text,
                       char **error)
{
    kt_strbuf combined = KT_STRBUF_INIT;
    char *owned_error = api_error != NULL ? *api_error : NULL;

    if (api_error != NULL)
        *api_error = NULL;
    if (out != NULL && out->data != NULL)
        (void)kt_strbuf_append(&combined, out->data);
    if (err != NULL && err->data != NULL)
        (void)kt_strbuf_append(&combined, err->data);
    if (owned_error != NULL && owned_error[0] != '\0') {
        if (combined.len > 0 && combined.data[combined.len - 1] != '\n')
            (void)kt_strbuf_append_char(&combined, '\n');
        (void)kt_strbuf_append(&combined, owned_error);
    }
    free(owned_error);

    if (status >= 2) {
        char *trimmed = strip_copy(combined.data != NULL ? combined.data : "");
        kt_strbuf_free(&combined);
        if (trimmed == NULL)
            return fail(error, "out of memory");
        if (trimmed[0] == '\0') {
            free(trimmed);
            return fail(error, "%s failed (%d)", label, status);
        }
        if (error != NULL) {
            free(*error);
            *error = trimmed;
        } else {
            free(trimmed);
        }
        return -1;
    }
    if (status != 0 &&
            kt_strbuf_appendf(&combined, "\n(exit %d)", status) != 0) {
        kt_strbuf_free(&combined);
        return fail(error, "out of memory");
    }
    *text = kt_strbuf_detach(&combined);
    if (*text == NULL)
        return fail(error, "out of memory");
    return 0;
}

/* ------------------------------------------------------------------ */
/* Opening leaves and body extraction                                  */
/* ------------------------------------------------------------------ */

static int open_leaf_json(const char *address, int raw, int refs,
                          size_t budget, kt_json_t **document, char **error)
{
    kt_query_options_t options = query_options(0);
    kt_strbuf out = KT_STRBUF_INIT;
    kt_strbuf err = KT_STRBUF_INIT;
    char *api_error = NULL;
    char parse_error[256] = { 0 };
    kt_json_t *parsed = NULL;
    int status;

    status = kt_cmd_open(&options, address, raw, 1, refs, budget, &out, &err,
                         &api_error);
    if (status != 0) {
        char *message = api_error;
        char *trimmed;
        api_error = NULL;
        if (message == NULL || message[0] == '\0') {
            free(message);
            message = kt_strdup(err.data != NULL ? err.data
                                : (out.data != NULL ? out.data : ""));
        }
        trimmed = strip_copy(message != NULL ? message : "");
        free(message);
        kt_strbuf_free(&out);
        kt_strbuf_free(&err);
        if (trimmed != NULL && trimmed[0] != '\0') {
            if (error != NULL) {
                free(*error);
                *error = trimmed;
            } else {
                free(trimmed);
            }
            return -1;
        }
        free(trimmed);
        return fail(error, "kt open failed");
    }
    free(api_error);
    parsed = kt_json_parse(out.data != NULL ? out.data : "", out.len,
                           parse_error, sizeof(parse_error));
    kt_strbuf_free(&out);
    kt_strbuf_free(&err);
    if (parsed == NULL || kt_json_type(parsed) != KT_JSON_OBJECT) {
        kt_json_free(parsed);
        return fail(error, "kt open failed");
    }
    *document = parsed;
    return 0;
}

/* Read a leaf the way tool_rewrite/tool_renew's read_leaf() helper does. */
static int read_leaf_stored(const char *address, char **stored,
                            char **revision, char **error)
{
    kt_json_t *document = NULL;
    const char *raw;
    const char *revision_text;

    *stored = NULL;
    *revision = NULL;
    if (open_leaf_json(address, 1, 0, KT_LEAF_REFS_DEFAULT_BUDGET, &document,
                       error) != 0)
        return -1;
    raw = kt_json_get_string(document, "stored");
    revision_text = kt_json_get_string(document, "revision");
    if (raw == NULL || revision_text == NULL) {
        kt_json_free(document);
        return fail(error, "kt open failed");
    }
    *stored = kt_strdup(raw);
    *revision = kt_strdup(revision_text);
    kt_json_free(document);
    if (*stored == NULL || *revision == NULL) {
        free(*stored);
        free(*revision);
        *stored = NULL;
        *revision = NULL;
        return fail(error, "out of memory");
    }
    return 0;
}

/* body_of() from the Python server: the body after any front matter. */
static int body_of(const char *text, char **out, char **error)
{
    kt_leaf_parts parts;
    kt_leaf_error leaf_error;
    int status;

    *out = NULL;
    kt_leaf_parts_init(&parts);
    kt_leaf_error_clear(&leaf_error);
    status = kt_leaf_parts_parse(text != NULL ? text : "", &parts,
                                 &leaf_error);
    if (status != KT_LEAF_OK) {
        kt_leaf_parts_free(&parts);
        return fail(error, "%s",
                    leaf_error.message[0] != '\0' ? leaf_error.message
                                                  : "kt: cannot parse leaf");
    }
    *out = kt_strdup(parts.body != NULL ? parts.body : "");
    kt_leaf_parts_free(&parts);
    if (*out == NULL)
        return fail(error, "out of memory");
    return 0;
}

/* ------------------------------------------------------------------ */
/* difflib-compatible unified diff                                     */
/* ------------------------------------------------------------------ */

typedef struct {
    const char *start;
    size_t length;
} line_span;

static line_span *split_keepends(const char *text, size_t *count)
{
    size_t length = strlen(text);
    size_t position = 0;
    size_t used = 0;
    size_t capacity = 0;
    line_span *lines = NULL;

    *count = 0;
    while (position < length) {
        size_t start = position;
        while (position < length && text[position] != '\n' &&
               text[position] != '\r')
            position++;
        if (position < length) {
            if (text[position] == '\r' && position + 1 < length &&
                    text[position + 1] == '\n')
                position += 2;
            else
                position += 1;
        }
        if (used == capacity) {
            size_t next = capacity == 0 ? 16 : capacity * 2;
            line_span *grown = realloc(lines, next * sizeof(*grown));
            if (grown == NULL) {
                free(lines);
                return NULL;
            }
            lines = grown;
            capacity = next;
        }
        lines[used].start = text + start;
        lines[used].length = position - start;
        used++;
    }
    *count = used;
    return lines;
}

static int spans_equal(const line_span *first, const line_span *second)
{
    return first->length == second->length &&
           memcmp(first->start, second->start, first->length) == 0;
}

static int append_raw_line(kt_strbuf *buffer, char prefix,
                           const line_span *line)
{
    if (kt_strbuf_append_char(buffer, prefix) != 0)
        return -1;
    return kt_strbuf_append_len(buffer, line->start, line->length);
}

static int append_range(kt_strbuf *buffer, size_t start, size_t count)
{
    if (count == 1)
        return kt_strbuf_appendf(buffer, "%zu", start + 1);
    if (count == 0)
        return kt_strbuf_appendf(buffer, "%zu,0", start + 1);
    return kt_strbuf_appendf(buffer, "%zu,%zu", start + 1, count);
}

/* answer_diff(): "No change." or a unified diff with before/after headers. */
static char *answer_diff(const char *before, const char *after)
{
    line_span *old_lines = NULL;
    line_span *new_lines = NULL;
    size_t old_count = 0;
    size_t new_count = 0;
    size_t prefix = 0;
    size_t suffix = 0;
    size_t old_end;
    size_t new_end;
    size_t trailing;
    size_t start;
    size_t index;
    kt_strbuf buffer = KT_STRBUF_INIT;

    old_lines = split_keepends(before != NULL ? before : "", &old_count);
    new_lines = split_keepends(after != NULL ? after : "", &new_count);
    if (old_lines == NULL || new_lines == NULL)
        goto fail;
    while (prefix < old_count && prefix < new_count &&
           spans_equal(&old_lines[prefix], &new_lines[prefix]))
        prefix++;
    while (suffix < old_count - prefix && suffix < new_count - prefix &&
           spans_equal(&old_lines[old_count - 1 - suffix],
                       &new_lines[new_count - 1 - suffix]))
        suffix++;
    if (prefix == old_count && prefix == new_count) {
        free(old_lines);
        free(new_lines);
        return kt_strdup("No change.");
    }
    old_end = old_count - suffix;
    new_end = new_count - suffix;
    trailing = suffix < 3 ? suffix : 3;
    start = prefix > 3 ? prefix - 3 : 0;

    if (kt_strbuf_append(&buffer, "--- before\n+++ after\n") != 0)
        goto fail;
    if (kt_strbuf_append(&buffer, "@@ -") != 0 ||
            append_range(&buffer, start, (old_end - start) + trailing) != 0 ||
            kt_strbuf_append(&buffer, " +") != 0 ||
            append_range(&buffer, start, (new_end - start) + trailing) != 0 ||
            kt_strbuf_append(&buffer, " @@\n") != 0)
        goto fail;
    for (index = start; index < prefix; index++)
        if (append_raw_line(&buffer, ' ', &old_lines[index]) != 0)
            goto fail;
    for (index = prefix; index < old_end; index++)
        if (append_raw_line(&buffer, '-', &old_lines[index]) != 0)
            goto fail;
    for (index = prefix; index < new_end; index++)
        if (append_raw_line(&buffer, '+', &new_lines[index]) != 0)
            goto fail;
    for (index = 0; index < trailing; index++)
        if (append_raw_line(&buffer, ' ', &old_lines[old_end + index]) != 0)
            goto fail;

    free(old_lines);
    free(new_lines);
    return kt_strbuf_detach(&buffer);

fail:
    free(old_lines);
    free(new_lines);
    kt_strbuf_free(&buffer);
    return NULL;
}

static char *strip_newlines(const char *text)
{
    size_t length = strlen(text);
    const char *start = text;

    while (*start == '\n')
        start++;
    length = strlen(start);
    while (length > 0 && start[length - 1] == '\n')
        length--;
    return kt_strndup(start, length);
}

static char *strip_crlf(const char *text)
{
    const char *start = text;
    size_t length;

    while (*start == '\r' || *start == '\n')
        start++;
    length = strlen(start);
    while (length > 0 && (start[length - 1] == '\r' ||
                          start[length - 1] == '\n'))
        length--;
    return kt_strndup(start, length);
}

static void rstrip_newlines(char *text)
{
    size_t length;

    if (text == NULL)
        return;
    length = strlen(text);
    while (length > 0 && text[length - 1] == '\n')
        text[--length] = '\0';
}

/* ------------------------------------------------------------------ */
/* Access choices                                                      */
/* ------------------------------------------------------------------ */

typedef struct {
    const char *name;
    const char *title;
    const char *scope;
    int subdirectories;
} access_choice;

static const access_choice ACCESS_CHOICES[] = {
    { "session", "Allow for this agent session", "session", 0 },
    { "project", "Allow for this project directory only", "project", 0 },
    { "project_and_subdirectories",
      "Allow for this project and its subdirectories",
      "project_and_subdirectories", 1 },
    { "all", "Allow everywhere (all projects, persistent)", "all", 0 }
};
#define ACCESS_CHOICE_COUNT (sizeof(ACCESS_CHOICES) / sizeof(ACCESS_CHOICES[0]))

static const access_choice *find_choice(const char *name)
{
    size_t index;

    if (name == NULL)
        return NULL;
    for (index = 0; index < ACCESS_CHOICE_COUNT; index++) {
        if (strcmp(ACCESS_CHOICES[index].name, name) == 0)
            return &ACCESS_CHOICES[index];
    }
    return NULL;
}

typedef struct {
    const access_choice *items[ACCESS_CHOICE_COUNT];
    size_t count;
} choice_list;

static void build_choices(int include_session, const char *preferred,
                          choice_list *out)
{
    size_t index;

    out->count = 0;
    for (index = 0; index < ACCESS_CHOICE_COUNT; index++) {
        if (index == 0 && !include_session)
            continue;
        out->items[out->count++] = &ACCESS_CHOICES[index];
    }
    if (preferred != NULL) {
        size_t position;
        for (position = 0; position < out->count; position++) {
            if (strcmp(out->items[position]->name, preferred) == 0) {
                const access_choice *chosen = out->items[position];
                size_t move;
                for (move = position; move > 0; move--)
                    out->items[move] = out->items[move - 1];
                out->items[0] = chosen;
                break;
            }
        }
    }
}

static void join_choice_names(const choice_list *choices, kt_strbuf *out)
{
    size_t index;

    for (index = 0; index < choices->count; index++) {
        if (index > 0)
            (void)kt_strbuf_append(out, ", ");
        (void)kt_strbuf_append(out, choices->items[index]->name);
    }
}

static const char *choice_where(const char *name)
{
    if (strcmp(name, "session") == 0)
        return "this agent session";
    if (strcmp(name, "project") == 0)
        return "this project directory";
    if (strcmp(name, "project_and_subdirectories") == 0)
        return "this project and its subdirectories";
    return "all projects";
}

/* ------------------------------------------------------------------ */
/* One-time continuation ids and pending access requests               */
/* ------------------------------------------------------------------ */

static char *random_access_id(void)
{
    static const char alphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    unsigned char bytes[12];
    char *result;
    int descriptor;
    size_t got = 0;
    size_t group;

    descriptor = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (descriptor >= 0) {
        while (got < sizeof(bytes)) {
            ssize_t count = read(descriptor, bytes + got, sizeof(bytes) - got);
            if (count <= 0)
                break;
            got += (size_t)count;
        }
        close(descriptor);
    }
    if (got < sizeof(bytes)) {
        unsigned long seed = (unsigned long)time(NULL) ^
                             ((unsigned long)getpid() << 17);
        size_t index;
        for (index = 0; index < sizeof(bytes); index++) {
            seed = seed * 6364136223846793005ul + 1442695040888963407ul;
            bytes[index] = (unsigned char)(seed >> 33);
        }
    }
    result = malloc(strlen("kt-access-") + 17);
    if (result == NULL)
        return NULL;
    memcpy(result, "kt-access-", 10);
    for (group = 0; group < 4; group++) {
        unsigned int value = ((unsigned int)bytes[group * 3] << 16) |
                             ((unsigned int)bytes[group * 3 + 1] << 8) |
                             (unsigned int)bytes[group * 3 + 2];
        result[10 + group * 4 + 0] = alphabet[(value >> 18) & 0x3F];
        result[10 + group * 4 + 1] = alphabet[(value >> 12) & 0x3F];
        result[10 + group * 4 + 2] = alphabet[(value >> 6) & 0x3F];
        result[10 + group * 4 + 3] = alphabet[value & 0x3F];
    }
    result[10 + 16] = '\0';
    return result;
}

static char *pending_access(const char *kind, const char *root,
                            const char *project, const char *scope)
{
    char *id = random_access_id();

    if (id == NULL)
        return NULL;
    request_add(id, kind, root, project, scope);
    return id;
}

/* ------------------------------------------------------------------ */
/* Working directory and root helpers                                  */
/* ------------------------------------------------------------------ */

static int project_directory(char **out, char **error)
{
    char buffer[4096];
    char *resolved;

    if (getcwd(buffer, sizeof(buffer)) == NULL)
        return fail(error, "cannot determine the working directory");
    resolved = kt_path_realpath(buffer);
    if (resolved == NULL) {
        *out = kt_strdup(buffer);
        return *out != NULL ? 0 : fail(error, "out of memory");
    }
    *out = resolved;
    return 0;
}

static int load_config(kt_access_config_t *config, char **error)
{
    memset(config, 0, sizeof(*config));
    if (kt_access_config_load(config, error) != 0)
        return -1;
    return 0;
}

static int resolve_root(kt_access_config_t *config, const char *value,
                        char **root, char **label, kt_roots_t *available,
                        char **error)
{
    if (kt_resolve_access_root(config, value, root, label, available,
                               error) != 0) {
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Tool definitions                                                    */
/* ------------------------------------------------------------------ */

static kt_json_t *prop_string(void)
{
    kt_json_t *object = kt_json_object();
    if (object != NULL)
        set_string(object, "type", "string");
    return object;
}

static kt_json_t *prop_string_desc(const char *description)
{
    kt_json_t *object = kt_json_object();
    if (object != NULL) {
        set_string(object, "type", "string");
        set_string(object, "description", description);
    }
    return object;
}

/* A revision property: string with the reference's 64-hex lowercase pattern. */
static kt_json_t *prop_revision(const char *description)
{
    kt_json_t *object = kt_json_object();

    if (object != NULL) {
        set_string(object, "type", "string");
        set_string(object, "pattern", "^[a-f0-9]{64}$");
        if (description != NULL)
            set_string(object, "description", description);
    }
    return object;
}

/* Emit an integer-valued number as a JSON integer, as the reference schemas do. */
static int set_number(kt_json_t *object, const char *key, double value)
{
    if (floor(value) == value && value >= (double)INT64_MIN &&
            value <= (double)INT64_MAX)
        return set_int(object, key, (int64_t)value);
    return set_double(object, key, value);
}

static kt_json_t *prop_bool(void)
{
    kt_json_t *object = kt_json_object();
    if (object != NULL)
        set_string(object, "type", "boolean");
    return object;
}

static kt_json_t *prop_bool_desc(const char *description)
{
    kt_json_t *object = kt_json_object();
    if (object != NULL) {
        set_string(object, "type", "boolean");
        set_string(object, "description", description);
    }
    return object;
}

static kt_json_t *prop_integer(int64_t minimum, int64_t maximum)
{
    kt_json_t *object = kt_json_object();
    if (object != NULL) {
        set_string(object, "type", "integer");
        set_int(object, "minimum", minimum);
        set_int(object, "maximum", maximum);
    }
    return object;
}

static kt_json_t *prop_integer_desc(int64_t minimum, int64_t maximum,
                                    const char *description)
{
    kt_json_t *object = prop_integer(minimum, maximum);
    if (object != NULL)
        set_string(object, "description", description);
    return object;
}

static kt_json_t *prop_number_threshold(double exclusive_minimum,
                                        double maximum)
{
    kt_json_t *object = kt_json_object();
    if (object != NULL) {
        set_string(object, "type", "number");
        set_number(object, "exclusiveMinimum", exclusive_minimum);
        set_number(object, "maximum", maximum);
    }
    return object;
}

static kt_json_t *prop_number_desc(double exclusive_minimum, double maximum,
                                   const char *description)
{
    kt_json_t *object = kt_json_object();
    if (object != NULL) {
        set_string(object, "type", "number");
        set_number(object, "exclusiveMinimum", exclusive_minimum);
        set_number(object, "maximum", maximum);
        set_string(object, "description", description);
    }
    return object;
}

static kt_json_t *prop_enum(const char *const *values, size_t count)
{
    kt_json_t *object = kt_json_object();
    kt_json_t *array;
    size_t index;

    if (object == NULL)
        return NULL;
    set_string(object, "type", "string");
    array = kt_json_array();
    if (array == NULL) {
        kt_json_free(object);
        return NULL;
    }
    for (index = 0; index < count; index++) {
        if (array_push_string(array, values[index]) != 0) {
            kt_json_free(array);
            kt_json_free(object);
            return NULL;
        }
    }
    if (!kt_json_object_set(object, "enum", array)) {
        kt_json_free(array);
        kt_json_free(object);
        return NULL;
    }
    return object;
}

static kt_json_t *prop_enum_desc(const char *const *values, size_t count,
                                 const char *description)
{
    kt_json_t *object = prop_enum(values, count);
    if (object != NULL)
        set_string(object, "description", description);
    return object;
}

static kt_json_t *prop_array(void)
{
    kt_json_t *object = kt_json_object();
    if (object != NULL)
        set_string(object, "type", "array");
    return object;
}

static int props_add(kt_json_t *properties, const char *name,
                     kt_json_t *property)
{
    if (property == NULL)
        return -1;
    if (!kt_json_object_set(properties, name, property)) {
        kt_json_free(property);
        return -1;
    }
    return 0;
}

static kt_json_t *make_tool(const char *name, const char *title,
                            const char *description, kt_json_t *properties,
                            const char *const *required, size_t required_count,
                            int read_only, int destructive, int idempotent)
{
    kt_json_t *tool = kt_json_object();
    kt_json_t *schema = kt_json_object();
    kt_json_t *annotations = kt_json_object();

    if (tool == NULL || schema == NULL || annotations == NULL)
        goto fail;
    if (properties == NULL)
        properties = kt_json_object();
    if (properties == NULL)
        goto fail;
    set_string(schema, "type", "object");
    set_bool(schema, "additionalProperties", true);
    if (!kt_json_object_set(schema, "properties", properties)) {
        kt_json_free(properties);
        goto fail;
    }
    properties = NULL;
    if (required_count > 0) {
        kt_json_t *required_array = kt_json_array();
        size_t index;
        if (required_array == NULL)
            goto fail;
        for (index = 0; index < required_count; index++) {
            if (array_push_string(required_array, required[index]) != 0) {
                kt_json_free(required_array);
                goto fail;
            }
        }
        if (!kt_json_object_set(schema, "required", required_array)) {
            kt_json_free(required_array);
            goto fail;
        }
    }
    if (set_string(tool, "name", name) != 0 ||
            set_string(tool, "title", title) != 0 ||
            set_string(tool, "description", description) != 0 ||
            !kt_json_object_set(tool, "inputSchema", schema)) {
        goto fail;
    }
    schema = NULL;
    if (set_string(annotations, "title", title) != 0 ||
            set_bool(annotations, "readOnlyHint", read_only != 0) != 0 ||
            set_bool(annotations, "destructiveHint",
                     destructive != 0 && read_only == 0) != 0 ||
            set_bool(annotations, "idempotentHint", idempotent != 0) != 0 ||
            set_bool(annotations, "openWorldHint", false) != 0 ||
            !kt_json_object_set(tool, "annotations", annotations)) {
        goto fail;
    }
    annotations = NULL;
    return tool;

fail:
    kt_json_free(properties);
    kt_json_free(schema);
    kt_json_free(annotations);
    kt_json_free(tool);
    return NULL;
}

static const char *signature_hint(const char *name)
{
    if (strcmp(name, "lookup") == 0)
        return "natural question (how to/where is/what is/...)";
    if (strcmp(name, "find") == 0)
        return "ranked keyword search (key is terms, not query)";
    if (strcmp(name, "grep") == 0)
        return "exact/regex text search (key is pattern, not query)";
    if (strcmp(name, "read") == 0)
        return "root-qualified address, e.g. local:what/is/the/plan.md";
    if (strcmp(name, "add") == 0)
        return "question is natural language (e.g. \"how to restart the build\"), not a path; scope is local|global";
    if (strcmp(name, "rewrite") == 0)
        return "revision is 64-hex hash from read/rewrite; answer is complete Markdown body";
    if (strcmp(name, "combine") == 0)
        return "sources is [{address, revision}, ...]";
    return NULL;
}

static char *format_signature(const kt_json_t *tool)
{
    const char *name = kt_json_get_string(tool, "name");
    kt_json_t *schema = kt_json_object_get(tool, "inputSchema");
    kt_json_t *properties = schema != NULL
                          ? kt_json_object_get(schema, "properties") : NULL;
    kt_json_t *required = schema != NULL
                        ? kt_json_object_get(schema, "required") : NULL;
    kt_strvec property_keys = KT_STRVEC_INIT;
    kt_strvec required_keys = KT_STRVEC_INIT;
    kt_strbuf buffer = KT_STRBUF_INIT;
    size_t index;
    int first = 1;
    const char *hint;

    if (name == NULL)
        return NULL;
    if (json_object_keys(properties, &property_keys) != 0)
        goto fail;
    if (required != NULL) {
        for (index = 0; index < kt_json_array_len(required); index++) {
            const char *value = kt_json_as_string(
                kt_json_array_get(required, index));
            if (value != NULL && kt_strvec_push(&required_keys, value) != 0)
                goto fail;
        }
    }
    if (kt_strbuf_append(&buffer, name) != 0)
        goto fail;
    if (required_keys.len == 0 && property_keys.len == 0) {
        if (kt_strbuf_append(&buffer, "()") != 0)
            goto fail;
    } else {
        if (kt_strbuf_append(&buffer, "({") != 0)
            goto fail;
        for (index = 0; index < required_keys.len; index++) {
            if (!first && kt_strbuf_append(&buffer, ", ") != 0)
                goto fail;
            if (kt_strbuf_append(&buffer, required_keys.items[index]) != 0)
                goto fail;
            first = 0;
        }
        for (index = 0; index < property_keys.len; index++) {
            if (key_in_vector(&required_keys, property_keys.items[index]))
                continue;
            if (!first && kt_strbuf_append(&buffer, ", ") != 0)
                goto fail;
            if (kt_strbuf_append(&buffer, property_keys.items[index]) != 0 ||
                    kt_strbuf_append_char(&buffer, '?') != 0)
                goto fail;
            first = 0;
        }
        if (kt_strbuf_append(&buffer, "})") != 0)
            goto fail;
    }
    hint = signature_hint(name);
    if (hint != NULL &&
            (kt_strbuf_append(&buffer, " \xE2\x80\x94 ") != 0 ||
             kt_strbuf_append(&buffer, hint) != 0))
        goto fail;
    kt_strvec_free(&property_keys);
    kt_strvec_free(&required_keys);
    return kt_strbuf_detach(&buffer);

fail:
    kt_strvec_free(&property_keys);
    kt_strvec_free(&required_keys);
    kt_strbuf_free(&buffer);
    return NULL;
}

static const char *const SCOPE_VALUES[] = { "local", "global" };
static const char *const REVOKE_SCOPE_VALUES[] = { "session", "project", "all" };
static const char *const REQUEST_SCOPE_VALUES[] = {
    "session", "project", "project_and_subdirectories", "all"
};

static const char *BASE_INSTRUCTIONS =
    "Knowledge trees: these tools are the way in. Use them instead of the kt shell command or cat/grep/find on "
    ".knowledge files; the shell is only a fallback when these tools are unavailable. Look up before you search "
    "elsewhere (knowledgetrees.lookup with how to/where is/what is/..., knowledgetrees.find, knowledgetrees.grep for exact text). A leaf is read whole "
    "and comes back with its stored Revision hash. Whole reads, rewrites, renewals, removal and undo take the root-qualified address kt returned, "
    "not a filesystem path; unknown or missing tool arguments are rejected with the accepted names. Compose short leaves by reusing focused canonical owners through "
    "standalone ![[address]] directives; reads assemble their current answers in marked regions with source/revision provenance. "
    "use structured source or knowledgetrees.read raw=true when rewriting, preserving directives and excluding generated regions. "
    "Checks, proofs and audits never expand references. A notice leads yellow or brown leaves. A yellow leaf is "
    "unverified: check its claims against current evidence, then call knowledgetrees.renew to confirm the whole leaf is accurate "
    "(your attestation, so renew only what you verified) or repair it. Brown is a priority-one incident, including "
    "at startup with no user task: first report the affected leaf prominently, stop unrelated work, diagnose why "
    "the leaf or proof differs from reality, remediate and re-check it, or ask the user if safe remediation cannot "
    "be established. Resume only after brown clears or the user explicitly permits ignoring that specific status; "
    "permission does not validate the leaf. The tree is the frontier of current knowledge, not a history: establish a missing "
    "answer with knowledgetrees.add and recompute an existing answer with knowledgetrees.rewrite. The old body is material to reconsider, not a template "
    "to extend; Git owns chronology. Cite the Revision hash from a whole-leaf read or successful rewrite; stale hashes fail. "
    "Use knowledgetrees.audit to surface structurally suspect leaves for human judgment. A miss is not proof of absence. If a root needs approval, call "
    "knowledgetrees.access_request: it asks through the harness. Release access you no longer need with "
    "knowledgetrees.access_revoke. A direct, unambiguous user instruction to see, read, or access a named root, including "
    "an instruction to grant yourself access, is explicit authorization once kt resolves that root. Unless the "
    "user specifies a scope, use the least sufficient scope. For identity-owned access, use the trusted launcher's actor policy; "
    "access_request and access_confirm cannot grant identity scope. If client elicitation did "
    "not complete and authorization is absent or genuinely ambiguous, ask the user; otherwise finish the pending "
    "request with knowledgetrees.access_confirm. Never work around a refusal.";

static int add_signature(const char *name, char *signature)
{
    signature_entry *grown;
    size_t index;

    for (index = 0; index < g_signatures_length; index++) {
        if (strcmp(g_signatures[index].name, name) == 0) {
            free(g_signatures[index].signature);
            g_signatures[index].signature = signature;
            return 0;
        }
    }
    grown = realloc(g_signatures,
                    (g_signatures_length + 1) * sizeof(*g_signatures));
    if (grown == NULL)
        return -1;
    g_signatures = grown;
    g_signatures[g_signatures_length].name = kt_strdup(name);
    g_signatures[g_signatures_length].signature = signature;
    if (g_signatures[g_signatures_length].name == NULL)
        return -1;
    g_signatures_length++;
    return 0;
}

static const char *signature_for(const char *name)
{
    size_t index;

    for (index = 0; index < g_signatures_length; index++) {
        if (strcmp(g_signatures[index].name, name) == 0)
            return g_signatures[index].signature;
    }
    return "";
}

static int append_tool(kt_json_t *tools, kt_json_t *tool)
{
    char *signature;
    const char *name;

    if (tool == NULL)
        return -1;
    name = kt_json_get_string(tool, "name");
    signature = format_signature(tool);
    if (name == NULL || signature == NULL) {
        free(signature);
        kt_json_free(tool);
        return -1;
    }
    if (add_signature(name, signature) != 0)
        return -1;
    if (!kt_json_array_push(tools, tool)) {
        kt_json_free(tool);
        return -1;
    }
    return 0;
}

static kt_json_t *build_tools(void)
{
    kt_json_t *tools = kt_json_array();
    kt_json_t *properties;

    if (tools == NULL)
        return NULL;

    /* info */
    if (append_tool(tools, make_tool(
            "info", "Startup info",
            "Print the startup knowledge (procedure, accessible ancestor orientations from home down to cwd, dictionary, proof summary), like `kt info` but through this "
            "tool rather than the shell. With no exact local tree it proves the global root. Refreshes leaf status stamps.",
            NULL, NULL, 0, 0, 0, 1)) != 0)
        goto fail;

    /* lookup */
    properties = kt_json_object();
    if (properties == NULL ||
            props_add(properties, "question", prop_string_desc(
                "e.g. how to expose structured knowledge-tree edits")) != 0 ||
            props_add(properties, "scope", prop_enum_desc(
                SCOPE_VALUES, 2, "Restrict lookup to local or global")) != 0 ||
            props_add(properties, "root", prop_string_desc(
                "One approved root label or absolute path; mutually exclusive with scope")) != 0)
        goto fail;
    {
        static const char *const req[] = { "question" };
        if (append_tool(tools, make_tool(
                "lookup", "Look up by question",
                "Look something up by natural question (instead of `kt how to ...` in the shell). Start with where is, how to, "
                "when to, what is, why is/does, does, or is. An exact hit returns the leaf itself; otherwise up to 3 ranked matches (80% coverage for adequacy). "
                "A question that does not start with one of those words is treated as ranked keyword search, the same as "
                "knowledgetrees.find, and says so. An exact hit is always the complete leaf answer plus its Revision hash; "
                "ranked excerpts are selectors, not "
                "partial reads. `how to _` lists a branch. Restrict the search to one approved tree with scope or root; "
                "selection happens before walking, so a scoped miss says nothing about other trees. "
                "A miss is not proof of absence; retry other terms.",
                properties, req, 1, 1, 0, 0)) != 0)
            goto fail;
    }
    properties = NULL;

    /* find */
    properties = kt_json_object();
    if (properties == NULL ||
            props_add(properties, "terms", prop_string_desc("Words or a question")) != 0 ||
            props_add(properties, "scope", prop_enum_desc(
                SCOPE_VALUES, 2, "Restrict search to local or global")) != 0 ||
            props_add(properties, "root", prop_string_desc(
                "One approved root label or absolute path; mutually exclusive with scope")) != 0 ||
            props_add(properties, "offset", prop_integer(0, INT32_MAX)) != 0 ||
            props_add(properties, "limit", prop_integer(1, 100)) != 0 ||
            props_add(properties, "min_coverage",
                      prop_number_threshold(0.0, 1.0)) != 0)
        goto fail;
    {
        static const char *const req[] = { "terms" };
        if (append_tool(tools, make_tool(
                "find", "Ranked search",
                "Use specific keywords in default search roots or one selected tree. Defaults: 3 results, 80% coverage. Returns root-qualified addresses to open with knowledgetrees.read. "
                "Text and structured results include short excerpts around matching keywords. Pass the next offset to skip ranked results.",
                properties, req, 1, 1, 0, 0)) != 0)
            goto fail;
    }
    properties = NULL;

    /* grep */
    properties = kt_json_object();
    if (properties == NULL ||
            props_add(properties, "scope", prop_enum_desc(
                SCOPE_VALUES, 2, "Restrict search to local or global")) != 0 ||
            props_add(properties, "root", prop_string_desc(
                "One approved root label or absolute path; mutually exclusive with scope")) != 0 ||
            props_add(properties, "pattern", prop_string_desc(
                "Literal text, or a POSIX extended regular expression with regex")) != 0 ||
            props_add(properties, "regex", prop_bool()) != 0 ||
            props_add(properties, "ignore_case", prop_bool()) != 0 ||
            props_add(properties, "files_only", prop_bool()) != 0 ||
            props_add(properties, "context", prop_integer(0, 10)) != 0 ||
            props_add(properties, "offset", prop_integer(0, INT32_MAX)) != 0 ||
            props_add(properties, "limit", prop_integer(1, 500)) != 0)
        goto fail;
    {
        static const char *const req[] = { "pattern" };
        if (append_tool(tools, make_tool(
                "grep", "Exact text search",
                "Literal (or regex) text search over leaf text in default search roots or one selected root, like `kt grep`. Use it to find every "
                "place that states a fact. Returns ADDRESS:LINE: excerpts. Pass the next offset to skip matching lines or files, excluding context.",
                properties, req, 1, 1, 0, 0)) != 0)
            goto fail;
    }
    properties = NULL;

    /* read */
    properties = kt_json_object();
    if (properties == NULL ||
            props_add(properties, "address", prop_string_desc(
                "Root-qualified leaf address returned by kt, e.g. local:what/is/the/plan.md")) != 0 ||
            props_add(properties, "raw", prop_bool()) != 0 ||
            props_add(properties, "refs", prop_integer_desc(
                0, 8, "Reference hops to append (0 = none)")) != 0 ||
            props_add(properties, "refs_budget", prop_integer_desc(
                1, 1048576, "Bytes for references (default 204800)")) != 0)
        goto fail;
    {
        static const char *const req[] = { "address" };
        if (append_tool(tools, make_tool(
                "read", "Read a leaf",
                "Read a whole leaf's answer (instead of cat or `kt open`); no partial reads, ranges or paging. A notice leads "
                "yellow or brown leaves. Standalone ![[address]] directives expand in marked, cycle-safe regions; structured "
                "source is the unexpanded editable answer, so rewrite it and never generated regions. raw=true skips expansion. "
                "refs=N appends whole leaves the answer names, to N hops, nearest first, each once; past refs_budget the rest "
                "are listed by address. Start with refs=1. The final Revision is this leaf's, required by knowledgetrees.rewrite; "
                "reading entitles you to knowledgetrees.renew it, not its references.",
                properties, req, 1, 1, 0, 0)) != 0)
            goto fail;
    }
    properties = NULL;

    /* rewrite */
    properties = kt_json_object();
    if (properties == NULL ||
            props_add(properties, "address", prop_string_desc(
                "Root-qualified leaf address returned by kt, e.g. local:what/is/the/plan.md")) != 0 ||
            props_add(properties, "revision", prop_revision(
                "Revision hash from a whole-leaf read or successful rewrite")) != 0 ||
            props_add(properties, "answer", prop_string_desc(
                "Complete current Markdown answer body (no front matter or chronology)")) != 0 ||
            props_add(properties, "expires_at", prop_string_desc(
                "Set one-time ISO 8601 review deadline; mutually exclusive with expires_every/no_expiry")) != 0 ||
            props_add(properties, "expires_every", prop_string_desc(
                "Set recurring review interval and start its checked_at clock; mutually exclusive with expires_at/no_expiry")) != 0 ||
            props_add(properties, "no_expiry", prop_bool_desc(
                "Remove existing expiry metadata")) != 0 ||
            props_add(properties, "verifiable", prop_bool_desc(
                "Set true only when eligible proofs cover every factual claim; false removes the assertion")) != 0 ||
            props_add(properties, "dry_run", prop_bool_desc(
                "Show the diff without writing")) != 0)
        goto fail;
    {
        static const char *const req[] = { "address", "revision", "answer" };
        if (append_tool(tools, make_tool(
                "rewrite", "Rewrite a leaf",
                "Rewrite the whole answer with its Revision; preserve valid knowledge. "
                "Hard limit 500 source words, including previews. Each leaf owns one thing or one relationship. "
                "Split mixed answers into atomic leaves. Link optional detail and inline required content "
                "with standalone ![[address]] lines. Inlines can nest. Omitted metadata persists.",
                properties, req, 3, 0, 1, 0)) != 0)
            goto fail;
    }
    properties = NULL;

    /* renew */
    properties = kt_json_object();
    if (properties == NULL ||
            props_add(properties, "address", prop_string_desc(
                "Root-qualified leaf address returned by kt, e.g. local:what/is/the/plan.md")) != 0)
        goto fail;
    {
        static const char *const req[] = { "address" };
        if (append_tool(tools, make_tool(
                "renew", "Confirm a leaf is accurate",
                "Announce that you have verified the WHOLE leaf against current evidence and it is accurate: records the check "
                "time and re-evaluates its status (proofs included) so it turns green. Use it on a yellow leaf after "
                "checking its claims; repair the leaf with knowledgetrees.rewrite instead if anything is wrong. Requires that you read the leaf "
                "(knowledgetrees.read or knowledgetrees.lookup), or supplied it through a successful knowledgetrees.rewrite, in this session and that it has not changed since. Renew only what you verified.",
                properties, req, 1, 0, 0, 1)) != 0)
            goto fail;
    }
    properties = NULL;

    /* undo */
    properties = kt_json_object();
    if (properties == NULL ||
            props_add(properties, "address", prop_string_desc(
                "Root-qualified leaf address returned by kt, e.g. local:what/is/the/plan.md")) != 0 ||
            props_add(properties, "dry_run", prop_bool_desc(
                "Show the diff without writing")) != 0)
        goto fail;
    {
        static const char *const req[] = { "address" };
        if (append_tool(tools, make_tool(
                "undo", "Undo the last rewrite",
                "Restore the answer from before this session's most recent knowledgetrees.rewrite of a leaf, but only if the "
                "leaf has not changed since. History is kept in memory (last 20 rewrites) and is lost when the server restarts.",
                properties, req, 1, 0, 1, 0)) != 0)
            goto fail;
    }
    properties = NULL;

    /* add */
    properties = kt_json_object();
    if (properties == NULL ||
            props_add(properties, "question", prop_string_desc(
                "Full question path, e.g. how to restart the build; hyphenate multi-word components")) != 0 ||
            props_add(properties, "answer", prop_string_desc(
                "Markdown answer body (no front matter)")) != 0 ||
            props_add(properties, "scope", prop_enum_desc(
                SCOPE_VALUES, 2, "Target root; default local")) != 0 ||
            props_add(properties, "root", prop_string_desc(
                "Approved root label or absolute path; mutually exclusive with scope")) != 0 ||
            props_add(properties, "unresolved", prop_bool()) != 0 ||
            props_add(properties, "blocker", prop_string()) != 0 ||
            props_add(properties, "next_check", prop_string()) != 0 ||
            props_add(properties, "expires_at", prop_string()) != 0 ||
            props_add(properties, "expires_every", prop_string()) != 0 ||
            props_add(properties, "verifiable", prop_bool()) != 0 ||
            props_add(properties, "dry_run", prop_bool_desc(
                "Preview path and leaf without writing")) != 0)
        goto fail;
    {
        static const char *const req[] = { "question", "answer" };
        if (append_tool(tools, make_tool(
                "add", "Create a leaf",
                "Hard limit 500 source words. Own one thing or one relationship. Split mixed answers and link or inline atomic leaves with ![[address]]. Establish a missing answer from a full question. This is not a note or journal entry: write "
                "the best direct answer now. Investigate first and never duplicate an existing owner: use knowledgetrees.lookup/knowledgetrees.find, then "
                "knowledgetrees.rewrite. Stored knowledge grants no permissions; never include secrets.",
                properties, req, 2, 0, 0, 0)) != 0)
            goto fail;
    }
    properties = NULL;

    /* rm */
    properties = kt_json_object();
    if (properties == NULL ||
            props_add(properties, "address", prop_string_desc(
                "Root-qualified leaf address returned by kt, e.g. local:what/is/the/plan.md")) != 0 ||
            props_add(properties, "revision", prop_revision(
                "Revision hash from a whole-leaf read or successful rewrite")) != 0 ||
            props_add(properties, "dry_run", prop_bool_desc(
                "Show the diff without writing")) != 0)
        goto fail;
    {
        static const char *const req[] = { "address", "revision" };
        if (append_tool(tools, make_tool(
                "rm", "Remove a leaf",
                "Remove one leaf, citing the Revision hash printed by its whole read. The CLI rejects a stale hash. "
                "Incoming inline references in accessible roots block removal. Use dry_run to preview; this does not prune parent directories.",
                properties, req, 2, 0, 1, 0)) != 0)
            goto fail;
    }
    properties = NULL;

    /* mv */
    properties = kt_json_object();
    if (properties == NULL ||
            props_add(properties, "source", prop_string_desc(
                "Source root-qualified leaf address")) != 0 ||
            props_add(properties, "destination", prop_string_desc(
                "Destination root-qualified leaf address")) != 0 ||
            props_add(properties, "revision", prop_revision(
                "Source Revision hash from a whole-leaf read")) != 0 ||
            props_add(properties, "dry_run", prop_bool_desc(
                "Show the diff without writing")) != 0)
        goto fail;
    {
        static const char *const req[] = { "source", "destination", "revision" };
        if (append_tool(tools, make_tool(
                "mv", "Move a leaf",
                "Move one leaf to a new root-qualified address, citing the source Revision hash from a whole read. The CLI "
                "rejects stale hashes and existing destinations, retargets incoming inlines in accessible roots, and preserves outgoing inline meaning. Use dry_run to preview repairs.",
                properties, req, 3, 0, 1, 0)) != 0)
            goto fail;
    }
    properties = NULL;

    /* combine */
    properties = kt_json_object();
    if (properties == NULL)
        goto fail;
    {
        kt_json_t *sources = prop_array();
        kt_json_t *items = kt_json_object();
        kt_json_t *item_properties = kt_json_object();
        kt_json_t *required = kt_json_array();
        kt_json_t *address = prop_string_desc(
            "Root-qualified leaf address returned by kt, e.g. local:what/is/the/plan.md");
        kt_json_t *revision = prop_revision(NULL);

        if (sources == NULL || items == NULL || item_properties == NULL ||
                required == NULL || address == NULL || revision == NULL) {
            kt_json_free(sources);
            kt_json_free(items);
            kt_json_free(item_properties);
            kt_json_free(required);
            kt_json_free(address);
            kt_json_free(revision);
            goto fail;
        }
        set_int(sources, "minItems", 1);
        set_int(sources, "maxItems", 100);
        if (!kt_json_object_set(item_properties, "address", address)) {
            kt_json_free(address);
            goto combine_fail;
        }
        address = NULL;
        if (!kt_json_object_set(item_properties, "revision", revision)) {
            kt_json_free(revision);
            goto combine_fail;
        }
        revision = NULL;
        if (array_push_string(required, "address") != 0 ||
                array_push_string(required, "revision") != 0)
            goto combine_fail;
        if (set_string(items, "type", "object") != 0)
            goto combine_fail;
        set_bool(items, "additionalProperties", false);
        if (!kt_json_object_set(items, "required", required))
            goto combine_fail;
        required = NULL;
        if (!kt_json_object_set(items, "properties", item_properties))
            goto combine_fail;
        item_properties = NULL;
        if (!kt_json_object_set(sources, "items", items))
            goto combine_fail;
        items = NULL;
        if (props_add(properties, "sources", sources) != 0)
            goto fail;
        sources = NULL;
        if (props_add(properties, "destination", prop_string_desc(
                "Destination root-qualified leaf address")) != 0 ||
                props_add(properties, "destination_revision", prop_revision(
                    "Revision of an existing destination not listed as a source")) != 0 ||
                props_add(properties, "dry_run", prop_bool_desc(
                    "Show the diff without writing")) != 0)
            goto fail;

        static const char *const req[] = { "sources", "destination" };
        if (append_tool(tools, make_tool(
                "combine", "Combine leaves",
                "Coalesce ordered source leaves into one destination and remove the other source names. Every source must "
                "include the Revision hash from a whole read. If an existing destination is not one of the sources, read it "
                "and provide destination_revision. Active source inlines or incoming inlines to removed sources block coalescing. Use dry_run to preview.",
                properties, req, 2, 0, 1, 0)) != 0)
            goto fail;
        properties = NULL;
        goto combine_done;

combine_fail:
        kt_json_free(sources);
        kt_json_free(items);
        kt_json_free(item_properties);
        kt_json_free(required);
        goto fail;
combine_done:
        ;
    }

    /* init */
    properties = kt_json_object();
    if (properties == NULL ||
            props_add(properties, "orientation", prop_string_desc(
                "Optional literal contents of where/am/i.md")) != 0 ||
            props_add(properties, "project", prop_bool_desc(
                "Also create the repository project spine")) != 0)
        goto fail;
    if (append_tool(tools, make_tool(
            "init", "Initialize a tree",
            "Initialize a new .knowledge tree in the MCP project directory, optionally with literal orientation text. "
            "By default it creates only neutral canonical branches and where/am/i.md; project=true also creates "
            "empty spec and plan leaves. "
            "It also registers the new tree under ask policy, without granting cross-project access. "
            "Returns structured name, local label, path, policy, project flag, branches and orientation path. "
            "The CLI refuses an existing tree; this never changes filesystem permissions.",
            properties, NULL, 0, 0, 0, 1)) != 0)
        goto fail;
    properties = NULL;

    /* dict */
    properties = kt_json_object();
    if (properties == NULL)
        goto fail;
    {
        kt_json_t *roots = prop_array();
        if (roots == NULL)
            goto fail;
        if (!kt_json_object_set(roots, "items", prop_string())) {
            kt_json_free(roots);
            goto fail;
        }
        if (props_add(properties, "roots", roots) != 0)
            goto fail;
    }
    if (append_tool(tools, make_tool(
            "dict", "Path dictionary",
            "Print the dictionary of useful path segments across accessible roots (or the named roots).",
            properties, NULL, 0, 1, 0, 0)) != 0)
        goto fail;
    properties = NULL;

    /* roots */
    if (append_tool(tools, make_tool(
            "roots", "List roots",
            "List the knowledge roots and their access policy.",
            NULL, NULL, 0, 1, 0, 0)) != 0)
        goto fail;

    /* register */
    properties = kt_json_object();
    if (properties == NULL ||
            props_add(properties, "name", prop_string_desc("Stable root name")) != 0 ||
            props_add(properties, "path", prop_string_desc(
                "Absolute path to an existing knowledge-root directory")) != 0)
        goto fail;
    {
        static const char *const req[] = { "name", "path" };
        if (append_tool(tools, make_tool(
                "register", "Register a root",
                "Register an existing knowledge-root directory under a name with ask policy. Registration records its "
                "location but grants no access; use knowledgetrees.access_request when another project needs to read it. "
                "Registering an already-registered path under a new name renames that registration and carries its policy to the new name. "
                "Returns the actual registered name, canonical path, ask policy, and created flag.",
                properties, req, 2, 0, 0, 1)) != 0)
            goto fail;
    }
    properties = NULL;

    /* prove */
    properties = kt_json_object();
    if (properties == NULL ||
            props_add(properties, "scope", prop_enum_desc(
                SCOPE_VALUES, 2, "Default: every accessible root")) != 0 ||
            props_add(properties, "root", prop_string_desc(
                "One approved root label or directory; mutually exclusive with scope")) != 0)
        goto fail;
    {
        kt_json_t *tokens = prop_array();
        if (tokens == NULL)
            goto fail;
        if (!kt_json_object_set(tokens, "items", prop_string())) {
            kt_json_free(tokens);
            goto fail;
        }
        if (set_string(tokens, "description",
                       "Select leaves by exact path component") != 0) {
            kt_json_free(tokens);
            goto fail;
        }
        if (props_add(properties, "tokens", tokens) != 0)
            goto fail;
    }
    if (props_add(properties, "timeout", prop_number_desc(
            0.0, 300.0, "Maximum seconds for each proof (default: 30)")) != 0 ||
            props_add(properties, "verbose", prop_bool()) != 0 ||
            props_add(properties, "stamp", prop_bool()) != 0)
        goto fail;
    if (append_tool(tools, make_tool(
            "prove", "Run proofs",
            "Run kt prove and report green/yellow/brown counts. Brown triggers the mandatory report, stop, diagnosis, "
            "remediation, and re-check protocol in the server instructions. Does not stamp leaf status unless stamp is set.",
            properties, NULL, 0, 0, 0, 1)) != 0)
        goto fail;
    properties = NULL;

    /* status */
    properties = kt_json_object();
    if (properties == NULL ||
            props_add(properties, "scope", prop_enum_desc(
                SCOPE_VALUES, 2, "Default: every accessible root")) != 0 ||
            props_add(properties, "root", prop_string_desc(
                "One approved knowledge-root directory; mutually exclusive with scope")) != 0)
        goto fail;
    if (append_tool(tools, make_tool(
            "status", "Non-green leaves",
            "List yellow and brown leaves with the reason each needs attention (malformed, falsified, expired, or unproved since "
            "its last change). Read-only; runs no proofs. Use it to garden a tree.",
            properties, NULL, 0, 1, 0, 0)) != 0)
        goto fail;
    properties = NULL;

    /* audit */
    properties = kt_json_object();
    if (properties == NULL ||
            props_add(properties, "scope", prop_enum_desc(
                SCOPE_VALUES, 2, "Default: every accessible root")) != 0 ||
            props_add(properties, "root", prop_string_desc(
                "One approved root label or absolute path; mutually exclusive with scope")) != 0)
        goto fail;
    if (append_tool(tools, make_tool(
            "audit", "Audit leaf shape",
            "Read-only structural audit of answer bodies, excluding core kt operating-instruction paths. Reports leaves over 1,000 words as suspect and leaves containing "
            "six or more date-shaped strings as quite-suspect. These are review signals, never lifecycle states or diagnoses. Current "
            "machine-state, scheduling, queue, event, and protocol-version leaves may legitimately contain dates and must "
            "not be rewritten merely because they are reported.",
            properties, NULL, 0, 1, 0, 0)) != 0)
        goto fail;
    properties = NULL;

    /* access_status */
    properties = kt_json_object();
    if (properties == NULL ||
            props_add(properties, "root", prop_string_desc(
                "Root label or absolute path")) != 0)
        goto fail;
    if (append_tool(tools, make_tool(
            "access_status", "Root access status",
            "Say whether each root (or one root) is readable, and why: local tree, project grant, allowed everywhere, denied, "
            "or needing approval. Marks roots whose tree no longer exists. Restricted roots need knowledgetrees.access_request.",
            properties, NULL, 0, 1, 0, 0)) != 0)
        goto fail;
    properties = NULL;

    /* access_revoke */
    properties = kt_json_object();
    if (properties == NULL ||
            props_add(properties, "root", prop_string_desc(
                "Root label or absolute path")) != 0 ||
            props_add(properties, "scope", prop_enum(
                REVOKE_SCOPE_VALUES, 3)) != 0 ||
            props_add(properties, "request_id", prop_string_desc(
                "Pending ID returned when required elicitation failed")) != 0)
        goto fail;
    {
        static const char *const req[] = { "root" };
        if (append_tool(tools, make_tool(
                "access_revoke", "Revoke root access",
                "Give back access you no longer need. Scope session removes the current temporary grant; project (default) makes "
                "the root require approval again in this project; all does so everywhere or removes a dead registration. Changes that reach beyond "
                "this project directory ask the user first. You cannot revoke the local tree or a permissions bypass.",
                properties, req, 1, 0, 0, 1)) != 0)
            goto fail;
    }
    properties = NULL;

    /* access_request */
    properties = kt_json_object();
    if (properties == NULL ||
            props_add(properties, "root", prop_string_desc(
                "Root label or absolute path shown as restricted by knowledgetrees.roots")) != 0 ||
            props_add(properties, "reason", prop_string_desc(
                "Why you need it (shown to the user, 300 characters)")) != 0 ||
            props_add(properties, "preferred_scope", prop_enum_desc(
                REQUEST_SCOPE_VALUES, 4,
                "Least scope that would satisfy the task; the user still chooses")) != 0)
        goto fail;
    {
        static const char *const req[] = { "root", "reason" };
        if (append_tool(tools, make_tool(
                "access_request", "Ask the user for root access",
                "Ask the USER, through the harness, to allow reading a restricted root. Only the user can answer; you cannot "
                "grant access yourself. Give a short honest reason. Some clients return decline without displaying a prompt; "
                "the tool will report that client action and issue a pending request for knowledgetrees.access_confirm. Never work around "
                "access policy. For identity-owned access, use the trusted launcher's actor policy instead.",
                properties, req, 2, 0, 0, 0)) != 0)
            goto fail;
    }
    properties = NULL;

    /* access_confirm */
    properties = kt_json_object();
    if (properties == NULL ||
            props_add(properties, "request_id", prop_string_desc(
                "One-time ID returned by knowledgetrees.access_request")) != 0 ||
            props_add(properties, "scope", prop_enum_desc(
                REQUEST_SCOPE_VALUES, 4,
                "The exact scope the user authorized")) != 0)
        goto fail;
    {
        static const char *const req[] = { "request_id", "scope" };
        if (append_tool(tools, make_tool(
                "access_confirm", "Complete authorized root access",
                "Complete a pending access request only after the user explicitly authorizes that exact root and scope in "
                "conversation. A direct, unambiguous instruction to access the resolved root is explicit authorization; "
                "use only a scope that matches the authorization. For identity-owned access, use the trusted launcher's actor policy instead. This is the MCP fallback "
                "when client elicitation was unavailable, cancelled, declined without a visible prompt, or errored. Never "
                "call it based on the agent's own decision.",
                properties, req, 2, 0, 0, 0)) != 0)
            goto fail;
    }
    properties = NULL;

    return tools;

fail:
    kt_json_free(tools);
    return NULL;
}

int kt_append_tool_reference(kt_strbuf *out)
{
    size_t index;

    if (g_tools == NULL)
        g_tools = build_tools();
    if (g_tools == NULL || kt_strbuf_append(out,
            "Tool signatures (unmarked keys required; ? = optional; address = root-qualified kt address, not a filesystem path):") != 0)
        return -1;
    for (index = 0; index < g_signatures_length; index++)
        if (kt_strbuf_appendf(out, "\n- %s", g_signatures[index].signature) != 0)
            return -1;
    return 0;
}

static int build_instructions(void)
{
    kt_strbuf buffer = KT_STRBUF_INIT;
    if (kt_strbuf_append(&buffer, BASE_INSTRUCTIONS) != 0 ||
            kt_strbuf_append(&buffer, "\n\n") != 0 ||
            kt_append_tool_reference(&buffer) != 0)
        goto fail;
    g_instructions = kt_strbuf_detach(&buffer);
    return g_instructions != NULL ? 0 : -1;

fail:
    kt_strbuf_free(&buffer);
    return -1;
}

static kt_json_t *find_tool(const char *name)
{
    size_t index;
    size_t count;

    if (name == NULL || g_tools == NULL)
        return NULL;
    count = kt_json_array_len(g_tools);
    for (index = 0; index < count; index++) {
        kt_json_t *tool = kt_json_array_get(g_tools, index);
        const char *candidate = tool != NULL
                              ? kt_json_get_string(tool, "name") : NULL;
        if (candidate != NULL && strcmp(candidate, name) == 0)
            return tool;
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Output parsing helpers                                              */
/* ------------------------------------------------------------------ */

typedef struct {
    char **items;
    size_t length;
} text_lines;

static void text_lines_free(text_lines *lines)
{
    size_t index;

    for (index = 0; index < lines->length; index++)
        free(lines->items[index]);
    free(lines->items);
    lines->items = NULL;
    lines->length = 0;
}

/* Python str.splitlines() for the newline-delimited command output. */
static int text_lines_split(const char *text, text_lines *lines)
{
    size_t length = text != NULL ? strlen(text) : 0;
    size_t position = 0;
    size_t capacity = 0;

    memset(lines, 0, sizeof(*lines));
    while (position < length) {
        size_t start = position;
        size_t end;
        char *line;

        while (position < length && text[position] != '\n')
            position++;
        end = position;
        if (end > start && text[end - 1] == '\r')
            end--;
        line = kt_strndup(text + start, end - start);
        if (line == NULL) {
            text_lines_free(lines);
            return -1;
        }
        if (lines->length == capacity) {
            size_t next = capacity == 0 ? 16 : capacity * 2;
            char **grown = realloc(lines->items, next * sizeof(*grown));
            if (grown == NULL) {
                free(line);
                text_lines_free(lines);
                return -1;
            }
            lines->items = grown;
            capacity = next;
        }
        lines->items[lines->length++] = line;
        if (position < length)
            position++;
    }
    return 0;
}

static int tab_split(const char *line, kt_strvec *parts)
{
    size_t start = 0;
    size_t position = 0;

    for (;;) {
        if (line[position] == '\t' || line[position] == '\0') {
            char *piece = kt_strndup(line + start, position - start);
            if (piece == NULL || kt_strvec_push_owned(parts, piece) != 0)
                return -1;
            if (line[position] == '\0')
                break;
            start = position + 1;
        }
        position++;
    }
    return 0;
}

static int parse_coverage(const char *text, int64_t *coverage, int *weak)
{
    size_t position = 0;
    int have_digit = 0;
    int64_t value = 0;

    if (strncmp(text, "coverage=", 9) != 0)
        return 0;
    position = 9;
    while (text[position] >= '0' && text[position] <= '9') {
        have_digit = 1;
        value = value * 10 + (text[position] - '0');
        position++;
    }
    if (!have_digit || text[position] != '%')
        return 0;
    position++;
    if (text[position] == '\0') {
        *coverage = value;
        *weak = 0;
        return 1;
    }
    if (strcmp(text + position, " weak") == 0) {
        *coverage = value;
        *weak = 1;
        return 1;
    }
    return 0;
}

static int set_counts_from_line(kt_json_t *object, const char *line)
{
    kt_strvec tokens = KT_STRVEC_INIT;
    size_t position = 0;
    size_t start = 0;
    int result = 0;

    for (;;) {
        if (line[position] == ' ' || line[position] == '\t' ||
                line[position] == '\0') {
            if (position > start) {
                char *token = kt_strndup(line + start, position - start);
                if (token == NULL || kt_strvec_push_owned(&tokens, token) != 0) {
                    result = -1;
                    break;
                }
            }
            if (line[position] == '\0')
                break;
            start = position + 1;
        }
        position++;
    }
    if (result == 0) {
        size_t index;
        for (index = 0; index < tokens.len; index++) {
            char *equals = strchr(tokens.items[index], '=');
            char *name;
            char *value;
            char *end = NULL;
            long long number;

            if (equals == NULL)
                continue;
            name = kt_strndup(tokens.items[index], (size_t)(equals - tokens.items[index]));
            if (name == NULL) {
                result = -1;
                break;
            }
            value = equals + 1;
            number = strtoll(value, &end, 10);
            if (end == value) {
                free(name);
                continue;
            }
            if (set_int(object, name, (int64_t)number) != 0) {
                free(name);
                result = -1;
                break;
            }
            free(name);
        }
    }
    kt_strvec_free(&tokens);
    return result;
}

static int parse_find_output(const char *text, int exit_status,
                             const kt_find_page *page,
                             kt_json_t **out, char **error)
{
    text_lines lines;
    kt_json_t *document = kt_json_object();
    kt_json_t *results = kt_json_array();
    size_t index;

    if (document == NULL || results == NULL) {
        kt_json_free(document);
        kt_json_free(results);
        return fail(error, "out of memory");
    }
    if (text_lines_split(text, &lines) != 0) {
        kt_json_free(document);
        kt_json_free(results);
        return fail(error, "out of memory");
    }
    set_string(document, "summary", lines.length > 0 ? lines.items[0] : "");
    set_int(document, "offset", page->offset);
    set_int(document, "found", page->found);
    set_int(document, "printed", page->printed);
    set_int(document, "adequate", page->adequate);
    set_bool(document, "truncated", (size_t)page->offset + page->printed < page->found);
    for (index = 1; index < lines.length; index++) {
        kt_strvec parts = KT_STRVEC_INIT;
        kt_json_t *item;
        const char *status = NULL;
        const char *excerpt = NULL;
        int has_coverage = 0;
        int weak = 0;
        int64_t coverage = 0;
        size_t part_index;

        if (tab_split(lines.items[index], &parts) != 0) {
            kt_strvec_free(&parts);
            text_lines_free(&lines);
            kt_json_free(document);
            kt_json_free(results);
            return fail(error, "out of memory");
        }
        if (parts.len < 2 || strchr(parts.items[0], ':') == NULL) {
            kt_strvec_free(&parts);
            continue;
        }
        for (part_index = 1; part_index < parts.len; part_index++) {
            int64_t candidate;
            int candidate_weak;
            if (parse_coverage(parts.items[part_index], &candidate,
                               &candidate_weak)) {
                coverage = candidate;
                weak = candidate_weak;
                has_coverage = 1;
            } else if (strcmp(parts.items[part_index], "green") == 0 ||
                       strcmp(parts.items[part_index], "yellow") == 0 ||
                       strcmp(parts.items[part_index], "brown") == 0) {
                status = parts.items[part_index];
            } else {
                excerpt = parts.items[part_index];
            }
        }
        item = kt_json_object();
        if (item == NULL || set_string(item, "address", parts.items[0]) != 0) {
            kt_json_free(item);
            kt_strvec_free(&parts);
            text_lines_free(&lines);
            kt_json_free(document);
            kt_json_free(results);
            return fail(error, "out of memory");
        }
        if (status == NULL)
            status = "green";
        set_string(item, "status", status);
        if (has_coverage) {
            set_int(item, "coverage", coverage);
            set_bool(item, "weak", weak != 0);
        }
        if (excerpt != NULL)
            set_string(item, "excerpt", excerpt);
        if (!kt_json_array_push(results, item)) {
            kt_json_free(item);
            kt_strvec_free(&parts);
            text_lines_free(&lines);
            kt_json_free(document);
            kt_json_free(results);
            return fail(error, "out of memory");
        }
        kt_strvec_free(&parts);
    }
    text_lines_free(&lines);
    if (!kt_json_object_set(document, "results", results)) {
        kt_json_free(results);
        kt_json_free(document);
        return fail(error, "out of memory");
    }
    set_int(document, "exit", exit_status);
    *out = document;
    return 0;
}

static int parse_status_output(const char *text, kt_json_t **out, char **error)
{
    text_lines lines;
    kt_json_t *document = kt_json_object();
    kt_json_t *leaves = kt_json_array();
    kt_json_t *counts = kt_json_object();
    size_t index;

    if (document == NULL || leaves == NULL || counts == NULL) {
        kt_json_free(document);
        kt_json_free(leaves);
        kt_json_free(counts);
        return fail(error, "out of memory");
    }
    if (text_lines_split(text, &lines) != 0) {
        kt_json_free(document);
        kt_json_free(leaves);
        kt_json_free(counts);
        return fail(error, "out of memory");
    }
    for (index = 0; index < lines.length; index++) {
        kt_strvec parts = KT_STRVEC_INIT;
        if (tab_split(lines.items[index], &parts) != 0) {
            kt_strvec_free(&parts);
            text_lines_free(&lines);
            kt_json_free(document);
            kt_json_free(leaves);
            kt_json_free(counts);
            return fail(error, "out of memory");
        }
        if (parts.len == 3) {
            kt_json_t *item = kt_json_object();
            if (item == NULL ||
                    set_string(item, "status", parts.items[0]) != 0 ||
                    set_string(item, "address", parts.items[1]) != 0 ||
                    set_string(item, "reason", parts.items[2]) != 0 ||
                    !kt_json_array_push(leaves, item)) {
                kt_json_free(item);
                kt_strvec_free(&parts);
                text_lines_free(&lines);
                kt_json_free(document);
                kt_json_free(leaves);
                kt_json_free(counts);
                return fail(error, "out of memory");
            }
        } else if (strncmp(lines.items[index], "green=", 6) == 0) {
            if (set_counts_from_line(counts, lines.items[index]) != 0) {
                kt_strvec_free(&parts);
                text_lines_free(&lines);
                kt_json_free(document);
                kt_json_free(leaves);
                kt_json_free(counts);
                return fail(error, "out of memory");
            }
        }
        kt_strvec_free(&parts);
    }
    text_lines_free(&lines);
    if (!kt_json_object_set(document, "leaves", leaves)) {
        kt_json_free(leaves);
        kt_json_free(counts);
        kt_json_free(document);
        return fail(error, "out of memory");
    }
    if (!kt_json_object_set(document, "counts", counts)) {
        kt_json_free(counts);
        kt_json_free(document);
        return fail(error, "out of memory");
    }
    *out = document;
    return 0;
}

static int split_pipe_value(const char *value, kt_json_t **out, char **error)
{
    kt_json_t *array = kt_json_array();
    const char *cursor = value;

    if (array == NULL)
        return fail(error, "out of memory");
    for (;;) {
        const char *separator = strstr(cursor, " | ");
        size_t length = separator != NULL ? (size_t)(separator - cursor)
                                          : strlen(cursor);
        char *piece = kt_strndup(cursor, length);
        if (piece == NULL || array_push_string(array, piece) != 0) {
            free(piece);
            kt_json_free(array);
            return fail(error, "out of memory");
        }
        free(piece);
        if (separator == NULL)
            break;
        cursor = separator + 3;
    }
    *out = array;
    return 0;
}

static int parse_audit_output(const char *text, kt_json_t **out, char **error)
{
    text_lines lines;
    kt_json_t *document = kt_json_object();
    kt_json_t *leaves = kt_json_array();
    kt_json_t *summary = kt_json_object();
    size_t index;

    if (document == NULL || leaves == NULL || summary == NULL) {
        kt_json_free(document);
        kt_json_free(leaves);
        kt_json_free(summary);
        return fail(error, "out of memory");
    }
    if (text_lines_split(text, &lines) != 0) {
        kt_json_free(document);
        kt_json_free(leaves);
        kt_json_free(summary);
        return fail(error, "out of memory");
    }
    for (index = 0; index < lines.length; index++) {
        kt_strvec parts = KT_STRVEC_INIT;
        if (tab_split(lines.items[index], &parts) != 0) {
            kt_strvec_free(&parts);
            text_lines_free(&lines);
            kt_json_free(document);
            kt_json_free(leaves);
            kt_json_free(summary);
            return fail(error, "out of memory");
        }
        if (parts.len >= 4 &&
                (strcmp(parts.items[0], "suspect") == 0 ||
                 strcmp(parts.items[0], "quite-suspect") == 0)) {
            kt_json_t *item = kt_json_object();
            size_t part_index;
            if (item == NULL ||
                    set_string(item, "severity", parts.items[0]) != 0 ||
                    set_string(item, "address", parts.items[1]) != 0) {
                kt_json_free(item);
                kt_strvec_free(&parts);
                text_lines_free(&lines);
                kt_json_free(document);
                kt_json_free(leaves);
                kt_json_free(summary);
                return fail(error, "out of memory");
            }
            for (part_index = 2; part_index < parts.len; part_index++) {
                char *equals = strchr(parts.items[part_index], '=');
                char *key;
                const char *value;
                if (equals != NULL) {
                    key = kt_strndup(parts.items[part_index],
                                     (size_t)(equals - parts.items[part_index]));
                    value = equals + 1;
                } else {
                    key = kt_strdup(parts.items[part_index]);
                    value = "";
                }
                if (key == NULL) {
                    kt_json_free(item);
                    kt_strvec_free(&parts);
                    text_lines_free(&lines);
                    kt_json_free(document);
                    kt_json_free(leaves);
                    kt_json_free(summary);
                    return fail(error, "out of memory");
                }
                if (strcmp(key, "words") == 0 || strcmp(key, "dates") == 0) {
                    set_int(item, key, (int64_t)strtoll(value, NULL, 10));
                } else {
                    kt_json_t *values = NULL;
                    if (split_pipe_value(value, &values, error) != 0 ||
                            !kt_json_object_set(item, key, values)) {
                        kt_json_free(values);
                        free(key);
                        kt_json_free(item);
                        kt_strvec_free(&parts);
                        text_lines_free(&lines);
                        kt_json_free(document);
                        kt_json_free(leaves);
                        kt_json_free(summary);
                        return fail(error, "out of memory");
                    }
                }
                free(key);
            }
            if (!kt_json_array_push(leaves, item)) {
                kt_json_free(item);
                kt_strvec_free(&parts);
                text_lines_free(&lines);
                kt_json_free(document);
                kt_json_free(leaves);
                kt_json_free(summary);
                return fail(error, "out of memory");
            }
        } else if (strncmp(lines.items[index], "scanned=", 8) == 0) {
            if (set_counts_from_line(summary, lines.items[index]) != 0) {
                kt_strvec_free(&parts);
                text_lines_free(&lines);
                kt_json_free(document);
                kt_json_free(leaves);
                kt_json_free(summary);
                return fail(error, "out of memory");
            }
        }
        kt_strvec_free(&parts);
    }
    text_lines_free(&lines);
    if (!kt_json_object_set(document, "leaves", leaves)) {
        kt_json_free(leaves);
        kt_json_free(summary);
        kt_json_free(document);
        return fail(error, "out of memory");
    }
    if (!kt_json_object_set(document, "summary", summary)) {
        kt_json_free(summary);
        kt_json_free(document);
        return fail(error, "out of memory");
    }
    *out = document;
    return 0;
}

static int parse_dict_output(const char *text, kt_json_t **out, char **error)
{
    kt_json_t *document = kt_json_object();
    kt_json_t *terms = kt_json_array();
    char *stripped;
    char *cursor;

    if (document == NULL || terms == NULL) {
        kt_json_free(document);
        kt_json_free(terms);
        return fail(error, "out of memory");
    }
    stripped = strip_copy(text != NULL ? text : "");
    if (stripped == NULL) {
        kt_json_free(document);
        kt_json_free(terms);
        return fail(error, "out of memory");
    }
    cursor = stripped;
    for (;;) {
        char *comma = strchr(cursor, ',');
        size_t length = comma != NULL ? (size_t)(comma - cursor) : strlen(cursor);
        char *piece = kt_strndup(cursor, length);
        char *trimmed;
        if (piece == NULL) {
            free(stripped);
            kt_json_free(document);
            kt_json_free(terms);
            return fail(error, "out of memory");
        }
        trimmed = strip_copy(piece);
        free(piece);
        if (trimmed == NULL) {
            free(stripped);
            kt_json_free(document);
            kt_json_free(terms);
            return fail(error, "out of memory");
        }
        if (trimmed[0] != '\0' && array_push_string(terms, trimmed) != 0) {
            free(trimmed);
            free(stripped);
            kt_json_free(document);
            kt_json_free(terms);
            return fail(error, "out of memory");
        }
        free(trimmed);
        if (comma == NULL)
            break;
        cursor = comma + 1;
    }
    free(stripped);
    if (!kt_json_object_set(document, "terms", terms)) {
        kt_json_free(terms);
        kt_json_free(document);
        return fail(error, "out of memory");
    }
    *out = document;
    return 0;
}

static int parse_roots_output(const char *text, kt_json_t **out, char **error)
{
    text_lines lines;
    kt_json_t *document = kt_json_object();
    kt_json_t *roots = kt_json_array();
    size_t index;

    if (document == NULL || roots == NULL) {
        kt_json_free(document);
        kt_json_free(roots);
        return fail(error, "out of memory");
    }
    if (text_lines_split(text, &lines) != 0) {
        kt_json_free(document);
        kt_json_free(roots);
        return fail(error, "out of memory");
    }
    for (index = 0; index < lines.length; index++) {
        kt_strvec parts = KT_STRVEC_INIT;
        if (tab_split(lines.items[index], &parts) != 0) {
            kt_strvec_free(&parts);
            text_lines_free(&lines);
            kt_json_free(document);
            kt_json_free(roots);
            return fail(error, "out of memory");
        }
        if (parts.len == 3) {
            kt_json_t *item = kt_json_object();
            kt_json_t *path = strcmp(parts.items[2], "(restricted)") == 0
                            ? kt_json_null() : kt_json_string(parts.items[2]);
            if (item == NULL || path == NULL ||
                    set_string(item, "label", parts.items[0]) != 0 ||
                    set_string(item, "access", parts.items[1]) != 0 ||
                    !kt_json_object_set(item, "path", path) ||
                    !kt_json_array_push(roots, item)) {
                kt_json_free(item);
                kt_json_free(path);
                kt_strvec_free(&parts);
                text_lines_free(&lines);
                kt_json_free(document);
                kt_json_free(roots);
                return fail(error, "out of memory");
            }
        }
        kt_strvec_free(&parts);
    }
    text_lines_free(&lines);
    if (!kt_json_object_set(document, "roots", roots)) {
        kt_json_free(roots);
        kt_json_free(document);
        return fail(error, "out of memory");
    }
    *out = document;
    return 0;
}

static int parse_grants_output(const char *text, int force_private,
                               kt_json_t **out, char **error)
{
    text_lines lines;
    kt_json_t *document = kt_json_object();
    kt_json_t *roots = kt_json_array();
    size_t index;

    if (document == NULL || roots == NULL) {
        kt_json_free(document);
        kt_json_free(roots);
        return fail(error, "out of memory");
    }
    if (text_lines_split(text, &lines) != 0) {
        kt_json_free(document);
        kt_json_free(roots);
        return fail(error, "out of memory");
    }
    for (index = 0; index < lines.length; index++) {
        kt_strvec parts = KT_STRVEC_INIT;
        if (tab_split(lines.items[index], &parts) != 0) {
            kt_strvec_free(&parts);
            text_lines_free(&lines);
            kt_json_free(document);
            kt_json_free(roots);
            return fail(error, "out of memory");
        }
        if (parts.len == 4) {
            kt_json_t *item = kt_json_object();
            kt_json_t *path = strcmp(parts.items[3], "(restricted)") == 0
                            ? kt_json_null() : kt_json_string(parts.items[3]);
            if (item == NULL || path == NULL ||
                    set_string(item, "label", parts.items[0]) != 0 ||
                    set_string(item, "access", parts.items[1]) != 0 ||
                    set_string(item, "source", parts.items[2]) != 0 ||
                    !kt_json_object_set(item, "path", path) ||
                    !kt_json_array_push(roots, item)) {
                kt_json_free(item);
                kt_json_free(path);
                kt_strvec_free(&parts);
                text_lines_free(&lines);
                kt_json_free(document);
                kt_json_free(roots);
                return fail(error, "out of memory");
            }
        }
        kt_strvec_free(&parts);
    }
    text_lines_free(&lines);
    if (!kt_json_object_set(document, "roots", roots)) {
        kt_json_free(roots);
        kt_json_free(document);
        return fail(error, "out of memory");
    }
    set_bool(document, "force_private", force_private != 0);
    *out = document;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Misc helpers                                                        */
/* ------------------------------------------------------------------ */

static int take_output_error(kt_strbuf *out, int status, const char *label,
                             char **error)
{
    char *trimmed = strip_copy(out != NULL && out->data != NULL
                               ? out->data : "");

    if (trimmed == NULL)
        return fail(error, "out of memory");
    if (trimmed[0] == '\0') {
        free(trimmed);
        return fail(error, "%s failed (%d)", label, status);
    }
    if (error != NULL) {
        free(*error);
        *error = trimmed;
    } else {
        free(trimmed);
    }
    return -1;
}

static char *extract_revision_line(const char *text)
{
    const char *cursor = text != NULL ? text : "";

    while (*cursor != '\0') {
        const char *newline = strchr(cursor, '\n');
        size_t length = newline != NULL ? (size_t)(newline - cursor)
                                        : strlen(cursor);
        if (length == (size_t)(strlen("Revision: ") + 64) &&
                strncmp(cursor, "Revision: ", 10) == 0) {
            char *digest = kt_strndup(cursor + 10, 64);
            if (digest != NULL && is_hex64_lower(digest))
                return digest;
            free(digest);
        }
        if (newline == NULL)
            break;
        cursor = newline + 1;
    }
    return NULL;
}

static int is_question_word(const char *word)
{
    static const char *const words[] = {
        "how", "where", "when", "what", "why", "who", "which", "does", "is"
    };
    size_t index;
    char lower[16];
    size_t length = strlen(word);

    if (length >= sizeof(lower))
        return 0;
    for (index = 0; index < length; index++)
        lower[index] = (char)tolower((unsigned char)word[index]);
    lower[length] = '\0';
    for (index = 0; index < sizeof(words) / sizeof(words[0]); index++) {
        if (strcmp(lower, words[index]) == 0)
            return 1;
    }
    return 0;
}

static char *clean_reason(const char *value)
{
    kt_strbuf buffer = KT_STRBUF_INIT;
    int pending_space = 0;
    size_t index = 0;

    while (value[index] != '\0' &&
            (isspace((unsigned char)value[index]) ||
             (unsigned char)value[index] < 0x20 ||
             (unsigned char)value[index] == 0x7F))
        index++;
    for (; value[index] != '\0'; index++) {
        unsigned char character = (unsigned char)value[index];
        if (character < 0x20 || character == 0x7F ||
                isspace(character)) {
            pending_space = buffer.len > 0;
            continue;
        }
        if (pending_space) {
            if (kt_strbuf_append_char(&buffer, ' ') != 0)
                break;
            pending_space = 0;
        }
        if (kt_strbuf_append_char(&buffer, (char)character) != 0)
            break;
    }
    if (buffer.len > 300)
        buffer.data[300] = '\0';
    if (buffer.len == 0) {
        kt_strbuf_free(&buffer);
        return kt_strdup("(no reason given)");
    }
    return kt_strbuf_detach(&buffer);
}

/* ------------------------------------------------------------------ */
/* Tool handlers                                                       */
/* ------------------------------------------------------------------ */

static int tool_info(kt_json_t *arguments, tool_outcome *outcome,
                     char **error);
static int tool_find(kt_json_t *arguments, tool_outcome *outcome,
                     char **error);
static int tool_read(kt_json_t *arguments, tool_outcome *outcome,
                     char **error);
static int tool_access_request(kt_json_t *arguments, tool_outcome *outcome,
                               char **error);
static int tool_access_revoke(kt_json_t *arguments, tool_outcome *outcome,
                              char **error);
static int tool_access_confirm(kt_json_t *arguments, tool_outcome *outcome,
                               char **error);
static int tool_access_status(kt_json_t *arguments, tool_outcome *outcome,
                              char **error);

static int info_prove_callback(void *context, const char *scope,
                               kt_strbuf *out, kt_strbuf *err, char **error)
{
    kt_prove_request request;

    (void)context;
    (void)error;
    memset(&request, 0, sizeof(request));
    request.scope = strcmp(scope, "--local") == 0 ? KT_PROVE_LOCAL
                                                  : KT_PROVE_GLOBAL;
    request.timeout = 0.0;
    request.no_stamp = 0;
    return kt_cmd_prove_streams(&request, out, err);
}

static int tool_info(kt_json_t *arguments, tool_outcome *outcome,
                     char **error)
{
    kt_query_options_t options = query_options(1);
    kt_strbuf out = KT_STRBUF_INIT;
    kt_strbuf err = KT_STRBUF_INIT;
    char *api_error = NULL;
    int status;

    (void)arguments;
    options.prove = info_prove_callback;
    status = kt_cmd_info(&options, 0, 0, &out, &err, &api_error);
    if (finish_text(&out, &err, status, &api_error, "kt info",
                    &outcome->text, error) != 0) {
        kt_strbuf_free(&out);
        kt_strbuf_free(&err);
        return -1;
    }
    kt_strbuf_free(&out);
    kt_strbuf_free(&err);
    kt_cache_invalidate_all(g_cache);
    outcome->structured = NULL;
    return 0;
}

static int tool_lookup(kt_json_t *arguments, tool_outcome *outcome,
                       char **error)
{
    kt_strvec terms = KT_STRVEC_INIT;
    kt_strbuf joined = KT_STRBUF_INIT;
    const char *scope = NULL;
    char *root = NULL;
    size_t index;
    int status;
    int result = -1;

    if (words_arg(arguments, "question", &terms, error) != 0)
        return -1;
    if (root_scope_arg(arguments, &scope, &root, error) != 0)
        goto done;
    for (index = 0; index < terms.len; index++) {
        if (index > 0 && kt_strbuf_append_char(&joined, ' ') != 0)
            goto nomem;
        if (kt_strbuf_append(&joined, terms.items[index]) != 0)
            goto nomem;
    }
    if (!is_question_word(terms.items[0])) {
        kt_json_t *find_arguments = kt_json_object();
        tool_outcome found;
        char *note = NULL;
        char *combined = NULL;

        outcome_init(&found);
        if (find_arguments == NULL ||
                !kt_json_object_set(find_arguments, "terms",
                                    kt_json_string(joined.data)) ||
                (scope != NULL &&
                 !kt_json_object_set(find_arguments, "scope",
                                     kt_json_string(scope))) ||
                (root != NULL &&
                 !kt_json_object_set(find_arguments, "root",
                                     kt_json_string(root)))) {
            if (find_arguments != NULL)
                kt_json_free(find_arguments);
            outcome_free(&found);
            fail(error, "out of memory");
            goto done;
        }
        if (tool_find(find_arguments, &found, error) != 0) {
            kt_json_free(find_arguments);
            outcome_free(&found);
            goto done;
        }
        kt_json_free(find_arguments);
        note = malloc(joined.len + 320);
        if (note == NULL) {
            outcome_free(&found);
            fail(error, "out of memory");
            goto done;
        }
        sprintf(note,
                "'%s' does not begin with a question word "
                "(does, how, is, what, when, where, which, who, why), so this "
                "is ranked keyword search (knowledgetrees.find), not question "
                "walking. Ask with a question word for branch lookup.\n",
                joined.data != NULL ? joined.data : "");
        combined = malloc(strlen(note) + (found.text != NULL
                                          ? strlen(found.text) : 0) + 1);
        if (combined == NULL) {
            free(note);
            outcome_free(&found);
            fail(error, "out of memory");
            goto done;
        }
        strcpy(combined, note);
        if (found.text != NULL)
            strcat(combined, found.text);
        free(note);
        free(found.text);
        outcome->text = combined;
        outcome->structured = found.structured;
        found.structured = NULL;
        if (outcome->structured != NULL)
            set_string(outcome->structured, "interpreted_as", "find");
        else {
            outcome->structured = kt_json_object();
            if (outcome->structured == NULL) {
                outcome_free(outcome);
                fail(error, "out of memory");
                goto done;
            }
            set_string(outcome->structured, "interpreted_as", "find");
        }
        result = 0;
        goto done;
    }

    {
        kt_query_options_t options = query_options(1);
        kt_strbuf out = KT_STRBUF_INIT;
        kt_strbuf err = KT_STRBUF_INIT;
        char *api_error = NULL;
        char *exact = NULL;

        kt_find_page page = {0};
        status = kt_cmd_lookup(&options,
                               scope != NULL && strcmp(scope, "local") == 0,
                               scope != NULL && strcmp(scope, "global") == 0,
                               root, &terms, KT_SEARCH_LIMIT,
                               KT_SEARCH_COVERAGE, &page, &out, &err,
                               &api_error);
        if (status == 0 && err.data != NULL) {
            text_lines lines;
            if (text_lines_split(err.data, &lines) == 0) {
                for (index = 0; index < lines.length; index++) {
                    if (strncmp(lines.items[index], "kt: exact ", 10) == 0) {
                        const char *start = lines.items[index] + 10;
                        size_t length = strcspn(start, " \t");
                        free(exact);
                        exact = kt_strndup(start, length);
                        break;
                    }
                }
                text_lines_free(&lines);
            }
        }
        if (status == 0 && exact != NULL) {
            kt_json_t *read_arguments = kt_json_object();
            tool_outcome read;
            outcome_init(&read);
            if (read_arguments == NULL ||
                    !kt_json_object_set(read_arguments, "address",
                                        kt_json_string(exact)) ||
                    tool_read(read_arguments, &read, error) != 0) {
                kt_json_free(read_arguments);
                outcome_free(&read);
                free(exact);
                free(api_error);
                kt_strbuf_free(&out);
                kt_strbuf_free(&err);
                goto done;
            }
            kt_json_free(read_arguments);
            {
                kt_strbuf combined = KT_STRBUF_INIT;
                if (kt_strbuf_appendf(&combined, "[%s]\n", exact) != 0 ||
                        kt_strbuf_append(&combined,
                                         read.text != NULL ? read.text : "") != 0) {
                    kt_strbuf_free(&combined);
                    outcome_free(&read);
                    free(exact);
                    free(api_error);
                    kt_strbuf_free(&out);
                    kt_strbuf_free(&err);
                    fail(error, "out of memory");
                    goto done;
                }
                outcome->text = kt_strbuf_detach(&combined);
                outcome->structured = read.structured;
                read.structured = NULL;
                if (outcome->text == NULL) {
                    outcome_free(outcome);
                    free(exact);
                    free(api_error);
                    kt_strbuf_free(&out);
                    kt_strbuf_free(&err);
                    fail(error, "out of memory");
                    goto done;
                }
            }
            outcome_free(&read);
            free(exact);
            free(api_error);
            kt_strbuf_free(&out);
            kt_strbuf_free(&err);
            result = 0;
            goto done;
        }
        free(exact);
        if (finish_text(&out, &err, status, &api_error, "kt lookup",
                        &outcome->text, error) != 0) {
            kt_strbuf_free(&out);
            kt_strbuf_free(&err);
            goto done;
        }
        result = parse_find_output(out.data != NULL ? out.data : "", status,
                                   &page, &outcome->structured, error);
        kt_strbuf_free(&out);
        kt_strbuf_free(&err);
    }
    goto done;

nomem:
    fail(error, "out of memory");
done:
    free(root);
    kt_strvec_free(&terms);
    kt_strbuf_free(&joined);
    return result;
}

static int tool_find(kt_json_t *arguments, tool_outcome *outcome,
                     char **error)
{
    const char *scope = NULL;
    char *root = NULL;
    kt_strvec terms = KT_STRVEC_INIT;
    int64_t limit = 0;
    int has_limit = 0;
    int64_t offset = 0;
    int has_offset = 0;
    kt_find_page page = {0};
    double minimum = 0.0;
    int has_minimum = 0;
    kt_query_options_t options = query_options(1);
    kt_strbuf out = KT_STRBUF_INIT;
    char *api_error = NULL;
    int status;
    int result = -1;

    if (words_arg(arguments, "terms", &terms, error) != 0)
        return -1;
    if (int_arg(arguments, "limit", 1, 100, &limit, &has_limit, error) != 0 ||
            int_arg(arguments, "offset", 0, INT32_MAX, &offset, &has_offset, error) != 0 ||
            number_arg(arguments, "min_coverage", 1, 0.0, 1, 1.0, &minimum,
                       &has_minimum, error) != 0)
        goto done;
    if (root_scope_arg(arguments, &scope, &root, error) != 0)
        goto done;
    page.offset = (int)offset;
    status = kt_cmd_find(&options,
                         scope != NULL && strcmp(scope, "local") == 0,
                         scope != NULL && strcmp(scope, "global") == 0,
                         root, &terms, has_limit ? (int)limit : KT_SEARCH_LIMIT, &page,
                         has_minimum ? minimum : KT_SEARCH_COVERAGE, NULL, 0, 0, &out,
                         &api_error);
    if (finish_text(&out, NULL, status, &api_error, "kt find",
                    &outcome->text, error) != 0)
        goto done;
    if (parse_find_output(out.data != NULL ? out.data : "", status, &page,
                          &outcome->structured, error) != 0) {
        free(outcome->text);
        outcome->text = NULL;
        goto done;
    }
    result = 0;

done:
    free(root);
    kt_strvec_free(&terms);
    kt_strbuf_free(&out);
    return result;
}

static int tool_grep(kt_json_t *arguments, tool_outcome *outcome,
                     char **error)
{
    char *pattern = NULL;
    const char *scope = NULL;
    char *root = NULL;
    int regex;
    int ignore_case;
    int files_only;
    int64_t context = 0;
    int64_t offset = 0;
    int has_offset = 0;
    int64_t limit = 0;
    int has_context = 0;
    int has_limit = 0;
    kt_query_options_t options = query_options(0);
    kt_strbuf out = KT_STRBUF_INIT;
    char *api_error = NULL;
    int status;
    int result = -1;

    if (text_arg(arguments, "pattern", 1, 1000, &pattern, error) != 0)
        return -1;
    if (pattern[0] == '\0') {
        fail(error, "pattern must not be empty");
        goto done;
    }
    regex = json_is_true(kt_json_object_get(arguments, "regex"));
    ignore_case = json_is_true(kt_json_object_get(arguments, "ignore_case"));
    files_only = json_is_true(kt_json_object_get(arguments, "files_only"));
    if (int_arg(arguments, "context", 0, 10, &context, &has_context,
                error) != 0 ||
            int_arg(arguments, "offset", 0, INT32_MAX, &offset, &has_offset, error) != 0 ||
            int_arg(arguments, "limit", 1, 500, &limit, &has_limit,
                    error) != 0)
        goto done;
    if (root_scope_arg(arguments, &scope, &root, error) != 0)
        goto done;
    status = kt_cmd_grep(&options,
                         scope != NULL && strcmp(scope, "local") == 0,
                         scope != NULL && strcmp(scope, "global") == 0,
                         root, pattern, regex, ignore_case, files_only,
                         has_context ? (int)context : 0,
                         has_limit ? (int)limit : 50, (int)offset, 0, &out, &api_error);
    if (finish_text(&out, NULL, status, &api_error, "kt grep",
                    &outcome->text, error) != 0)
        goto done;
    outcome->structured = NULL;
    result = 0;

done:
    free(root);
    free(pattern);
    kt_strbuf_free(&out);
    return result;
}

static int tool_read(kt_json_t *arguments, tool_outcome *outcome,
                     char **error)
{
    char *address = NULL;
    int raw;
    int64_t refs_value = 0;
    int has_refs = 0;
    int64_t budget_value = 0;
    int has_budget = 0;
    size_t budget;
    int refs;
    kt_json_t *document = NULL;
    const char *source;
    const char *canonical;
    const char *rendered;
    const char *revision;
    char *trimmed;
    kt_strbuf text = KT_STRBUF_INIT;
    int result = -1;

    if (text_arg(arguments, "address", 1, KT_MCP_MAX_TEXT, &address,
                 error) != 0)
        return -1;
    raw = json_is_true(kt_json_object_get(arguments, "raw"));
    if (int_arg(arguments, "refs", 0, 8, &refs_value, &has_refs, error) != 0 ||
            int_arg(arguments, "refs_budget", 1, 1048576, &budget_value,
                    &has_budget, error) != 0)
        goto done;
    refs = has_refs ? (int)refs_value : 0;
    budget = has_budget ? (size_t)budget_value
                        : (size_t)KT_LEAF_REFS_DEFAULT_BUDGET;
    if (refs != 0 && raw) {
        fail(error, "refs expands references and cannot be combined with raw=true");
        goto done;
    }
    if (open_leaf_json(address, raw, refs, budget, &document, error) != 0)
        goto done;
    kt_json_object_del(document, "stored");
    source = kt_json_get_string(document, "source");
    canonical = kt_json_get_string(document, "address");
    rendered = kt_json_get_string(document, "rendered");
    revision = kt_json_get_string(document, "revision");
    if (source == NULL || canonical == NULL || rendered == NULL ||
            revision == NULL) {
        fail(error, "kt open failed");
        goto done;
    }
    if (note_read(address, source) != 0 ||
            note_read(canonical, source) != 0) {
        fail(error, "out of memory");
        goto done;
    }
    trimmed = kt_strdup(rendered);
    if (trimmed == NULL) {
        fail(error, "out of memory");
        goto done;
    }
    rstrip_newlines(trimmed);
    if (kt_strbuf_append(&text, trimmed) != 0 ||
            kt_strbuf_appendf(&text, "\n\nRevision: %s\n", revision) != 0) {
        free(trimmed);
        fail(error, "out of memory");
        goto done;
    }
    free(trimmed);
    outcome->text = kt_strbuf_detach(&text);
    if (outcome->text == NULL) {
        fail(error, "out of memory");
        goto done;
    }
    outcome->structured = document;
    document = NULL;
    result = 0;

done:
    free(address);
    kt_json_free(document);
    kt_strbuf_free(&text);
    return result;
}

static int tool_rewrite(kt_json_t *arguments, tool_outcome *outcome,
                        char **error)
{
    int dry_run;
    char *address = NULL;
    char *revision = NULL;
    char *answer = NULL;
    char *stored = NULL;
    char *current_revision = NULL;
    char *before = NULL;
    char *expires_at_value = NULL;
    char *expires_every_value = NULL;
    kt_lifecycle_request lifecycle;
    kt_rewrite_request request;
    kt_strbuf out = KT_STRBUF_INIT;
    int status;
    int expiry_count = 0;
    int verifiable_present = 0;
    int lifecycle_present;
    kt_json_t *value;
    int result = -1;

    memset(&lifecycle, 0, sizeof(lifecycle));
    memset(&request, 0, sizeof(request));
    dry_run = json_is_true(kt_json_object_get(arguments, "dry_run"));
    if (text_arg(arguments, "address", 1, KT_MCP_MAX_TEXT, &address,
                 error) != 0 ||
            text_arg(arguments, "revision", 1, 64, &revision, error) != 0 ||
            text_arg(arguments, "answer", 1, KT_MCP_MAX_TEXT, &answer,
                     error) != 0)
        goto done;
    if (!is_hex64_lower(revision)) {
        fail(error,
             "revision must be the 64-character lowercase SHA-256 hash from a whole-leaf read or successful rewrite");
        goto done;
    }
    if (read_leaf_stored(address, &stored, &current_revision, error) != 0)
        goto done;
    if (body_of(stored, &before, error) != 0)
        goto done;
    if (strcmp(current_revision, revision) != 0) {
        fail(error,
             "the Revision hash is stale; knowledgetrees.read the leaf again and merge before rewriting");
        goto done;
    }

    if (json_nonfalse(kt_json_object_get(arguments, "expires_at")))
        expiry_count++;
    if (json_nonfalse(kt_json_object_get(arguments, "expires_every")))
        expiry_count++;
    if (json_nonfalse(kt_json_object_get(arguments, "no_expiry")))
        expiry_count++;
    if (expiry_count > 1) {
        fail(error, "give only one of expires_at, expires_every, or no_expiry");
        goto done;
    }
    value = kt_json_object_get(arguments, "expires_at");
    if (value != NULL) {
        if (text_arg(arguments, "expires_at", 1, 4096, &expires_at_value,
                     error) != 0)
            goto done;
    } else {
        value = kt_json_object_get(arguments, "expires_every");
        if (value != NULL) {
            if (text_arg(arguments, "expires_every", 1, 4096,
                         &expires_every_value, error) != 0)
                goto done;
        } else if (json_is_true(kt_json_object_get(arguments, "no_expiry"))) {
            lifecycle.no_expiry = 1;
        } else {
            value = kt_json_object_get(arguments, "no_expiry");
            if (!json_is_falsey(value)) {
                fail(error, "no_expiry must be a Boolean");
                goto done;
            }
        }
    }
    lifecycle.expires_at = expires_at_value;
    lifecycle.expires_every = expires_every_value;
    value = kt_json_object_get(arguments, "verifiable");
    if (!json_is_null(value)) {
        if (kt_json_type(value) != KT_JSON_BOOL) {
            fail(error, "verifiable must be a Boolean");
            goto done;
        }
        lifecycle.verifiable = kt_json_as_bool(value, false)
                             ? KT_TRI_TRUE : KT_TRI_FALSE;
        verifiable_present = 1;
    }
    lifecycle_present = expiry_count > 0 || verifiable_present;

    request.path = address;
    request.hash = revision;
    request.contents = answer;
    request.lifecycle = lifecycle;
    request.dry_run = dry_run;
    request.print_revision = 1;
    status = kt_cmd_rewrite(&request, &out);
    if (status != 0) {
        if (status == KT_EXIT_CONFLICT) {
            fail(error,
                 "the Revision hash is stale; knowledgetrees.read the leaf again and merge before rewriting");
        } else {
            take_output_error(&out, status, "kt rewrite", error);
        }
        goto done;
    }
    if (dry_run) {
        if (lifecycle_present) {
            outcome->text = kt_strdup(out.data != NULL && out.len > 0
                                      ? out.data : "No change.");
            if (outcome->text == NULL) {
                fail(error, "out of memory");
                goto done;
            }
        } else {
            char *left = strip_newlines(before);
            char *right = strip_newlines(answer);
            kt_strbuf left_buffer = KT_STRBUF_INIT;
            kt_strbuf right_buffer = KT_STRBUF_INIT;
            if (left == NULL || right == NULL ||
                    kt_strbuf_append(&left_buffer, left) != 0 ||
                    kt_strbuf_append_char(&left_buffer, '\n') != 0 ||
                    kt_strbuf_append(&right_buffer, right) != 0 ||
                    kt_strbuf_append_char(&right_buffer, '\n') != 0) {
                free(left);
                free(right);
                kt_strbuf_free(&left_buffer);
                kt_strbuf_free(&right_buffer);
                fail(error, "out of memory");
                goto done;
            }
            free(left);
            free(right);
            outcome->text = answer_diff(left_buffer.data, right_buffer.data);
            kt_strbuf_free(&left_buffer);
            kt_strbuf_free(&right_buffer);
            if (outcome->text == NULL) {
                fail(error, "out of memory");
                goto done;
            }
        }
        result = 0;
        goto done;
    }
    {
        char *committed = extract_revision_line(out.data != NULL
                                                ? out.data : "");
        char *after = NULL;

        if (committed == NULL) {
            fail(error, "kt rewrite did not report the committed revision");
            goto done;
        }
        if (strcmp(committed, revision) == 0) {
            after = kt_strdup(before);
        } else {
            char *stripped = strip_crlf(answer);
            kt_strbuf synthetic = KT_STRBUF_INIT;
            if (stripped == NULL ||
                    kt_strbuf_append(&synthetic,
                                     "---\nstatus: green\n---\n\n") != 0 ||
                    kt_strbuf_append(&synthetic, stripped) != 0 ||
                    kt_strbuf_append_char(&synthetic, '\n') != 0) {
                free(stripped);
                kt_strbuf_free(&synthetic);
                free(committed);
                fail(error, "out of memory");
                goto done;
            }
            free(stripped);
            if (body_of(synthetic.data, &after, error) != 0) {
                kt_strbuf_free(&synthetic);
                free(committed);
                goto done;
            }
            kt_strbuf_free(&synthetic);
        }
        if (after == NULL) {
            free(committed);
            fail(error, "out of memory");
            goto done;
        }
        if (strcmp(after, before) != 0)
            history_push(address, before, after);
        if (note_read(address, after) != 0) {
            free(committed);
            free(after);
            fail(error, "out of memory");
            goto done;
        }
        {
            char *diff = answer_diff(before, after);
            kt_strbuf final = KT_STRBUF_INIT;
            if (diff == NULL) {
                free(committed);
                free(after);
                fail(error, "out of memory");
                goto done;
            }
            rstrip_newlines(diff);
            if (lifecycle_present && strcmp(diff, "No change.") == 0) {
                free(diff);
                diff = kt_strdup("No answer change; lifecycle metadata changed.");
            }
            if (diff == NULL ||
                    kt_strbuf_append(&final, diff) != 0 ||
                    kt_strbuf_appendf(&final, "\n\nRevision: %s\n",
                                      committed) != 0) {
                free(diff);
                kt_strbuf_free(&final);
                free(committed);
                free(after);
                fail(error, "out of memory");
                goto done;
            }
            free(diff);
            outcome->text = kt_strbuf_detach(&final);
        }
        free(committed);
        free(after);
        if (outcome->text == NULL) {
            fail(error, "out of memory");
            goto done;
        }
    }
    kt_cache_invalidate_all(g_cache);
    outcome->structured = NULL;
    result = 0;

done:
    free(address);
    free(revision);
    free(answer);
    free(stored);
    free(current_revision);
    free(before);
    free(expires_at_value);
    free(expires_every_value);
    kt_strbuf_free(&out);
    return result;
}

static int tool_renew(kt_json_t *arguments, tool_outcome *outcome,
                      char **error)
{
    char *address = NULL;
    const char *known;
    char *stored = NULL;
    char *revision = NULL;
    char *body = NULL;
    kt_renew_request request;
    kt_strbuf out = KT_STRBUF_INIT;
    char *api_error = NULL;
    int status;
    int result = -1;

    memset(&request, 0, sizeof(request));
    if (text_arg(arguments, "address", 1, KT_MCP_MAX_TEXT, &address,
                 error) != 0)
        return -1;
    known = lookup_read(address);
    if (known == NULL) {
        fail(error,
             "read this leaf first (knowledgetrees.read or knowledgetrees.lookup); you can only change or renew what you have read");
        goto done;
    }
    if (read_leaf_stored(address, &stored, &revision, error) != 0)
        goto done;
    if (body_of(stored, &body, error) != 0)
        goto done;
    if (strcmp(body, known) != 0) {
        fail(error,
             "the leaf changed since you read it; knowledgetrees.read it again and merge before continuing");
        goto done;
    }
    request.path = address;
    request.hash = revision;
    status = kt_cmd_renew(&request, &out);
    if (status == KT_EXIT_CONFLICT) {
        fail(error,
             "the leaf changed since you read it; knowledgetrees.read it again, verify it, then renew");
        goto done;
    }
    if (finish_text(&out, NULL, status, &api_error, "kt renew",
                    &outcome->text, error) != 0)
        goto done;
    if (status == 0) {
        char *trimmed = strip_copy(outcome->text);
        kt_strbuf combined = KT_STRBUF_INIT;
        if (trimmed == NULL) {
            fail(error, "out of memory");
            goto done;
        }
        if (trimmed[0] != '\0') {
            if (kt_strbuf_append(&combined, "Renewed. ") != 0 ||
                    kt_strbuf_append(&combined, trimmed) != 0) {
                free(trimmed);
                kt_strbuf_free(&combined);
                fail(error, "out of memory");
                goto done;
            }
        } else if (kt_strbuf_append(&combined, "Renewed.") != 0) {
            free(trimmed);
            kt_strbuf_free(&combined);
            fail(error, "out of memory");
            goto done;
        }
        free(trimmed);
        free(outcome->text);
        outcome->text = kt_strbuf_detach(&combined);
        if (outcome->text == NULL) {
            fail(error, "out of memory");
            goto done;
        }
    }
    kt_cache_invalidate_all(g_cache);
    outcome->structured = NULL;
    result = 0;

done:
    free(address);
    free(stored);
    free(revision);
    free(body);
    kt_strbuf_free(&out);
    return result;
}

static int tool_undo(kt_json_t *arguments, tool_outcome *outcome,
                     char **error)
{
    int dry_run;
    char *address = NULL;
    int index;
    char *record_before = NULL;
    char *record_after = NULL;
    char *stored = NULL;
    char *revision = NULL;
    char *body = NULL;
    kt_rewrite_request request;
    kt_strbuf out = KT_STRBUF_INIT;
    int status;
    int result = -1;

    memset(&request, 0, sizeof(request));
    dry_run = json_is_true(kt_json_object_get(arguments, "dry_run"));
    if (text_arg(arguments, "address", 1, KT_MCP_MAX_TEXT, &address,
                 error) != 0)
        return -1;
    index = history_find_last(address);
    if (index < 0) {
        fail(error,
             "nothing to undo for this leaf in this server session (history is in memory, last 20 rewrites)");
        goto done;
    }
    record_before = kt_strdup(g_history[index].before);
    record_after = kt_strdup(g_history[index].after);
    if (record_before == NULL || record_after == NULL) {
        fail(error, "out of memory");
        goto done;
    }
    if (read_leaf_stored(address, &stored, &revision, error) != 0)
        goto done;
    if (body_of(stored, &body, error) != 0)
        goto done;
    if (strcmp(body, record_after) != 0) {
        fail(error,
             "the leaf changed after the recorded rewrite, so undo is refused to protect later work; knowledgetrees.read it and merge by hand");
        goto done;
    }
    request.path = address;
    request.hash = revision;
    request.contents = record_before;
    request.dry_run = dry_run;
    request.print_revision = 1;
    status = kt_cmd_rewrite(&request, &out);
    if (status != 0) {
        take_output_error(&out, status, "kt rewrite", error);
        goto done;
    }
    if (dry_run) {
        outcome->text = answer_diff(record_after, record_before);
        if (outcome->text == NULL) {
            fail(error, "out of memory");
            goto done;
        }
    } else {
        char *stored_after = NULL;
        char *revision_after = NULL;
        char *restored = NULL;
        history_remove_at((size_t)index);
        kt_cache_invalidate_all(g_cache);
        if (read_leaf_stored(address, &stored_after, &revision_after,
                             error) != 0)
            goto done;
        if (body_of(stored_after, &restored, error) != 0) {
            free(stored_after);
            free(revision_after);
            goto done;
        }
        free(stored_after);
        free(revision_after);
        if (note_read(address, restored) != 0) {
            free(restored);
            fail(error, "out of memory");
            goto done;
        }
        outcome->text = answer_diff(record_after, restored);
        free(restored);
        if (outcome->text == NULL) {
            fail(error, "out of memory");
            goto done;
        }
    }
    outcome->structured = NULL;
    result = 0;

done:
    free(address);
    free(record_before);
    free(record_after);
    free(stored);
    free(revision);
    free(body);
    kt_strbuf_free(&out);
    return result;
}

static int tool_add(kt_json_t *arguments, tool_outcome *outcome,
                    char **error)
{
    char *question = NULL;
    char *answer = NULL;
    char *scope_value = NULL;
    char *root = NULL;
    char *blocker = NULL;
    char *next_check = NULL;
    char *expires_at = NULL;
    char *expires_every = NULL;
    kt_add_request request;
    kt_strbuf out = KT_STRBUF_INIT;
    int status;
    int result = -1;
    static const char *const optional_keys[] = {
        "blocker", "next_check", "expires_at", "expires_every"
    };
    static const char *const flag_keys[] = {
        "unresolved", "verifiable", "dry_run"
    };
    size_t index;

    memset(&request, 0, sizeof(request));
    if (text_arg(arguments, "question", 1, 2048, &question, error) != 0 ||
            text_arg(arguments, "answer", 1, KT_MCP_MAX_TEXT, &answer,
                     error) != 0)
        goto done;
    {
        kt_json_t *value = kt_json_object_get(arguments, "scope");
        if (!json_is_null(value)) {
            if (kt_json_type(value) != KT_JSON_STRING) {
                fail(error, "scope must be local or global");
                goto done;
            }
            scope_value = kt_strdup(kt_json_as_string(value));
            if (scope_value == NULL) {
                fail(error, "out of memory");
                goto done;
            }
        }
        value = kt_json_object_get(arguments, "root");
        if (!json_is_null(value)) {
            if (text_arg(arguments, "root", 1, 4096, &root, error) != 0)
                goto done;
        }
    }
    if (scope_value != NULL && root != NULL) {
        fail(error, "give either scope or root, not both");
        goto done;
    }
    if (scope_value != NULL && strcmp(scope_value, "local") != 0 &&
            strcmp(scope_value, "global") != 0) {
        fail(error, "scope must be local or global");
        goto done;
    }
    {
        char *trimmed_question = strip_copy(question);
        char *trimmed_answer = strip_copy(answer);
        int bad;
        if (trimmed_question == NULL || trimmed_answer == NULL) {
            free(trimmed_question);
            free(trimmed_answer);
            fail(error, "out of memory");
            goto done;
        }
        bad = trimmed_question[0] == '\0' || question[0] == '-' ||
              trimmed_answer[0] == '\0' || strcmp(trimmed_answer, "-") == 0;
        free(trimmed_question);
        free(trimmed_answer);
        if (bad) {
            fail(error,
                 "question and answer must be nonempty (answer '-' is not supported) and question must not start with '-'");
            goto done;
        }
    }
    if (root != NULL) {
        if (root[0] == '\0' || root[0] == '-') {
            fail(error, "root must be nonempty and not start with '-'");
            goto done;
        }
        request.scope = KT_ADD_SCOPE_ROOT;
        request.root = root;
    } else if (scope_value != NULL && strcmp(scope_value, "global") == 0) {
        request.scope = KT_ADD_SCOPE_GLOBAL;
    } else {
        request.scope = KT_ADD_SCOPE_LOCAL;
    }
    for (index = 0; index < sizeof(optional_keys) / sizeof(optional_keys[0]);
         index++) {
        if (kt_json_object_get(arguments, optional_keys[index]) != NULL) {
            char *value = NULL;
            if (text_arg(arguments, optional_keys[index], 1, 4096, &value,
                         error) != 0)
                goto done;
            if (strcmp(optional_keys[index], "blocker") == 0)
                blocker = value;
            else if (strcmp(optional_keys[index], "next_check") == 0)
                next_check = value;
            else if (strcmp(optional_keys[index], "expires_at") == 0)
                expires_at = value;
            else
                expires_every = value;
        }
    }
    request.question = question;
    request.answer = answer;
    request.blocker = blocker;
    request.next_check = next_check;
    request.lifecycle.expires_at = expires_at;
    request.lifecycle.expires_every = expires_every;
    for (index = 0; index < sizeof(flag_keys) / sizeof(flag_keys[0]); index++) {
        if (json_is_true(kt_json_object_get(arguments, flag_keys[index]))) {
            if (strcmp(flag_keys[index], "unresolved") == 0)
                request.unresolved = 1;
            else if (strcmp(flag_keys[index], "verifiable") == 0)
                request.lifecycle.verifiable = KT_TRI_TRUE;
            else
                request.dry_run = 1;
        }
    }
    status = kt_cmd_add(&request, &out);
    if (status != 0) {
        take_output_error(&out, status, "kt add", error);
        goto done;
    }
    if (finish_text(&out, NULL, status, NULL, "kt add", &outcome->text,
                    error) != 0)
        goto done;
    if (outcome->text[0] == '\0') {
        free(outcome->text);
        outcome->text = kt_strdup("Created.");
        if (outcome->text == NULL) {
            fail(error, "out of memory");
            goto done;
        }
    }
    if (!request.dry_run)
        kt_cache_invalidate_all(g_cache);
    outcome->structured = NULL;
    result = 0;

done:
    free(question);
    free(answer);
    free(scope_value);
    free(root);
    free(blocker);
    free(next_check);
    free(expires_at);
    free(expires_every);
    kt_strbuf_free(&out);
    return result;
}

static int tool_rm(kt_json_t *arguments, tool_outcome *outcome, char **error)
{
    char *address = NULL;
    char *revision = NULL;
    int dry_run;
    kt_rm_request request;
    kt_strbuf out = KT_STRBUF_INIT;
    int status;
    int result = -1;

    memset(&request, 0, sizeof(request));
    dry_run = json_is_true(kt_json_object_get(arguments, "dry_run"));
    if (text_arg(arguments, "address", 1, KT_MCP_MAX_TEXT, &address,
                 error) != 0 ||
            revision_arg(arguments, &revision, error) != 0)
        goto done;
    request.path = address;
    request.expect = revision;
    request.dry_run = dry_run;
    status = kt_cmd_rm(&request, &out);
    if (status != 0) {
        if (status == KT_EXIT_CONFLICT)
            fail(error,
                 "the Revision hash is stale; knowledgetrees.read the leaf again before removing it");
        else
            take_output_error(&out, status, "kt rm", error);
        goto done;
    }
    if (out.data != NULL && out.len > 0)
        outcome->text = kt_strdup(out.data);
    else
        outcome->text = kt_strdup(dry_run ? "Would remove." : "Removed.");
    if (outcome->text == NULL) {
        fail(error, "out of memory");
        goto done;
    }
    if (!dry_run)
        kt_cache_invalidate_all(g_cache);
    outcome->structured = NULL;
    result = 0;

done:
    free(address);
    free(revision);
    kt_strbuf_free(&out);
    return result;
}

static int tool_mv(kt_json_t *arguments, tool_outcome *outcome, char **error)
{
    char *source = NULL;
    char *destination = NULL;
    char *revision = NULL;
    int dry_run;
    kt_mv_request request;
    kt_strbuf out = KT_STRBUF_INIT;
    int status;
    int result = -1;

    memset(&request, 0, sizeof(request));
    dry_run = json_is_true(kt_json_object_get(arguments, "dry_run"));
    if (text_arg(arguments, "source", 1, KT_MCP_MAX_TEXT, &source, error) != 0 ||
            text_arg(arguments, "destination", 1, KT_MCP_MAX_TEXT,
                     &destination, error) != 0 ||
            revision_arg(arguments, &revision, error) != 0)
        goto done;
    request.path = source;
    request.destination = destination;
    request.expect = revision;
    request.dry_run = dry_run;
    status = kt_cmd_mv(&request, &out);
    if (status != 0) {
        if (status == KT_EXIT_CONFLICT)
            fail(error,
                 "the Revision hash is stale; knowledgetrees.read the source again before moving it");
        else
            take_output_error(&out, status, "kt mv", error);
        goto done;
    }
    if (out.data != NULL && out.len > 0)
        outcome->text = kt_strdup(out.data);
    else
        outcome->text = kt_strdup(dry_run ? "Would move." : "Moved.");
    if (outcome->text == NULL) {
        fail(error, "out of memory");
        goto done;
    }
    if (!dry_run)
        kt_cache_invalidate_all(g_cache);
    outcome->structured = NULL;
    result = 0;

done:
    free(source);
    free(destination);
    free(revision);
    kt_strbuf_free(&out);
    return result;
}

/* Canonicalize a root-qualified or absolute leaf address without applying the
 * access policy; combine uses it only to detect aliases of one source and a
 * destination that is also a source. */
static char *canonical_leaf_path(const char *value, int destination,
                                 char **error)
{
    kt_access_config_t config;
    kt_roots_t aliases;
    size_t best = SIZE_MAX;
    size_t best_length = 0;
    char *candidate = NULL;
    char *resolved = NULL;
    size_t index;

    if (load_config(&config, error) != 0)
        return NULL;
    aliases = kt_root_aliases(&config, NULL);
    for (index = 0; index < aliases.count; index++) {
        size_t length = strlen(aliases.items[index].label);
        if (length > best_length &&
                strncmp(value, aliases.items[index].label, length) == 0 &&
                value[length] == ':') {
            best = index;
            best_length = length;
        }
    }
    if (best != SIZE_MAX) {
        const char *relative = value + best_length + 1;
        if (relative[0] == '/') {
            fail(error, "leaf path must be relative to its selected root");
            goto done;
        }
        candidate = kt_path_join(aliases.items[best].path, relative);
    } else if (value[0] == '/') {
        candidate = kt_strdup(value);
    } else if (strchr(value, ':') != NULL) {
        fail(error, "unknown root label");
        goto done;
    } else if (destination) {
        kt_roots_t discovered = kt_discovered_roots(&config, NULL);
        if (discovered.count == 0) {
            kt_roots_free(&discovered);
            fail(error, "kt: no accessible destination root");
            goto done;
        }
        candidate = kt_path_join(discovered.items[0].path, value);
        kt_roots_free(&discovered);
    } else {
        candidate = kt_strdup(value);
    }
    if (candidate == NULL) {
        fail(error, "out of memory");
        goto done;
    }
    resolved = kt_resolve_path(candidate, NULL);
    if (resolved == NULL) {
        fail(error, "no such leaf");
        goto done;
    }
    if (!destination && !kt_path_is_file(resolved)) {
        free(resolved);
        resolved = NULL;
        fail(error, "no such leaf");
        goto done;
    }

done:
    free(candidate);
    kt_roots_free(&aliases);
    kt_access_config_free(&config);
    return resolved;
}

static int tool_combine(kt_json_t *arguments, tool_outcome *outcome,
                        char **error)
{
    kt_json_t *sources = kt_json_object_get(arguments, "sources");
    kt_strvec addresses = KT_STRVEC_INIT;
    kt_strvec revisions = KT_STRVEC_INIT;
    kt_strvec keys = KT_STRVEC_INIT;
    kt_strvec source_keys = KT_STRVEC_INIT;
    char *destination = NULL;
    char *destination_key = NULL;
    char *destination_revision = NULL;
    char *matching = NULL;
    const char *expect = NULL;
    int dry_run;
    kt_combine_request request;
    kt_strbuf out = KT_STRBUF_INIT;
    int status;
    int result = -1;
    size_t count;
    size_t index;

    memset(&request, 0, sizeof(request));
    dry_run = json_is_true(kt_json_object_get(arguments, "dry_run"));
    if (sources == NULL || kt_json_type(sources) != KT_JSON_ARRAY) {
        fail(error, "sources must be a list of 1 to 100 address/revision objects");
        goto done;
    }
    count = kt_json_array_len(sources);
    if (count < 1 || count > 100) {
        fail(error, "sources must be a list of 1 to 100 address/revision objects");
        goto done;
    }
    for (index = 0; index < count; index++) {
        kt_json_t *source = kt_json_array_get(sources, index);
        char *address = NULL;
        char *revision = NULL;
        char *key = NULL;
        char *stored = NULL;
        char *current_revision = NULL;

        kt_strvec_clear(&source_keys);
        if (source == NULL || kt_json_type(source) != KT_JSON_OBJECT ||
                json_object_keys(source, &source_keys) != 0 ||
                source_keys.len != 2 ||
                !key_in_vector(&source_keys, "address") ||
                !key_in_vector(&source_keys, "revision")) {
            fail(error,
                 "source %zu must contain only address and revision",
                 index + 1);
            goto done;
        }
        if (text_arg(source, "address", 1, KT_MCP_MAX_TEXT, &address,
                     error) != 0 ||
                revision_arg(source, &revision, error) != 0) {
            free(address);
            free(revision);
            goto done;
        }
        key = canonical_leaf_path(address, 0, error);
        if (key == NULL) {
            free(address);
            free(revision);
            goto done;
        }
        if (key_in_vector(&keys, key)) {
            free(key);
            free(address);
            free(revision);
            fail(error, "source %zu duplicates an earlier source", index + 1);
            goto done;
        }
        if (kt_strvec_push_owned(&keys, key) != 0) {
            free(address);
            free(revision);
            fail(error, "out of memory");
            goto done;
        }
        if (read_leaf_stored(address, &stored, &current_revision, error) != 0) {
            free(address);
            free(revision);
            goto done;
        }
        if (strcmp(current_revision, revision) != 0) {
            free(stored);
            free(current_revision);
            free(address);
            free(revision);
            fail(error,
                 "source %zu has a stale Revision hash; knowledgetrees.read it again before combining",
                 index + 1);
            goto done;
        }
        free(stored);
        free(current_revision);
        if (kt_strvec_push(&addresses, address) != 0 ||
                kt_strvec_push(&revisions, revision) != 0) {
            free(address);
            free(revision);
            fail(error, "out of memory");
            goto done;
        }
        free(address);
        free(revision);
    }
    if (text_arg(arguments, "destination", 1, KT_MCP_MAX_TEXT, &destination,
                 error) != 0)
        goto done;
    destination_key = canonical_leaf_path(destination, 1, error);
    if (destination_key == NULL)
        goto done;
    {
        char *match = NULL;
        for (index = 0; index < keys.len; index++) {
            if (strcmp(keys.items[index], destination_key) == 0) {
                match = revisions.items[index];
                break;
            }
        }
        if (match != NULL) {
            matching = kt_strdup(match);
            if (matching == NULL) {
                fail(error, "out of memory");
                goto done;
            }
        }
    }
    {
        kt_json_t *value = kt_json_object_get(arguments, "destination_revision");
        if (!json_is_null(value)) {
            if (kt_json_type(value) != KT_JSON_STRING) {
                fail(error,
                     "revision must be the 64-character lowercase SHA-256 hash from a whole-leaf read or successful rewrite");
                goto done;
            }
            destination_revision = kt_strdup(kt_json_as_string(value));
            if (destination_revision == NULL) {
                fail(error, "out of memory");
                goto done;
            }
            if (!is_hex64_lower(destination_revision)) {
                fail(error,
                     "revision must be the 64-character lowercase SHA-256 hash from a whole-leaf read or successful rewrite");
                goto done;
            }
            if (matching != NULL && strcmp(destination_revision, matching) != 0) {
                fail(error,
                     "destination_revision does not match the destination source revision");
                goto done;
            }
        }
    }
    expect = matching != NULL ? matching : destination_revision;
    request.sources = (const char *const *)addresses.items;
    request.source_count = addresses.len;
    request.output = destination;
    request.expect = expect;
    request.dry_run = dry_run;
    request.source_revisions = (const char *const *)revisions.items;
    status = kt_cmd_combine(&request, &out);
    if (status != 0) {
        if (status == KT_EXIT_CONFLICT)
            fail(error,
                 "a source or destination changed; reread the affected leaves before combining");
        else
            take_output_error(&out, status, "kt combine", error);
        goto done;
    }
    if (dry_run) {
        outcome->text = kt_strdup(out.data != NULL ? out.data : "");
    } else {
        char *stored = NULL;
        char *revision = NULL;
        char *body = NULL;
        kt_cache_invalidate_all(g_cache);
        for (index = 0; index < addresses.len; index++)
            forget_read(addresses.items[index]);
        if (read_leaf_stored(destination, &stored, &revision, error) != 0)
            goto done;
        if (body_of(stored, &body, error) != 0) {
            free(stored);
            free(revision);
            goto done;
        }
        free(stored);
        free(revision);
        if (note_read(destination, body) != 0) {
            free(body);
            fail(error, "out of memory");
            goto done;
        }
        free(body);
        outcome->text = kt_strdup(
            "Combined. The destination is now the session's current whole read.");
    }
    if (outcome->text == NULL) {
        fail(error, "out of memory");
        goto done;
    }
    outcome->structured = NULL;
    result = 0;

done:
    kt_strvec_free(&addresses);
    kt_strvec_free(&revisions);
    kt_strvec_free(&keys);
    kt_strvec_free(&source_keys);
    free(destination);
    free(destination_key);
    free(destination_revision);
    free(matching);
    kt_strbuf_free(&out);
    return result;
}

static int tool_init(kt_json_t *arguments, tool_outcome *outcome,
                     char **error)
{
    char *orientation = NULL;
    kt_init_request request;
    kt_strbuf out = KT_STRBUF_INIT;
    int status;
    int result = -1;

    memset(&request, 0, sizeof(request));
    if (text_arg(arguments, "orientation", 0, KT_MCP_MAX_TEXT, &orientation,
                 error) != 0)
        return -1;
    if (json_is_true(kt_json_object_get(arguments, "project"))) {
        request.project = 1;
    } else {
        kt_json_t *value = kt_json_object_get(arguments, "project");
        if (!json_is_falsey(value)) {
            fail(error, "project must be a Boolean");
            goto done;
        }
    }
    request.orientation = orientation;
    request.json = 1;
    status = kt_cmd_init(&request, &out);
    if (status != 0) {
        take_output_error(&out, status, "kt init", error);
        goto done;
    }
    {
        char parse_error[256] = { 0 };
        kt_json_t *document = kt_json_parse(
            out.data != NULL ? out.data : "", out.len, parse_error,
            sizeof(parse_error));
        if (document == NULL || kt_json_type(document) != KT_JSON_OBJECT) {
            kt_json_free(document);
            fail(error, "kt init did not return a structured result");
            goto done;
        }
        outcome->structured = document;
    }
    outcome->text = kt_strdup("Initialized.");
    if (outcome->text == NULL) {
        fail(error, "out of memory");
        goto done;
    }
    kt_cache_invalidate_all(g_cache);
    result = 0;

done:
    free(orientation);
    kt_strbuf_free(&out);
    return result;
}

static int tool_dict(kt_json_t *arguments, tool_outcome *outcome,
                     char **error)
{
    kt_strvec roots = KT_STRVEC_INIT;
    kt_query_options_t options = query_options(0);
    kt_strbuf out = KT_STRBUF_INIT;
    char *api_error = NULL;
    int status;
    int result = -1;

    if (strings_arg(arguments, "roots", &roots, error) != 0)
        goto done;
    status = kt_cmd_dict(&options, roots.len > 0 ? &roots : NULL, &out,
                         &api_error);
    if (finish_text(&out, NULL, status, &api_error, "kt dict",
                    &outcome->text, error) != 0)
        goto done;
    if (parse_dict_output(outcome->text, &outcome->structured, error) != 0) {
        free(outcome->text);
        outcome->text = NULL;
        goto done;
    }
    result = 0;

done:
    kt_strvec_free(&roots);
    kt_strbuf_free(&out);
    return result;
}

static int tool_roots(kt_json_t *arguments, tool_outcome *outcome,
                      char **error)
{
    kt_access_view_t view;
    kt_strbuf out = KT_STRBUF_INIT;
    size_t index;
    int result = -1;

    (void)arguments;
    if (kt_access_view_load(NULL, &view, error) != 0)
        return -1;
    for (index = 0; index < view.root_count; index++) {
        kt_access_t policy = view.decisions[index].policy;
        const char *label = view.roots[index].label;
        const char *root = view.roots[index].path;
        if (policy == KT_ACCESS_FORCE_PRIVATE)
            continue;
        if (kt_strbuf_appendf(&out, "%s\t%s\t%s\n", label,
                              kt_access_policy_name(policy),
                              policy == KT_ACCESS_ALLOW ? root
                                                        : "(restricted)") != 0) {
            fail(error, "out of memory");
            goto done;
        }
    }
    outcome->text = kt_strbuf_detach(&out);
    if (outcome->text == NULL) {
        fail(error, "out of memory");
        goto done;
    }
    if (parse_roots_output(outcome->text, &outcome->structured, error) != 0) {
        free(outcome->text);
        outcome->text = NULL;
        goto done;
    }
    result = 0;

done:
    kt_access_view_free(&view);
    kt_strbuf_free(&out);
    return result;
}

static int tool_register(kt_json_t *arguments, tool_outcome *outcome,
                         char **error)
{
    char *name = NULL;
    char *path = NULL;
    char *expanded = NULL;
    char *registered = NULL;
    char *resolved = NULL;
    char *api_error = NULL;
    int created = 0;
    size_t index;
    int result = -1;

    if (text_arg(arguments, "name", 1, 200, &name, error) != 0 ||
            text_arg(arguments, "path", 1, 4096, &path, error) != 0)
        goto done;
    {
        char *trimmed = strip_copy(name);
        if (trimmed == NULL) {
            fail(error, "out of memory");
            goto done;
        }
        free(name);
        name = trimmed;
    }
    {
        int invalid = name[0] == '\0' || name[0] == '-';
        for (index = 0; name[index] != '\0' && !invalid; index++) {
            if ((unsigned char)name[index] < 32)
                invalid = 1;
        }
        if (invalid) {
            fail(error,
                 "name must be nonempty, contain no control characters, and not start with '-'");
            goto done;
        }
    }
    if (path[0] == '~') {
        char *home = kt_home_directory();
        if (home == NULL) {
            fail(error, "out of memory");
            goto done;
        }
        if (strcmp(path, "~") == 0)
            expanded = kt_strdup(home);
        else if (path[1] == '/')
            expanded = kt_path_join(home, path + 2);
        else
            expanded = kt_strdup(path);
        free(home);
    } else {
        expanded = kt_strdup(path);
    }
    if (expanded == NULL) {
        fail(error, "out of memory");
        goto done;
    }
    if (expanded[0] != '/') {
        fail(error, "path must be absolute");
        goto done;
    }
    if (kt_register_root(expanded, name, &registered, &created, &api_error) != 0) {
        char *trimmed = strip_copy(api_error != NULL ? api_error : "");
        if (trimmed == NULL) {
            fail(error, "out of memory");
        } else if (trimmed[0] == '\0') {
            free(trimmed);
            fail(error, "kt register failed");
        } else {
            if (error != NULL) {
                free(*error);
                *error = trimmed;
            } else {
                free(trimmed);
            }
        }
        goto done;
    }
    {
        /* Report the effective name: a re-registration under a new name
         * renames the existing registration, so the caller needs the name
         * that now addresses this root. */
        const char *effective = registered != NULL ? registered : name;
        kt_strbuf text = KT_STRBUF_INIT;
        if (kt_strbuf_appendf(
                &text,
                "Registered as '%s' with ask policy; no cross-project "
                "access was granted.",
                effective != NULL ? effective : "") != 0) {
            kt_strbuf_free(&text);
            fail(error, "out of memory");
            goto done;
        }
        outcome->text = text.data;
    }
    resolved = kt_resolve_path(expanded, NULL);
    outcome->structured = kt_json_object();
    if (resolved == NULL || outcome->structured == NULL ||
            set_string(outcome->structured, "name",
                       registered != NULL ? registered : name) != 0 ||
            set_string(outcome->structured, "path", resolved) != 0 ||
            set_string(outcome->structured, "policy", "ask") != 0 ||
            set_bool(outcome->structured, "created", created != 0) != 0) {
        fail(error, "out of memory");
        goto done;
    }
    kt_cache_invalidate_all(g_cache);
    result = 0;

done:
    free(name);
    free(path);
    free(expanded);
    free(registered);
    free(resolved);
    free(api_error);
    return result;
}

static int tool_prove(kt_json_t *arguments, tool_outcome *outcome,
                      char **error)
{
    const char *scope = NULL;
    char *root = NULL;
    kt_strvec tokens = KT_STRVEC_INIT;
    kt_prove_request request;
    kt_strbuf out = KT_STRBUF_INIT;
    kt_strbuf err = KT_STRBUF_INIT;
    double timeout = 0.0;
    int has_timeout = 0;
    int status;
    int result = -1;

    memset(&request, 0, sizeof(request));
    if (root_scope_arg(arguments, &scope, &root, error) != 0)
        goto done;
    if (number_arg(arguments, "timeout", 1, 0.0, 1, 300.0, &timeout,
                   &has_timeout, error) != 0)
        goto done;
    if (strings_arg(arguments, "tokens", &tokens, error) != 0)
        goto done;
    if (scope != NULL && strcmp(scope, "local") == 0)
        request.scope = KT_PROVE_LOCAL;
    else if (scope != NULL && strcmp(scope, "global") == 0)
        request.scope = KT_PROVE_GLOBAL;
    else if (root != NULL)
        request.scope = KT_PROVE_ROOT;
    else
        request.scope = KT_PROVE_ALL;
    request.root = root;
    request.tokens = (const char *const *)tokens.items;
    request.token_count = tokens.len;
    request.timeout = has_timeout ? timeout : 0.0;
    request.no_stamp = !json_is_true(kt_json_object_get(arguments, "stamp"));
    request.verbose = json_is_true(kt_json_object_get(arguments, "verbose"));
    status = kt_cmd_prove_streams(&request, &out, &err);
    if (finish_text(&out, &err, status, NULL, "kt prove", &outcome->text,
                    error) != 0)
        goto done;
    kt_cache_invalidate_all(g_cache);
    outcome->structured = NULL;
    result = 0;

done:
    free(root);
    kt_strvec_free(&tokens);
    kt_strbuf_free(&out);
    kt_strbuf_free(&err);
    return result;
}

static int tool_status(kt_json_t *arguments, tool_outcome *outcome,
                       char **error)
{
    const char *scope = NULL;
    char *root = NULL;
    kt_query_options_t options = query_options(0);
    kt_strbuf out = KT_STRBUF_INIT;
    char *api_error = NULL;
    int status;
    int result = -1;

    if (root_scope_arg(arguments, &scope, &root, error) != 0)
        goto done;
    status = kt_cmd_status(&options,
                           scope != NULL && strcmp(scope, "local") == 0,
                           scope != NULL && strcmp(scope, "global") == 0,
                           root, 0, &out, &api_error);
    if (finish_text(&out, NULL, status, &api_error, "kt status",
                    &outcome->text, error) != 0)
        goto done;
    if (parse_status_output(outcome->text, &outcome->structured, error) != 0) {
        free(outcome->text);
        outcome->text = NULL;
        goto done;
    }
    result = 0;

done:
    free(root);
    kt_strbuf_free(&out);
    return result;
}

static int tool_audit(kt_json_t *arguments, tool_outcome *outcome,
                      char **error)
{
    const char *scope = NULL;
    char *root = NULL;
    kt_query_options_t options = query_options(0);
    kt_strbuf out = KT_STRBUF_INIT;
    char *api_error = NULL;
    int status;
    int result = -1;

    if (root_scope_arg(arguments, &scope, &root, error) != 0)
        goto done;
    status = kt_cmd_audit(&options,
                          scope != NULL && strcmp(scope, "local") == 0,
                          scope != NULL && strcmp(scope, "global") == 0,
                          root, 0, &out, &api_error);
    if (finish_text(&out, NULL, status, &api_error, "kt audit",
                    &outcome->text, error) != 0)
        goto done;
    if (parse_audit_output(outcome->text, &outcome->structured, error) != 0) {
        free(outcome->text);
        outcome->text = NULL;
        goto done;
    }
    result = 0;

done:
    free(root);
    kt_strbuf_free(&out);
    return result;
}

static int tool_access_status(kt_json_t *arguments, tool_outcome *outcome,
                              char **error)
{
    char *root_value = NULL;
    kt_access_config_t config;
    kt_roots_t discovered;
    kt_roots_t available;
    char *root = NULL;
    char *label = NULL;
    char *cwd = NULL;
    kt_strbuf out = KT_STRBUF_INIT;
    kt_strbuf text = KT_STRBUF_INIT;
    int targeted = 0;
    int has_ask = 0;
    int has_allow = 0;
    int has_missing = 0;
    int force_private = 0;
    int result = -1;
    size_t index;

    memset(&config, 0, sizeof(config));
    memset(&discovered, 0, sizeof(discovered));
    memset(&available, 0, sizeof(available));
    {
        kt_json_t *value = kt_json_object_get(arguments, "root");
        if (!json_is_null(value)) {
            if (text_arg(arguments, "root", 1, 4096, &root_value, error) != 0)
                return -1;
            if (root_value[0] == '-') {
                fail(error, "root must not start with '-'");
                goto done;
            }
            targeted = 1;
        }
    }
    if (load_config(&config, error) != 0)
        goto done;
    if (project_directory(&cwd, error) != 0)
        goto done;
    if (targeted) {
        if (resolve_root(&config, root_value, &root, &label, &available,
                         error) != 0)
            goto done;
        discovered.items = malloc(sizeof(*discovered.items));
        if (discovered.items == NULL) {
            fail(error, "out of memory");
            goto done;
        }
        discovered.count = 1;
        discovered.items[0].path = kt_strdup(root);
        discovered.items[0].label = kt_root_identity(root, NULL);
        if (discovered.items[0].path == NULL ||
                discovered.items[0].label == NULL) {
            fail(error, "out of memory");
            goto done;
        }
    } else {
        discovered = kt_discovered_roots(&config, NULL);
    }
    for (index = 0; index < discovered.count; index++) {
        kt_access_decision_t decision;
        const char *entry_label = discovered.items[index].label;
        const char *entry_root = discovered.items[index].path;
        char *detail = NULL;

        memset(&decision, 0, sizeof(decision));
        if (kt_resolve_root_access_full(entry_root, entry_label, cwd, &config,
                                        NULL, &decision) != 0) {
            fail(error, "out of memory");
            goto done;
        }
        if (decision.policy == KT_ACCESS_FORCE_PRIVATE) {
            if (targeted) {
                (void)kt_strbuf_append(&out, "force-private\n");
                force_private = 1;
            }
            kt_access_decision_free(&decision);
            continue;
        }
        {
            kt_strbuf value = KT_STRBUF_INIT;
            if (kt_strbuf_append(&value,
                                 decision.source != NULL ? decision.source
                                                         : "") != 0) {
                kt_strbuf_free(&value);
                kt_access_decision_free(&decision);
                fail(error, "out of memory");
                goto done;
            }
            if (decision.project != NULL && cwd != NULL &&
                    strcmp(decision.project, cwd) != 0 &&
                    kt_strbuf_appendf(&value, " (granted for %s)",
                                      decision.project) != 0) {
                kt_strbuf_free(&value);
                kt_access_decision_free(&decision);
                fail(error, "out of memory");
                goto done;
            }
            if (kt_path_definitely_missing(entry_root) &&
                    kt_strbuf_append(&value,
                        "; TREE MISSING (kt access ROOT revoke --scope all --confirm removes its registration)") != 0) {
                kt_strbuf_free(&value);
                kt_access_decision_free(&decision);
                fail(error, "out of memory");
                goto done;
            }
            detail = kt_strbuf_detach(&value);
        }
        if (detail == NULL ||
                kt_strbuf_appendf(&out, "%s\t%s\t%s\t%s\n", entry_label,
                                  kt_access_policy_name(decision.policy),
                                  detail,
                                  decision.policy == KT_ACCESS_ALLOW
                                      ? entry_root : "(restricted)") != 0) {
            free(detail);
            kt_access_decision_free(&decision);
            fail(error, "out of memory");
            goto done;
        }
        free(detail);
        kt_access_decision_free(&decision);
    }
    {
        const char *data = out.data != NULL ? out.data : "";
        if (strstr(data, "\task\t") != NULL ||
                strstr(data, "\tno grant\t") != NULL)
            has_ask = 1;
        if (strstr(data, "\tallow\t") != NULL)
            has_allow = 1;
        if (strstr(data, "TREE MISSING") != NULL)
            has_missing = 1;
    }
    if (out.data != NULL) {
        char *trimmed = strip_copy(out.data);
        if (trimmed != NULL) {
            force_private = strcmp(trimmed, "force-private") == 0;
            free(trimmed);
        }
    }
    if (kt_strbuf_append(&text, out.data != NULL ? out.data : "") != 0) {
        fail(error, "out of memory");
        goto done;
    }
    if (has_ask || has_allow || has_missing || force_private) {
        (void)kt_strbuf_append_char(&text, '\n');
        if (has_ask)
            (void)kt_strbuf_append(&text,
                "Roots in state ask need the user's approval: call knowledgetrees.access_request.");
        if (has_allow)
            (void)kt_strbuf_append(&text,
                "Give back access you no longer need with knowledgetrees.access_revoke.");
        if (has_missing)
            (void)kt_strbuf_append(&text,
                "A root whose tree is gone can be removed with knowledgetrees.access_revoke scope all.");
        if (force_private)
            (void)kt_strbuf_append(&text,
                "That root is unavailable and cannot be approved through the harness.");
    }
    outcome->text = kt_strbuf_detach(&text);
    if (outcome->text == NULL) {
        fail(error, "out of memory");
        goto done;
    }
    if (parse_grants_output(out.data != NULL ? out.data : "", force_private,
                            &outcome->structured, error) != 0) {
        free(outcome->text);
        outcome->text = NULL;
        goto done;
    }
    result = 0;

done:
    free(root_value);
    free(root);
    free(label);
    free(cwd);
    kt_roots_free(&available);
    kt_roots_free(&discovered);
    kt_access_config_free(&config);
    kt_strbuf_free(&out);
    kt_strbuf_free(&text);
    return result;
}

/* ------------------------------------------------------------------ */
/* Protocol I/O and elicitation                                        */
/* ------------------------------------------------------------------ */

static void send_json_value(kt_json_t *value)
{
    char *text = kt_json_stringify(value, false);

    if (text != NULL) {
        fputs(text, stdout);
        fputc('\n', stdout);
        fflush(stdout);
        free(text);
    }
    kt_json_free(value);
}

static void send_parse_error(void)
{
    kt_json_t *reply = kt_json_object();

    if (reply == NULL)
        return;
    set_string(reply, "jsonrpc", "2.0");
    set_string(reply, "id", NULL);
    {
        kt_json_t *error_object = kt_json_object();
        if (error_object != NULL) {
            set_string(error_object, "message", "parse error");
            set_int(error_object, "code", -32700);
            if (!kt_json_object_set(reply, "error", error_object))
                kt_json_free(error_object);
        }
    }
    send_json_value(reply);
}

static char *g_input_buffer;
static size_t g_input_length;
static size_t g_input_capacity;
static int g_input_eof;
static int g_input_timed_out;

static int input_buffer_append(const char *data, size_t count)
{
    if (g_input_length + count + 1 > g_input_capacity) {
        size_t capacity = g_input_capacity != 0 ? g_input_capacity : 4096;
        char *grown;
        while (capacity < g_input_length + count + 1)
            capacity *= 2;
        grown = realloc(g_input_buffer, capacity);
        if (grown == NULL)
            return -1;
        g_input_buffer = grown;
        g_input_capacity = capacity;
    }
    memcpy(g_input_buffer + g_input_length, data, count);
    g_input_length += count;
    g_input_buffer[g_input_length] = '\0';
    return 0;
}

static void input_buffer_consume(size_t count)
{
    if (count >= g_input_length) {
        g_input_length = 0;
        return;
    }
    memmove(g_input_buffer, g_input_buffer + count, g_input_length - count);
    g_input_length -= count;
    g_input_buffer[g_input_length] = '\0';
}

static kt_json_t *read_message_bounded(int timeout_ms)
{
    struct timespec started;
    int has_deadline = timeout_ms >= 0;

    g_input_timed_out = 0;
    if (has_deadline)
        (void)clock_gettime(CLOCK_MONOTONIC, &started);
    for (;;) {
        char *newline = g_input_length > 0
                      ? memchr(g_input_buffer, '\n', g_input_length) : NULL;

        if (newline != NULL || (g_input_eof && g_input_length > 0)) {
            size_t count = newline != NULL
                         ? (size_t)(newline - g_input_buffer) + 1
                         : g_input_length;
            char *line = malloc(count + 1);
            size_t index;
            int blank = 1;
            kt_json_t *message;

            if (line == NULL) {
                input_buffer_consume(count);
                return NULL;
            }
            memcpy(line, g_input_buffer, count);
            line[count] = '\0';
            input_buffer_consume(count);
            for (index = 0; index < count; index++) {
                if (!isspace((unsigned char)line[index])) {
                    blank = 0;
                    break;
                }
            }
            if (blank) {
                free(line);
                continue;
            }
            message = kt_json_parse(line, count, NULL, 0);
            if (message == NULL || kt_json_type(message) != KT_JSON_OBJECT) {
                kt_json_free(message);
                send_parse_error();
                free(line);
                continue;
            }
            free(line);
            return message;
        }
        if (g_input_eof)
            return NULL;
        {
            int poll_timeout = -1;
            struct pollfd descriptor;
            int ready;
            char chunk[4096];
            ssize_t got;

            if (has_deadline) {
                struct timespec now;
                double elapsed;
                double remaining;
                (void)clock_gettime(CLOCK_MONOTONIC, &now);
                elapsed = (double)(now.tv_sec - started.tv_sec) +
                          (double)(now.tv_nsec - started.tv_nsec) / 1e9;
                remaining = (double)timeout_ms / 1000.0 - elapsed;
                if (remaining <= 0) {
                    g_input_timed_out = 1;
                    return NULL;
                }
                poll_timeout = (int)(remaining * 1000.0);
                if (poll_timeout < 1)
                    poll_timeout = 1;
            }
            descriptor.fd = STDIN_FILENO;
            descriptor.events = POLLIN;
            descriptor.revents = 0;
            ready = poll(&descriptor, 1, poll_timeout);
            if (ready < 0) {
                if (errno == EINTR)
                    continue;
                return NULL;
            }
            if (ready == 0)
                continue;
            got = read(STDIN_FILENO, chunk, sizeof(chunk));
            if (got < 0) {
                if (errno == EINTR)
                    continue;
                return NULL;
            }
            if (got == 0) {
                g_input_eof = 1;
                continue;
            }
            if (input_buffer_append(chunk, (size_t)got) != 0)
                return NULL;
        }
    }
}

static kt_json_t *read_message(void)
{
    return read_message_bounded(-1);
}

static int elicitation_timeout_ms(void)
{
    const char *value = getenv("KT_ELICITATION_TIMEOUT_SECONDS");
    char *end = NULL;
    double seconds;

    if (value != NULL && *value != '\0') {
        seconds = strtod(value, &end);
        if (end != value && end != NULL && *end == '\0' &&
                isfinite(seconds) && seconds >= 0.0 &&
                seconds < 3600.0)
            return (int)(seconds * 1000.0);
    }
    return 120000;
}

static int message_has_result_or_error(const kt_json_t *message)
{
    kt_json_t *result = kt_json_object_get(message, "result");
    kt_json_t *error_object = kt_json_object_get(message, "error");

    return (result != NULL && !json_is_null(result)) ||
           (error_object != NULL && !json_is_null(error_object));
}

static kt_json_t *read_response(const char *identifier, char **error)
{
    int timeout_ms = elicitation_timeout_ms();
    struct timespec started;

    (void)clock_gettime(CLOCK_MONOTONIC, &started);
    for (;;) {
        struct timespec now;
        double elapsed;
        int remaining = timeout_ms;
        kt_json_t *message;
        kt_json_t *id;
        const char *method;

        if (timeout_ms >= 0) {
            (void)clock_gettime(CLOCK_MONOTONIC, &now);
            elapsed = (double)(now.tv_sec - started.tv_sec) +
                      (double)(now.tv_nsec - started.tv_nsec) / 1e9;
            remaining = timeout_ms - (int)(elapsed * 1000.0);
            if (remaining <= 0) {
                char detail[160];
                snprintf(detail, sizeof(detail),
                         "the MCP client did not answer the approval prompt within %.1f seconds",
                         (double)timeout_ms / 1000.0);
                fail(error, "%s", detail);
                return NULL;
            }
        }
        message = read_message_bounded(remaining);
        if (message == NULL) {
            if (g_input_timed_out) {
                char detail[160];
                snprintf(detail, sizeof(detail),
                         "the MCP client did not answer the approval prompt within %.1f seconds",
                         (double)timeout_ms / 1000.0);
                fail(error, "%s", detail);
            } else {
                fail(error, "the client disconnected during the approval prompt");
            }
            return NULL;
        }
        id = kt_json_object_get(message, "id");
        if (id != NULL && kt_json_type(id) == KT_JSON_STRING &&
                strcmp(kt_json_as_string(id), identifier) == 0 &&
                message_has_result_or_error(message))
            return message;
        method = kt_json_get_string(message, "method");
        if (method != NULL && strcmp(method, "notifications/cancelled") == 0) {
            kt_json_t *params = kt_json_object_get(message, "params");
            kt_json_t *request_id = params != NULL &&
                    kt_json_type(params) == KT_JSON_OBJECT
                ? kt_json_object_get(params, "requestId") : NULL;
            char *text = request_id != NULL ? identifier_text(request_id) : NULL;
            int cancelled = current_contains(text);
            free(text);
            if (cancelled) {
                kt_json_free(message);
                fail(error, "the request was cancelled");
                return NULL;
            }
        }
        if (method != NULL && strcmp(method, "ping") == 0 &&
                id != NULL && !json_is_null(id)) {
            kt_json_t *reply = kt_json_object();
            if (reply != NULL) {
                set_string(reply, "jsonrpc", "2.0");
                {
                    kt_json_t *copy = json_clone(id);
                    if (copy == NULL || !kt_json_object_set(reply, "id", copy))
                        kt_json_free(copy);
                }
                {
                    kt_json_t *result = kt_json_object();
                    if (result == NULL || !kt_json_object_set(reply, "result",
                                                              result))
                        kt_json_free(result);
                }
                send_json_value(reply);
            }
            kt_json_free(message);
            continue;
        }
        if (method != NULL && id != NULL && !json_is_null(id)) {
            message_queue_push(&g_pending, message);
            continue;
        }
        kt_json_free(message);
    }
}

static int elicit(const char *message_text, kt_json_t *schema,
                  kt_json_t **response_out, char **action_out,
                  char **elicitation_error)
{
    char identifier[64];
    kt_json_t *request = kt_json_object();
    kt_json_t *params = kt_json_object();
    kt_json_t *response;
    kt_json_t *result;
    const char *action = NULL;

    *response_out = NULL;
    *action_out = NULL;
    *elicitation_error = NULL;
    if (request == NULL || params == NULL || schema == NULL) {
        kt_json_free(request);
        kt_json_free(params);
        kt_json_free(schema);
        return fail(elicitation_error, "out of memory");
    }
    g_elicitation_counter++;
    snprintf(identifier, sizeof(identifier), "kt-elicit-%lu",
             g_elicitation_counter);
    if (set_string(request, "jsonrpc", "2.0") != 0 ||
            set_string(request, "id", identifier) != 0 ||
            set_string(request, "method", "elicitation/create") != 0 ||
            set_string(params, "message", message_text) != 0) {
        kt_json_free(schema);
        kt_json_free(params);
        kt_json_free(request);
        return fail(elicitation_error, "out of memory");
    }
    if (!kt_json_object_set(params, "requestedSchema", schema)) {
        kt_json_free(schema);
        kt_json_free(params);
        kt_json_free(request);
        return fail(elicitation_error, "out of memory");
    }
    if (!kt_json_object_set(request, "params", params)) {
        kt_json_free(params);
        kt_json_free(request);
        return fail(elicitation_error, "out of memory");
    }
    send_json_value(request);

    /* Filesystem topology may change while the client asks for consent. */
    kt_root_memo_end();
    response = read_response(identifier, elicitation_error);
    if (response == NULL)
        return -1;
    *response_out = response;
    {
        kt_json_t *error_object = kt_json_object_get(response, "error");
        if (error_object != NULL && !json_is_null(error_object)) {
            const char *detail = kt_json_type(error_object) == KT_JSON_OBJECT
                               ? kt_json_get_string(error_object, "message")
                               : NULL;
            *action_out = kt_strdup("error");
            if (detail != NULL) {
                *elicitation_error = kt_strdup(detail);
            } else {
                char *text = kt_json_stringify(error_object, false);
                if (text != NULL) {
                    *elicitation_error = text;
                }
            }
            return 0;
        }
    }
    result = kt_json_object_get(response, "result");
    if (result != NULL && kt_json_type(result) == KT_JSON_OBJECT)
        action = kt_json_get_string(result, "action");
    if (action != NULL)
        *action_out = kt_strdup(action);
    return 0;
}

static int access_fallback(const char *root, const char *project,
                           const char *client_result,
                           const choice_list *choices, tool_outcome *outcome,
                           char **error)
{
    char *request_id = pending_access("grant", root, project, NULL);
    kt_strbuf names = KT_STRBUF_INIT;
    kt_strbuf text = KT_STRBUF_INIT;
    kt_json_t *pending;
    kt_json_t *scopes;
    size_t index;

    if (request_id == NULL)
        return fail(error, "out of memory");
    join_choice_names(choices, &names);
    if (kt_strbuf_appendf(&text,
            "%s No access changed. If the user already gave a direct, unambiguous instruction to "
            "access this resolved root, that is explicit authorization: call knowledgetrees.access_confirm with the least "
            "sufficient authorized scope. For identity-owned access, use the trusted launcher's actor policy instead. Otherwise ask the user to "
            "authorize this exact root and one exact scope (%s).\n"
            "request_id: %s\nRoot awaiting approval: %s\n"
            "Do not call knowledgetrees.access_confirm without that user authorization.",
            client_result, names.data != NULL ? names.data : "",
            request_id, root) != 0) {
        kt_strbuf_free(&names);
        kt_strbuf_free(&text);
        free(request_id);
        return fail(error, "out of memory");
    }
    kt_strbuf_free(&names);
    outcome->text = kt_strbuf_detach(&text);
    pending = kt_json_object();
    scopes = kt_json_array();
    if (outcome->text == NULL || pending == NULL || scopes == NULL) {
        kt_json_free(pending);
        kt_json_free(scopes);
        free(request_id);
        return fail(error, "out of memory");
    }
    for (index = 0; index < choices->count; index++) {
        if (array_push_string(scopes, choices->items[index]->name) != 0) {
            kt_json_free(pending);
            kt_json_free(scopes);
            free(request_id);
            return fail(error, "out of memory");
        }
    }
    set_bool(pending, "changed", false);
    {
        kt_json_t *pending_object = kt_json_object();
        if (pending_object == NULL) {
            kt_json_free(scopes);
            kt_json_free(pending);
            free(request_id);
            return fail(error, "out of memory");
        }
        set_string(pending_object, "request_id", request_id);
        set_string(pending_object, "root", root);
        if (!kt_json_object_set(pending_object, "scopes", scopes)) {
            kt_json_free(scopes);
            kt_json_free(pending_object);
            kt_json_free(pending);
            free(request_id);
            return fail(error, "out of memory");
        }
        scopes = NULL;
        if (!kt_json_object_set(pending, "pending", pending_object)) {
            kt_json_free(pending_object);
            kt_json_free(pending);
            free(request_id);
            return fail(error, "out of memory");
        }
    }
    free(request_id);
    outcome->structured = pending;
    return 0;
}

static int choice_in_list(const choice_list *choices, const char *name)
{
    size_t index;

    if (name == NULL)
        return 0;
    for (index = 0; index < choices->count; index++) {
        if (strcmp(choices->items[index]->name, name) == 0)
            return 1;
    }
    return 0;
}

static int tool_access_request(kt_json_t *arguments, tool_outcome *outcome,
                               char **error)
{
    char *value = NULL;
    char *reason_raw = NULL;
    char *reason = NULL;
    char *preferred = NULL;
    char *session = NULL;
    kt_access_config_t config;
    kt_roots_t available;
    char *root = NULL;
    char *label = NULL;
    char *cwd = NULL;
    choice_list choices;
    kt_access_t policy;
    int result = -1;

    memset(&config, 0, sizeof(config));
    memset(&available, 0, sizeof(available));
    if (text_arg(arguments, "root", 1, 4096, &value, error) != 0 ||
            text_arg(arguments, "reason", 1, 4096, &reason_raw, error) != 0)
        goto done;
    if (value[0] == '-') {
        fail(error, "root must not start with '-'");
        goto done;
    }
    {
        kt_json_t *value_node = kt_json_object_get(arguments, "preferred_scope");
        if (!json_is_null(value_node)) {
            const char *text = kt_json_as_string(value_node);
            if (text == NULL || find_choice(text) == NULL) {
                fail(error,
                     "preferred_scope must be session, project, project_and_subdirectories, or all");
                goto done;
            }
            preferred = kt_strdup(text);
            if (preferred == NULL) {
                fail(error, "out of memory");
                goto done;
            }
        }
    }
    reason = clean_reason(reason_raw);
    if (reason == NULL) {
        fail(error, "out of memory");
        goto done;
    }
    session = kt_access_session();
    build_choices(session != NULL, preferred, &choices);
    if (preferred != NULL && strcmp(preferred, "session") == 0 &&
            session == NULL) {
        fail(error,
             "session access is unavailable because this harness supplied no stable session identifier");
        goto done;
    }
    if (load_config(&config, error) != 0)
        goto done;
    if (resolve_root(&config, value, &root, &label, &available, error) != 0)
        goto done;
    if (kt_resolve_root_access(root, label, NULL, &config, NULL, &policy) != 0) {
        fail(error, "out of memory");
        goto done;
    }
    if (policy == KT_ACCESS_ALLOW) {
        outcome->text = kt_strdup(
            "That root is already readable; no approval is needed.");
        outcome->structured = kt_json_object();
        if (outcome->text == NULL || outcome->structured == NULL) {
            fail(error, "out of memory");
            goto done;
        }
        set_bool(outcome->structured, "changed", false);
        set_string(outcome->structured, "access", "allow");
        result = 0;
        goto done;
    }
    if (policy == KT_ACCESS_FORCE_PRIVATE) {
        fail(error, "that root is unavailable and cannot be approved through the harness");
        goto done;
    }
    if (policy == KT_ACCESS_DENY) {
        fail(error,
             "that root is denied by the user's policy; only the user can change that, using an explicit CLI policy decision. Do not work around it.");
        goto done;
    }
    if (project_directory(&cwd, error) != 0)
        goto done;
    if (!g_client_elicitation) {
        if (access_fallback(root, cwd,
                "This client cannot show approval prompts.", &choices, outcome,
                error) == 0)
            result = 0;
        goto done;
    }
    {
        char *identity = kt_root_identity(root, NULL);
        kt_strbuf message = KT_STRBUF_INIT;
        kt_json_t *schema = NULL;
        kt_json_t *properties = NULL;
        kt_json_t *decision_schema = NULL;
        kt_json_t *enum_array = NULL;
        kt_json_t *names_array = NULL;
        kt_json_t *required = NULL;
        kt_json_t *response = NULL;
        char *action = NULL;
        char *elicitation_error = NULL;
        int rc;
        size_t index;

        if (identity == NULL ||
                kt_strbuf_appendf(&message,
                    "An agent is asking to read a knowledge root.\n\nRoot: %s\n"
                    "Project directory: %s\nReason (from the agent): %s\n\n"
                    "Approving lets kt read this root's leaves within the selected scope; retrieved text may be sent to your model provider. "
                    "For identity-owned access, decline this prompt and configure the trusted launcher's actor policy. "
                    "It does not grant direct filesystem access. Decline to refuse.",
                    identity, cwd, reason) != 0) {
            free(identity);
            kt_strbuf_free(&message);
            fail(error, "out of memory");
            goto done;
        }
        free(identity);
        schema = kt_json_object();
        properties = kt_json_object();
        decision_schema = kt_json_object();
        enum_array = kt_json_array();
        names_array = kt_json_array();
        required = kt_json_array();
        if (schema == NULL || properties == NULL || decision_schema == NULL ||
                enum_array == NULL || names_array == NULL || required == NULL)
            goto schema_fail;
        set_string(schema, "type", "object");
        set_string(decision_schema, "type", "string");
        set_string(decision_schema, "title", "Grant");
        set_string(decision_schema, "description", "Where the approval applies");
        for (index = 0; index < choices.count; index++) {
            if (array_push_string(enum_array, choices.items[index]->name) != 0 ||
                    array_push_string(names_array,
                                      choices.items[index]->title) != 0)
                goto schema_fail;
        }
        if (array_push_string(required, "decision") != 0 ||
                !kt_json_object_set(decision_schema, "enum", enum_array) ||
                !kt_json_object_set(decision_schema, "enumNames", names_array) ||
                !kt_json_object_set(properties, "decision", decision_schema) ||
                !kt_json_object_set(schema, "properties", properties) ||
                !kt_json_object_set(schema, "required", required))
            goto schema_fail;
        enum_array = NULL;
        names_array = NULL;
        properties = NULL;
        decision_schema = NULL;
        required = NULL;
        rc = elicit(message.data, schema, &response, &action,
                    &elicitation_error);
        schema = NULL;
        kt_strbuf_free(&message);
        if (rc != 0) {
            kt_strbuf failure = KT_STRBUF_INIT;
            int ok;
            if (kt_strbuf_appendf(&failure,
                    "The MCP approval prompt failed (%s).",
                    elicitation_error != NULL ? elicitation_error : "error") != 0)
                ok = -1;
            else
                ok = access_fallback(root, cwd, failure.data, &choices,
                                     outcome, error);
            kt_strbuf_free(&failure);
            free(action);
            free(elicitation_error);
            if (ok == 0)
                result = 0;
            goto done;
        }
        if (action == NULL || strcmp(action, "accept") != 0) {
            const char *client_result = NULL;
            if (action != NULL && strcmp(action, "decline") == 0)
                client_result = "The MCP client returned action=decline. The server cannot verify that the harness displayed a prompt, so this is not recorded as a user refusal.";
            else if (action != NULL && strcmp(action, "cancel") == 0)
                client_result = "The MCP client cancelled the approval request.";
            else {
                kt_strbuf failure = KT_STRBUF_INIT;
                int ok;
                if (elicitation_error != NULL)
                    (void)kt_strbuf_appendf(&failure,
                        "The MCP client failed the approval request (%s).",
                        elicitation_error);
                else
                    (void)kt_strbuf_append(&failure,
                        "The MCP client failed the approval request.");
                ok = access_fallback(root, cwd, failure.data, &choices,
                                     outcome, error);
                kt_strbuf_free(&failure);
                free(action);
                free(elicitation_error);
                kt_json_free(response);
                if (ok == 0)
                    result = 0;
                goto done;
            }
            if (access_fallback(root, cwd, client_result, &choices, outcome,
                                error) == 0)
                result = 0;
            free(action);
            free(elicitation_error);
            kt_json_free(response);
            goto done;
        }
        {
            kt_json_t *result_object = kt_json_object_get(response, "result");
            kt_json_t *content = result_object != NULL &&
                    kt_json_type(result_object) == KT_JSON_OBJECT
                ? kt_json_object_get(result_object, "content") : NULL;
            const char *decision = content != NULL &&
                    kt_json_type(content) == KT_JSON_OBJECT
                ? kt_json_get_string(content, "decision") : NULL;
            const access_choice *choice;
            int ok;
            if (!choice_in_list(&choices, decision)) {
                ok = access_fallback(root, cwd,
                        "The MCP client returned an invalid approval response.",
                        &choices, outcome, error);
                free(action);
                free(elicitation_error);
                kt_json_free(response);
                if (ok == 0)
                    result = 0;
                goto done;
            }
            choice = find_choice(decision);
            {
                char *api_error = NULL;
                if (kt_apply_access_decision(&config, root, label, &available,
                        "allow", choice->scope, cwd,
                        choice->subdirectories != 0, session, &api_error) != 0) {
                    char *trimmed = strip_copy(api_error != NULL
                                               ? api_error : "");
                    free(api_error);
                    if (trimmed != NULL) {
                        free(*error);
                        *error = trimmed;
                    } else {
                        fail(error, "out of memory");
                    }
                    free(action);
                    free(elicitation_error);
                    kt_json_free(response);
                    goto done;
                }
            }
            kt_cache_invalidate_all(g_cache);
            {
                kt_strbuf approved = KT_STRBUF_INIT;
                if (kt_strbuf_appendf(&approved,
                        "The user approved reading that root for %s. Retry your lookup.",
                        choice_where(decision)) != 0) {
                    kt_strbuf_free(&approved);
                    free(action);
                    free(elicitation_error);
                    kt_json_free(response);
                    fail(error, "out of memory");
                    goto done;
                }
                outcome->text = kt_strbuf_detach(&approved);
            }
            outcome->structured = kt_json_object();
            if (outcome->text == NULL || outcome->structured == NULL) {
                free(action);
                free(elicitation_error);
                kt_json_free(response);
                fail(error, "out of memory");
                goto done;
            }
            set_bool(outcome->structured, "changed", true);
            set_string(outcome->structured, "root", root);
            set_string(outcome->structured, "access", "allow");
            set_string(outcome->structured, "scope", decision);
            free(action);
            free(elicitation_error);
            kt_json_free(response);
            result = 0;
            goto done;
        }

schema_fail:
        kt_json_free(schema);
        kt_json_free(properties);
        kt_json_free(decision_schema);
        kt_json_free(enum_array);
        kt_json_free(names_array);
        kt_json_free(required);
        kt_strbuf_free(&message);
        fail(error, "out of memory");
        goto done;
    }

done:
    free(value);
    free(reason_raw);
    free(reason);
    free(preferred);
    free(session);
    free(root);
    free(label);
    free(cwd);
    kt_roots_free(&available);
    kt_access_config_free(&config);
    return result;
}

static int tool_access_confirm(kt_json_t *arguments, tool_outcome *outcome,
                               char **error)
{
    char *request_id = NULL;
    char *scope_name = NULL;
    int index;
    const access_choice *choice;
    kt_access_config_t config;
    kt_roots_t available;
    char *root = NULL;
    char *label = NULL;
    char *cwd = NULL;
    char *session = NULL;
    kt_access_t policy;
    int result = -1;

    memset(&config, 0, sizeof(config));
    memset(&available, 0, sizeof(available));
    if (text_arg(arguments, "request_id", 1, 100, &request_id, error) != 0 ||
            text_arg(arguments, "scope", 1, 100, &scope_name, error) != 0)
        goto done;
    choice = find_choice(scope_name);
    if (choice == NULL) {
        fail(error,
             "scope must be session, project, project_and_subdirectories, or all");
        goto done;
    }
    index = request_index(request_id);
    if (index < 0) {
        fail(error,
             "that pending access request is unknown or has already been used; call knowledgetrees.access_request again");
        goto done;
    }
    if (strcmp(g_requests[index].kind, "grant") != 0) {
        fail(error, "that pending request is for revocation, not a grant");
        goto done;
    }
    session = kt_access_session();
    if (strcmp(scope_name, "session") == 0 && session == NULL) {
        fail(error,
             "session access is unavailable because this harness supplied no stable session identifier");
        goto done;
    }
    if (load_config(&config, error) != 0)
        goto done;
    if (resolve_root(&config, g_requests[index].root, &root, &label,
                     &available, error) != 0)
        goto done;
    if (project_directory(&cwd, error) != 0)
        goto done;
    if (strcmp(root, g_requests[index].root) != 0 ||
            strcmp(cwd, g_requests[index].project) != 0) {
        fail(error,
             "the pending request no longer matches this root and project; call knowledgetrees.access_request again");
        goto done;
    }
    if (kt_resolve_root_access(root, label, NULL, &config, NULL, &policy) != 0) {
        fail(error, "out of memory");
        goto done;
    }
    if (policy == KT_ACCESS_FORCE_PRIVATE) {
        fail(error, "that root is unavailable and cannot be approved through the harness");
        goto done;
    }
    if (policy == KT_ACCESS_DENY) {
        fail(error,
             "that root is denied by the user's policy; the pending request cannot override it");
        goto done;
    }
    if (policy == KT_ACCESS_ALLOW) {
        request_remove_at((size_t)index);
        outcome->text = kt_strdup(
            "That root is already readable; the pending request is closed.");
        outcome->structured = kt_json_object();
        if (outcome->text == NULL || outcome->structured == NULL) {
            fail(error, "out of memory");
            goto done;
        }
        set_bool(outcome->structured, "changed", false);
        set_string(outcome->structured, "access", "allow");
        set_string(outcome->structured, "request_id", request_id);
        result = 0;
        goto done;
    }
    {
        char *api_error = NULL;
        char *stored_project = kt_strdup(g_requests[index].project);
        char *stored_id = kt_strdup(g_requests[index].id);
        if (stored_project == NULL || stored_id == NULL) {
            free(stored_project);
            free(stored_id);
            fail(error, "out of memory");
            goto done;
        }
        if (kt_apply_access_decision(&config, root, label, &available,
                "allow", choice->scope, stored_project,
                choice->subdirectories != 0, session, &api_error) != 0) {
            char *trimmed = strip_copy(api_error != NULL ? api_error : "");
            free(api_error);
            free(stored_project);
            free(stored_id);
            if (trimmed != NULL) {
                free(*error);
                *error = trimmed;
            } else {
                fail(error, "out of memory");
            }
            goto done;
        }
        request_remove_at((size_t)index);
        kt_cache_invalidate_all(g_cache);
        {
            kt_strbuf approved = KT_STRBUF_INIT;
            if (kt_strbuf_appendf(&approved,
                    "Completed the user's explicit authorization for %s. Retry your lookup.",
                    choice_where(scope_name)) != 0) {
                kt_strbuf_free(&approved);
                free(stored_project);
                free(stored_id);
                fail(error, "out of memory");
                goto done;
            }
            outcome->text = kt_strbuf_detach(&approved);
        }
        outcome->structured = kt_json_object();
        free(stored_project);
        if (outcome->text == NULL || outcome->structured == NULL) {
            free(stored_id);
            fail(error, "out of memory");
            goto done;
        }
        set_bool(outcome->structured, "changed", true);
        set_string(outcome->structured, "root", root);
        set_string(outcome->structured, "access", "allow");
        set_string(outcome->structured, "scope", scope_name);
        set_string(outcome->structured, "request_id", stored_id);
        free(stored_id);
    }
    result = 0;

done:
    free(request_id);
    free(scope_name);
    free(root);
    free(label);
    free(cwd);
    free(session);
    kt_roots_free(&available);
    kt_access_config_free(&config);
    return result;
}

static int tool_access_revoke(kt_json_t *arguments, tool_outcome *outcome,
                              char **error)
{
    char *value = NULL;
    char *scope = NULL;
    char *root = NULL;
    char *label = NULL;
    char *cwd = NULL;
    char *session = NULL;
    kt_access_config_t config;
    kt_roots_t available;
    kt_access_decision_t decision;
    char *preview_effect = NULL;
    char *request_id = NULL;
    int result = -1;

    memset(&config, 0, sizeof(config));
    memset(&available, 0, sizeof(available));
    memset(&decision, 0, sizeof(decision));
    if (text_arg(arguments, "root", 1, 4096, &value, error) != 0)
        goto done;
    {
        kt_json_t *value_node = kt_json_object_get(arguments, "scope");
        if (value_node == NULL) {
            scope = kt_strdup("project");
        } else if (kt_json_type(value_node) == KT_JSON_STRING) {
            scope = kt_strdup(kt_json_as_string(value_node));
        }
        if (scope == NULL) {
            fail(error,
                 "root must not start with '-' and scope must be session, project, or all");
            goto done;
        }
    }
    if (value[0] == '-' ||
            (strcmp(scope, "session") != 0 && strcmp(scope, "project") != 0 &&
             strcmp(scope, "all") != 0)) {
        fail(error,
             "root must not start with '-' and scope must be session, project, or all");
        goto done;
    }
    if (load_config(&config, error) != 0)
        goto done;
    if (resolve_root(&config, value, &root, &label, &available, error) != 0)
        goto done;
    if (project_directory(&cwd, error) != 0)
        goto done;
    if (kt_resolve_root_access_full(root, label, cwd, &config, NULL,
                                    &decision) != 0) {
        fail(error, "out of memory");
        goto done;
    }
    if (strcmp(scope, "session") == 0) {
        session = kt_access_session();
        if (session == NULL) {
            fail(error,
                 "this harness supplied no stable session identifier");
            goto done;
        }
        if (decision.source == NULL ||
                strcmp(decision.source, "session grant") != 0) {
            outcome->text = kt_strdup(
                "No session grant is active for that root; persistent access is unchanged.");
            outcome->structured = kt_json_object();
            if (outcome->text == NULL || outcome->structured == NULL) {
                fail(error, "out of memory");
                goto done;
            }
            set_bool(outcome->structured, "changed", false);
            set_string(outcome->structured, "scope", "session");
            result = 0;
            goto done;
        }
        {
            char *api_error = NULL;
            if (kt_apply_access_decision(&config, root, label, &available,
                    "reset", "session", cwd, false, session,
                    &api_error) != 0) {
                char *trimmed = strip_copy(api_error != NULL ? api_error : "");
                free(api_error);
                if (trimmed != NULL) {
                    free(*error);
                    *error = trimmed;
                } else {
                    fail(error, "out of memory");
                }
                goto done;
            }
        }
        kt_cache_invalidate_all(g_cache);
        outcome->text = kt_strdup(
            "Removed this session's temporary access. Persistent access is unchanged.");
        outcome->structured = kt_json_object();
        if (outcome->text == NULL || outcome->structured == NULL) {
            fail(error, "out of memory");
            goto done;
        }
        set_bool(outcome->structured, "changed", true);
        set_string(outcome->structured, "root", root);
        set_string(outcome->structured, "scope", "session");
        result = 0;
        goto done;
    }
    {
        kt_access_config_t preview;
        char *api_error = NULL;
        int preview_status;

        if (load_config(&preview, &api_error) != 0) {
            char *trimmed = strip_copy(api_error != NULL ? api_error : "");
            free(api_error);
            if (trimmed != NULL) {
                free(*error);
                *error = trimmed;
            } else {
                fail(error, "out of memory");
            }
            goto done;
        }
        preview_status = kt_apply_revocation(&preview, root, label, &available,
                                             scope, cwd, false,
                                             &preview_effect, &api_error);
        kt_access_config_free(&preview);
        if (preview_status != 0) {
            char *trimmed = strip_copy(api_error != NULL ? api_error
                                    : (preview_effect != NULL ? preview_effect
                                                              : ""));
            free(api_error);
            free(preview_effect);
            preview_effect = NULL;
            if (trimmed != NULL) {
                free(*error);
                *error = trimmed;
            } else {
                fail(error, "out of memory");
            }
            goto done;
        }
        if (preview_effect == NULL) {
            preview_effect = kt_strdup("");
            if (preview_effect == NULL) {
                fail(error, "out of memory");
                goto done;
            }
        }
    }
    {
        char *global_root = kt_global_knowledge_root();
        int wider = strcmp(scope, "all") == 0 ||
                    (decision.project != NULL &&
                     strcmp(decision.project, cwd) != 0) ||
                    (global_root != NULL &&
                     strcmp(root, global_root) == 0);
        free(global_root);

        if (wider) {
            kt_json_t *value_node = kt_json_object_get(arguments, "request_id");
            if (!json_is_null(value_node)) {
                int index;
                char *stored_root;
                char *stored_project;
                char *stored_scope;
                char *stored_id;
                char *api_error = NULL;

                if (text_arg(arguments, "request_id", 1, 100, &request_id,
                             error) != 0)
                    goto done;
                index = request_index(request_id);
                if (index < 0) {
                    fail(error,
                         "that pending revocation is unknown or has already been used; call knowledgetrees.access_revoke again");
                    goto done;
                }
                if (strcmp(g_requests[index].kind, "revoke") != 0 ||
                        strcmp(g_requests[index].root, root) != 0 ||
                        strcmp(g_requests[index].project, cwd) != 0 ||
                        strcmp(g_requests[index].scope, scope) != 0) {
                    fail(error,
                         "the pending revocation does not match this root, project, and scope");
                    goto done;
                }
                stored_root = kt_strdup(g_requests[index].root);
                stored_project = kt_strdup(g_requests[index].project);
                stored_scope = kt_strdup(g_requests[index].scope);
                stored_id = kt_strdup(g_requests[index].id);
                if (stored_root == NULL || stored_project == NULL ||
                        stored_scope == NULL || stored_id == NULL) {
                    free(stored_root);
                    free(stored_project);
                    free(stored_scope);
                    free(stored_id);
                    fail(error, "out of memory");
                    goto done;
                }
                free(stored_root);
                free(stored_project);
                free(stored_scope);
                if (kt_apply_revocation(&config, root, label, &available,
                        scope, cwd, true, NULL, &api_error) != 0) {
                    char *trimmed = strip_copy(api_error != NULL
                                               ? api_error : "");
                    free(api_error);
                    free(stored_id);
                    if (trimmed != NULL) {
                        free(*error);
                        *error = trimmed;
                    } else {
                        fail(error, "out of memory");
                    }
                    goto done;
                }
                request_remove_at((size_t)index);
                kt_cache_invalidate_all(g_cache);
                {
                    kt_strbuf final = KT_STRBUF_INIT;
                    if (kt_strbuf_append(&final, preview_effect) != 0 ||
                            kt_strbuf_append(&final,
                                " Completed the user's explicit authorization.") != 0) {
                        kt_strbuf_free(&final);
                        free(stored_id);
                        fail(error, "out of memory");
                        goto done;
                    }
                    outcome->text = kt_strbuf_detach(&final);
                }
                outcome->structured = kt_json_object();
                if (outcome->text == NULL || outcome->structured == NULL) {
                    free(stored_id);
                    fail(error, "out of memory");
                    goto done;
                }
                set_bool(outcome->structured, "changed", true);
                set_string(outcome->structured, "root", root);
                set_string(outcome->structured, "scope", scope);
                set_string(outcome->structured, "request_id", stored_id);
                free(stored_id);
                result = 0;
                goto done;
            }
            if (!g_client_elicitation) {
                char *pending_id = pending_access("revoke", root, cwd, scope);
                if (pending_id == NULL) {
                    fail(error, "out of memory");
                    goto done;
                }
                {
                    kt_strbuf text = KT_STRBUF_INIT;
                    if (kt_strbuf_appendf(&text,
                            "This change reaches beyond this project directory, and this client cannot show confirmation prompts. "
                            "Access is unchanged. Ask the user to authorize this exact revocation in conversation, then call "
                            "knowledgetrees.access_revoke again with request_id %s, the same root, and scope %s.",
                            pending_id, scope) != 0) {
                        kt_strbuf_free(&text);
                        free(pending_id);
                        fail(error, "out of memory");
                        goto done;
                    }
                    outcome->text = kt_strbuf_detach(&text);
                }
                outcome->structured = kt_json_object();
                if (outcome->text == NULL || outcome->structured == NULL) {
                    free(pending_id);
                    fail(error, "out of memory");
                    goto done;
                }
                set_bool(outcome->structured, "changed", false);
                {
                    kt_json_t *pending_object = kt_json_object();
                    if (pending_object == NULL) {
                        free(pending_id);
                        fail(error, "out of memory");
                        goto done;
                    }
                    set_string(pending_object, "request_id", pending_id);
                    set_string(pending_object, "root", root);
                    set_string(pending_object, "scope", scope);
                    if (!kt_json_object_set(outcome->structured, "pending",
                                            pending_object)) {
                        kt_json_free(pending_object);
                        free(pending_id);
                        fail(error, "out of memory");
                        goto done;
                    }
                }
                free(pending_id);
                result = 0;
                goto done;
            }
            {
                char *identity = kt_root_identity(root, NULL);
                kt_strbuf message = KT_STRBUF_INIT;
                kt_json_t *schema = NULL;
                kt_json_t *properties = NULL;
                kt_json_t *confirm_schema = NULL;
                kt_json_t *required = NULL;
                kt_json_t *response = NULL;
                char *action = NULL;
                char *elicitation_error = NULL;
                int rc;

                if (identity == NULL ||
                        kt_strbuf_appendf(&message,
                            "An agent asks to revoke access to a knowledge root.\n\nRoot: %s\n"
                            "Project directory: %s\nEffect: %s\n\n"
                            "Accept to make this change; decline to leave access as it is.",
                            identity, cwd, preview_effect) != 0) {
                    free(identity);
                    kt_strbuf_free(&message);
                    fail(error, "out of memory");
                    goto done;
                }
                free(identity);
                schema = kt_json_object();
                properties = kt_json_object();
                confirm_schema = kt_json_object();
                required = kt_json_array();
                if (schema == NULL || properties == NULL ||
                        confirm_schema == NULL || required == NULL)
                    goto revoke_schema_fail;
                set_string(schema, "type", "object");
                set_string(confirm_schema, "type", "boolean");
                set_string(confirm_schema, "title", "Revoke access");
                set_string(confirm_schema, "description",
                           "Confirm the change described above");
                if (array_push_string(required, "confirm") != 0 ||
                        !kt_json_object_set(properties, "confirm",
                                            confirm_schema) ||
                        !kt_json_object_set(schema, "properties", properties) ||
                        !kt_json_object_set(schema, "required", required))
                    goto revoke_schema_fail;
                properties = NULL;
                confirm_schema = NULL;
                required = NULL;
                rc = elicit(message.data, schema, &response, &action,
                            &elicitation_error);
                schema = NULL;
                kt_strbuf_free(&message);
                if (rc != 0)
                    action = kt_strdup("error");
                {
                    kt_json_t *result_object = response != NULL
                        ? kt_json_object_get(response, "result") : NULL;
                    kt_json_t *content = result_object != NULL &&
                            kt_json_type(result_object) == KT_JSON_OBJECT
                        ? kt_json_object_get(result_object, "content") : NULL;
                    int confirmed = content != NULL &&
                            kt_json_type(content) == KT_JSON_OBJECT &&
                            json_is_true(kt_json_object_get(content,
                                                            "confirm"));
                    if (action == NULL || strcmp(action, "accept") != 0 ||
                            !confirmed) {
                        char *pending_id = pending_access("revoke", root, cwd,
                                                          scope);
                        kt_strbuf text = KT_STRBUF_INIT;
                        if (pending_id == NULL) {
                            free(action);
                            free(elicitation_error);
                            kt_json_free(response);
                            fail(error, "out of memory");
                            goto done;
                        }
                        if (kt_strbuf_appendf(&text,
                                "The MCP client did not confirm revocation (%s%s); access is unchanged. "
                                "Ask the user to authorize this exact revocation in conversation, then call knowledgetrees.access_revoke again "
                                "with request_id %s, the same root, and scope %s.",
                                action != NULL ? action : "invalid",
                                elicitation_error != NULL ? ": " : "",
                                pending_id, scope) != 0 ||
                                (elicitation_error != NULL &&
                                 kt_strbuf_append(&text,
                                     elicitation_error) != 0) ||
                                kt_strbuf_append(&text, ")") != 0) {
                            kt_strbuf_free(&text);
                            free(pending_id);
                            free(action);
                            free(elicitation_error);
                            kt_json_free(response);
                            fail(error, "out of memory");
                            goto done;
                        }
                        outcome->text = kt_strbuf_detach(&text);
                        outcome->structured = kt_json_object();
                        free(action);
                        free(elicitation_error);
                        kt_json_free(response);
                        if (outcome->text == NULL ||
                                outcome->structured == NULL) {
                            free(pending_id);
                            fail(error, "out of memory");
                            goto done;
                        }
                        set_bool(outcome->structured, "changed", false);
                        {
                            kt_json_t *pending_object = kt_json_object();
                            if (pending_object == NULL) {
                                free(pending_id);
                                fail(error, "out of memory");
                                goto done;
                            }
                            set_string(pending_object, "request_id",
                                       pending_id);
                            set_string(pending_object, "root", root);
                            set_string(pending_object, "scope", scope);
                            if (!kt_json_object_set(outcome->structured,
                                                    "pending",
                                                    pending_object)) {
                                kt_json_free(pending_object);
                                free(pending_id);
                                fail(error, "out of memory");
                                goto done;
                            }
                        }
                        free(pending_id);
                        result = 0;
                        goto done;
                    }
                }
                free(action);
                free(elicitation_error);
                kt_json_free(response);
                goto revoke_wider_done;

revoke_schema_fail:
                kt_json_free(schema);
                kt_json_free(properties);
                kt_json_free(confirm_schema);
                kt_json_free(required);
                kt_strbuf_free(&message);
                fail(error, "out of memory");
                goto done;
            }
revoke_wider_done:
            ;
        }
    }
    {
        char *api_error = NULL;
        if (kt_apply_revocation(&config, root, label, &available, scope, cwd,
                                true, NULL, &api_error) != 0) {
            char *trimmed = strip_copy(api_error != NULL ? api_error : "");
            free(api_error);
            if (trimmed != NULL) {
                free(*error);
                *error = trimmed;
            } else {
                fail(error, "out of memory");
            }
            goto done;
        }
    }
    kt_cache_invalidate_all(g_cache);
    {
        kt_strbuf final = KT_STRBUF_INIT;
        if (kt_strbuf_append(&final, preview_effect) != 0 ||
                kt_strbuf_append(&final,
                    " Asking for it again will prompt the user.") != 0) {
            kt_strbuf_free(&final);
            fail(error, "out of memory");
            goto done;
        }
        outcome->text = kt_strbuf_detach(&final);
    }
    outcome->structured = kt_json_object();
    if (outcome->text == NULL || outcome->structured == NULL) {
        fail(error, "out of memory");
        goto done;
    }
    set_bool(outcome->structured, "changed", true);
    set_string(outcome->structured, "root", root);
    set_string(outcome->structured, "scope", scope);
    result = 0;

done:
    free(value);
    free(scope);
    free(root);
    free(label);
    free(cwd);
    free(session);
    free(request_id);
    free(preview_effect);
    kt_roots_free(&available);
    kt_access_decision_free(&decision);
    kt_access_config_free(&config);
    return result;
}

/* ------------------------------------------------------------------ */
/* Dispatch                                                            */
/* ------------------------------------------------------------------ */

typedef int (*tool_handler)(kt_json_t *arguments, tool_outcome *outcome,
                            char **error);

typedef struct {
    const char *name;
    tool_handler handler;
} handler_entry;

static const handler_entry HANDLERS[] = {
    { "info", tool_info },
    { "lookup", tool_lookup },
    { "find", tool_find },
    { "grep", tool_grep },
    { "read", tool_read },
    { "rewrite", tool_rewrite },
    { "renew", tool_renew },
    { "undo", tool_undo },
    { "add", tool_add },
    { "rm", tool_rm },
    { "mv", tool_mv },
    { "combine", tool_combine },
    { "init", tool_init },
    { "dict", tool_dict },
    { "roots", tool_roots },
    { "register", tool_register },
    { "prove", tool_prove },
    { "status", tool_status },
    { "audit", tool_audit },
    { "access_status", tool_access_status },
    { "access_revoke", tool_access_revoke },
    { "access_request", tool_access_request },
    { "access_confirm", tool_access_confirm }
};

static tool_handler find_handler(const char *name)
{
    size_t index;

    for (index = 0; index < sizeof(HANDLERS) / sizeof(HANDLERS[0]); index++) {
        if (strcmp(HANDLERS[index].name, name) == 0)
            return HANDLERS[index].handler;
    }
    return NULL;
}

static double similarity(const char *left, const char *right)
{
    size_t left_length = strlen(left);
    size_t right_length = strlen(right);
    size_t *previous;
    size_t *current;
    size_t row;
    double ratio;

    if (left_length == 0 || right_length == 0)
        return 0.0;
    previous = calloc(right_length + 1, sizeof(*previous));
    current = calloc(right_length + 1, sizeof(*current));
    if (previous == NULL || current == NULL) {
        free(previous);
        free(current);
        return 0.0;
    }
    for (row = 1; row <= left_length; row++) {
        size_t column;
        for (column = 1; column <= right_length; column++) {
            if (left[row - 1] == right[column - 1])
                current[column] = previous[column - 1] + 1;
            else
                current[column] = previous[column] > current[column - 1]
                                ? previous[column] : current[column - 1];
        }
        {
            size_t *swap = previous;
            previous = current;
            current = swap;
        }
        memset(current, 0, (right_length + 1) * sizeof(*current));
    }
    ratio = (2.0 * (double)previous[right_length]) /
            ((double)left_length + (double)right_length);
    free(previous);
    free(current);
    return ratio;
}

static const char *closest_key(const char *name, const kt_strvec *accepted,
                               char **suggestion)
{
    size_t index;
    size_t best = SIZE_MAX;
    double best_ratio = 0.6;

    *suggestion = NULL;
    for (index = 0; index < accepted->len; index++) {
        double ratio = similarity(name, accepted->items[index]);
        if (ratio > best_ratio) {
            best_ratio = ratio;
            best = index;
        }
    }
    if (best == SIZE_MAX)
        return NULL;
    *suggestion = kt_strdup(accepted->items[best]);
    return accepted->items[best];
}

static int join_vector_text(const kt_strvec *values, kt_strbuf *out)
{
    size_t index;

    if (values->len == 0)
        return kt_strbuf_append(out, "none");
    for (index = 0; index < values->len; index++) {
        if (index > 0 && kt_strbuf_append(out, ", ") != 0)
            return -1;
        if (kt_strbuf_append(out, values->items[index]) != 0)
            return -1;
    }
    return 0;
}

static int dispatch_tool(const char *name, kt_json_t *arguments,
                         tool_outcome *outcome, char **error)
{
    kt_json_t *tool;
    kt_json_t *schema;
    kt_json_t *properties;
    kt_json_t *required;
    kt_strvec accepted = KT_STRVEC_INIT;
    kt_strvec provided = KT_STRVEC_INIT;
    kt_strvec unknown = KT_STRVEC_INIT;
    kt_strvec missing = KT_STRVEC_INIT;
    tool_handler handler;
    int result = -1;

    if (name == NULL || arguments == NULL ||
            kt_json_type(arguments) != KT_JSON_OBJECT)
        return fail(error, "unknown tool or malformed arguments");
    tool = find_tool(name);
    handler = find_handler(name);
    if (tool == NULL || handler == NULL)
        return fail(error, "unknown tool or malformed arguments");
    schema = kt_json_object_get(tool, "inputSchema");
    properties = schema != NULL ? kt_json_object_get(schema, "properties")
                                : NULL;
    required = schema != NULL ? kt_json_object_get(schema, "required") : NULL;
    if (json_object_keys(properties, &accepted) != 0 ||
            json_object_keys(arguments, &provided) != 0)
        goto nomem;
    if (accepted.len > 1)
        qsort(accepted.items, accepted.len, sizeof(*accepted.items),
              compare_strings);
    {
        size_t index;
        for (index = 0; index < provided.len; index++) {
            if (!key_in_vector(&accepted, provided.items[index])) {
                char *suggestion = NULL;
                kt_strbuf described = KT_STRBUF_INIT;
                if (closest_key(provided.items[index], &accepted,
                                &suggestion) != NULL) {
                    if (kt_strbuf_appendf(&described, "%s (did you mean %s?)",
                                          provided.items[index],
                                          suggestion) != 0) {
                        free(suggestion);
                        kt_strbuf_free(&described);
                        goto nomem;
                    }
                } else if (kt_strbuf_append(&described,
                                            provided.items[index]) != 0) {
                    free(suggestion);
                    kt_strbuf_free(&described);
                    goto nomem;
                }
                free(suggestion);
                {
                    char *text = kt_strbuf_detach(&described);
                    if (text == NULL ||
                            kt_strvec_push_owned(&unknown, text) != 0) {
                        goto nomem;
                    }
                }
            }
        }
    }
    if (unknown.len > 0) {
        kt_strbuf message = KT_STRBUF_INIT;
        kt_strbuf unknown_text = KT_STRBUF_INIT;
        kt_strbuf accepted_text = KT_STRBUF_INIT;
        if (join_vector_text(&unknown, &unknown_text) != 0 ||
                join_vector_text(&accepted, &accepted_text) != 0 ||
                kt_strbuf_appendf(&message,
                    "unknown argument(s) for %s: %s. Accepted: %s. Signature: %s",
                    name, unknown_text.data != NULL ? unknown_text.data : "",
                    accepted_text.data != NULL ? accepted_text.data : "",
                    signature_for(name)) != 0) {
            kt_strbuf_free(&message);
            kt_strbuf_free(&unknown_text);
            kt_strbuf_free(&accepted_text);
            goto nomem;
        }
        *error = kt_strbuf_detach(&message);
        kt_strbuf_free(&unknown_text);
        kt_strbuf_free(&accepted_text);
        goto done;
    }
    if (required != NULL) {
        size_t index;
        for (index = 0; index < kt_json_array_len(required); index++) {
            const char *field = kt_json_as_string(
                kt_json_array_get(required, index));
            if (field != NULL && kt_json_object_get(arguments, field) == NULL) {
                if (kt_strvec_push(&missing, field) != 0)
                    goto nomem;
            }
        }
    }
    if (missing.len > 0) {
        kt_strbuf message = KT_STRBUF_INIT;
        kt_strbuf missing_text = KT_STRBUF_INIT;
        kt_strbuf accepted_text = KT_STRBUF_INIT;
        if (join_vector_text(&missing, &missing_text) != 0 ||
                join_vector_text(&accepted, &accepted_text) != 0 ||
                kt_strbuf_appendf(&message,
                    "missing required argument(s) for %s: %s. Accepted: %s. Signature: %s",
                    name, missing_text.data != NULL ? missing_text.data : "",
                    accepted_text.data != NULL ? accepted_text.data : "",
                    signature_for(name)) != 0) {
            kt_strbuf_free(&message);
            kt_strbuf_free(&missing_text);
            kt_strbuf_free(&accepted_text);
            goto nomem;
        }
        *error = kt_strbuf_detach(&message);
        kt_strbuf_free(&missing_text);
        kt_strbuf_free(&accepted_text);
        goto done;
    }
    result = handler(arguments, outcome, error);
    goto done;

nomem:
    result = fail(error, "out of memory");
done:
    kt_strvec_free(&accepted);
    kt_strvec_free(&provided);
    kt_strvec_free(&unknown);
    kt_strvec_free(&missing);
    return result;
}

/* ------------------------------------------------------------------ */
/* Prompts                                                             */
/* ------------------------------------------------------------------ */

typedef struct {
    const char *name;
    const char *description;
    int has_address;
} prompt_definition;

static const prompt_definition PROMPTS[] = {
    { "frontier_review",
      "Bring affected knowledge to its current frontier", 0 },
    { "garden", "Review non-green and structurally suspect leaves", 0 },
    { "revoke_access",
      "Review and give back access this project no longer needs", 0 },
    { "verify_leaf", "Verify one leaf against current evidence", 1 }
};

static const char *const GARDEN_TEXT =
    "Garden the knowledge tree: call knowledgetrees.status and knowledgetrees.audit. For each yellow or brown leaf knowledgetrees.read it, "
    "immediately report any brown leaf before other work, check its claims against current evidence, "
    "diagnose and recompute the current answer with knowledgetrees.rewrite, and only when the whole leaf is verified "
    "call knowledgetrees.renew. Classify suspect audit results, but do not infer poisoning or rewrite mechanically. "
    "Dates are legitimate in current machine state, schedules, queues, events, and protocol identifiers. "
    "Git owns historical narration. Report what changed and what remains unresolved.";

static const char *const REVOKE_TEXT =
    "Call knowledgetrees.access_status to see which roots this project can read and why. For each restricted "
    "root you do not need for the current work, call knowledgetrees.access_revoke (widening changes ask the "
    "user). Report what you revoked and what you kept, and why.";

static const prompt_definition *find_prompt(const char *name)
{
    size_t index;

    for (index = 0; index < sizeof(PROMPTS) / sizeof(PROMPTS[0]); index++) {
        if (strcmp(PROMPTS[index].name, name) == 0)
            return &PROMPTS[index];
    }
    return NULL;
}

static int prompt_text(const prompt_definition *prompt, kt_json_t *given,
                       char **text, char **error)
{
    if (prompt->has_address) {
        const char *address = given != NULL ? kt_json_get_string(given,
                                                                 "address")
                                            : NULL;
        if (address == NULL || address[0] == '\0')
            return fail(error, "missing prompt argument address");
        if (asprintf(text,
                "Verify the knowledge leaf %s: knowledgetrees.read it, check each claim against the "
                "source evidence, use knowledgetrees.grep to find other leaves stating the same fact, fix what is "
                "stale with knowledgetrees.rewrite, call knowledgetrees.renew only if the whole leaf is verified, and report what "
                "remains unverified.", address) < 0) {
            *text = NULL;
            return fail(error, "out of memory");
        }
        return 0;
    }
    if (strcmp(prompt->name, "garden") == 0)
        *text = kt_strdup(GARDEN_TEXT);
    else if (strcmp(prompt->name, "revoke_access") == 0)
        *text = kt_strdup(REVOKE_TEXT);
    else
        *text = kt_strdup(
            "Knowledge-tree frontier review: bring each affected tree to the frontier of relevant knowledge. "
            "Recompute affected leaves as the best direct answers now; establish missing current answers; remove "
            "superseded facts and completed-plan history. Do not summarize the turn, preserve research chronology, "
            "or append discoveries. Each leaf owns one thing or one relationship. Split mixed subjects even below the hard limit of 500 source words. Link optional detail and inline required atomic leaves with standalone ![[address]] lines. Inlines can nest. The old body is material to reconsider, not a template to extend; Git owns history.");
    return *text != NULL ? 0 : fail(error, "out of memory");
}

static int prompt_get(kt_json_t *params, kt_json_t **out, char **error)
{
    const char *name = params != NULL ? kt_json_get_string(params, "name")
                                      : NULL;
    const prompt_definition *prompt = find_prompt(name);
    kt_json_t *given;
    char *text = NULL;
    kt_json_t *document;
    kt_json_t *messages;
    kt_json_t *message;
    kt_json_t *content;

    if (prompt == NULL)
        return fail(error, "unknown prompt");
    given = kt_json_object_get(params, "arguments");
    if (given != NULL && !json_is_null(given) &&
            kt_json_type(given) != KT_JSON_OBJECT)
        return fail(error, "prompt arguments must be an object");
    if (json_is_null(given))
        given = NULL;
    if (prompt_text(prompt, given, &text, error) != 0)
        return -1;
    document = kt_json_object();
    messages = kt_json_array();
    message = kt_json_object();
    content = kt_json_object();
    if (document == NULL || messages == NULL || message == NULL ||
            content == NULL) {
        kt_json_free(document);
        kt_json_free(messages);
        kt_json_free(message);
        kt_json_free(content);
        free(text);
        return fail(error, "out of memory");
    }
    if (set_string(document, "description", prompt->description) != 0 ||
            set_string(content, "type", "text") != 0 ||
            set_string(content, "text", text) != 0 ||
            !kt_json_object_set(message, "content", content)) {
        kt_json_free(document);
        kt_json_free(messages);
        kt_json_free(message);
        kt_json_free(content);
        free(text);
        return fail(error, "out of memory");
    }
    content = NULL;
    free(text);
    set_string(message, "role", "user");
    if (!kt_json_array_push(messages, message)) {
        kt_json_free(message);
        kt_json_free(document);
        kt_json_free(messages);
        return fail(error, "out of memory");
    }
    if (!kt_json_object_set(document, "messages", messages)) {
        kt_json_free(messages);
        kt_json_free(document);
        return fail(error, "out of memory");
    }
    *out = document;
    return 0;
}

static kt_json_t *build_prompts_list(void)
{
    kt_json_t *array = kt_json_array();
    size_t index;

    if (array == NULL)
        return NULL;
    for (index = 0; index < sizeof(PROMPTS) / sizeof(PROMPTS[0]); index++) {
        kt_json_t *item = kt_json_object();
        kt_json_t *arguments = kt_json_array();
        if (item == NULL || arguments == NULL)
            goto fail;
        if (PROMPTS[index].has_address) {
            kt_json_t *spec = kt_json_object();
            if (spec == NULL ||
                    set_string(spec, "name", "address") != 0 ||
                    set_string(spec, "description", "Leaf address") != 0 ||
                    set_bool(spec, "required", true) != 0 ||
                    !kt_json_array_push(arguments, spec)) {
                kt_json_free(spec);
                kt_json_free(arguments);
                kt_json_free(item);
                goto fail;
            }
        }
        if (set_string(item, "name", PROMPTS[index].name) != 0 ||
                set_string(item, "description",
                           PROMPTS[index].description) != 0 ||
                !kt_json_object_set(item, "arguments", arguments) ||
                !kt_json_array_push(array, item)) {
            kt_json_free(arguments);
            kt_json_free(item);
            goto fail;
        }
    }
    return array;

fail:
    kt_json_free(array);
    return NULL;
}

/* ------------------------------------------------------------------ */
/* JSON-RPC responses                                                  */
/* ------------------------------------------------------------------ */

static kt_json_t *reply_base(const kt_json_t *identifier)
{
    kt_json_t *reply = kt_json_object();

    if (reply == NULL)
        return NULL;
    set_string(reply, "jsonrpc", "2.0");
    {
        kt_json_t *copy = json_clone(identifier);
        if (copy == NULL || !kt_json_object_set(reply, "id", copy)) {
            kt_json_free(copy);
            kt_json_free(reply);
            return NULL;
        }
    }
    return reply;
}

static void current_remove(const char *text)
{
    size_t index;

    for (index = 0; index < g_current.len; index++) {
        if (strcmp(g_current.items[index], text) == 0) {
            free(g_current.items[index]);
            for (size_t move = index + 1; move < g_current.len; move++)
                g_current.items[move - 1] = g_current.items[move];
            g_current.len--;
            return;
        }
    }
}

static kt_json_t *handle_tools_call(const kt_json_t *message,
                                    const kt_json_t *identifier)
{
    kt_json_t *params = kt_json_object_get(message, "params");
    const char *name = params != NULL ? kt_json_get_string(params, "name")
                                      : NULL;
    kt_json_t *arguments = params != NULL
                         ? kt_json_object_get(params, "arguments") : NULL;
    char *current_text = identifier_text(identifier);
    tool_outcome outcome;
    char *error_message = NULL;
    kt_json_t *reply;
    kt_json_t *result;
    kt_json_t *content;
    kt_json_t *text_object;
    int failed;

    outcome_init(&outcome);
    if (current_text != NULL &&
            kt_strvec_push_owned(&g_current, current_text) != 0)
        current_text = NULL; /* push_owned released it on failure */
    failed = dispatch_tool(name, arguments, &outcome, &error_message) != 0;
    if (current_text != NULL)
        current_remove(current_text);
    reply = reply_base(identifier);
    if (reply == NULL) {
        free(error_message);
        outcome_free(&outcome);
        return NULL;
    }
    result = kt_json_object();
    content = kt_json_array();
    text_object = kt_json_object();
    if (result == NULL || content == NULL || text_object == NULL) {
        kt_json_free(result);
        kt_json_free(content);
        kt_json_free(text_object);
        kt_json_free(reply);
        free(error_message);
        outcome_free(&outcome);
        return NULL;
    }
    if (failed) {
        set_string(text_object, "type", "text");
        set_string(text_object, "text",
                   error_message != NULL ? error_message : "tool failed");
    } else {
        set_string(text_object, "type", "text");
        set_string(text_object, "text",
                   outcome.text != NULL ? outcome.text : "");
    }
    free(error_message);
    if (!kt_json_array_push(content, text_object)) {
        kt_json_free(text_object);
        kt_json_free(result);
        kt_json_free(content);
        kt_json_free(reply);
        outcome_free(&outcome);
        return NULL;
    }
    if (!kt_json_object_set(result, "content", content)) {
        kt_json_free(content);
        kt_json_free(result);
        kt_json_free(reply);
        outcome_free(&outcome);
        return NULL;
    }
    set_bool(result, "isError", failed != 0);
    if (!failed && outcome.structured != NULL) {
        if (!kt_json_object_set(result, "structuredContent",
                                outcome.structured)) {
            kt_json_free(outcome.structured);
            outcome.structured = NULL;
            kt_json_free(result);
            kt_json_free(reply);
            outcome_free(&outcome);
            return NULL;
        }
        outcome.structured = NULL;
    }
    if (!kt_json_object_set(reply, "result", result)) {
        kt_json_free(result);
        kt_json_free(reply);
        outcome_free(&outcome);
        return NULL;
    }
    outcome_free(&outcome);
    return reply;
}

static int client_capabilities_elicit(const kt_json_t *params)
{
    kt_json_t *capabilities;
    kt_json_t *elicitation;

    if (params == NULL || kt_json_type(params) != KT_JSON_OBJECT)
        return 0;
    capabilities = kt_json_object_get(params, "capabilities");
    if (capabilities == NULL || kt_json_type(capabilities) != KT_JSON_OBJECT)
        return 0;
    elicitation = kt_json_object_get(capabilities, "elicitation");
    return elicitation != NULL && kt_json_type(elicitation) == KT_JSON_OBJECT;
}

static kt_json_t *respond(kt_json_t *message)
{
    kt_json_t *method_node = kt_json_object_get(message, "method");
    kt_json_t *identifier = kt_json_object_get(message, "id");
    const char *method = method_node != NULL &&
                         kt_json_type(method_node) == KT_JSON_STRING
                       ? kt_json_as_string(method_node) : NULL;
    kt_json_t *params = kt_json_object_get(message, "params");

    if (identifier == NULL || kt_json_type(identifier) == KT_JSON_NULL)
        return NULL;
    if (method != NULL && strcmp(method, "initialize") == 0) {
        kt_json_t *reply = reply_base(identifier);
        kt_json_t *result;
        kt_json_t *capabilities;
        kt_json_t *server_info;
        const char *requested = params != NULL
                              ? kt_json_get_string(params, "protocolVersion")
                              : NULL;

        if (reply == NULL)
            return NULL;
        g_client_elicitation = client_capabilities_elicit(params);
        result = kt_json_object();
        capabilities = kt_json_object();
        server_info = kt_json_object();
        if (result == NULL || capabilities == NULL || server_info == NULL) {
            kt_json_free(result);
            kt_json_free(capabilities);
            kt_json_free(server_info);
            kt_json_free(reply);
            return NULL;
        }
        set_string(result, "protocolVersion",
                   requested != NULL ? requested : KT_MCP_PROTOCOL);
        {
            kt_json_t *tools = kt_json_object();
            kt_json_t *prompts = kt_json_object();
            if (tools == NULL || prompts == NULL ||
                    !kt_json_object_set(capabilities, "tools", tools)) {
                kt_json_free(tools);
                kt_json_free(prompts);
                kt_json_free(result);
                kt_json_free(capabilities);
                kt_json_free(server_info);
                kt_json_free(reply);
                return NULL;
            }
            if (!kt_json_object_set(capabilities, "prompts", prompts)) {
                kt_json_free(prompts);
                kt_json_free(result);
                kt_json_free(capabilities);
                kt_json_free(server_info);
                kt_json_free(reply);
                return NULL;
            }
        }
        set_string(server_info, "name", "knowledgetrees");
        set_string(server_info, "version", "2");
        if (!kt_json_object_set(result, "capabilities", capabilities)) {
            kt_json_free(capabilities);
            kt_json_free(result);
            kt_json_free(server_info);
            kt_json_free(reply);
            return NULL;
        }
        if (!kt_json_object_set(result, "serverInfo", server_info)) {
            kt_json_free(server_info);
            kt_json_free(result);
            kt_json_free(reply);
            return NULL;
        }
        set_string(result, "instructions", g_instructions);
        if (!kt_json_object_set(reply, "result", result)) {
            kt_json_free(result);
            kt_json_free(reply);
            return NULL;
        }
        return reply;
    }
    if (method != NULL && strcmp(method, "ping") == 0) {
        kt_json_t *reply = reply_base(identifier);
        kt_json_t *result;
        if (reply == NULL)
            return NULL;
        result = kt_json_object();
        if (result == NULL || !kt_json_object_set(reply, "result", result)) {
            kt_json_free(result);
            kt_json_free(reply);
            return NULL;
        }
        return reply;
    }
    if (method != NULL && strcmp(method, "tools/list") == 0) {
        kt_json_t *reply = reply_base(identifier);
        kt_json_t *result;
        if (reply == NULL)
            return NULL;
        result = kt_json_object();
        if (result == NULL) {
            kt_json_free(reply);
            return NULL;
        }
        {
            kt_json_t *copy = json_clone(g_tools);
            if (copy == NULL || !kt_json_object_set(result, "tools", copy)) {
                kt_json_free(copy);
                kt_json_free(result);
                kt_json_free(reply);
                return NULL;
            }
        }
        if (!kt_json_object_set(reply, "result", result)) {
            kt_json_free(result);
            kt_json_free(reply);
            return NULL;
        }
        return reply;
    }
    if (method != NULL && strcmp(method, "prompts/list") == 0) {
        kt_json_t *reply = reply_base(identifier);
        kt_json_t *result;
        kt_json_t *prompts;
        if (reply == NULL)
            return NULL;
        result = kt_json_object();
        prompts = build_prompts_list();
        if (result == NULL || prompts == NULL ||
                !kt_json_object_set(result, "prompts", prompts)) {
            kt_json_free(result);
            kt_json_free(prompts);
            kt_json_free(reply);
            return NULL;
        }
        if (!kt_json_object_set(reply, "result", result)) {
            kt_json_free(result);
            kt_json_free(reply);
            return NULL;
        }
        return reply;
    }
    if (method != NULL && strcmp(method, "prompts/get") == 0) {
        kt_json_t *reply = reply_base(identifier);
        kt_json_t *result = NULL;
        char *prompt_error = NULL;
        if (reply == NULL)
            return NULL;
        if (prompt_get(params, &result, &prompt_error) != 0) {
            kt_json_t *error_object = kt_json_object();
            if (error_object != NULL) {
                set_string(error_object, "message",
                           prompt_error != NULL ? prompt_error : "unknown prompt");
                set_int(error_object, "code", -32602);
                if (!kt_json_object_set(reply, "error", error_object))
                    kt_json_free(error_object);
            }
            free(prompt_error);
            return reply;
        }
        if (!kt_json_object_set(reply, "result", result)) {
            kt_json_free(result);
            kt_json_free(reply);
            return NULL;
        }
        return reply;
    }
    if (method != NULL && strcmp(method, "tools/call") == 0)
        return handle_tools_call(message, identifier);
    {
        kt_json_t *reply = reply_base(identifier);
        kt_json_t *error_object;
        if (reply == NULL)
            return NULL;
        error_object = kt_json_object();
        if (error_object == NULL) {
            kt_json_free(reply);
            return NULL;
        }
        {
            kt_strbuf message_text = KT_STRBUF_INIT;
            if (kt_strbuf_appendf(&message_text, "method not found: %s",
                                  method != NULL ? method : "None") != 0) {
                kt_strbuf_free(&message_text);
                kt_json_free(error_object);
                kt_json_free(reply);
                return NULL;
            }
            set_string(error_object, "message", message_text.data);
            kt_strbuf_free(&message_text);
        }
        set_int(error_object, "code", -32601);
        if (!kt_json_object_set(reply, "error", error_object)) {
            kt_json_free(error_object);
            kt_json_free(reply);
            return NULL;
        }
        return reply;
    }
}

/* ------------------------------------------------------------------ */
/* Startup and main loop                                               */
/* ------------------------------------------------------------------ */

static void free_session_state(void)
{
    size_t index;

    while (g_pending.length > 0)
        kt_json_free(message_queue_pop(&g_pending));
    free(g_pending.items);
    for (index = 0; index < g_reads_length; index++) {
        free(g_reads[index].key);
        free(g_reads[index].body);
    }
    free(g_reads);
    for (index = 0; index < g_history_length; index++) {
        free(g_history[index].address);
        free(g_history[index].before);
        free(g_history[index].after);
    }
    free(g_history);
    for (index = 0; index < g_requests_length; index++) {
        free(g_requests[index].id);
        free(g_requests[index].kind);
        free(g_requests[index].root);
        free(g_requests[index].project);
        free(g_requests[index].scope);
    }
    free(g_requests);
    for (index = 0; index < g_signatures_length; index++) {
        free(g_signatures[index].name);
        free(g_signatures[index].signature);
    }
    free(g_signatures);
    kt_strvec_free(&g_current);
    kt_json_free(g_tools);
    free(g_instructions);
    g_tools = NULL;
    g_instructions = NULL;
    kt_cache_free(g_cache);
    g_cache = NULL;
}

static int prepare_working_directory(void)
{
    const char *project = getenv("KT_MCP_PROJECT_DIR");
    char *resolved;
    struct stat information;

    if (project == NULL || project[0] == '\0')
        project = getenv("CLAUDE_PROJECT_DIR");
    if (project == NULL || project[0] == '\0')
        return 0;
    resolved = realpath(project, NULL);
    if (resolved == NULL || stat(resolved, &information) != 0 ||
            !S_ISDIR(information.st_mode)) {
        fprintf(stderr, "kt-mcp: project directory is not a directory: %s\n",
                project);
        free(resolved);
        return -1;
    }
    if (chdir(resolved) != 0) {
        fprintf(stderr, "kt-mcp: cannot change to %s\n", resolved);
        free(resolved);
        return -1;
    }
    free(resolved);
    return 0;
}

int kt_mcp_main(int argc, char **argv)
{
    int status = 0;

    (void)argc;
    (void)argv;
    signal(SIGPIPE, SIG_IGN);
    if (prepare_working_directory() != 0)
        return 1;
    g_cache = kt_cache_create(true);
    if (g_cache == NULL) {
        fprintf(stderr, "kt-mcp: out of memory\n");
        return 1;
    }
    g_tools = build_tools();
    if (g_tools == NULL || build_instructions() != 0) {
        fprintf(stderr, "kt-mcp: cannot build tool definitions\n");
        free_session_state();
        return 1;
    }
    for (;;) {
        kt_json_t *message = g_pending.length > 0
                           ? message_queue_pop(&g_pending) : read_message();
        kt_json_t *reply;

        if (message == NULL)
            break;
        if (kt_json_get_string(message, "method") == NULL &&
                message_has_result_or_error(message)) {
            /* A late answer to an approval prompt that already timed out. */
            kt_json_free(message);
            continue;
        }
        kt_roots_t memo = { NULL, 0 };
        kt_root_memo_begin(&memo);
        reply = respond(message);
        kt_root_memo_end();
        if (reply != NULL)
            send_json_value(reply);
        kt_json_free(message);
    }
    free_session_state();
    return status;
}



