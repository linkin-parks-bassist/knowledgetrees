/* kt_access.c - root discovery, registry, and access policy for kt.
 *
 * Ported from the reference Python implementation with the same decision
 * order, source strings, error messages, and persistence formats.  See
 * kt_access.h for the public contract.
 */
#include "kt_access.h"

#include "kt_sqlite.h"
#include "kt_util.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <pwd.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define KT_ACTOR_NAME_MAX 64
#define KT_SESSION_GRANT_TTL (7 * 86400)

/* ------------------------------------------------------------------ */
/* Error helpers                                                       */
/* ------------------------------------------------------------------ */

static int set_error(char **error, const char *message)
{
    if (error != NULL) {
        char *copy = kt_strdup(message);
        if (copy == NULL)
            return -1;
        free(*error);
        *error = copy;
    }
    return -1;
}

static int set_errorf(char **error, const char *format, ...)
{
    va_list ap;
    va_list ap_copy;
    int needed;
    char *message;

    if (error == NULL)
        return -1;
    va_start(ap, format);
    va_copy(ap_copy, ap);
    needed = vsnprintf(NULL, 0, format, ap);
    va_end(ap);
    if (needed < 0) {
        va_end(ap_copy);
        return -1;
    }
    message = malloc((size_t)needed + 1);
    if (message == NULL) {
        va_end(ap_copy);
        return -1;
    }
    vsnprintf(message, (size_t)needed + 1, format, ap_copy);
    va_end(ap_copy);
    free(*error);
    *error = message;
    return -1;
}

/* ------------------------------------------------------------------ */
/* Small vectors                                                       */
/* ------------------------------------------------------------------ */

void kt_roots_free(kt_roots_t *roots)
{
    size_t i;

    if (roots == NULL)
        return;
    for (i = 0; i < roots->count; i++) {
        free(roots->items[i].label);
        free(roots->items[i].path);
    }
    free(roots->items);
    roots->items = NULL;
    roots->count = 0;
}

static int roots_reserve(kt_roots_t *roots, size_t needed)
{
    kt_root_t *grown;
    size_t capacity;

    if (needed <= roots->count)
        return 0;
    capacity = roots->count ? roots->count : 8;
    while (capacity < needed) {
        if (capacity > SIZE_MAX / 2)
            return -1;
        capacity *= 2;
    }
    grown = realloc(roots->items, capacity * sizeof(*grown));
    if (grown == NULL)
        return -1;
    roots->items = grown;
    return 0;
}

static int roots_push_owned(kt_roots_t *roots, char *label, char *path)
{
    if (label == NULL || path == NULL) {
        free(label);
        free(path);
        return -1;
    }
    if (roots_reserve(roots, roots->count + 1) != 0) {
        free(label);
        free(path);
        return -1;
    }
    roots->items[roots->count].label = label;
    roots->items[roots->count].path = path;
    roots->count++;
    return 0;
}

static int roots_push(kt_roots_t *roots, const char *label, const char *path)
{
    char *label_copy = kt_strdup(label);
    char *path_copy = kt_strdup(path);

    if (label_copy == NULL || path_copy == NULL) {
        free(label_copy);
        free(path_copy);
        return -1;
    }
    return roots_push_owned(roots, label_copy, path_copy);
}

static const char *roots_find(const kt_roots_t *roots, const char *label)
{
    size_t i;

    for (i = 0; i < roots->count; i++) {
        if (strcmp(roots->items[i].label, label) == 0)
            return roots->items[i].path;
    }
    return NULL;
}

/* Dict-style assignment: replace an existing label in place, otherwise
 * append. */
static int roots_assign(kt_roots_t *roots, const char *label,
                        const char *path)
{
    size_t i;
    char *copy;

    for (i = 0; i < roots->count; i++) {
        if (strcmp(roots->items[i].label, label) != 0)
            continue;
        copy = kt_strdup(path);
        if (copy == NULL)
            return -1;
        free(roots->items[i].path);
        roots->items[i].path = copy;
        return 0;
    }
    return roots_push(roots, label, path);
}

static int roots_setdefault(kt_roots_t *roots, const char *label,
                            const char *path)
{
    if (roots_find(roots, label) != NULL)
        return 0;
    return roots_push(roots, label, path);
}

/* ------------------------------------------------------------------ */
/* Paths                                                               */
/* ------------------------------------------------------------------ */

static char *expand_user(const char *path)
{
    const char *slash;
    size_t name_length;
    char *home = NULL;
    struct passwd *entry;
    kt_strbuf buffer;

    if (path == NULL)
        path = "";
    if (path[0] != '~')
        return kt_strdup(path);

    slash = strchr(path, '/');
    name_length = slash ? (size_t)(slash - path - 1) : strlen(path) - 1;
    if (name_length == 0) {
        const char *environment_home = getenv("HOME");
        if (environment_home != NULL) {
            home = kt_strdup(environment_home);
        } else {
            entry = getpwuid(getuid());
            if (entry != NULL)
                home = kt_strdup(entry->pw_dir);
        }
    } else {
        char *name = kt_strndup(path + 1, name_length);
        if (name == NULL)
            return NULL;
        entry = getpwnam(name);
        free(name);
        if (entry != NULL)
            home = kt_strdup(entry->pw_dir);
    }
    if (home == NULL)
        return kt_strdup(path);

    memset(&buffer, 0, sizeof(buffer));
    if (kt_strbuf_append(&buffer, home) != 0 ||
        (slash != NULL && kt_strbuf_append(&buffer, slash) != 0)) {
        free(home);
        kt_strbuf_free(&buffer);
        return NULL;
    }
    free(home);
    return kt_strbuf_detach(&buffer);
}

static char *path_lexical(const char *path)
{
    int absolute;
    char *copy;
    char *token;
    char *save = NULL;
    kt_strvec parts;
    kt_strbuf out;
    char *result = NULL;

    if (path == NULL)
        path = "";
    absolute = path[0] == '/';
    copy = kt_strdup(path);
    if (copy == NULL)
        return NULL;
    memset(&parts, 0, sizeof(parts));
    memset(&out, 0, sizeof(out));

    for (token = strtok_r(copy, "/", &save); token != NULL;
         token = strtok_r(NULL, "/", &save)) {
        if (strcmp(token, ".") == 0 || token[0] == '\0')
            continue;
        if (strcmp(token, "..") == 0) {
            if (parts.len > 0 &&
                strcmp(parts.items[parts.len - 1], "..") != 0) {
                free(parts.items[--parts.len]);
            } else if (!absolute) {
                if (kt_strvec_push(&parts, "..") != 0)
                    goto done;
            }
            continue;
        }
        if (kt_strvec_push(&parts, token) != 0)
            goto done;
    }

    if (absolute && kt_strbuf_append_char(&out, '/') != 0)
        goto done;
    for (size_t i = 0; i < parts.len; i++) {
        if (i > 0 && kt_strbuf_append_char(&out, '/') != 0)
            goto done;
        if (kt_strbuf_append(&out, parts.items[i]) != 0)
            goto done;
    }
    if (out.len == 0 && kt_strbuf_append(&out, ".") != 0)
        goto done;
    result = kt_strbuf_detach(&out);

done:
    kt_strbuf_free(&out);
    kt_strvec_free(&parts);
    free(copy);
    return result;
}

/* One short-lived namespace per CLI dispatch or MCP request. Only successful
 * root/cwd realpaths are memoised, never arbitrary leaf names, missing paths
 * or access decisions. Use the exact expanded absolute spelling as key: '..'
 * cannot be normalised before resolving symlinks. */
static _Thread_local kt_roots_t *root_memo;

void kt_root_memo_begin(kt_roots_t *memo)
{
    root_memo = memo;
}

void kt_root_memo_end(void)
{
    if (root_memo != NULL)
        kt_roots_free(root_memo);
    root_memo = NULL;
}

static char *resolve_path(const char *path, const char *base, bool root)
{
    char *expanded;
    char *absolute;
    char *real = NULL;
    char *work;
    char *result;

    expanded = expand_user(path);
    if (expanded == NULL)
        return NULL;

    if (expanded[0] == '/') {
        absolute = expanded;
    } else {
        char *directory = NULL;
        if (base != NULL && base[0] != '\0') {
            directory = kt_strdup(base);
        } else {
            char cwd[4096];
            if (getcwd(cwd, sizeof(cwd)) != NULL)
                directory = kt_strdup(cwd);
        }
        if (directory == NULL) {
            free(expanded);
            return NULL;
        }
        absolute = kt_path_join(directory, expanded);
        free(directory);
        free(expanded);
        if (absolute == NULL)
            return NULL;
    }

    if (root && root_memo != NULL) {
        const char *hit = roots_find(root_memo, absolute);
        if (hit != NULL) {
            free(absolute);
            return kt_strdup(hit);
        }
    }
    real = realpath(absolute, NULL);
    if (real != NULL) {
        if (root && root_memo != NULL)
            (void)roots_push(root_memo, absolute, real);
        free(absolute);
        return real;
    }

    /* Resolve the longest existing prefix, then normalize the remainder.
     * This mirrors pathlib's non-strict resolve for paths that do not yet
     * exist. */
    work = kt_strdup(absolute);
    if (work == NULL) {
        free(absolute);
        return NULL;
    }
    for (;;) {
        real = realpath(work, NULL);
        if (real != NULL)
            break;
        size_t length = strlen(work);
        if (length <= 1)
            break;
        char *slash = strrchr(work, '/');
        if (slash == NULL)
            break;
        if (slash == work)
            work[1] = '\0';
        else
            *slash = '\0';
    }

    if (real == NULL) {
        result = path_lexical(absolute);
    } else {
        const char *remainder = absolute + strlen(work);
        kt_strbuf buffer;
        memset(&buffer, 0, sizeof(buffer));
        if (kt_strbuf_append(&buffer, real) != 0 ||
            kt_strbuf_append(&buffer, remainder) != 0) {
            kt_strbuf_free(&buffer);
            result = NULL;
        } else {
            result = path_lexical(buffer.data);
            kt_strbuf_free(&buffer);
        }
        free(real);
    }
    free(work);
    free(absolute);
    return result;
}

char *kt_resolve_path(const char *path, const char *base)
{
    return resolve_path(path, base, false);
}

static char *resolve_root_path(const char *path, const char *base)
{
    return resolve_path(path, base, true);
}

char *kt_home_directory(void)
{
    return kt_resolve_path("~", NULL);
}

int kt_path_is_relative_to(const char *path, const char *root)
{
    size_t path_length;
    size_t root_length;

    if (path == NULL || root == NULL)
        return 0;
    path_length = strlen(path);
    root_length = strlen(root);
    while (path_length > 1 && path[path_length - 1] == '/')
        path_length--;
    while (root_length > 1 && root[root_length - 1] == '/')
        root_length--;

    if (path_length == root_length &&
        strncmp(path, root, root_length) == 0)
        return 1;
    if (root_length == 1 && root[0] == '/')
        return path_length > 0 && path[0] == '/';
    if (path_length <= root_length)
        return 0;
    if (strncmp(path, root, root_length) != 0)
        return 0;
    return path[root_length] == '/';
}

int kt_path_definitely_missing(const char *path)
{
    struct stat status;

    if (path == NULL)
        return 1;
    if (stat(path, &status) == 0)
        return 0;
    if (errno == ENOENT || errno == ENOTDIR)
        return 1;
    return 0;
}

static size_t path_component_count(const char *path)
{
    size_t count = 0;
    int previous_separator = 1;

    if (path == NULL)
        return 0;
    for (; *path != '\0'; path++) {
        if (*path == '/') {
            previous_separator = 1;
        } else if (previous_separator) {
            count++;
            previous_separator = 0;
        }
    }
    return count;
}

/* Path equality as pathlib sees it: ignore empty and "." components but keep
 * ".." literal. */
static int path_components_equal(const char *left, const char *right)
{
    const char *a = left != NULL ? left : "";
    const char *b = right != NULL ? right : "";

    for (;;) {
        while (*a == '/')
            a++;
        while (*b == '/')
            b++;
        size_t alen = 0;
        size_t blen = 0;
        while (a[alen] != '\0' && a[alen] != '/')
            alen++;
        while (b[blen] != '\0' && b[blen] != '/')
            blen++;
        if (alen == 1 && a[0] == '.') {
            a += alen;
            continue;
        }
        if (blen == 1 && b[0] == '.') {
            b += blen;
            continue;
        }
        if (alen != blen || strncmp(a, b, alen) != 0)
            return 0;
        if (alen == 0)
            return 1;
        a += alen;
        b += blen;
    }
}

/* ------------------------------------------------------------------ */
/* Ordered JSON mirror                                                 */
/* ------------------------------------------------------------------ */
/* kt_json exposes values by key but not object iteration.  Config order is
 * significant (later root policies win, and files should round trip in
 * order), so this small scanner records member order from the compact JSON
 * produced by kt_json itself.  Scalar values are skipped; only object keys
 * and nested objects are retained. */

typedef struct jm_node {
    char *key;
    int is_object;
    struct jm_node **children;
    size_t count;
    size_t capacity;
} jm_node;

static void jm_free(jm_node *node)
{
    size_t i;

    if (node == NULL)
        return;
    for (i = 0; i < node->count; i++)
        jm_free(node->children[i]);
    free(node->children);
    free(node->key);
    free(node);
}

static jm_node *jm_new(const char *key)
{
    jm_node *node = calloc(1, sizeof(*node));

    if (node == NULL)
        return NULL;
    if (key != NULL) {
        node->key = kt_strdup(key);
        if (node->key == NULL) {
            free(node);
            return NULL;
        }
    }
    return node;
}

static int jm_add(jm_node *parent, jm_node *child)
{
    jm_node **grown;
    size_t capacity;

    if (parent->count == parent->capacity) {
        capacity = parent->capacity ? parent->capacity * 2 : 8;
        grown = realloc(parent->children, capacity * sizeof(*grown));
        if (grown == NULL)
            return -1;
        parent->children = grown;
        parent->capacity = capacity;
    }
    parent->children[parent->count++] = child;
    return 0;
}

static int hex_value(int c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

static int append_codepoint(kt_strbuf *buffer, unsigned codepoint)
{
    char encoded[4];
    size_t length;

    if (codepoint <= 0x7F) {
        encoded[0] = (char)codepoint;
        length = 1;
    } else if (codepoint <= 0x7FF) {
        encoded[0] = (char)(0xC0 | (codepoint >> 6));
        encoded[1] = (char)(0x80 | (codepoint & 0x3F));
        length = 2;
    } else if (codepoint <= 0xFFFF) {
        encoded[0] = (char)(0xE0 | (codepoint >> 12));
        encoded[1] = (char)(0x80 | ((codepoint >> 6) & 0x3F));
        encoded[2] = (char)(0x80 | (codepoint & 0x3F));
        length = 3;
    } else if (codepoint <= 0x10FFFF) {
        encoded[0] = (char)(0xF0 | (codepoint >> 18));
        encoded[1] = (char)(0x80 | ((codepoint >> 12) & 0x3F));
        encoded[2] = (char)(0x80 | ((codepoint >> 6) & 0x3F));
        encoded[3] = (char)(0x80 | (codepoint & 0x3F));
        length = 4;
    } else {
        return -1;
    }
    return kt_strbuf_append_len(buffer, encoded, length);
}

static int parse_json_string(const char **cursor, char **out)
{
    const char *p;
    kt_strbuf buffer;
    char *result = NULL;

    if (cursor == NULL || *cursor == NULL)
        return -1;
    p = *cursor;
    if (*p != '"')
        return -1;
    p++;
    memset(&buffer, 0, sizeof(buffer));

    while (*p != '\0' && *p != '"') {
        unsigned char c = (unsigned char)*p++;
        if (c == '\\') {
            char escape = *p++;
            switch (escape) {
            case '"':
            case '\\':
            case '/':
                if (kt_strbuf_append_char(&buffer, escape) != 0)
                    goto fail;
                break;
            case 'b':
                if (kt_strbuf_append_char(&buffer, '\b') != 0)
                    goto fail;
                break;
            case 'f':
                if (kt_strbuf_append_char(&buffer, '\f') != 0)
                    goto fail;
                break;
            case 'n':
                if (kt_strbuf_append_char(&buffer, '\n') != 0)
                    goto fail;
                break;
            case 'r':
                if (kt_strbuf_append_char(&buffer, '\r') != 0)
                    goto fail;
                break;
            case 't':
                if (kt_strbuf_append_char(&buffer, '\t') != 0)
                    goto fail;
                break;
            case 'u': {
                unsigned codepoint = 0;
                for (int i = 0; i < 4; i++) {
                    int digit = hex_value((unsigned char)*p++);
                    if (digit < 0)
                        goto fail;
                    codepoint = (codepoint << 4) | (unsigned)digit;
                }
                if (codepoint >= 0xD800 && codepoint <= 0xDBFF &&
                    p[0] == '\\' && p[1] == 'u') {
                    unsigned low = 0;
                    p += 2;
                    for (int i = 0; i < 4; i++) {
                        int digit = hex_value((unsigned char)*p++);
                        if (digit < 0)
                            goto fail;
                        low = (low << 4) | (unsigned)digit;
                    }
                    if (low >= 0xDC00 && low <= 0xDFFF)
                        codepoint = 0x10000 + ((codepoint - 0xD800) << 10) +
                                    (low - 0xDC00);
                    else
                        goto fail;
                }
                if (append_codepoint(&buffer, codepoint) != 0)
                    goto fail;
                break;
            }
            default:
                goto fail;
            }
        } else if (c < 0x20) {
            goto fail;
        } else if (kt_strbuf_append_char(&buffer, (char)c) != 0) {
            goto fail;
        }
    }
    if (*p != '"')
        goto fail;
    p++;
    *cursor = p;
    if (out != NULL) {
        result = kt_strbuf_detach(&buffer);
        if (result == NULL)
            goto fail_empty;
        *out = result;
    }
    kt_strbuf_free(&buffer);
    return 0;

fail:
    kt_strbuf_free(&buffer);
    return -1;
fail_empty:
    kt_strbuf_free(&buffer);
    return -1;
}

static const char *skip_whitespace(const char *p)
{
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
        p++;
    return p;
}

static const char *jm_parse_value(const char *p, jm_node *node);
static const char *jm_parse_object(const char *p, jm_node *node);

static const char *jm_parse_array(const char *p)
{
    p++; /* '[' */
    p = skip_whitespace(p);
    if (*p == ']')
        return p + 1;
    for (;;) {
        p = jm_parse_value(p, NULL);
        if (p == NULL)
            return NULL;
        p = skip_whitespace(p);
        if (*p == ',') {
            p++;
            continue;
        }
        if (*p == ']')
            return p + 1;
        return NULL;
    }
}

static const char *jm_parse_object(const char *p, jm_node *node)
{
    p++; /* '{' */
    p = skip_whitespace(p);
    if (*p == '}') {
        if (node != NULL)
            node->is_object = 1;
        return p + 1;
    }
    for (;;) {
        char *key = NULL;
        jm_node *child = NULL;
        const char *next;

        p = skip_whitespace(p);
        if (parse_json_string(&p, &key) != 0)
            return NULL;
        p = skip_whitespace(p);
        if (*p != ':') {
            free(key);
            return NULL;
        }
        p++;
        if (node != NULL) {
            child = jm_new(NULL);
            if (child == NULL) {
                free(key);
                return NULL;
            }
            free(child->key);
            child->key = key;
            if (child->key == NULL) {
                jm_free(child);
                return NULL;
            }
        } else {
            free(key);
        }
        next = jm_parse_value(p, child);
        if (next == NULL) {
            jm_free(child);
            return NULL;
        }
        if (node != NULL) {
            if (jm_add(node, child) != 0) {
                jm_free(child);
                return NULL;
            }
        } else {
            jm_free(child);
        }
        p = skip_whitespace(next);
        if (*p == ',') {
            p++;
            continue;
        }
        if (*p == '}') {
            if (node != NULL)
                node->is_object = 1;
            return p + 1;
        }
        return NULL;
    }
}

static const char *jm_parse_value(const char *p, jm_node *node)
{
    p = skip_whitespace(p);
    if (*p == '{')
        return jm_parse_object(p, node);
    if (*p == '[')
        return jm_parse_array(p);
    if (*p == '"') {
        char *discard = NULL;
        if (parse_json_string(&p, &discard) != 0)
            return NULL;
        free(discard);
        return p;
    }
    if (*p == 't' && strncmp(p, "true", 4) == 0)
        return p + 4;
    if (*p == 'f' && strncmp(p, "false", 5) == 0)
        return p + 5;
    if (*p == 'n' && strncmp(p, "null", 4) == 0)
        return p + 4;
    if (*p == '-' || (*p >= '0' && *p <= '9')) {
        p++;
        while (*p != '\0' && *p != ',' && *p != '}' && *p != ']' &&
               *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r')
            p++;
        return p;
    }
    return NULL;
}

static jm_node *jm_from_json(const kt_json_t *value)
{
    char *text;
    jm_node *root;
    const char *end;

    text = kt_json_stringify(value, false);
    if (text == NULL)
        return NULL;
    root = jm_new(NULL);
    if (root == NULL) {
        free(text);
        return NULL;
    }
    end = jm_parse_value(text, root);
    free(text);
    if (end == NULL || root->is_object == 0) {
        jm_free(root);
        return NULL;
    }
    return root;
}

static jm_node *jm_object_get(const jm_node *object, const char *key)
{
    size_t i;

    if (object == NULL || key == NULL)
        return NULL;
    for (i = 0; i < object->count; i++) {
        if (object->children[i]->key != NULL &&
            strcmp(object->children[i]->key, key) == 0)
            return object->children[i];
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* JSON helpers                                                        */
/* ------------------------------------------------------------------ */

static int json_set_string(kt_json_t *object, const char *key,
                           const char *value)
{
    kt_json_t *member = kt_json_string(value);

    if (member == NULL)
        return -1;
    if (!kt_json_object_set(object, key, member)) {
        kt_json_free(member);
        return -1;
    }
    return 0;
}

static int json_set_bool(kt_json_t *object, const char *key, bool value)
{
    kt_json_t *member = kt_json_bool(value);

    if (member == NULL)
        return -1;
    if (!kt_json_object_set(object, key, member)) {
        kt_json_free(member);
        return -1;
    }
    return 0;
}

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

static kt_json_t *json_ensure_object(kt_json_t *object, const char *key)
{
    kt_json_t *member = kt_json_object_get(object, key);

    if (member != NULL && kt_json_type(member) == KT_JSON_OBJECT)
        return member;
    member = kt_json_object();
    if (member == NULL)
        return NULL;
    if (!kt_json_object_set(object, key, member)) {
        kt_json_free(member);
        return NULL;
    }
    return member;
}

static int json_setdefault_object(kt_json_t *object, const char *key)
{
    if (kt_json_object_get(object, key) != NULL)
        return 0;
    kt_json_t *member = kt_json_object();
    if (member == NULL)
        return -1;
    if (!kt_json_object_set(object, key, member)) {
        kt_json_free(member);
        return -1;
    }
    return 0;
}

int kt_access_policy_parse(const char *value, kt_access_t *out)
{
    if (value == NULL)
        return -1;
    if (strcmp(value, "allow") == 0)
        *out = KT_ACCESS_ALLOW;
    else if (strcmp(value, "ask") == 0)
        *out = KT_ACCESS_ASK;
    else if (strcmp(value, "deny") == 0)
        *out = KT_ACCESS_DENY;
    else if (strcmp(value, "force-private") == 0)
        *out = KT_ACCESS_FORCE_PRIVATE;
    else
        return -1;
    return 0;
}

const char *kt_access_policy_name(kt_access_t policy)
{
    switch (policy) {
    case KT_ACCESS_ALLOW:
        return "allow";
    case KT_ACCESS_ASK:
        return "ask";
    case KT_ACCESS_DENY:
        return "deny";
    case KT_ACCESS_FORCE_PRIVATE:
        return "force-private";
    }
    return "ask";
}

int kt_grant_parse_string(const char *value, kt_access_t *access,
                          kt_search_mode_t *search)
{
    if (value == NULL)
        return -1;
    if (strcmp(value, "allow-on-demand") == 0) {
        *access = KT_ACCESS_ALLOW;
        *search = KT_SEARCH_ON_DEMAND;
        return 0;
    }
    if (strcmp(value, "allow") == 0 || strcmp(value, "ask") == 0 ||
        strcmp(value, "deny") == 0) {
        if (kt_access_policy_parse(value, access) != 0)
            return -1;
        *search = KT_SEARCH_DEFAULT;
        return 0;
    }
    return -1;
}

int kt_grant_parse_json(const kt_json_t *entry, kt_access_t *access,
                        kt_search_mode_t *search)
{
    if (entry == NULL)
        return -1;
    if (kt_json_type(entry) == KT_JSON_STRING)
        return kt_grant_parse_string(kt_json_as_string(entry), access, search);
    if (kt_json_type(entry) != KT_JSON_OBJECT)
        return -1;
    const char *value = kt_json_get_string(entry, "access");
    const char *mode = kt_json_get_string(entry, "search");
    if (value == NULL)
        return -1;
    if (mode == NULL)
        mode = "default";
    if (strcmp(value, "allow-on-demand") == 0) {
        value = "allow";
        mode = "on-demand";
    }
    if (kt_access_policy_parse(value, access) != 0)
        return -1;
    if (*access == KT_ACCESS_FORCE_PRIVATE)
        return -1;
    if (strcmp(mode, "default") == 0)
        *search = KT_SEARCH_DEFAULT;
    else if (strcmp(mode, "on-demand") == 0)
        *search = KT_SEARCH_ON_DEMAND;
    else
        return -1;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Configuration validation                                            */
/* ------------------------------------------------------------------ */

static int actor_name_valid(const char *name)
{
    size_t length;
    size_t i;

    if (name == NULL)
        return 0;
    length = strlen(name);
    if (length == 0 || length > KT_ACTOR_NAME_MAX)
        return 0;
    if (name[0] < 'a' || name[0] > 'z')
        return 0;
    for (i = 1; i < length; i++) {
        char c = name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
              c == '.' || c == '_' || c == '-'))
            return 0;
    }
    return 1;
}

static int root_name_valid(const char *name)
{
    size_t i;

    if (name == NULL || name[0] < 'a' || name[0] > 'z')
        return 0;
    for (i = 1; name[i] != '\0'; i++) {
        char c = name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'))
            return 0;
    }
    return 1;
}

static int auto_root_name(const char *name)
{
    size_t length;

    if (name == NULL)
        return 0;
    length = strlen(name);
    if (length != 17 || strncmp(name, "root-", 5) != 0)
        return 0;
    for (size_t i = 5; i < length; i++) {
        char c = name[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
            return 0;
    }
    return 1;
}

static int policy_value_valid(const char *value)
{
    return value != NULL &&
           (strcmp(value, "allow") == 0 || strcmp(value, "ask") == 0 ||
            strcmp(value, "deny") == 0 ||
            strcmp(value, "force-private") == 0);
}

static int grant_value_valid(const char *value)
{
    return value != NULL &&
           (strcmp(value, "allow") == 0 ||
            strcmp(value, "allow-on-demand") == 0 ||
            strcmp(value, "ask") == 0 || strcmp(value, "deny") == 0);
}

static int expanded_absolute(const char *path)
{
    char *expanded;
    int absolute;

    expanded = expand_user(path);
    if (expanded == NULL)
        return 0;
    absolute = expanded[0] == '/';
    free(expanded);
    return absolute;
}

static int grant_json_valid(const kt_json_t *value)
{
    if (value == NULL)
        return 0;
    if (kt_json_type(value) == KT_JSON_STRING)
        return grant_value_valid(kt_json_as_string(value));
    if (kt_json_type(value) != KT_JSON_OBJECT)
        return 0;

    const kt_json_t *access = kt_json_object_get(value, "access");
    if (access == NULL || kt_json_type(access) != KT_JSON_STRING ||
        !grant_value_valid(kt_json_as_string(access)))
        return 0;
    const kt_json_t *search = kt_json_object_get(value, "search");
    if (search != NULL) {
        if (kt_json_type(search) != KT_JSON_STRING)
            return 0;
        const char *mode = kt_json_as_string(search);
        if (strcmp(mode, "default") != 0 && strcmp(mode, "on-demand") != 0)
            return 0;
    }
    return 1;
}

static int project_grant_valid(const kt_json_t *value)
{
    if (value == NULL)
        return 0;
    if (kt_json_type(value) == KT_JSON_STRING)
        return grant_value_valid(kt_json_as_string(value));
    if (kt_json_type(value) != KT_JSON_OBJECT)
        return 0;

    const kt_json_t *access = kt_json_object_get(value, "access");
    if (access == NULL || kt_json_type(access) != KT_JSON_STRING ||
        !grant_value_valid(kt_json_as_string(access)))
        return 0;
    const kt_json_t *subdirectories =
        kt_json_object_get(value, "subdirectories");
    if (subdirectories != NULL &&
        kt_json_type(subdirectories) != KT_JSON_BOOL)
        return 0;
    const kt_json_t *search = kt_json_object_get(value, "search");
    if (search != NULL) {
        if (kt_json_type(search) != KT_JSON_STRING)
            return 0;
        const char *mode = kt_json_as_string(search);
        if (strcmp(mode, "default") != 0 && strcmp(mode, "on-demand") != 0)
            return 0;
    }
    return 1;
}

static int config_validate(kt_json_t *json, const jm_node *mirror,
                           char **error)
{
    const kt_json_t *roots_value;
    const kt_json_t *projects_value;
    const kt_json_t *bypass_value;
    const jm_node *roots_mirror;
    const jm_node *projects_mirror;
    const jm_node *actors_mirror;

    if (kt_json_type(json) != KT_JSON_OBJECT)
        return set_error(error, "invalid kt access configuration");
    roots_value = kt_json_object_get(json, "roots");
    projects_value = kt_json_object_get(json, "projects");
    if ((roots_value != NULL && kt_json_type(roots_value) != KT_JSON_OBJECT) ||
        (projects_value != NULL &&
         kt_json_type(projects_value) != KT_JSON_OBJECT))
        return set_error(error, "invalid kt access configuration");
    bypass_value = kt_json_object_get(json, "dangerously_skip_permissions");
    if (bypass_value != NULL && kt_json_type(bypass_value) != KT_JSON_BOOL)
        return set_error(error, "invalid kt permission bypass setting");

    roots_mirror = jm_object_get(mirror, "roots");
    if (roots_mirror != NULL) {
        for (size_t i = 0; i < roots_mirror->count; i++) {
            const char *name = roots_mirror->children[i]->key;
            const kt_json_t *spec = kt_json_object_get(roots_value, name);
            const kt_json_t *access;
            const char *policy = "ask";
            const kt_json_t *path;

            if (spec == NULL || kt_json_type(spec) != KT_JSON_OBJECT)
                return set_error(error, "invalid configured root policy");
            access = kt_json_object_get(spec, "access");
            if (access != NULL) {
                if (kt_json_type(access) != KT_JSON_STRING ||
                    !policy_value_valid(kt_json_as_string(access)))
                    return set_error(error, "invalid configured root policy");
                policy = kt_json_as_string(access);
            }
            (void)policy;
            path = kt_json_object_get(spec, "path");
            if (strcmp(name, "local") != 0 && strcmp(name, "project") != 0 &&
                strcmp(name, "global") != 0) {
                if (path == NULL || kt_json_type(path) != KT_JSON_STRING)
                    return set_error(
                        error, "configured root needs an absolute path");
            }
            if (path != NULL &&
                (kt_json_type(path) != KT_JSON_STRING ||
                 !expanded_absolute(kt_json_as_string(path))))
                return set_error(
                    error,
                    "registered root paths must be absolute (tilde expansion is allowed)");
        }
    }

    projects_mirror = jm_object_get(mirror, "projects");
    if (projects_mirror != NULL) {
        for (size_t i = 0; i < projects_mirror->count; i++) {
            const char *project = projects_mirror->children[i]->key;
            const kt_json_t *grants =
                kt_json_object_get(projects_value, project);
            const jm_node *grants_mirror = projects_mirror->children[i];

            if (project == NULL || project[0] != '/' ||
                grants == NULL || kt_json_type(grants) != KT_JSON_OBJECT)
                return set_error(error, "invalid project access grants");
            for (size_t j = 0; j < grants_mirror->count; j++) {
                const char *root = grants_mirror->children[j]->key;
                const kt_json_t *grant = kt_json_object_get(grants, root);
                if (root == NULL || !project_grant_valid(grant))
                    return set_error(error, "invalid project access grants");
            }
        }
    }

    actors_mirror = jm_object_get(mirror, "actors");
    if (actors_mirror == NULL &&
        kt_json_object_get(json, "actors") != NULL)
        return set_error(error, "invalid actor access grants");
    if (actors_mirror != NULL) {
        const kt_json_t *actors = kt_json_object_get(json, "actors");
        if (actors == NULL || kt_json_type(actors) != KT_JSON_OBJECT)
            return set_error(error, "invalid actor access grants");
        for (size_t i = 0; i < actors_mirror->count; i++) {
            const char *name = actors_mirror->children[i]->key;
            const kt_json_t *policy = kt_json_object_get(actors, name);

            if (!actor_name_valid(name) || policy == NULL)
                return set_error(error, "invalid actor access grants");
            if (kt_json_type(policy) == KT_JSON_STRING) {
                if (!grant_value_valid(kt_json_as_string(policy)))
                    return set_error(error, "invalid actor access grants");
                continue;
            }
            if (kt_json_type(policy) != KT_JSON_OBJECT)
                return set_error(error, "invalid actor access grants");
            const kt_json_t *default_policy =
                kt_json_object_get(policy, "default");
            if (default_policy != NULL &&
                kt_json_type(default_policy) != KT_JSON_NULL &&
                !grant_json_valid(default_policy))
                return set_error(error, "invalid actor access grants");
            const kt_json_t *root_grants =
                kt_json_object_get(policy, "roots");
            if (root_grants != NULL &&
                kt_json_type(root_grants) != KT_JSON_OBJECT)
                return set_error(error, "invalid actor access grants");
            const jm_node *root_mirror =
                jm_object_get(actors_mirror->children[i], "roots");
            if (root_mirror != NULL) {
                for (size_t j = 0; j < root_mirror->count; j++) {
                    const char *path = root_mirror->children[j]->key;
                    const kt_json_t *grant =
                        kt_json_object_get(root_grants, path);
                    if (path == NULL || !expanded_absolute(path) ||
                        !grant_json_valid(grant))
                        return set_error(error,
                                         "invalid actor access grants");
                }
            }
        }
    }

    return 0;
}

/* ------------------------------------------------------------------ */
/* Typed configuration views                                           */
/* ------------------------------------------------------------------ */

static void config_clear_views(kt_access_config_t *config)
{
    size_t i;
    size_t j;

    for (i = 0; i < config->root_count; i++) {
        free(config->roots[i].name);
        free(config->roots[i].path);
    }
    free(config->roots);
    config->roots = NULL;
    config->root_count = 0;

    for (i = 0; i < config->project_count; i++) {
        free(config->projects[i].project);
        for (j = 0; j < config->projects[i].count; j++)
            free(config->projects[i].grants[j].root);
        free(config->projects[i].grants);
    }
    free(config->projects);
    config->projects = NULL;
    config->project_count = 0;

    for (i = 0; i < config->actor_count; i++) {
        free(config->actors[i].name);
        for (j = 0; j < config->actors[i].root_count; j++)
            free(config->actors[i].roots[j].path);
        free(config->actors[i].roots);
    }
    free(config->actors);
    config->actors = NULL;
    config->actor_count = 0;
}

static int rebuild_roots(kt_access_config_t *config, const jm_node *mirror,
                         char **error)
{
    const kt_json_t *roots = kt_json_object_get(config->json, "roots");
    const jm_node *order = jm_object_get(mirror, "roots");

    if (order == NULL || order->count == 0)
        return 0;
    config->roots = calloc(order->count, sizeof(*config->roots));
    if (config->roots == NULL)
        return set_error(error, "out of memory");
    config->root_count = order->count;
    for (size_t i = 0; i < order->count; i++) {
        const char *name = order->children[i]->key;
        const kt_json_t *spec = kt_json_object_get(roots, name);
        const kt_json_t *path;
        const kt_json_t *access;
        kt_config_root_t *entry = &config->roots[i];

        entry->name = kt_strdup(name);
        if (entry->name == NULL)
            return set_error(error, "out of memory");
        path = spec != NULL ? kt_json_object_get(spec, "path") : NULL;
        if (path != NULL) {
            entry->path = kt_strdup(kt_json_as_string(path));
            if (entry->path == NULL)
                return set_error(error, "out of memory");
            entry->has_path = true;
        }
        access = spec != NULL ? kt_json_object_get(spec, "access") : NULL;
        entry->access = KT_ACCESS_ASK;
        if (access != NULL)
            kt_access_policy_parse(kt_json_as_string(access), &entry->access);
    }
    return 0;
}

static int rebuild_projects(kt_access_config_t *config, const jm_node *mirror,
                            char **error)
{
    const kt_json_t *projects =
        kt_json_object_get(config->json, "projects");
    const jm_node *order = jm_object_get(mirror, "projects");

    if (order == NULL || order->count == 0)
        return 0;
    config->projects = calloc(order->count, sizeof(*config->projects));
    if (config->projects == NULL)
        return set_error(error, "out of memory");
    config->project_count = order->count;
    for (size_t i = 0; i < order->count; i++) {
        const char *project = order->children[i]->key;
        const kt_json_t *grants = kt_json_object_get(projects, project);
        const jm_node *grant_order = order->children[i];
        kt_project_t *entry = &config->projects[i];

        entry->project = kt_strdup(project);
        if (entry->project == NULL)
            return set_error(error, "out of memory");
        if (grant_order->count == 0)
            continue;
        entry->grants = calloc(grant_order->count, sizeof(*entry->grants));
        if (entry->grants == NULL)
            return set_error(error, "out of memory");
        entry->count = grant_order->count;
        for (size_t j = 0; j < grant_order->count; j++) {
            const char *root = grant_order->children[j]->key;
            const kt_json_t *grant = kt_json_object_get(grants, root);
            kt_project_grant_t *item = &entry->grants[j];

            item->root = kt_strdup(root);
            if (item->root == NULL)
                return set_error(error, "out of memory");
            item->access = KT_ACCESS_ASK;
            item->search = KT_SEARCH_DEFAULT;
            kt_grant_parse_json(grant, &item->access, &item->search);
            if (kt_json_type(grant) == KT_JSON_OBJECT) {
                const kt_json_t *sub =
                    kt_json_object_get(grant, "subdirectories");
                if (sub != NULL)
                    item->subdirectories = kt_json_as_bool(sub, false);
            }
        }
    }
    return 0;
}

static int rebuild_actors(kt_access_config_t *config, const jm_node *mirror,
                          char **error)
{
    const kt_json_t *actors = kt_json_object_get(config->json, "actors");
    const jm_node *order = jm_object_get(mirror, "actors");

    if (order == NULL || order->count == 0)
        return 0;
    config->actors = calloc(order->count, sizeof(*config->actors));
    if (config->actors == NULL)
        return set_error(error, "out of memory");
    config->actor_count = order->count;
    for (size_t i = 0; i < order->count; i++) {
        const char *name = order->children[i]->key;
        const kt_json_t *policy = kt_json_object_get(actors, name);
        kt_actor_t *entry = &config->actors[i];

        entry->name = kt_strdup(name);
        if (entry->name == NULL)
            return set_error(error, "out of memory");
        if (kt_json_type(policy) == KT_JSON_STRING) {
            entry->simple = true;
            kt_grant_parse_string(kt_json_as_string(policy),
                                  &entry->simple_access,
                                  &entry->simple_search);
            continue;
        }
        if (kt_json_type(policy) != KT_JSON_OBJECT)
            continue;
        const kt_json_t *default_policy =
            kt_json_object_get(policy, "default");
        if (default_policy != NULL &&
            kt_json_type(default_policy) != KT_JSON_NULL) {
            entry->has_default = true;
            kt_grant_parse_json(default_policy, &entry->default_access,
                                &entry->default_search);
        }
        const kt_json_t *root_grants =
            kt_json_object_get(policy, "roots");
        const jm_node *root_order =
            jm_object_get(order->children[i], "roots");
        if (root_order == NULL || root_order->count == 0)
            continue;
        entry->roots = calloc(root_order->count, sizeof(*entry->roots));
        if (entry->roots == NULL)
            return set_error(error, "out of memory");
        entry->root_count = root_order->count;
        for (size_t j = 0; j < root_order->count; j++) {
            const char *path = root_order->children[j]->key;
            const kt_json_t *grant =
                kt_json_object_get(root_grants, path);
            kt_actor_root_t *item = &entry->roots[j];

            item->path = kt_strdup(path);
            if (item->path == NULL)
                return set_error(error, "out of memory");
            item->access = KT_ACCESS_ASK;
            item->search = KT_SEARCH_DEFAULT;
            kt_grant_parse_json(grant, &item->access, &item->search);
        }
    }
    return 0;
}

int kt_access_config_rebuild(kt_access_config_t *config, char **error)
{
    jm_node *mirror;
    const kt_json_t *bypass;

    if (config == NULL || config->json == NULL)
        return set_error(error, "invalid kt access configuration");
    config_clear_views(config);
    mirror = jm_from_json(config->json);
    if (mirror == NULL)
        return set_error(error, "invalid kt access configuration");

    if (rebuild_roots(config, mirror, error) != 0 ||
        rebuild_projects(config, mirror, error) != 0 ||
        rebuild_actors(config, mirror, error) != 0) {
        jm_free(mirror);
        config_clear_views(config);
        return -1;
    }
    jm_free(mirror);

    bypass = kt_json_object_get(config->json, "dangerously_skip_permissions");
    config->has_dangerously_skip_permissions = bypass != NULL;
    config->dangerously_skip_permissions =
        bypass != NULL ? kt_json_as_bool(bypass, false) : false;
    return 0;
}

static int json_add_new_object(kt_json_t *parent, const char *key)
{
    kt_json_t *object = kt_json_object();

    if (object == NULL)
        return -1;
    if (!kt_json_object_set(parent, key, object)) {
        kt_json_free(object);
        return -1;
    }
    return 0;
}

void kt_access_config_init_empty(kt_access_config_t *config)
{
    memset(config, 0, sizeof(*config));
    config->json = kt_json_object();
    if (config->json == NULL)
        return;
    if (json_add_new_object(config->json, "roots") != 0 ||
        json_add_new_object(config->json, "projects") != 0 ||
        json_add_new_object(config->json, "actors") != 0 ||
        json_set_bool(config->json, "dangerously_skip_permissions", false) != 0) {
        kt_json_free(config->json);
        config->json = NULL;
        return;
    }
    config->has_dangerously_skip_permissions = true;
    config->dangerously_skip_permissions = false;
    (void)kt_access_config_rebuild(config, NULL);
}

int kt_access_config_load(kt_access_config_t *config, char **error)
{
    char *path;
    char *text;
    size_t length = 0;
    kt_json_t *json;
    jm_node *mirror;

    memset(config, 0, sizeof(*config));
    {
        const char *actor = getenv("KT_ACTOR");
        if (actor != NULL && !actor_name_valid(actor))
            return set_error(error, "invalid knowledge actor identity");
    }
    path = kt_access_config_path();
    if (path == NULL)
        return set_error(error, "out of memory");
    if (!kt_path_exists(path)) {
        free(path);
        kt_access_config_init_empty(config);
        if (config->json == NULL)
            return set_error(error, "out of memory");
        return 0;
    }
    text = kt_read_file(path, &length);
    if (text == NULL) {
        int saved = errno;
        free(path);
        return set_errorf(error, "cannot read kt access configuration: %s",
                          strerror(saved));
    }
    free(path);
    json = kt_json_parse(text, length, NULL, 0);
    free(text);
    if (json == NULL)
        return set_error(error, "invalid kt access configuration");
    mirror = jm_from_json(json);
    if (mirror == NULL) {
        kt_json_free(json);
        return set_error(error, "invalid kt access configuration");
    }
    if (config_validate(json, mirror, error) != 0) {
        jm_free(mirror);
        kt_json_free(json);
        return -1;
    }
    jm_free(mirror);

    /* Reference order at this point: actors, roots, projects. */
    if (json_setdefault_object(json, "actors") != 0 ||
        json_setdefault_object(json, "roots") != 0 ||
        json_setdefault_object(json, "projects") != 0) {
        kt_json_free(json);
        return set_error(error, "out of memory");
    }
    config->json = json;
    if (kt_access_config_rebuild(config, error) != 0) {
        kt_access_config_free(config);
        return -1;
    }
    return 0;
}

int kt_access_config_save(const kt_access_config_t *config, char **error)
{
    char *path = NULL;
    char *directory = NULL;
    char *template = NULL;
    char *text = NULL;
    int descriptor = -1;
    int result = -1;
    size_t length;
    size_t offset;

    if (config == NULL || config->json == NULL)
        return set_error(error, "invalid kt access configuration");
    path = kt_access_config_path();
    if (path == NULL) {
        set_error(error, "out of memory");
        goto done;
    }
    directory = kt_path_dirname(path);
    if (directory == NULL) {
        set_error(error, "out of memory");
        goto done;
    }
    if (kt_mkdir_p(directory, 0700) != 0) {
        set_errorf(error, "cannot create kt configuration directory: %s",
                   strerror(errno));
        goto done;
    }
    template = kt_path_join(directory, ".kt-config-XXXXXX");
    if (template == NULL) {
        set_error(error, "out of memory");
        goto done;
    }
    descriptor = mkstemp(template);
    if (descriptor < 0) {
        set_errorf(error, "cannot create temporary kt configuration: %s",
                   strerror(errno));
        goto done;
    }
    text = kt_json_stringify(config->json, true);
    if (text == NULL) {
        set_error(error, "out of memory");
        goto done;
    }
    length = strlen(text);
    for (offset = 0; offset < length;) {
        ssize_t written = write(descriptor, text + offset, length - offset);
        if (written < 0) {
            if (errno == EINTR)
                continue;
            set_errorf(error, "cannot write kt configuration: %s",
                       strerror(errno));
            goto done;
        }
        offset += (size_t)written;
    }
    if (write(descriptor, "\n", 1) != 1) {
        set_errorf(error, "cannot write kt configuration: %s",
                   strerror(errno));
        goto done;
    }
    if (close(descriptor) != 0) {
        descriptor = -1;
        set_errorf(error, "cannot close kt configuration: %s",
                   strerror(errno));
        goto done;
    }
    descriptor = -1;
    if (rename(template, path) != 0) {
        set_errorf(error, "cannot replace kt configuration: %s",
                   strerror(errno));
        goto done;
    }
    result = 0;

done:
    if (descriptor >= 0)
        close(descriptor);
    if (result != 0 && template != NULL)
        unlink(template);
    free(text);
    free(template);
    free(directory);
    free(path);
    return result;
}

void kt_access_config_free(kt_access_config_t *config)
{
    if (config == NULL)
        return;
    config_clear_views(config);
    kt_json_free(config->json);
    config->json = NULL;
    config->has_dangerously_skip_permissions = false;
    config->dangerously_skip_permissions = false;
}

const kt_config_root_t *kt_access_config_find_root(
    const kt_access_config_t *config, const char *name)
{
    size_t i;

    if (config == NULL || name == NULL)
        return NULL;
    for (i = 0; i < config->root_count; i++) {
        if (strcmp(config->roots[i].name, name) == 0)
            return &config->roots[i];
    }
    return NULL;
}

const kt_project_t *kt_access_config_find_project(
    const kt_access_config_t *config, const char *project)
{
    size_t i;

    if (config == NULL || project == NULL)
        return NULL;
    for (i = 0; i < config->project_count; i++) {
        if (strcmp(config->projects[i].project, project) == 0)
            return &config->projects[i];
    }
    return NULL;
}

const kt_actor_t *kt_access_config_find_actor(
    const kt_access_config_t *config, const char *name)
{
    size_t i;

    if (config == NULL || name == NULL)
        return NULL;
    for (i = 0; i < config->actor_count; i++) {
        if (strcmp(config->actors[i].name, name) == 0)
            return &config->actors[i];
    }
    return NULL;
}

int kt_access_config_set_bypass(kt_access_config_t *config, bool enabled,
                                char **error)
{
    if (config == NULL || config->json == NULL)
        return set_error(error, "invalid kt access configuration");
    if (json_set_bool(config->json, "dangerously_skip_permissions", enabled) != 0)
        return set_error(error, "out of memory");
    config->has_dangerously_skip_permissions = true;
    config->dangerously_skip_permissions = enabled;
    return kt_access_config_save(config, error);
}

/* ------------------------------------------------------------------ */
/* Root discovery                                                      */
/* ------------------------------------------------------------------ */

char *kt_global_knowledge_root(void)
{
    const char *value = getenv("KT_GLOBAL_ROOT");
    return resolve_root_path(value != NULL ? value : "~/.knowledge", NULL);
}

char *kt_access_config_path(void)
{
    const char *configured = getenv("KT_CONFIG");
    const char *global;
    char *base;
    char *path;

    if (configured != NULL) {
        if (configured[0] == '\0')
            return kt_strdup(".");
        return expand_user(configured);
    }
    global = getenv("KT_GLOBAL_ROOT");
    base = expand_user(global != NULL ? global : "~/.knowledge");
    if (base == NULL)
        return NULL;
    path = kt_path_join(base, ".tools/roots.json");
    free(base);
    return path;
}

char *kt_local_root(const char *cwd)
{
    char *directory;
    char *name;
    char *result;

    directory = resolve_root_path(cwd != NULL ? cwd : ".", NULL);
    if (directory == NULL)
        return NULL;
    name = kt_path_basename(directory);
    if (name != NULL && strcmp(name, ".knowledge") == 0) {
        free(name);
        return directory;
    }
    free(name);
    char *child = kt_path_join(directory, ".knowledge");
    free(directory);
    if (child == NULL)
        return NULL;
    result = resolve_root_path(child, NULL);
    free(child);
    return result;
}

char *kt_configured_root(const char *name, const kt_config_root_t *spec,
                         const char *cwd)
{
    if (spec != NULL && spec->has_path && spec->path != NULL)
        return resolve_root_path(spec->path, cwd);
    if (name != NULL &&
        (strcmp(name, "local") == 0 || strcmp(name, "project") == 0))
        return kt_local_root(cwd);
    return kt_global_knowledge_root();
}

char *kt_root_identity(const char *root, const char *cwd)
{
    char *resolved;
    char *local;
    char *global;
    char *identity;

    resolved = resolve_root_path(root, cwd);
    if (resolved == NULL)
        return NULL;
    local = kt_local_root(cwd);
    global = kt_global_knowledge_root();
    if (local != NULL && strcmp(resolved, local) == 0) {
        identity = kt_strdup("local");
    } else if (global != NULL && strcmp(resolved, global) == 0) {
        identity = kt_strdup("global");
    } else {
        identity = kt_strdup(resolved);
    }
    free(local);
    free(global);
    free(resolved);
    return identity;
}

static int path_in_roots(const kt_roots_t *roots, const char *path)
{
    size_t i;

    for (i = 0; i < roots->count; i++) {
        if (strcmp(roots->items[i].path, path) == 0)
            return 1;
    }
    return 0;
}

kt_roots_t kt_discovered_roots(const kt_access_config_t *config,
                               const char *cwd)
{
    kt_roots_t result = { NULL, 0 };
    kt_roots_t paths = { NULL, 0 };
    char *local;
    char *global;
    size_t i;

    local = kt_local_root(cwd);
    global = kt_global_knowledge_root();
    if (local == NULL || global == NULL)
        goto done;
    if (kt_path_is_dir(local))
        (void)roots_push(&paths, "", local);
    if (!path_in_roots(&paths, global))
        (void)roots_push(&paths, "", global);
    if (config != NULL) {
        for (i = 0; i < config->root_count; i++) {
            char *path = kt_configured_root(config->roots[i].name,
                                            &config->roots[i], cwd);
            if (path == NULL)
                continue;
            if (!path_in_roots(&paths, path))
                (void)roots_push(&paths, "", path);
            free(path);
        }
    }
    for (i = 0; i < paths.count; i++) {
        char *label = kt_root_identity(paths.items[i].path, cwd);
        if (label == NULL)
            continue;
        if (roots_push(&result, label, paths.items[i].path) != 0)
            free(label);
        free(label);
    }

done:
    free(local);
    free(global);
    kt_roots_free(&paths);
    return result;
}

kt_roots_t kt_root_aliases(const kt_access_config_t *config, const char *cwd)
{
    kt_roots_t discovered = kt_discovered_roots(config, cwd);
    kt_roots_t aliases = { NULL, 0 };
    char *local = NULL;
    char *global = NULL;
    size_t i;

    for (i = 0; i < discovered.count; i++) {
        if (roots_push(&aliases, discovered.items[i].label,
                       discovered.items[i].path) != 0)
            goto fail;
        /* A canonical address copied in another cwd must still resolve
         * when this tree is displayed as local or global here. */
        if (strcmp(discovered.items[i].label, discovered.items[i].path) != 0 &&
            roots_setdefault(&aliases, discovered.items[i].path,
                             discovered.items[i].path) != 0)
            goto fail;
    }
    local = kt_local_root(cwd);
    global = kt_global_knowledge_root();
    if (local == NULL || global == NULL)
        goto fail;
    if (kt_path_is_dir(local)) {
        if (roots_assign(&aliases, "local", local) != 0 ||
            roots_assign(&aliases, "project", local) != 0)
            goto fail;
    }
    if (roots_assign(&aliases, "global", global) != 0)
        goto fail;
    if (config != NULL) {
        for (i = 0; i < config->root_count; i++) {
            char *path = kt_configured_root(config->roots[i].name,
                                            &config->roots[i], cwd);
            if (path == NULL)
                goto fail;
            if (roots_setdefault(&aliases, config->roots[i].name, path) != 0) {
                free(path);
                goto fail;
            }
            free(path);
        }
    }
    free(local);
    free(global);
    kt_roots_free(&discovered);
    return aliases;

fail:
    free(local);
    free(global);
    kt_roots_free(&discovered);
    kt_roots_free(&aliases);
    return aliases;
}

kt_roots_t kt_ancestor_orientation_roots(const kt_access_config_t *config,
                                         const char *cwd)
{
    kt_roots_t result = { NULL, 0 };
    kt_strvec directories = { NULL, 0, 0 };
    char *resolved = NULL;
    char *home = NULL;
    char *name = NULL;
    char *directory = NULL;
    size_t i;

    resolved = resolve_root_path(cwd != NULL ? cwd : ".", NULL);
    home = kt_home_directory();
    if (resolved == NULL || home == NULL)
        goto done;
    name = kt_path_basename(resolved);
    if (name != NULL && strcmp(name, ".knowledge") == 0) {
        directory = kt_path_dirname(resolved);
    } else {
        directory = kt_strdup(resolved);
    }
    if (directory == NULL)
        goto done;

    if (strcmp(directory, home) == 0 ||
        kt_path_is_relative_to(directory, home)) {
        char *current = kt_strdup(directory);
        while (current != NULL) {
            if (kt_strvec_push(&directories, current) != 0) {
                free(current);
                goto done;
            }
            if (strcmp(current, home) == 0)
                break;
            char *parent = kt_path_dirname(current);
            free(current);
            current = parent;
        }
        free(current);
        for (i = 0; i < directories.len / 2; i++) {
            char *temporary = directories.items[i];
            directories.items[i] =
                directories.items[directories.len - 1 - i];
            directories.items[directories.len - 1 - i] = temporary;
        }
    } else {
        char *local = kt_local_root(cwd);
        if (local != NULL && kt_path_is_dir(local))
            (void)kt_strvec_push(&directories, directory);
        free(local);
    }

    for (i = 0; i < directories.len; i++) {
        char *child = kt_path_join(directories.items[i], ".knowledge");
        char *root;
        char *label;
        kt_access_t policy;

        if (child == NULL)
            continue;
        root = resolve_root_path(child, NULL);
        free(child);
        if (root == NULL || !kt_path_is_dir(root)) {
            free(root);
            continue;
        }
        label = kt_root_identity(root, cwd);
        if (label == NULL) {
            free(root);
            continue;
        }
        if (kt_resolve_root_access(root, label, cwd, config, NULL,
                                   &policy) == 0 &&
            policy == KT_ACCESS_ALLOW) {
            if (roots_push(&result, label, root) != 0) {
                free(label);
                free(root);
                goto done;
            }
        }
        free(label);
        free(root);
    }

done:
    free(name);
    free(directory);
    free(home);
    free(resolved);
    kt_strvec_free(&directories);
    return result;
}

/* ------------------------------------------------------------------ */
/* Effective decisions                                                 */
/* ------------------------------------------------------------------ */

void kt_access_decision_free(kt_access_decision_t *decision)
{
    if (decision == NULL)
        return;
    free(decision->source);
    free(decision->project);
    decision->source = NULL;
    decision->project = NULL;
    decision->policy = KT_ACCESS_ASK;
    decision->search = KT_SEARCH_DEFAULT;
}

void kt_configured_policies_free(kt_configured_policies_t *policies)
{
    size_t i;

    if (policies == NULL)
        return;
    for (i = 0; i < policies->count; i++)
        free(policies->items[i].path);
    free(policies->items);
    policies->items = NULL;
    policies->count = 0;
}

int kt_configured_policies_build(const kt_access_config_t *config,
                                 const char *cwd,
                                 kt_configured_policies_t *out,
                                 char **error)
{
    size_t i;

    memset(out, 0, sizeof(*out));
    if (config == NULL || config->root_count == 0)
        return 0;
    out->items = calloc(config->root_count, sizeof(*out->items));
    if (out->items == NULL)
        return set_error(error, "out of memory");
    out->count = config->root_count;
    for (i = 0; i < config->root_count; i++) {
        out->items[i].path = kt_configured_root(config->roots[i].name,
                                                &config->roots[i], cwd);
        if (out->items[i].path == NULL) {
            kt_configured_policies_free(out);
            return set_error(error, "out of memory");
        }
        out->items[i].access = config->roots[i].access;
    }
    return 0;
}

static int decision_assign(kt_access_decision_t *out, kt_access_t policy,
                           const char *source, const char *project,
                           kt_search_mode_t search)
{
    out->policy = policy;
    out->search = search;
    out->source = kt_strdup(source != NULL ? source : "");
    out->project = project != NULL ? kt_strdup(project) : NULL;
    if (out->source == NULL || (project != NULL && out->project == NULL)) {
        kt_access_decision_free(out);
        return -1;
    }
    return 0;
}

static int actor_source(kt_access_decision_t *out, kt_access_t access,
                        kt_search_mode_t search, const char *actor,
                        int root_grant)
{
    kt_strbuf buffer;
    int result;

    memset(&buffer, 0, sizeof(buffer));
    if (kt_strbuf_appendf(&buffer, "%s grant (%s)",
                          root_grant ? "actor root" : "actor", actor) != 0) {
        kt_strbuf_free(&buffer);
        return -1;
    }
    if (search == KT_SEARCH_ON_DEMAND &&
        kt_strbuf_append(&buffer, " [on-demand]") != 0) {
        kt_strbuf_free(&buffer);
        return -1;
    }
    result = decision_assign(out, access, buffer.data, NULL, search);
    kt_strbuf_free(&buffer);
    return result;
}

static int project_source(kt_access_decision_t *out, kt_access_t access,
                          kt_search_mode_t search, bool inherit,
                          const char *project)
{
    kt_strbuf buffer;
    int result;

    memset(&buffer, 0, sizeof(buffer));
    if (kt_strbuf_append(&buffer, "project grant") != 0) {
        kt_strbuf_free(&buffer);
        return -1;
    }
    if (inherit && kt_strbuf_append(&buffer, " including subdirectories") != 0) {
        kt_strbuf_free(&buffer);
        return -1;
    }
    if (search == KT_SEARCH_ON_DEMAND &&
        kt_strbuf_append(&buffer, " [on-demand]") != 0) {
        kt_strbuf_free(&buffer);
        return -1;
    }
    result = decision_assign(out, access, buffer.data, project, search);
    kt_strbuf_free(&buffer);
    return result;
}

static int policy_source(kt_access_decision_t *out, kt_access_t access,
                         const char *source)
{
    return decision_assign(out, access, source, NULL, KT_SEARCH_DEFAULT);
}

/* Open lazily only when policy evaluation reaches session grants. One
 * catalog traversal can share the read-only handle, never grant results. */
static int open_session_store(kt_sqlite **store)
{
    char *directory;
    char *path;

    directory = kt_access_state_directory();
    if (directory == NULL)
        return -1;
    path = kt_path_join(directory, "access.sqlite3");
    free(directory);
    if (path == NULL)
        return -1;
    if (kt_path_is_file(path))
        (void)kt_sqlite_open(path, 1, store);
    free(path);
    return 0;
}

/* Read a session grant.  Returns 1 when a matching grant was found, 0 when
 * none applies, -1 on allocation failure. */
static int session_grant_lookup(const char *session, const char *root,
                                const char *cwd, kt_sqlite **store,
                                kt_access_decision_t *out)
{
    kt_sqlite *database;
    kt_sqlite_stmt *statement = NULL;
    char digest[65];
    int found = 0;
    int best_parts = -1;
    kt_access_t best_access = KT_ACCESS_ASK;
    int result = 0;

    if (*store == NULL && open_session_store(store) != 0)
        return -1;
    database = *store;
    if (database == NULL)
        return 0;
    if (kt_sqlite_prepare(
            database,
            "SELECT name FROM sqlite_master WHERE name='grants'", &statement,
            NULL, 0) != KT_SQLITE_OK)
        goto done;
    int step = kt_sqlite_step(statement);
    kt_sqlite_finalize(statement);
    statement = NULL;
    if (step != KT_SQLITE_ROW)
        goto done;

    if (kt_sqlite_prepare(
            database,
            "SELECT project, access FROM grants WHERE session=? AND root=? AND touched>?",
            &statement, NULL, 0) != KT_SQLITE_OK)
        goto done;
    kt_sha256_hex((const uint8_t *)session, strlen(session), digest);
    if (kt_sqlite_bind_text(statement, 1, digest) != KT_SQLITE_OK ||
        kt_sqlite_bind_text(statement, 2, root) != KT_SQLITE_OK ||
        kt_sqlite_bind_int64(statement, 3,
                             (int64_t)time(NULL) - KT_SESSION_GRANT_TTL) !=
            KT_SQLITE_OK)
        goto done;

    while ((step = kt_sqlite_step(statement)) == KT_SQLITE_ROW) {
        const char *project = kt_sqlite_column_text(statement, 0);
        const char *access = kt_sqlite_column_text(statement, 1);
        if (project == NULL || access == NULL)
            continue;
        if (!path_components_equal(project, cwd))
            continue;
        int parts = (int)path_component_count(project);
        if (parts > best_parts) {
            kt_access_t parsed = KT_ACCESS_DENY;
            if (kt_access_policy_parse(access, &parsed) != 0)
                parsed = KT_ACCESS_DENY;
            best_parts = parts;
            best_access = parsed;
            found = 1;
        }
    }
    if (found == 1 && decision_assign(out, best_access, "session grant", NULL,
                                      KT_SEARCH_DEFAULT) != 0)
        found = -1;
    result = found;

done:
    if (statement != NULL)
        kt_sqlite_finalize(statement);
    return result;
}

static int resolve_root_access(
    const char *root, const char *label, const char *cwd,
    const kt_access_config_t *config, const kt_configured_policies_t *policies,
    kt_sqlite **store, kt_access_decision_t *out)
{
    char *cwd_resolved = NULL;
    char *root_resolved = NULL;
    char *local = NULL;
    kt_configured_policies_t local_policies = { NULL, 0 };
    const kt_configured_policies_t *effective = policies;
    const char *actor;
    const kt_actor_t *actor_entry;
    kt_access_t policy = KT_ACCESS_ASK;
    const char *source = "no grant";
    char *root_source = NULL;
    int result = -1;

    (void)label;
    memset(out, 0, sizeof(*out));
    if (config == NULL)
        return set_error(NULL, "invalid kt access configuration");

    cwd_resolved = resolve_root_path(cwd != NULL ? cwd : ".", NULL);
    if (cwd_resolved == NULL)
        goto done;
    root_resolved = resolve_root_path(root, cwd);
    if (root_resolved == NULL)
        goto done;
    local = kt_local_root(cwd_resolved);
    if (local == NULL)
        goto done;
    if (effective == NULL) {
        if (kt_configured_policies_build(config, cwd_resolved,
                                         &local_policies,
                                         NULL) != 0)
            goto done;
        effective = &local_policies;
    }

    /* Forced privacy is checked before bypass or grants and is inherited. */
    if (strcmp(root_resolved, local) != 0) {
        for (size_t i = 0; i < effective->count; i++) {
            if (effective->items[i].access == KT_ACCESS_FORCE_PRIVATE &&
                kt_path_is_relative_to(root_resolved,
                                       effective->items[i].path)) {
                if (decision_assign(out, KT_ACCESS_FORCE_PRIVATE,
                                    "forced private", NULL,
                                    KT_SEARCH_DEFAULT) != 0)
                    goto done;
                result = 0;
                goto done;
            }
        }
    }
    if (config->dangerously_skip_permissions) {
        if (policy_source(out, KT_ACCESS_ALLOW, "permissions bypass") != 0)
            goto done;
        result = 0;
        goto done;
    }
    for (size_t i = 0; i < effective->count; i++) {
        if (effective->items[i].access == KT_ACCESS_DENY &&
            kt_path_is_relative_to(root_resolved,
                                   effective->items[i].path)) {
            if (decision_assign(out, KT_ACCESS_DENY,
                                "denied by root policy", NULL,
                                KT_SEARCH_DEFAULT) != 0)
                goto done;
            result = 0;
            goto done;
        }
    }

    actor = getenv("KT_ACTOR");
    actor_entry = actor != NULL ? kt_access_config_find_actor(config, actor)
                                : NULL;
    if (strcmp(root_resolved, local) != 0 && actor_entry != NULL) {
        if (actor_entry->simple) {
            if (actor_source(out, actor_entry->simple_access,
                             actor_entry->simple_search, actor, 0) != 0)
                goto done;
            result = 0;
            goto done;
        }
        int best_parts = -1;
        kt_access_t best_access = KT_ACCESS_ASK;
        kt_search_mode_t best_search = KT_SEARCH_DEFAULT;
        char *best_path = NULL;
        for (size_t i = 0; i < actor_entry->root_count; i++) {
            char *candidate = resolve_root_path(actor_entry->roots[i].path,
                                                 NULL);
            if (candidate == NULL)
                continue;
            if (strcmp(root_resolved, candidate) == 0 ||
                kt_path_is_relative_to(root_resolved, candidate)) {
                int parts = (int)path_component_count(candidate);
                if (parts > best_parts) {
                    free(best_path);
                    best_path = candidate;
                    candidate = NULL;
                    best_parts = parts;
                    best_access = actor_entry->roots[i].access;
                    best_search = actor_entry->roots[i].search;
                }
            }
            free(candidate);
        }
        free(best_path);
        if (best_parts >= 0) {
            if (actor_source(out, best_access, best_search, actor, 1) != 0)
                goto done;
            result = 0;
            goto done;
        }
        if (actor_entry->has_default) {
            if (actor_source(out, actor_entry->default_access,
                             actor_entry->default_search, actor, 0) != 0)
                goto done;
            result = 0;
            goto done;
        }
    }

    {
        int matched = 0;
        kt_access_t last = KT_ACCESS_ASK;
        int has_allow = 0;
        for (size_t i = 0; i < effective->count; i++) {
            if (strcmp(effective->items[i].path, root_resolved) == 0) {
                matched = 1;
                last = effective->items[i].access;
                if (last == KT_ACCESS_ALLOW)
                    has_allow = 1;
            }
        }
        if (strcmp(root_resolved, local) == 0) {
            policy = KT_ACCESS_ALLOW;
            source = "local tree";
        } else if (has_allow) {
            policy = KT_ACCESS_ALLOW;
            source = "allowed everywhere";
        } else if (matched) {
            kt_strbuf buffer;
            policy = last;
            memset(&buffer, 0, sizeof(buffer));
            if (kt_strbuf_appendf(&buffer, "root policy (%s)",
                                  kt_access_policy_name(last)) != 0) {
                kt_strbuf_free(&buffer);
                goto done;
            }
            root_source = kt_strbuf_detach(&buffer);
            if (root_source == NULL)
                goto done;
        } else {
            policy = KT_ACCESS_ASK;
            source = "no grant";
        }
        if (policy == KT_ACCESS_FORCE_PRIVATE) {
            free(root_source);
            root_source = NULL;
            policy = KT_ACCESS_ALLOW;
            source = "local tree";
        }
    }

    {
        size_t *order = NULL;
        size_t count = 0;
        if (config->project_count > 0)
            order = malloc(config->project_count * sizeof(*order));
        if (config->project_count > 0 && order == NULL)
            goto done;
        for (size_t i = 0; i < config->project_count; i++) {
            if (kt_path_is_relative_to(cwd_resolved,
                                       config->projects[i].project)) {
                size_t position = count;
                while (position > 0 &&
                       path_component_count(
                           config->projects[order[position - 1]].project) <
                           path_component_count(
                               config->projects[i].project)) {
                    order[position] = order[position - 1];
                    position--;
                }
                order[position] = i;
                count++;
            }
        }
        for (size_t k = 0; k < count; k++) {
            const kt_project_t *project = &config->projects[order[k]];
            for (size_t j = 0; j < project->count; j++) {
                const kt_project_grant_t *grant = &project->grants[j];
                if (strcmp(grant->root, root_resolved) != 0)
                    continue;
                if (path_components_equal(cwd_resolved, project->project) ||
                    grant->subdirectories) {
                    if (project_source(out, grant->access, grant->search,
                                       grant->subdirectories,
                                       project->project) != 0) {
                        free(order);
                        goto done;
                    }
                    free(order);
                    result = 0;
                    goto done;
                }
            }
        }
        free(order);
    }

    {
        char *session = kt_access_session();
        if (session != NULL && session[0] != '\0') {
            int found = session_grant_lookup(session, root_resolved,
                                             cwd_resolved, store, out);
            free(session);
            if (found < 0)
                goto done;
            if (found > 0) {
                result = 0;
                goto done;
            }
        } else {
            free(session);
        }
    }

    if (policy_source(out, policy,
                      root_source != NULL ? root_source : source) != 0)
        goto done;
    result = 0;

done:
    free(root_source);
    kt_configured_policies_free(&local_policies);
    free(cwd_resolved);
    free(root_resolved);
    free(local);
    if (result != 0 && out->source != NULL)
        kt_access_decision_free(out);
    return result;
}

int kt_resolve_root_access_full(
    const char *root, const char *label, const char *cwd,
    const kt_access_config_t *config,
    const kt_configured_policies_t *policies, kt_access_decision_t *out)
{
    kt_sqlite *store = NULL;
    int result = resolve_root_access(root, label, cwd, config, policies,
                                     &store, out);
    kt_sqlite_close(store);
    return result;
}

int kt_resolve_root_access(const char *root, const char *label,
                           const char *cwd,
                           const kt_access_config_t *config,
                           const kt_configured_policies_t *policies,
                           kt_access_t *out)
{
    kt_access_decision_t decision;

    if (kt_resolve_root_access_full(root, label, cwd, config, policies,
                                    &decision) != 0)
        return -1;
    *out = decision.policy;
    kt_access_decision_free(&decision);
    return 0;
}

int kt_root_access(const char *root, const char *label, const char *cwd,
                   kt_access_t *out, char **error)
{
    kt_access_config_t config;
    int result;

    if (kt_access_config_load(&config, error) != 0)
        return -1;
    result = kt_resolve_root_access(root, label, cwd, &config, NULL, out);
    kt_access_config_free(&config);
    if (result != 0)
        return set_error(error, "out of memory");
    return 0;
}

/* ------------------------------------------------------------------ */
/* Invocation-scoped view                                              */
/* ------------------------------------------------------------------ */

void kt_access_view_free(kt_access_view_t *view)
{
    size_t i;

    if (view == NULL)
        return;
    for (i = 0; i < view->root_count; i++) {
        free(view->roots[i].label);
        free(view->roots[i].path);
    }
    free(view->roots);
    for (i = 0; i < view->decision_count; i++) {
        free(view->decisions[i].source);
        free(view->decisions[i].project);
    }
    free(view->decisions);
    view->roots = NULL;
    view->root_count = 0;
    view->decisions = NULL;
    view->decision_count = 0;
}

int kt_access_view_load(const char *cwd, kt_access_view_t *view, char **error)
{
    kt_access_config_t config;
    kt_roots_t catalog = { NULL, 0 };
    kt_configured_policies_t policies = { NULL, 0 };
    int result = -1;
    kt_sqlite *store = NULL;
    char *directory = NULL;

    memset(view, 0, sizeof(*view));
    if (kt_access_config_load(&config, error) != 0)
        return -1;
    if (cwd == NULL) {
        directory = getcwd(NULL, 0);
        cwd = directory;
    }
    catalog = kt_discovered_roots(&config, cwd);
    if (catalog.count > 0 && catalog.items == NULL) {
        set_error(error, "out of memory");
        goto done;
    }
    if (kt_configured_policies_build(&config, cwd, &policies, error) != 0)
        goto done;
    view->roots = catalog.items;
    view->root_count = catalog.count;
    catalog.items = NULL;
    catalog.count = 0;
    if (view->root_count > 0) {
        view->decisions = calloc(view->root_count, sizeof(*view->decisions));
        if (view->decisions == NULL) {
            set_error(error, "out of memory");
            goto done;
        }
        view->decision_count = view->root_count;
        for (size_t i = 0; i < view->root_count; i++) {
            if (resolve_root_access(
                    view->roots[i].path, view->roots[i].label, cwd,
                    &config, &policies, &store, &view->decisions[i]) != 0) {
                set_error(error, "out of memory");
                goto done;
            }
        }
    }
    result = 0;

done:
    kt_sqlite_close(store);
    free(directory);
    if (result != 0)
        kt_access_view_free(view);
    kt_configured_policies_free(&policies);
    kt_roots_free(&catalog);
    kt_access_config_free(&config);
    return result;
}

const kt_access_decision_t *kt_access_view_decision(
    const kt_access_view_t *view, const char *root)
{
    char *resolved;
    size_t i;

    if (view == NULL || root == NULL)
        return NULL;
    resolved = kt_resolve_path(root, NULL);
    if (resolved == NULL)
        return NULL;
    for (i = 0; i < view->decision_count; i++) {
        if (strcmp(view->roots[i].path, resolved) == 0) {
            free(resolved);
            return &view->decisions[i];
        }
    }
    free(resolved);
    return NULL;
}

int kt_access_view_allows(const kt_access_view_t *view, const char *path)
{
    char *resolved;
    size_t best = SIZE_MAX;
    size_t best_parts = 0;
    int allowed = 0;

    if (view == NULL || path == NULL)
        return 0;
    resolved = kt_resolve_path(path, NULL);
    if (resolved == NULL)
        return 0;
    for (size_t i = 0; i < view->decision_count; i++) {
        if (!kt_path_is_relative_to(resolved, view->roots[i].path))
            continue;
        size_t parts = path_component_count(view->roots[i].path);
        if (best == SIZE_MAX || parts > best_parts) {
            best = i;
            best_parts = parts;
        }
    }
    if (best != SIZE_MAX)
        allowed = view->decisions[best].policy == KT_ACCESS_ALLOW;
    free(resolved);
    return allowed;
}

int kt_access_view_allowed_roots(const kt_access_view_t *view,
                                 bool include_on_demand, kt_roots_t *out)
{
    memset(out, 0, sizeof(*out));
    if (view == NULL)
        return 0;
    for (size_t i = 0; i < view->root_count &&
                       i < view->decision_count; i++) {
        if (view->decisions[i].policy != KT_ACCESS_ALLOW)
            continue;
        if (!include_on_demand &&
            view->decisions[i].search != KT_SEARCH_DEFAULT)
            continue;
        if (roots_push(out, view->roots[i].label, view->roots[i].path) != 0) {
            kt_roots_free(out);
            return -1;
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Leaf ownership                                                      */
/* ------------------------------------------------------------------ */

int kt_owning_root(const kt_access_config_t *config, const char *path,
                   kt_root_t *out)
{
    kt_roots_t roots;
    char *resolved;
    size_t best = SIZE_MAX;
    size_t best_parts = 0;

    memset(out, 0, sizeof(*out));
    roots = kt_discovered_roots(config, NULL);
    resolved = kt_resolve_path(path, NULL);
    if (resolved == NULL) {
        kt_roots_free(&roots);
        return -1;
    }
    for (size_t i = 0; i < roots.count; i++) {
        if (!kt_path_is_relative_to(resolved, roots.items[i].path))
            continue;
        size_t parts = path_component_count(roots.items[i].path);
        if (best == SIZE_MAX || parts > best_parts) {
            best = i;
            best_parts = parts;
        }
    }
    free(resolved);
    if (best == SIZE_MAX) {
        kt_roots_free(&roots);
        return 0;
    }
    out->label = kt_strdup(roots.items[best].label);
    out->path = kt_strdup(roots.items[best].path);
    kt_roots_free(&roots);
    if (out->label == NULL || out->path == NULL) {
        free(out->label);
        free(out->path);
        out->label = NULL;
        out->path = NULL;
        return -1;
    }
    return 1;
}

int kt_leaf_allowed(const kt_access_config_t *config, const char *path)
{
    kt_root_t owner;
    kt_access_t policy = KT_ACCESS_ASK;
    int found;
    int allowed = 0;

    found = kt_owning_root(config, path, &owner);
    if (found <= 0)
        return 0;
    if (kt_resolve_root_access(owner.path, owner.label, NULL, config, NULL,
                               &policy) == 0)
        allowed = policy == KT_ACCESS_ALLOW;
    free(owner.label);
    free(owner.path);
    return allowed;
}

/* ------------------------------------------------------------------ */
/* Session state                                                       */
/* ------------------------------------------------------------------ */

char *kt_access_session(void)
{
    static const char *const names[] = {
        "KT_SESSION_ID",
        "CODEX_THREAD_ID",
        "OPENCODE_SESSION_ID"
    };

    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        const char *value = getenv(names[i]);
        if (value != NULL && value[0] != '\0')
            return kt_strdup(value);
    }
    return NULL;
}

char *kt_access_state_directory(void)
{
    const char *override = getenv("KT_ACCESS_STATE_DIR");
    const char *state_home;
    char *base = NULL;
    char *joined;

    if (override != NULL)
        return kt_strdup(override[0] != '\0' ? override : ".");
    state_home = getenv("XDG_STATE_HOME");
    if (state_home != NULL) {
        base = kt_strdup(state_home);
    } else {
        char *home = kt_home_directory();
        if (home == NULL)
            return NULL;
        base = kt_path_join(home, ".local/state");
        free(home);
    }
    if (base == NULL)
        return NULL;
    joined = kt_path_join(base, "knowledgetrees");
    free(base);
    return joined;
}

char *kt_access_database(void)
{
    char *directory = kt_access_state_directory();
    char *path;
    int descriptor;

    if (directory == NULL)
        return NULL;
    if (kt_mkdir_p(directory, 0700) != 0) {
        free(directory);
        return NULL;
    }
    path = kt_path_join(directory, "access.sqlite3");
    free(directory);
    if (path == NULL)
        return NULL;
    descriptor = open(path, O_CREAT | O_WRONLY, 0600);
    if (descriptor < 0) {
        free(path);
        return NULL;
    }
    close(descriptor);
    (void)chmod(path, 0600);
    return path;
}

/* ------------------------------------------------------------------ */
/* Requirement errors                                                  */
/* ------------------------------------------------------------------ */

static char *python_repr(const char *value)
{
    kt_strbuf buffer;
    const unsigned char *p = (const unsigned char *)(value != NULL ? value : "");

    memset(&buffer, 0, sizeof(buffer));
    if (kt_strbuf_append_char(&buffer, '\'') != 0)
        goto fail;
    for (; *p != '\0'; p++) {
        char escape[8];
        switch (*p) {
        case '\\':
            if (kt_strbuf_append(&buffer, "\\\\") != 0)
                goto fail;
            break;
        case '\'':
            if (kt_strbuf_append(&buffer, "\\'") != 0)
                goto fail;
            break;
        case '\n':
            if (kt_strbuf_append(&buffer, "\\n") != 0)
                goto fail;
            break;
        case '\r':
            if (kt_strbuf_append(&buffer, "\\r") != 0)
                goto fail;
            break;
        case '\t':
            if (kt_strbuf_append(&buffer, "\\t") != 0)
                goto fail;
            break;
        default:
            if (*p < 0x20 || *p == 0x7F) {
                snprintf(escape, sizeof(escape), "\\x%02x", *p);
                if (kt_strbuf_append(&buffer, escape) != 0)
                    goto fail;
            } else if (kt_strbuf_append_char(&buffer, (char)*p) != 0) {
                goto fail;
            }
            break;
        }
    }
    if (kt_strbuf_append_char(&buffer, '\'') != 0)
        goto fail;
    return kt_strbuf_detach(&buffer);

fail:
    kt_strbuf_free(&buffer);
    return NULL;
}

static int shlex_safe(unsigned char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '@' || c == '%' ||
           c == '+' || c == '=' || c == ':' || c == ',' || c == '.' ||
           c == '/' || c == '-';
}

static char *shlex_quote(const char *value)
{
    kt_strbuf buffer;
    int safe = value != NULL && value[0] != '\0';

    if (value == NULL)
        value = "";
    for (const unsigned char *p = (const unsigned char *)value; *p; p++) {
        if (!shlex_safe(*p)) {
            safe = 0;
            break;
        }
    }
    if (safe)
        return kt_strdup(value);

    memset(&buffer, 0, sizeof(buffer));
    if (kt_strbuf_append_char(&buffer, '\'') != 0)
        goto fail;
    for (const unsigned char *p = (const unsigned char *)value; *p; p++) {
        if (*p == '\'') {
            if (kt_strbuf_append(&buffer, "'\\''") != 0)
                goto fail;
        } else if (kt_strbuf_append_char(&buffer, (char)*p) != 0) {
            goto fail;
        }
    }
    if (kt_strbuf_append_char(&buffer, '\'') != 0)
        goto fail;
    return kt_strbuf_detach(&buffer);

fail:
    kt_strbuf_free(&buffer);
    return NULL;
}

static int require_failure(const char *root, kt_access_t policy,
                           char **error)
{
    char *name;
    int result;

    if (policy == KT_ACCESS_FORCE_PRIVATE)
        return set_error(error, "kt: requested root is unavailable");
    name = kt_root_identity(root, NULL);
    if (name == NULL)
        return set_error(error, "out of memory");
    if (policy == KT_ACCESS_DENY) {
        char *repr = python_repr(name);
        if (repr == NULL) {
            free(name);
            return set_error(error, "out of memory");
        }
        result = set_errorf(error, "kt: root %s is denied", repr);
        free(repr);
    } else {
        char *quoted = shlex_quote(name);
        if (quoted == NULL) {
            free(name);
            return set_error(error, "out of memory");
        }
        result = set_errorf(
            error,
            "kt: root %s requires approval; ask the user with the knowledgetrees.access_request tool if you have it, otherwise have them run: kt access %s allow --scope project --confirm",
            python_repr(name), quoted);
        free(quoted);
    }
    free(name);
    return result;
}

int kt_require_root(const char *root, const char *label, char **error)
{
    kt_access_config_t config;
    kt_roots_t discovered = { NULL, 0 };
    char *resolved = NULL;
    char *chosen = NULL;
    kt_access_decision_t decision;
    int result = -1;

    memset(&decision, 0, sizeof(decision));
    if (kt_access_config_load(&config, error) != 0)
        return -1;
    resolved = kt_resolve_path(root, NULL);
    if (resolved == NULL) {
        set_error(error, "out of memory");
        goto done;
    }
    if (label != NULL) {
        chosen = kt_strdup(label);
    } else {
        discovered = kt_discovered_roots(&config, NULL);
        for (size_t i = 0; i < discovered.count; i++) {
            if (strcmp(discovered.items[i].path, resolved) == 0) {
                chosen = kt_strdup(discovered.items[i].label);
                break;
            }
        }
    }
    if (kt_resolve_root_access_full(resolved, chosen, NULL, &config, NULL,
                                    &decision) != 0) {
        set_error(error, "out of memory");
        goto done;
    }
    if (decision.policy == KT_ACCESS_ALLOW) {
        result = 0;
        goto done;
    }
    result = require_failure(resolved, decision.policy, error);

done:
    kt_access_decision_free(&decision);
    kt_roots_free(&discovered);
    free(chosen);
    free(resolved);
    kt_access_config_free(&config);
    return result;
}

int kt_require_leaf_root(const kt_access_config_t *config, const char *path,
                         kt_root_t *out, char **error)
{
    kt_roots_t discovered;
    char *resolved;
    size_t best = SIZE_MAX;
    size_t best_parts = 0;
    kt_access_decision_t decision;
    int result = -1;

    memset(out, 0, sizeof(*out));
    memset(&decision, 0, sizeof(decision));
    discovered = kt_discovered_roots(config, NULL);
    resolved = kt_resolve_path(path, NULL);
    if (resolved == NULL) {
        kt_roots_free(&discovered);
        return set_error(error, "out of memory");
    }
    for (size_t i = 0; i < discovered.count; i++) {
        if (!kt_path_is_relative_to(resolved, discovered.items[i].path))
            continue;
        size_t parts = path_component_count(discovered.items[i].path);
        if (best == SIZE_MAX || parts > best_parts) {
            best = i;
            best_parts = parts;
        }
    }
    free(resolved);
    if (best == SIZE_MAX) {
        kt_roots_free(&discovered);
        return set_error(error,
                         "kt: leaf is outside configured knowledge roots");
    }
    if (kt_resolve_root_access_full(discovered.items[best].path,
                                    discovered.items[best].label, NULL, config,
                                    NULL, &decision) != 0) {
        kt_roots_free(&discovered);
        return set_error(error, "out of memory");
    }
    if (decision.policy != KT_ACCESS_ALLOW) {
        result = require_failure(discovered.items[best].path,
                                 decision.policy, error);
        goto done;
    }
    out->label = kt_strdup(discovered.items[best].label);
    out->path = kt_strdup(discovered.items[best].path);
    if (out->label == NULL || out->path == NULL) {
        free(out->label);
        free(out->path);
        out->label = NULL;
        out->path = NULL;
        result = set_error(error, "out of memory");
        goto done;
    }
    result = 0;

done:
    kt_access_decision_free(&decision);
    kt_roots_free(&discovered);
    return result;
}

/* ------------------------------------------------------------------ */
/* Registry mutation helpers                                           */
/* ------------------------------------------------------------------ */

static size_t json_object_member_count(const kt_json_t *object)
{
    jm_node *mirror;
    size_t count;

    if (object == NULL)
        return 0;
    mirror = jm_from_json(object);
    if (mirror == NULL)
        return SIZE_MAX;
    count = mirror->count;
    jm_free(mirror);
    return count;
}

static int json_set_root_registration(kt_json_t *roots, const char *name,
                                      const char *path,
                                      const char *access)
{
    kt_json_t *spec = kt_json_object();

    if (spec == NULL)
        return -1;
    if (json_set_string(spec, "path", path) != 0 ||
        json_set_string(spec, "access", access) != 0 ||
        !kt_json_object_set(roots, name, spec)) {
        kt_json_free(spec);
        return -1;
    }
    return 0;
}

static int json_set_project_grant(kt_json_t *grants, const char *root,
                                  const char *decision, bool subdirectories)
{
    if (!subdirectories)
        return json_set_string(grants, root, decision);

    kt_json_t *grant = kt_json_object();
    if (grant == NULL)
        return -1;
    if (json_set_string(grant, "access", decision) != 0 ||
        json_set_bool(grant, "subdirectories", true) != 0 ||
        !kt_json_object_set(grants, root, grant)) {
        kt_json_free(grant);
        return -1;
    }
    return 0;
}

static int available_has(const kt_roots_t *available, const char *label)
{
    return roots_find(available, label) != NULL;
}

static char *root_hash_name(const char *root)
{
    char hex[65];
    char name[24];

    kt_sha256_hex((const uint8_t *)root, strlen(root), hex);
    snprintf(name, sizeof(name), "root-%.12s", hex);
    return kt_strdup(name);
}

static int config_mutated(kt_access_config_t *config, char **error)
{
    if (kt_access_config_rebuild(config, error) != 0)
        return -1;
    return kt_access_config_save(config, error);
}

/* ------------------------------------------------------------------ */
/* Registration and root resolution                                    */
/* ------------------------------------------------------------------ */

static int root_name_reserved(const char *name)
{
    return strcmp(name, "local") == 0 || strcmp(name, "project") == 0 ||
           strcmp(name, "global") == 0;
}

/*
 * rename_registered_root(): move an existing registration key to a new
 * name, carrying the stored policy (access and any other fields) with it.
 * The requested name must be well-formed, unreserved, and unused by any
 * other registered path.
 */
static int rename_registered_root(kt_access_config_t *config,
                                  const char *existing, const char *name,
                                  char **error)
{
    kt_json_t *roots = json_ensure_object(config->json, "roots");
    kt_json_t *spec;
    kt_json_t *copy;
    char *dumped;
    char parse_error[128];

    if (roots == NULL) {
        set_error(error, "out of memory");
        return -1;
    }
    if (!root_name_valid(name) || root_name_reserved(name)) {
        set_error(error,
                  "choose a unique root name using lowercase words and hyphens");
        return -1;
    }
    if (kt_access_config_find_root(config, name) != NULL) {
        set_error(error,
                  "that root name is already registered for a different path");
        return -1;
    }
    spec = kt_json_object_get(roots, existing);
    if (spec == NULL) {
        set_error(error, "the existing root registration is unreadable");
        return -1;
    }
    dumped = kt_json_stringify(spec, false);
    if (dumped == NULL) {
        set_error(error, "out of memory");
        return -1;
    }
    copy = kt_json_parse(dumped, strlen(dumped), parse_error,
                         sizeof(parse_error));
    free(dumped);
    if (copy == NULL) {
        set_error(error, "cannot rename the root registration");
        return -1;
    }
    if (!kt_json_object_set(roots, name, copy)) {
        kt_json_free(copy);
        set_error(error, "out of memory");
        return -1;
    }
    (void)kt_json_object_del(roots, existing);
    return 0;
}

static int register_in_config(kt_access_config_t *config, const char *root,
                              const char *name, char **registered_name,
                              int *created, bool save, char **error)
{
    char *resolved = NULL;
    char *chosen = NULL;
    kt_json_t *roots = NULL;
    int result = -1;

    if (registered_name != NULL)
        *registered_name = NULL;
    if (created != NULL)
        *created = 0;
    if (root == NULL) {
        set_error(error, "register an existing knowledge-root directory");
        goto done;
    }
    resolved = kt_resolve_path(root, NULL);
    if (resolved == NULL) {
        set_error(error, "out of memory");
        goto done;
    }
    for (size_t i = 0; i < config->root_count; i++) {
        if (!config->roots[i].has_path || config->roots[i].path == NULL)
            continue;
        char *candidate = kt_resolve_path(config->roots[i].path, NULL);
        int same = candidate != NULL && strcmp(candidate, resolved) == 0;
        free(candidate);
        if (!same)
            continue;
        /* The path is already registered. Without a new name this is the
         * idempotent no-op; with one, the requested name is adopted so a
         * tree that `kt init` registered under an automatic hash name can
         * gain a usable `NAME:` qualifier. The stored policy moves with
         * the entry; only the name changes. */
        if (name == NULL || strcmp(name, config->roots[i].name) == 0) {
            if (registered_name != NULL)
                *registered_name = kt_strdup(config->roots[i].name);
            result = 0;
            goto done;
        }
        if (rename_registered_root(config, config->roots[i].name, name,
                                   error) != 0)
            goto done;
        if (config_mutated(config, error) != 0)
            goto done;
        if (registered_name != NULL) {
            *registered_name = kt_strdup(name);
            if (*registered_name == NULL) {
                set_error(error, "out of memory");
                goto done;
            }
        }
        result = 0;
        goto done;
    }
    if (!kt_path_is_dir(resolved)) {
        set_error(error, "register an existing knowledge-root directory");
        goto done;
    }
    if (name != NULL)
        chosen = kt_strdup(name);
    else
        chosen = root_hash_name(resolved);
    if (chosen == NULL) {
        set_error(error, "out of memory");
        goto done;
    }
    if (!root_name_valid(chosen) || root_name_reserved(chosen)) {
        set_error(error,
                  "choose a unique root name using lowercase words and hyphens");
        goto done;
    }
    if (kt_access_config_find_root(config, chosen) != NULL) {
        set_error(error,
                  "that root name is already registered for a different path");
        goto done;
    }
    roots = json_ensure_object(config->json, "roots");
    if (roots == NULL ||
        json_set_root_registration(roots, chosen, resolved, "ask") != 0) {
        set_error(error, "out of memory");
        goto done;
    }
    if (kt_access_config_rebuild(config, error) != 0 ||
        (save && kt_access_config_save(config, error) != 0))
        goto done;
    if (created != NULL)
        *created = 1;
    if (registered_name != NULL) {
        *registered_name = kt_strdup(chosen);
        if (*registered_name == NULL) {
            set_error(error, "out of memory");
            goto done;
        }
    }
    result = 0;

done:
    free(chosen);
    free(resolved);
    return result;
}

int kt_register_add_root(kt_access_config_t *config, const char *root,
                         bool save, char **error)
{
    return register_in_config(config, root, NULL, NULL, NULL, save, error);
}

int kt_register_root(const char *root, const char *name,
                     char **registered_name, int *created, char **error)
{
    kt_access_config_t config;
    int result;

    if (kt_access_config_load(&config, error) != 0)
        return -1;
    result = register_in_config(&config, root, name, registered_name, created,
                                true, error);
    kt_access_config_free(&config);
    return result;
}

int kt_resolve_access_root(const kt_access_config_t *config, const char *value,
                           char **root, char **label, kt_roots_t *available,
                           char **error)
{
    char *matched;

    if (root != NULL)
        *root = NULL;
    if (label != NULL)
        *label = NULL;
    if (available != NULL)
        memset(available, 0, sizeof(*available));
    if (config == NULL || value == NULL)
        return set_error(error, "select a discovered root label or an absolute knowledge-root path");
    kt_roots_t aliases = kt_root_aliases(config, NULL);
    if (available != NULL) {
        *available = aliases;
        aliases.items = NULL;
        aliases.count = 0;
    }

    matched = (char *)roots_find(available != NULL ? available : &aliases,
                                 value);
    if (matched != NULL) {
        if (root != NULL) {
            *root = kt_strdup(matched);
            if (*root == NULL) {
                set_error(error, "out of memory");
                goto fail;
            }
        }
        if (label != NULL) {
            *label = kt_strdup(value);
            if (*label == NULL) {
                set_error(error, "out of memory");
                goto fail;
            }
        }
        kt_roots_free(&aliases);
        return 0;
    }
    if (!expanded_absolute(value)) {
        set_error(error,
                  "unknown root label in this registry; check kt roots or supply an absolute knowledge-root path");
        goto fail;
    }
    char *resolved = kt_resolve_path(value, NULL);
    if (resolved == NULL) {
        set_error(error, "out of memory");
        goto fail;
    }
    int known = 0;
    for (size_t i = 0; i < aliases.count; i++) {
        if (strcmp(aliases.items[i].path, resolved) == 0) {
            known = 1;
            break;
        }
    }
    if (!kt_path_is_dir(resolved) && !known) {
        free(resolved);
        set_error(error, "knowledge root does not exist");
        goto fail;
    }
    if (root != NULL)
        *root = kt_strdup(resolved);
    if (label != NULL) {
        *label = NULL;
        for (size_t i = 0; i < aliases.count; i++) {
            if (strcmp(aliases.items[i].path, resolved) == 0) {
                *label = kt_strdup(aliases.items[i].label);
                break;
            }
        }
        if (*label == NULL)
            *label = root_hash_name(resolved);
        if (*label == NULL) {
            free(resolved);
            set_error(error, "out of memory");
            goto fail;
        }
    }
    free(resolved);
    kt_roots_free(&aliases);
    if (root != NULL && *root == NULL) {
        set_error(error, "out of memory");
        return -1;
    }
    return 0;

fail:
    if (root != NULL) {
        free(*root);
        *root = NULL;
    }
    if (label != NULL) {
        free(*label);
        *label = NULL;
    }
    kt_roots_free(&aliases);
    if (available != NULL)
        kt_roots_free(available);
    return -1;
}

/* ------------------------------------------------------------------ */
/* Decisions                                                           */
/* ------------------------------------------------------------------ */

static int session_decision(kt_access_config_t *config, const char *root,
                            const char *decision, const char *project,
                            const char *session, char **error)
{
    char *path = kt_access_database();
    kt_sqlite *database = NULL;
    kt_sqlite_stmt *statement = NULL;
    char digest[65];
    int result = -1;

    (void)config;
    if (path == NULL)
        return set_error(error, "cannot create the kt access database");
    if (session == NULL || session[0] == '\0') {
        free(path);
        return set_error(error,
                         "session scope requires KT_SESSION_ID (or CODEX_THREAD_ID/OPENCODE_SESSION_ID); use the same identifier in the agent environment");
    }
    if (kt_sqlite_open(path, 0, &database) != 0) {
        free(path);
        return set_error(error, "cannot open the kt access database");
    }
    free(path);
    if (kt_sqlite_exec(
            database,
            "CREATE TABLE IF NOT EXISTS grants (session TEXT, project TEXT, root TEXT, access TEXT, touched REAL, PRIMARY KEY(session,project,root))",
            NULL, 0) != KT_SQLITE_OK)
        goto done;
    if (kt_sqlite_prepare(database, "DELETE FROM grants WHERE touched<?",
                          &statement, NULL, 0) != KT_SQLITE_OK)
        goto done;
    if (kt_sqlite_bind_int64(statement, 1,
                             (int64_t)time(NULL) - KT_SESSION_GRANT_TTL) !=
        KT_SQLITE_OK)
        goto done;
    if (kt_sqlite_step(statement) != KT_SQLITE_DONE)
        goto done;
    kt_sqlite_finalize(statement);
    statement = NULL;

    if (strcmp(decision, "reset") == 0) {
        if (kt_sqlite_prepare(
                database,
                "DELETE FROM grants WHERE session=? AND project=? AND root=?",
                &statement, NULL, 0) != KT_SQLITE_OK)
            goto done;
    } else {
        if (kt_sqlite_prepare(
                database,
                "INSERT OR REPLACE INTO grants VALUES (?,?,?,?,?)",
                &statement, NULL, 0) != KT_SQLITE_OK)
            goto done;
    }
    kt_sha256_hex((const uint8_t *)session, strlen(session), digest);
    if (kt_sqlite_bind_text(statement, 1, digest) != KT_SQLITE_OK ||
        kt_sqlite_bind_text(statement, 2, project) != KT_SQLITE_OK ||
        kt_sqlite_bind_text(statement, 3, root) != KT_SQLITE_OK)
        goto done;
    if (strcmp(decision, "reset") != 0) {
        if (kt_sqlite_bind_text(statement, 4, decision) != KT_SQLITE_OK ||
            kt_sqlite_bind_int64(statement, 5, (int64_t)time(NULL)) !=
                KT_SQLITE_OK)
            goto done;
    }
    if (kt_sqlite_step(statement) != KT_SQLITE_DONE)
        goto done;
    result = 0;

done:
    if (statement != NULL)
        kt_sqlite_finalize(statement);
    kt_sqlite_close(database);
    if (result != 0)
        set_error(error, "cannot update the kt access database");
    return result;
}

static int matching_root_names(const kt_access_config_t *config,
                               const char *root, kt_strvec *out)
{
    for (size_t i = 0; i < config->root_count; i++) {
        char *candidate = kt_configured_root(config->roots[i].name,
                                             &config->roots[i], NULL);
        int same = candidate != NULL && strcmp(candidate, root) == 0;
        free(candidate);
        if (same && kt_strvec_push(out, config->roots[i].name) != 0)
            return -1;
    }
    return 0;
}

int kt_apply_access_decision(kt_access_config_t *config, const char *root,
                             const char *label, const kt_roots_t *available,
                             const char *decision, const char *scope,
                             const char *project, bool subdirectories,
                             const char *session, char **error)
{
    char *root_resolved = NULL;
    char *label_value = NULL;
    int result = -1;

    if (config == NULL || config->json == NULL || root == NULL ||
        decision == NULL || scope == NULL || project == NULL)
        return set_error(error, "invalid kt access configuration");
    root_resolved = kt_resolve_path(root, NULL);
    if (root_resolved == NULL)
        return set_error(error, "out of memory");
    if (label != NULL) {
        label_value = kt_strdup(label);
    } else {
        label_value = kt_root_identity(root_resolved, NULL);
    }
    if (label_value == NULL) {
        set_error(error, "out of memory");
        goto done;
    }

    if (strcmp(scope, "session") == 0) {
        result = session_decision(config, root_resolved, decision, project,
                                  session, error);
        goto done;
    }
    if (strcmp(scope, "all") == 0) {
        kt_strvec names = { NULL, 0, 0 };
        kt_json_t *roots = json_ensure_object(config->json, "roots");
        if (roots == NULL || matching_root_names(config, root_resolved,
                                                 &names) != 0) {
            kt_strvec_free(&names);
            set_error(error, "out of memory");
            goto done;
        }
        if (strcmp(decision, "reset") == 0) {
            for (size_t i = 0; i < names.len; i++)
                (void)kt_json_object_del(roots, names.items[i]);
        } else {
            int ok = 1;
            if (names.len == 0) {
                ok = json_set_root_registration(roots, label_value,
                                                root_resolved, decision) == 0;
            } else {
                for (size_t i = 0; i < names.len; i++) {
                    if (json_set_root_registration(roots, names.items[i],
                                                   root_resolved,
                                                   decision) != 0) {
                        ok = 0;
                        break;
                    }
                }
            }
            if (!ok) {
                kt_strvec_free(&names);
                set_error(error, "out of memory");
                goto done;
            }
        }
        kt_strvec_free(&names);
        result = config_mutated(config, error);
        goto done;
    }

    {
        kt_json_t *projects = json_ensure_object(config->json, "projects");
        if (projects == NULL) {
            set_error(error, "out of memory");
            goto done;
        }
        kt_json_t *grants = json_ensure_object(projects, project);
        if (grants == NULL) {
            set_error(error, "out of memory");
            goto done;
        }
        if (strcmp(decision, "reset") == 0) {
            (void)kt_json_object_del(grants, root_resolved);
        } else if (json_set_project_grant(grants, root_resolved, decision,
                                          subdirectories) != 0) {
            set_error(error, "out of memory");
            goto done;
        }
        if (available == NULL || !available_has(available, label_value)) {
            kt_json_t *roots = json_ensure_object(config->json, "roots");
            if (roots == NULL ||
                json_set_root_registration(roots, label_value, root_resolved,
                                           "ask") != 0) {
                set_error(error, "out of memory");
                goto done;
            }
        }
    }
    result = config_mutated(config, error);

done:
    free(label_value);
    free(root_resolved);
    return result;
}

int kt_apply_revocation(kt_access_config_t *config, const char *root,
                        const char *label, const kt_roots_t *available,
                        const char *scope, const char *cwd, bool save,
                        char **effect, char **error)
{
    char *root_resolved = NULL;
    char *cwd_resolved = NULL;
    char *label_value = NULL;
    kt_access_decision_t decision;
    kt_strvec matching = { NULL, 0, 0 };
    kt_json_t *projects;
    char *original_project = NULL;
    const char *chosen_scope = scope != NULL ? scope : "project";
    int result = -1;

    (void)label;
    (void)available;
    if (effect != NULL)
        *effect = NULL;
    memset(&decision, 0, sizeof(decision));
    if (config == NULL || config->json == NULL || root == NULL)
        return set_error(error, "invalid kt access configuration");
    root_resolved = kt_resolve_path(root, NULL);
    cwd_resolved = kt_resolve_path(cwd != NULL ? cwd : ".", NULL);
    label_value = kt_root_identity(root_resolved, NULL);
    if (root_resolved == NULL || cwd_resolved == NULL ||
        label_value == NULL) {
        set_error(error, "out of memory");
        goto done;
    }
    if (kt_resolve_root_access_full(root_resolved, label_value, cwd_resolved,
                                    config, NULL, &decision) != 0) {
        set_error(error, "out of memory");
        goto done;
    }
    if (decision.project != NULL) {
        original_project = kt_strdup(decision.project);
        if (original_project == NULL) {
            set_error(error, "out of memory");
            goto done;
        }
    }
    if (decision.policy == KT_ACCESS_FORCE_PRIVATE) {
        set_error(error, "that root is unavailable");
        goto done;
    }
    {
        char *local = kt_local_root(cwd_resolved);
        int is_local = local != NULL && strcmp(root_resolved, local) == 0;
        free(local);
        if (is_local) {
            set_error(error,
                      "the exact local tree is always readable and cannot be revoked");
            goto done;
        }
    }
    if (decision.source != NULL &&
        strcmp(decision.source, "permissions bypass") == 0) {
        set_error(error,
                  "the permissions bypass is on; only `kt permissions --reset --confirm` turns it off");
        goto done;
    }
    if (decision.source != NULL &&
        strcmp(decision.source, "session grant") == 0) {
        set_error(error,
                  "this is a session grant; it expires on its own, or reset it with the same session id: kt access ROOT reset --scope session --confirm");
        goto done;
    }
    if (decision.source != NULL &&
        strncmp(decision.source, "actor grant (", 13) == 0) {
        set_error(error,
                  "this is actor authority; reset it with kt actor NAME reset --confirm");
        goto done;
    }
    if (matching_root_names(config, root_resolved, &matching) != 0) {
        set_error(error, "out of memory");
        goto done;
    }
    projects = json_ensure_object(config->json, "projects");
    if (projects == NULL) {
        set_error(error, "out of memory");
        goto done;
    }

    if (strcmp(chosen_scope, "all") == 0) {
        for (size_t i = 0; i < config->project_count; i++) {
            kt_json_t *grants = kt_json_object_get(
                projects, config->projects[i].project);
            if (grants == NULL || kt_json_type(grants) != KT_JSON_OBJECT)
                continue;
            (void)kt_json_object_del(grants, root_resolved);
            size_t remaining = json_object_member_count(grants);
            if (remaining == 0)
                (void)kt_json_object_del(projects,
                                         config->projects[i].project);
        }
        kt_json_t *roots = json_ensure_object(config->json, "roots");
        if (roots == NULL) {
            set_error(error, "out of memory");
            goto done;
        }
        if (kt_path_definitely_missing(root_resolved)) {
            for (size_t i = 0; i < matching.len; i++)
                (void)kt_json_object_del(roots, matching.items[i]);
            if (save && kt_access_config_save(config, error) != 0)
                goto done;
            if (effect != NULL)
                *effect = kt_strdup(
                    "Removed the registration of a root whose tree no longer exists, and every grant for it.");
            result = 0;
            goto done;
        }
        if (matching.len == 0) {
            if (json_set_root_registration(roots, label_value, root_resolved,
                                           "ask") != 0) {
                set_error(error, "out of memory");
                goto done;
            }
        } else {
            for (size_t i = 0; i < matching.len; i++) {
                if (json_set_root_registration(roots, matching.items[i],
                                               root_resolved, "ask") != 0) {
                    set_error(error, "out of memory");
                    goto done;
                }
            }
        }
        if (save && kt_access_config_save(config, error) != 0)
            goto done;
        if (effect != NULL)
            *effect = kt_strdup(
                "Access to that root now requires approval again, in every project.");
        result = 0;
        goto done;
    }

    if (decision.policy != KT_ACCESS_ALLOW) {
        if (effect != NULL)
            *effect = kt_strdup(
                "That root is not currently readable from here; nothing to revoke.");
        result = 0;
        goto done;
    }
    if (decision.project != NULL) {
        kt_json_t *grants = kt_json_object_get(projects, decision.project);
        if (grants != NULL && kt_json_type(grants) == KT_JSON_OBJECT) {
            (void)kt_json_object_del(grants, root_resolved);
            if (json_object_member_count(grants) == 0)
                (void)kt_json_object_del(projects, decision.project);
        }
    }
    /* Recompute after the edit so a still-global allow becomes a local ask. */
    if (kt_access_config_rebuild(config, error) != 0)
        goto done;
    kt_access_decision_free(&decision);
    memset(&decision, 0, sizeof(decision));
    {
        kt_access_t policy = KT_ACCESS_ASK;
        if (kt_resolve_root_access(root_resolved, label_value, cwd_resolved,
                                   config, NULL, &policy) != 0) {
            set_error(error, "out of memory");
            goto done;
        }
        if (policy == KT_ACCESS_ALLOW) {
            projects = json_ensure_object(config->json, "projects");
            if (projects == NULL) {
                set_error(error, "out of memory");
                goto done;
            }
            kt_json_t *grants = json_ensure_object(projects, cwd_resolved);
            if (grants == NULL ||
                json_set_string(grants, root_resolved, "ask") != 0) {
                set_error(error, "out of memory");
                goto done;
            }
        }
    }
    if (save && kt_access_config_save(config, error) != 0)
        goto done;
    if (effect != NULL) {
        kt_strbuf buffer;
        memset(&buffer, 0, sizeof(buffer));
        if (kt_strbuf_append(
                &buffer,
                "Access to that root now requires approval again in this project") != 0)
            goto effect_fail;
        if (original_project != NULL) {
            if (kt_strbuf_appendf(&buffer, " (the grant was made for %s",
                                  original_project) != 0)
                goto effect_fail;
            if (!path_components_equal(original_project, cwd_resolved) &&
                kt_strbuf_append(&buffer, " and its subdirectories") != 0)
                goto effect_fail;
            if (kt_strbuf_append(&buffer, ").") != 0)
                goto effect_fail;
        } else if (kt_strbuf_append_char(&buffer, '.') != 0) {
            goto effect_fail;
        }
        *effect = kt_strbuf_detach(&buffer);
    }
    result = 0;
    goto done;

effect_fail:
    set_error(error, "out of memory");
    if (effect != NULL) {
        free(*effect);
        *effect = NULL;
    }

done:
    kt_access_decision_free(&decision);
    kt_strvec_free(&matching);
    free(original_project);
    free(label_value);
    free(cwd_resolved);
    free(root_resolved);
    return result;
}

/* ------------------------------------------------------------------ */
/* Stale approval pruning                                              */
/* ------------------------------------------------------------------ */

void kt_pruned_grants_free(kt_pruned_grants_t *pruned)
{
    size_t i;

    if (pruned == NULL)
        return;
    for (i = 0; i < pruned->count; i++) {
        free(pruned->items[i].name);
        free(pruned->items[i].root);
    }
    free(pruned->items);
    pruned->items = NULL;
    pruned->count = 0;
}

static int pruned_push(kt_pruned_grants_t *pruned, const char *name,
                       const char *root)
{
    kt_pruned_grant_t *grown;
    kt_pruned_grant_t *item;

    grown = realloc(pruned->items,
                    (pruned->count + 1) * sizeof(*pruned->items));
    if (grown == NULL)
        return -1;
    pruned->items = grown;
    item = &pruned->items[pruned->count];
    item->name = kt_strdup(name);
    item->root = root != NULL ? kt_strdup(root) : NULL;
    if (item->name == NULL || (root != NULL && item->root == NULL)) {
        free(item->name);
        free(item->root);
        return -1;
    }
    pruned->count++;
    return 0;
}

int kt_prune_stale_grants(kt_pruned_grants_t *out, char **error)
{
    kt_access_config_t config;
    kt_json_t *roots;
    kt_json_t *projects;
    int result = -1;

    memset(out, 0, sizeof(*out));
    if (kt_access_config_load(&config, error) != 0)
        return -1;
    roots = json_ensure_object(config.json, "roots");
    projects = json_ensure_object(config.json, "projects");
    if (roots == NULL || projects == NULL) {
        set_error(error, "out of memory");
        goto done;
    }

    for (size_t i = 0; i < config.root_count; i++) {
        const kt_config_root_t *spec = &config.roots[i];
        const char *name = spec->name;
        int disposable;
        char *path;

        if (strcmp(name, "local") == 0 || strcmp(name, "project") == 0 ||
            strcmp(name, "global") == 0)
            continue;
        disposable = spec->access == KT_ACCESS_ALLOW ||
                     (spec->access == KT_ACCESS_ASK && auto_root_name(name));
        if (!disposable)
            continue;
        path = kt_configured_root(name, spec, NULL);
        if (path == NULL) {
            set_error(error, "out of memory");
            goto done;
        }
        if (kt_path_definitely_missing(path)) {
            if (pruned_push(out, name, NULL) != 0) {
                free(path);
                set_error(error, "out of memory");
                goto done;
            }
            (void)kt_json_object_del(roots, name);
        }
        free(path);
    }

    for (size_t i = 0; i < config.project_count; i++) {
        const kt_project_t *project = &config.projects[i];
        if (kt_path_definitely_missing(project->project)) {
            if (pruned_push(out, project->project, NULL) != 0) {
                set_error(error, "out of memory");
                goto done;
            }
            (void)kt_json_object_del(projects, project->project);
            continue;
        }
        kt_json_t *grants = kt_json_object_get(projects, project->project);
        if (grants == NULL || kt_json_type(grants) != KT_JSON_OBJECT)
            continue;
        for (size_t j = 0; j < project->count; j++) {
            const char *root = project->grants[j].root;
            if (!kt_path_definitely_missing(root))
                continue;
            if (pruned_push(out, project->project, root) != 0) {
                set_error(error, "out of memory");
                goto done;
            }
            (void)kt_json_object_del(grants, root);
        }
        if (json_object_member_count(grants) == 0)
            (void)kt_json_object_del(projects, project->project);
    }

    if (out->count > 0) {
        if (kt_access_config_save(&config, error) != 0) {
            kt_pruned_grants_free(out);
            if (error != NULL) {
                free(*error);
                *error = NULL;
            }
            result = 0;
            goto done;
        }
        fprintf(stderr,
                "kt: removed %zu stale access approval(s) for trees that no longer exist "
                "(approvals are tied to a path and must not carry over to a recreated tree)\n",
                out->count);
    }
    result = 0;

done:
    (void)kt_access_config_rebuild(&config, NULL);
    kt_access_config_free(&config);
    if (result != 0)
        kt_pruned_grants_free(out);
    return result;
}

/* ------------------------------------------------------------------ */
/* Actor authority                                                     */
/* ------------------------------------------------------------------ */

static kt_json_t *actor_roots_object(const kt_json_t *policy)
{
    const kt_json_t *roots;

    if (policy == NULL || kt_json_type(policy) != KT_JSON_OBJECT)
        return kt_json_object();
    roots = kt_json_object_get(policy, "roots");
    if (roots == NULL || kt_json_type(roots) != KT_JSON_OBJECT)
        return kt_json_object();
    return json_clone(roots);
}

int kt_actor_apply(kt_access_config_t *config, const char *name,
                   const char *decision, const char *root, char **error)
{
    char *resolved = NULL;
    char *label = NULL;
    kt_roots_t available = { NULL, 0 };
    kt_json_t *actors;
    kt_json_t *existing;
    int result = -1;

    if (!actor_name_valid(name))
        return set_error(error, "invalid knowledge actor identity");
    if (config == NULL || config->json == NULL)
        return set_error(error, "invalid kt access configuration");
    if (decision == NULL)
        return 0;
    if (root != NULL) {
        if (kt_resolve_access_root(config, root, &resolved, &label,
                                   &available, error) != 0)
            goto done;
    }
    actors = json_ensure_object(config->json, "actors");
    if (actors == NULL) {
        set_error(error, "out of memory");
        goto done;
    }
    existing = kt_json_object_get(actors, name);

    if (resolved != NULL) {
        int existing_is_string =
            existing != NULL && kt_json_type(existing) == KT_JSON_STRING;
        kt_json_t *roots = actor_roots_object(existing);
        kt_json_t *object = kt_json_object();
        int ok = roots != NULL && object != NULL;

        if (!ok) {
            kt_json_free(roots);
            kt_json_free(object);
            set_error(error, "out of memory");
            goto done;
        }
        if (existing_is_string) {
            if (json_set_string(object, "default",
                                kt_json_as_string(existing)) != 0 ||
                !kt_json_object_set(object, "roots", roots)) {
                ok = 0;
            } else {
                roots = NULL;
            }
        } else {
            if (!kt_json_object_set(object, "roots", roots)) {
                ok = 0;
            } else {
                roots = NULL;
                if (existing != NULL &&
                    kt_json_type(existing) == KT_JSON_OBJECT) {
                    const kt_json_t *value =
                        kt_json_object_get(existing, "default");
                    if (value != NULL &&
                        kt_json_type(value) != KT_JSON_NULL) {
                        kt_json_t *copy = json_clone(value);
                        if (copy == NULL ||
                            !kt_json_object_set(object, "default", copy)) {
                            kt_json_free(copy);
                            ok = 0;
                        }
                    }
                }
            }
        }
        kt_json_free(roots);
        if (!ok) {
            kt_json_free(object);
            set_error(error, "out of memory");
            goto done;
        }
        kt_json_t *root_map = kt_json_object_get(object, "roots");
        if (strcmp(decision, "reset") == 0) {
            (void)kt_json_object_del(root_map, resolved);
        } else if (json_set_string(root_map, resolved, decision) != 0) {
            kt_json_free(object);
            set_error(error, "out of memory");
            goto done;
        }
        size_t remaining = json_object_member_count(root_map);
        const kt_json_t *default_value =
            kt_json_object_get(object, "default");
        if (remaining == 0 && default_value == NULL) {
            (void)kt_json_object_del(actors, name);
        } else if (remaining == 0) {
            kt_json_t *copy = json_clone(default_value);
            if (copy == NULL ||
                !kt_json_object_set(actors, name, copy)) {
                kt_json_free(copy);
                kt_json_free(object);
                set_error(error, "out of memory");
                goto done;
            }
        } else if (!kt_json_object_set(actors, name, object)) {
            kt_json_free(object);
            set_error(error, "out of memory");
            goto done;
        } else {
            object = NULL;
        }
        kt_json_free(object);
    } else if (strcmp(decision, "reset") == 0) {
        (void)kt_json_object_del(actors, name);
    } else {
        const kt_json_t *roots = existing != NULL &&
                                         kt_json_type(existing) ==
                                             KT_JSON_OBJECT
                                     ? kt_json_object_get(existing, "roots")
                                     : NULL;
        int has_roots = roots != NULL &&
                        kt_json_type(roots) == KT_JSON_OBJECT &&
                        json_object_member_count(roots) > 0;
        if (has_roots) {
            kt_json_t *object = kt_json_object();
            kt_json_t *copy = json_clone(roots);
            if (object == NULL || copy == NULL) {
                kt_json_free(object);
                kt_json_free(copy);
                set_error(error, "out of memory");
                goto done;
            }
            if (json_set_string(object, "default", decision) != 0 ||
                !kt_json_object_set(object, "roots", copy)) {
                kt_json_free(copy);
                kt_json_free(object);
                set_error(error, "out of memory");
                goto done;
            }
            copy = NULL;
            if (!kt_json_object_set(actors, name, object)) {
                kt_json_free(object);
                set_error(error, "out of memory");
                goto done;
            }
        } else if (json_set_string(actors, name, decision) != 0) {
            set_error(error, "out of memory");
            goto done;
        }
    }
    result = config_mutated(config, error);

done:
    kt_roots_free(&available);
    free(resolved);
    free(label);
    return result;
}
