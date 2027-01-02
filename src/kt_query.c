/* kt_query.c - in-process read commands for kt and kt-mcp. */

#include "kt_query.h"
#include "kt_tool_reference.h"

#include <ctype.h>
#include <errno.h>
#include <regex.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "kt_json.h"
#include "kt_leaf.h"

/* ------------------------------------------------------------------ */
/* Diagnostics and small helpers                                       */
/* ------------------------------------------------------------------ */

static int query_error(char **error, const char *format, ...)
{
    va_list arguments;
    char *message;
    int length;

    if (error == NULL)
        return -1;
    va_start(arguments, format);
    length = vsnprintf(NULL, 0, format, arguments);
    va_end(arguments);
    if (length < 0)
        return -1;
    message = malloc((size_t)length + 1);
    if (message == NULL)
        return -1;
    va_start(arguments, format);
    vsnprintf(message, (size_t)length + 1, format, arguments);
    va_end(arguments);
    free(*error);
    *error = message;
    return -1;
}

#define KT_ERROR_RESULT(error, ...) \
    (query_error((error), __VA_ARGS__), KT_QUERY_ERROR)

static int has_nonspace(const char *text)
{
    const unsigned char *cursor = (const unsigned char *)text;

    if (text == NULL)
        return 0;
    while (*cursor != '\0') {
        if (!isspace(*cursor))
            return 1;
        cursor++;
    }
    return 0;
}

static void append_stdout(kt_strbuf *out, const char *text)
{
    size_t length;

    if (out == NULL || text == NULL || text[0] == '\0')
        return;
    (void)kt_strbuf_append(out, text);
    length = strlen(text);
    if (text[length - 1] != '\n')
        (void)kt_strbuf_append_char(out, '\n');
}

static size_t path_component_count(const char *path)
{
    size_t count = 0;
    int inside = 0;

    for (; path != NULL && *path != '\0'; path++) {
        if (*path == '/') {
            inside = 0;
        } else if (!inside) {
            inside = 1;
            count++;
        }
    }
    return count;
}

static char *path_relative(const char *path, const char *root)
{
    size_t root_length;

    if (path == NULL || root == NULL ||
            !kt_path_is_relative_to(path, root))
        return NULL;
    root_length = strlen(root);
    while (root_length > 1 && root[root_length - 1] == '/')
        root_length--;
    while (path[root_length] == '/')
        root_length++;
    return kt_strdup(path + root_length);
}

static char *join_vector(const kt_strvec *items, const char *separator)
{
    kt_strbuf buffer = KT_STRBUF_INIT;
    size_t index;

    if (items == NULL)
        return kt_strdup("");
    for (index = 0; index < items->len; index++) {
        if (index > 0 && kt_strbuf_append(&buffer, separator) != 0)
            goto fail;
        if (kt_strbuf_append(&buffer, items->items[index]) != 0)
            goto fail;
    }
    return kt_strbuf_detach(&buffer);

fail:
    kt_strbuf_free(&buffer);
    return NULL;
}

static int vector_contains(const kt_strvec *items, const char *value)
{
    size_t index;

    for (index = 0; index < items->len; index++) {
        if (strcmp(items->items[index], value) == 0)
            return 1;
    }
    return 0;
}

static int vectors_equal(const kt_strvec *first, const kt_strvec *second)
{
    size_t index;

    if (first->len != second->len)
        return 0;
    for (index = 0; index < first->len; index++) {
        if (strcmp(first->items[index], second->items[index]) != 0)
            return 0;
    }
    return 1;
}

static void strip_trailing_newlines(char *text)
{
    size_t length = strlen(text);

    while (length > 0 && text[length - 1] == '\n')
        text[--length] = '\0';
}

/* ------------------------------------------------------------------ */
/* Tokenization                                                        */
/* ------------------------------------------------------------------ */

static int token_is_word(unsigned char value)
{
    return (value >= 'a' && value <= 'z') ||
           (value >= 'A' && value <= 'Z') ||
           (value >= '0' && value <= '9') || value >= 0x80;
}

static void lowercase_bytes(char *text)
{
    size_t index;

    for (index = 0; text[index] != '\0'; index++) {
        unsigned char value = (unsigned char)text[index];
        if (value >= 'A' && value <= 'Z')
            text[index] = (char)(value - 'A' + 'a');
    }
}

/* words(): unique lowercase tokens, split at every non-word byte. */
static int words_from_text(const char *text, kt_strvec *out)
{
    const unsigned char *cursor = (const unsigned char *)text;

    memset(out, 0, sizeof(*out));
    while (*cursor != '\0') {
        size_t start;
        char *token;

        if (!token_is_word(*cursor)) {
            cursor++;
            continue;
        }
        start = (size_t)(cursor - (const unsigned char *)text);
        while (token_is_word(*cursor))
            cursor++;
        token = kt_strndup(text + start,
                           (size_t)(cursor - (const unsigned char *)text) -
                           start);
        if (token == NULL)
            goto fail;
        lowercase_bytes(token);
        if (!vector_contains(out, token)) {
            if (kt_strvec_push_owned(out, token) != 0)
                goto fail;
        } else {
            free(token);
        }
    }
    return 0;

fail:
    kt_strvec_free(out);
    return -1;
}

/*
 * Question components: a word with internal single hyphens, or a standalone
 * underscore.  This mirrors re.findall(r"[^\W_]+(?:-[^\W_]+)*|_", ...).
 */
static int components_from_text(const char *text, kt_strvec *out)
{
    const unsigned char *cursor = (const unsigned char *)text;

    memset(out, 0, sizeof(*out));
    while (*cursor != '\0') {
        size_t start;
        char *token;

        if (*cursor == '_') {
            if (kt_strvec_push(out, "_") != 0)
                goto fail;
            cursor++;
            continue;
        }
        if (!token_is_word(*cursor)) {
            cursor++;
            continue;
        }
        start = (size_t)(cursor - (const unsigned char *)text);
        while (token_is_word(*cursor))
            cursor++;
        while (*cursor == '-' && token_is_word(cursor[1])) {
            cursor++;
            while (token_is_word(*cursor))
                cursor++;
        }
        token = kt_strndup(text + start,
                           (size_t)(cursor - (const unsigned char *)text) -
                           start);
        if (token == NULL)
            goto fail;
        lowercase_bytes(token);
        if (kt_strvec_push_owned(out, token) != 0)
            goto fail;
    }
    return 0;

fail:
    kt_strvec_free(out);
    return -1;
}

/* ------------------------------------------------------------------ */
/* Stop words                                                          */
/* ------------------------------------------------------------------ */

static const char *const grammatical_words[] = {
    "a", "an", "the", "to", "is", "are", "of", "for", "in", "on", "at",
    "with", "how", "what", "where", "when", "why", "who", "which", "does",
    "do", "can", "should", "i", "we", "my", "our", "this", "that", "it",
    "be", "as", "and", "or"
};

static const char *const dictionary_stopwords[] = {
    /* dictionary extra beyond the grammatical set */
    "about", "above", "across", "after", "against", "along", "also", "among",
    "around", "before", "behind", "below", "beneath", "beside", "besides",
    "between", "beyond", "both", "by", "concerning", "considering", "despite",
    "down", "during", "each", "either", "every", "except", "following", "from",
    "here", "inside", "into", "like", "near", "neither", "off", "onto",
    "opposite", "outside", "over", "past", "per", "regarding", "round",
    "since", "than", "then", "there", "throughout", "through", "toward",
    "towards", "under", "underneath", "unlike", "until", "upon", "versus",
    "via", "within", "without",
    "adopted", "aggregate", "approach", "arguments", "ask", "attempt",
    "begin", "behave", "brought", "call", "chosen", "cleanup", "come",
    "correctly", "current", "currently", "deep", "deferred", "deliver",
    "empty", "encoded", "end", "entire", "establish", "example", "follow",
    "handled", "have", "incomplete", "intended", "look", "made", "managed",
    "missing", "new", "next", "operate", "options", "output", "preferred",
    "preparation", "preserve", "progress", "progressing", "qualified",
    "released", "remain", "request", "requests", "response", "retain",
    "retained", "reusable", "running", "safely", "selected", "separate",
    "sequence", "shared", "size", "sizes", "start", "step", "structured",
    "switching", "task", "tasks", "tracked", "turn", "turns", "use",
    "visible", "work", "wrong",
    "directory", "directories", "file", "files", "folder", "folders",
    "knowledge", "knowledge-tree", "knowledgetree", "knowledgetrees", "leaf",
    "leaves", "root", "roots", "tree", "trees"
};

static int in_string_list(const char *const *list, size_t count,
                          const char *word)
{
    size_t index;

    for (index = 0; index < count; index++) {
        if (strcmp(list[index], word) == 0)
            return 1;
    }
    return 0;
}

static int is_grammatical(const char *word)
{
    return in_string_list(grammatical_words,
                          sizeof(grammatical_words) /
                              sizeof(grammatical_words[0]),
                          word);
}

static int is_dictionary_stopword(const char *word)
{
    return is_grammatical(word) ||
           in_string_list(dictionary_stopwords,
                          sizeof(dictionary_stopwords) /
                              sizeof(dictionary_stopwords[0]),
                          word);
}

/* ------------------------------------------------------------------ */
/* Query session                                                       */
/* ------------------------------------------------------------------ */

typedef struct {
    const kt_query_options_t *options;
    kt_cache_t *cache;
    int owns_cache;
    const char *cwd;
    int pretty;
    int lean;
    const kt_access_view_t *view;
    char *authorized_selector;
    kt_access_config_t config;
    int config_loaded;
    kt_roots_t aliases;
    int aliases_loaded;
    kt_roots_t discovered;
    int discovered_loaded;
} kt_query_session;

static int session_config(kt_query_session *session, char **error);
static int session_aliases(kt_query_session *session, char **error);
static int session_discovered(kt_query_session *session, char **error);
static int select_leaf_roots(kt_query_session *session, int local, int global,
                             const char *root_value, kt_roots_t *out,
                             char **error);

static int roots_append(kt_roots_t *roots, const char *label,
                        const char *path)
{
    kt_root_t *grown;
    char *label_copy;
    char *path_copy;

    grown = realloc(roots->items, (roots->count + 1) * sizeof(*grown));
    if (grown == NULL)
        return -1;
    roots->items = grown;
    label_copy = kt_strdup(label != NULL ? label : "");
    path_copy = kt_strdup(path);
    if (label_copy == NULL || path_copy == NULL) {
        free(label_copy);
        free(path_copy);
        return -1;
    }
    roots->items[roots->count].label = label_copy;
    roots->items[roots->count].path = path_copy;
    roots->count++;
    return 0;
}

static int session_begin(kt_query_session *session,
                         const kt_query_options_t *options, char **error)
{
    static const kt_query_options_t defaults;

    memset(session, 0, sizeof(*session));
    session->options = options != NULL ? options : &defaults;
    session->cwd = session->options->cwd;
    session->pretty = session->options->pretty;
    session->lean = session->options->lean;
    session->cache = session->options->cache;
    if (session->cache == NULL) {
        session->cache = kt_cache_create(false);
        if (session->cache == NULL)
            return query_error(error, "kt: out of memory");
        session->owns_cache = 1;
    }
    if (kt_cache_access_view(session->cache, session->cwd, &session->view,
                             error) != 0) {
        if (session->owns_cache)
            kt_cache_free(session->cache);
        memset(session, 0, sizeof(*session));
        return -1;
    }
    return 0;
}

static void session_end(kt_query_session *session)
{
    if (session == NULL)
        return;
    if (session->aliases_loaded)
        kt_roots_free(&session->aliases);
    if (session->discovered_loaded)
        kt_roots_free(&session->discovered);
    if (session->config_loaded)
        kt_access_config_free(&session->config);
    free(session->authorized_selector);
    if (session->owns_cache)
        kt_cache_free(session->cache);
    memset(session, 0, sizeof(*session));
}

static int session_config(kt_query_session *session, char **error)
{
    if (session->config_loaded)
        return 0;
    if (kt_access_config_load(&session->config, error) != 0)
        return -1;
    session->config_loaded = 1;
    return 0;
}

static int session_aliases(kt_query_session *session, char **error)
{
    if (session->aliases_loaded)
        return 0;
    if (session_config(session, error) != 0)
        return -1;
    session->aliases = kt_root_aliases(&session->config, session->cwd);
    session->aliases_loaded = 1;
    if (session->aliases.count > 0 && session->aliases.items == NULL)
        return query_error(error, "kt: out of memory");
    return 0;
}

static int session_discovered(kt_query_session *session, char **error)
{
    if (session->discovered_loaded)
        return 0;
    if (session_config(session, error) != 0)
        return -1;
    session->discovered = kt_discovered_roots(&session->config, session->cwd);
    session->discovered_loaded = 1;
    if (session->discovered.count > 0 && session->discovered.items == NULL)
        return query_error(error, "kt: out of memory");
    return 0;
}

static int session_allowed_roots(kt_query_session *session, kt_roots_t *out,
                                 char **error)
{
    if (kt_access_view_allowed_roots(session->view, 0, out) != 0)
        return query_error(error, "kt: out of memory");
    return 0;
}

/*
 * Deepest discovered root owning path.  Returns 1 (found, output owns its
 * strings), 0 (outside every root) and -1 (allocation failure).
 */
static int session_owning_root(kt_query_session *session, const char *path,
                               kt_root_t *out, char **error)
{
    char *resolved;
    size_t best = SIZE_MAX;
    size_t best_parts = 0;
    size_t index;

    memset(out, 0, sizeof(*out));
    if (session_discovered(session, error) != 0)
        return -1;
    resolved = kt_resolve_path(path, NULL);
    if (resolved == NULL)
        return query_error(error, "kt: out of memory");
    for (index = 0; index < session->discovered.count; index++) {
        size_t parts;
        const char *root = session->discovered.items[index].path;
        if (!kt_path_is_relative_to(resolved, root))
            continue;
        parts = path_component_count(root);
        if (best == SIZE_MAX || parts > best_parts) {
            best = index;
            best_parts = parts;
        }
    }
    free(resolved);
    if (best == SIZE_MAX)
        return 0;
    out->label = kt_strdup(session->discovered.items[best].label);
    out->path = kt_strdup(session->discovered.items[best].path);
    if (out->label == NULL || out->path == NULL) {
        free(out->label);
        free(out->path);
        memset(out, 0, sizeof(*out));
        query_error(error, "kt: out of memory");
        return -1;
    }
    return 1;
}

static int session_root_policy(kt_query_session *session, const char *root,
                               const char *label, kt_access_t *policy,
                               char **error)
{
    char *resolved;
    size_t index;

    resolved = kt_resolve_path(root, session->cwd);
    if (resolved == NULL)
        return query_error(error, "kt: out of memory");
    if (session->view != NULL) {
        for (index = 0; index < session->view->decision_count; index++) {
            if (strcmp(session->view->roots[index].path, resolved) == 0) {
                *policy = session->view->decisions[index].policy;
                free(resolved);
                return 0;
            }
        }
    }
    if (session_config(session, error) != 0) {
        free(resolved);
        return -1;
    }
    if (kt_resolve_root_access(resolved, label, session->cwd, &session->config,
                               NULL, policy) != 0) {
        free(resolved);
        return query_error(error, "kt: out of memory");
    }
    free(resolved);
    return 0;
}

static char *shell_quote(const char *value)
{
    kt_strbuf buffer = KT_STRBUF_INIT;
    const char *cursor;
    int safe = 1;

    if (value == NULL || value[0] == '\0')
        return kt_strdup("''");
    for (cursor = value; *cursor != '\0'; cursor++) {
        unsigned char character = (unsigned char)*cursor;
        if (!(isalnum(character) || strchr("_@%+=:,./-", character) != NULL)) {
            safe = 0;
            break;
        }
    }
    if (safe)
        return kt_strdup(value);
    if (kt_strbuf_append_char(&buffer, '\'') != 0)
        goto fail;
    for (cursor = value; *cursor != '\0'; cursor++) {
        if (*cursor == '\'') {
            if (kt_strbuf_append(&buffer, "'\\''") != 0)
                goto fail;
        } else if (kt_strbuf_append_char(&buffer, *cursor) != 0) {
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

/* Returns 0 allowed, KT_QUERY_ACCESS refused, -1 allocation failure. */
static int session_require_root(kt_query_session *session, const char *root,
                                const char *label, char **error)
{
    char *resolved;
    char *identity;
    char *quoted;
    kt_access_t policy = KT_ACCESS_ASK;
    int status;

    if (session_root_policy(session, root, label, &policy, error) != 0)
        return -1;
    if (policy == KT_ACCESS_ALLOW)
        return 0;
    resolved = kt_resolve_path(root, session->cwd);
    if (resolved == NULL)
        return query_error(error, "kt: out of memory");
    identity = kt_root_identity(resolved, session->cwd);
    if (identity == NULL) {
        free(resolved);
        return query_error(error, "kt: out of memory");
    }
    if (policy == KT_ACCESS_FORCE_PRIVATE) {
        query_error(error, "kt: requested root is unavailable");
        status = KT_QUERY_ACCESS;
    } else if (policy == KT_ACCESS_DENY) {
        query_error(error, "kt: root '%s' is denied", identity);
        status = KT_QUERY_ACCESS;
    } else {
        quoted = shell_quote(identity);
        if (quoted == NULL) {
            status = query_error(error, "kt: out of memory");
        } else {
            query_error(error,
                        "kt: root '%s' requires approval; ask the user with the "
                        "knowledgetrees.access_request tool if you have it, "
                        "otherwise ask the user to authorize the agent identity for %s",
                        identity, quoted);
            free(quoted);
            status = KT_QUERY_ACCESS;
        }
    }
    free(identity);
    free(resolved);
    return status;
}

static int session_allows_canonical(kt_query_session *session,
                                    const char *path)
{
    size_t best = SIZE_MAX;
    size_t best_parts = 0;
    size_t index;

    if (session->view == NULL)
        return 0;
    for (index = 0; index < session->view->decision_count; index++) {
        const char *root = session->view->roots[index].path;
        size_t parts;
        if (!kt_path_is_relative_to(path, root))
            continue;
        parts = path_component_count(root);
        if (best == SIZE_MAX || parts > best_parts) {
            best = index;
            best_parts = parts;
        }
    }
    if (best != SIZE_MAX)
        return session->view->decisions[best].policy == KT_ACCESS_ALLOW;
    /* An explicitly authorized directory may not be in the discovery
     * catalog. Never override a catalog decision, including nested denials. */
    return session->authorized_selector != NULL &&
           kt_path_is_relative_to(path, session->authorized_selector);
}

static int session_allows(kt_query_session *session, const char *path)
{
    char *resolved;
    int allowed;

    if (session->view == NULL)
        return 0;
    resolved = kt_resolve_path(path, NULL);
    if (resolved == NULL)
        return 0;
    allowed = session_allows_canonical(session, resolved);
    free(resolved);
    return allowed;
}

/* ------------------------------------------------------------------ */
/* Address resolution and inline rendering                             */
/* ------------------------------------------------------------------ */

static int ends_with_md(const char *value)
{
    size_t length = strlen(value);
    return length > 3 && strcmp(value + length - 3, ".md") == 0;
}

static int value_is_absolute(const char *value)
{
    return value[0] == '/' || value[0] == '~';
}

typedef struct {
    kt_query_session *session;
} kt_resolver_context;

static int session_inline_owner(kt_query_session *session, const char *path,
                                kt_root_t *out, char **error)
{
    int found;
    kt_roots_t orientations;
    size_t best = SIZE_MAX;
    size_t best_parts = 0;
    size_t index;

    found = session_owning_root(session, path, out, error);
    if (found < 0)
        return -1;
    if (found == 1) {
        int status = session_require_root(session, out->path, out->label,
                                          error);
        if (status != 0) {
            free(out->label);
            free(out->path);
            memset(out, 0, sizeof(*out));
            return -1;
        }
        return 0;
    }
    if (session_config(session, error) != 0)
        return -1;
    orientations = kt_ancestor_orientation_roots(&session->config,
                                                 session->cwd);
    {
        char *resolved = kt_resolve_path(path, NULL);
        if (resolved == NULL) {
            kt_roots_free(&orientations);
            return query_error(error, "kt: out of memory");
        }
        for (index = 0; index < orientations.count; index++) {
            const char *root = orientations.items[index].path;
            size_t parts;
            if (!kt_path_is_relative_to(resolved, root))
                continue;
            parts = path_component_count(root);
            if (best == SIZE_MAX || parts > best_parts) {
                best = index;
                best_parts = parts;
            }
        }
        free(resolved);
    }
    if (best == SIZE_MAX) {
        kt_roots_free(&orientations);
        query_error(error, "kt: inline leaf is outside accessible roots");
        return -1;
    }
    out->label = kt_strdup(orientations.items[best].label);
    out->path = kt_strdup(orientations.items[best].path);
    kt_roots_free(&orientations);
    if (out->label == NULL || out->path == NULL) {
        free(out->label);
        free(out->path);
        memset(out, 0, sizeof(*out));
        return query_error(error, "kt: out of memory");
    }
    return 0;
}

static int session_address_for(kt_query_session *session, const char *path,
                               char **address, kt_leaf_error *error)
{
    kt_root_t owner;
    char *relative;
    char *message = NULL;
    kt_strbuf buffer = KT_STRBUF_INIT;

    if (session_inline_owner(session, path, &owner, &message) != 0) {
        int code = message != NULL && strstr(message, "out of memory") != NULL
                 ? KT_LEAF_ERR_NOMEM : KT_LEAF_ERR_ACCESS;
        if (message != NULL)
            kt_leaf_error_set(error, code, "%s", message);
        free(message);
        return code;
    }
    relative = path_relative(path, owner.path);
    if (relative == NULL) {
        free(owner.label);
        free(owner.path);
        return kt_leaf_error_set(error, KT_LEAF_ERR_ACCESS,
                                 "kt: leaf address is unavailable");
    }
    if (kt_strbuf_appendf(&buffer, "%s:%s", owner.label, relative) != 0) {
        kt_strbuf_free(&buffer);
        free(relative);
        free(owner.label);
        free(owner.path);
        return kt_leaf_error_set(error, KT_LEAF_ERR_NOMEM,
                                 "kt: out of memory");
    }
    *address = kt_strbuf_detach(&buffer);
    free(relative);
    free(owner.label);
    free(owner.path);
    if (*address == NULL)
        return kt_leaf_error_set(error, KT_LEAF_ERR_NOMEM,
                                 "kt: out of memory");
    return KT_LEAF_OK;
}

static int longest_alias(const kt_roots_t *aliases, const char *value,
                         const char **root, const char **relative)
{
    size_t best = SIZE_MAX;
    size_t best_length = 0;
    size_t index;

    for (index = 0; index < aliases->count; index++) {
        size_t length = strlen(aliases->items[index].label);
        if (length == 0)
            continue;
        if (strncmp(value, aliases->items[index].label, length) == 0 &&
                value[length] == ':' && (best == SIZE_MAX ||
                                         length > best_length)) {
            best = index;
            best_length = length;
        }
    }
    if (best == SIZE_MAX)
        return 0;
    *root = aliases->items[best].path;
    *relative = value + best_length + 1;
    return 1;
}

static int inline_relative_valid(const char *relative)
{
    const char *cursor;
    const char *part;
    size_t length;

    if (relative == NULL || relative[0] == '\0' || relative[0] == '/')
        return 0;
    if (strchr(relative, '\\') != NULL || strchr(relative, '#') != NULL ||
            strchr(relative, '|') != NULL)
        return 0;
    if (!ends_with_md(relative))
        return 0;
    length = strlen(relative);
    part = relative;
    for (cursor = relative; ; cursor++) {
        if (*cursor == '/' || *cursor == '\0') {
            size_t part_length = (size_t)(cursor - part);
            if (part_length == 0 ||
                    (part_length == 1 && part[0] == '.') ||
                    (part_length == 2 && part[0] == '.' && part[1] == '.'))
                return 0;
            if (*cursor == '\0')
                break;
            part = cursor + 1;
        }
    }
    return length > 0;
}

static int resolver_resolve(void *opaque, const char *owner_path,
                            const char *value, char **path, char **address,
                            kt_leaf_error *error)
{
    kt_resolver_context *context = opaque;
    kt_query_session *session = context->session;
    char *owner_root = NULL;
    const char *root;
    const char *relative;
    char *joined = NULL;
    char *resolved = NULL;
    char *message = NULL;
    kt_root_t owner;
    int status;

    *path = NULL;
    *address = NULL;
    if (value == NULL)
        return kt_leaf_error_set(error, KT_LEAF_ERR_INVALID,
                                 "inline target is required");
    if (owner_path != NULL) {
        if (session_inline_owner(session, owner_path, &owner, &message) != 0) {
            if (message != NULL)
                kt_leaf_error_set(error, KT_LEAF_ERR_ACCESS, "%s", message);
            free(message);
            return KT_LEAF_ERR_ACCESS;
        }
        owner_root = owner.path;
        free(owner.label);
    }
    if (owner_path != NULL &&
            (strncmp(value, "local:", 6) == 0 ||
             strncmp(value, "project:", 8) == 0)) {
        root = owner_root;
        relative = strchr(value, ':') + 1;
    } else {
        const char *alias_root;
        const char *alias_relative;
        if (session_aliases(session, &message) != 0) {
            free(owner_root);
            if (message != NULL)
                kt_leaf_error_set(error, KT_LEAF_ERR_NOMEM, "%s", message);
            free(message);
            return KT_LEAF_ERR_NOMEM;
        }
        if (longest_alias(&session->aliases, value, &alias_root,
                          &alias_relative)) {
            root = alias_root;
            relative = alias_relative;
        } else if (strchr(value, ':') != NULL) {
            free(owner_root);
            return kt_leaf_error_set(error, KT_LEAF_ERR_INVALID,
                                     "unknown inline root");
        } else if (owner_path == NULL) {
            free(owner_root);
            return kt_leaf_error_set(
                error, KT_LEAF_ERR_INVALID,
                "inline target must be a root-relative .md leaf address");
        } else {
            root = owner_root;
            relative = value;
        }
    }
    if (!inline_relative_valid(relative)) {
        free(owner_root);
        return kt_leaf_error_set(
            error, KT_LEAF_ERR_INVALID,
            "inline target must be a root-relative .md leaf address");
    }
    status = session_require_root(session, root, NULL, &message);
    if (status != 0) {
        if (message != NULL)
            kt_leaf_error_set(error, KT_LEAF_ERR_ACCESS, "%s", message);
        free(message);
        free(owner_root);
        return status < 0 ? KT_LEAF_ERR_NOMEM : KT_LEAF_ERR_ACCESS;
    }
    joined = kt_path_join(root, relative);
    if (joined == NULL) {
        free(owner_root);
        return kt_leaf_error_set(error, KT_LEAF_ERR_NOMEM,
                                 "kt: out of memory");
    }
    resolved = kt_resolve_path(joined, NULL);
    free(joined);
    if (resolved == NULL) {
        free(owner_root);
        return kt_leaf_error_set(error, KT_LEAF_ERR_NOMEM,
                                 "kt: out of memory");
    }
    if (!kt_path_is_relative_to(resolved, root)) {
        free(resolved);
        free(owner_root);
        return kt_leaf_error_set(error, KT_LEAF_ERR_INVALID,
                                 "inline target escapes its root");
    }
    {
        kt_root_t actual;
        if (session_inline_owner(session, resolved, &actual, &message) != 0) {
            if (message != NULL)
                kt_leaf_error_set(error, KT_LEAF_ERR_ACCESS, "%s", message);
            free(message);
            free(resolved);
            free(owner_root);
            return KT_LEAF_ERR_ACCESS;
        }
        free(actual.label);
        free(actual.path);
    }
    *path = resolved;
    free(owner_root);
    {
        char *leaf_address = NULL;
        int address_status = session_address_for(session, resolved,
                                                 &leaf_address, error);
        if (address_status != KT_LEAF_OK) {
            free(*path);
            *path = NULL;
            return address_status;
        }
        *address = leaf_address;
    }
    return KT_LEAF_OK;
}

static int resolver_address(void *opaque, const char *path, char **address,
                            kt_leaf_error *error)
{
    kt_resolver_context *context = opaque;
    return session_address_for(context->session, path, address, error);
}

static int resolver_allowed(void *opaque, const char *path)
{
    kt_resolver_context *context = opaque;
    kt_query_session *session = context->session;
    kt_root_t owner;
    char *message = NULL;
    int found;

    found = session_owning_root(session, path, &owner, &message);
    if (found < 0) {
        free(message);
        return 0;
    }
    if (found == 1) {
        kt_access_t policy;
        int status = session_root_policy(session, owner.path, owner.label,
                                         &policy, &message);
        free(owner.label);
        free(owner.path);
        if (status != 0) {
            free(message);
            return 0;
        }
        return policy == KT_ACCESS_ALLOW;
    }
    /* A presentation-only ancestor orientation may still be readable. */
    if (session_inline_owner(session, path, &owner, &message) == 0) {
        free(owner.label);
        free(owner.path);
        return 1;
    }
    free(message);
    return 0;
}

static int resolver_read(void *opaque, const char *path, char **data,
                         size_t *length, kt_leaf_error *error)
{
    kt_resolver_context *context = opaque;
    const kt_cache_leaf_t *entry = NULL;
    char *cache_error_message = NULL;
    int status;

    (void)opaque;
    status = kt_cache_leaf_get(context->session->cache, path, &entry,
                               &cache_error_message);
    if (status == 0) {
        char *copy = kt_strndup(entry->raw, entry->raw_len);
        free(cache_error_message);
        if (copy == NULL)
            return kt_leaf_error_set(error, KT_LEAF_ERR_NOMEM,
                                     "kt: out of memory");
        *data = copy;
        *length = entry->raw_len;
        return KT_LEAF_OK;
    }
    free(cache_error_message);
    return kt_leaf_error_set(error, KT_LEAF_ERR_IO,
                             "kt: cannot read leaf: %s", strerror(errno));
}

static void resolver_init(kt_leaf_resolver *resolver,
                          kt_resolver_context *context,
                          kt_query_session *session)
{
    memset(resolver, 0, sizeof(*resolver));
    context->session = session;
    resolver->context = context;
    resolver->resolve = resolver_resolve;
    resolver->address_for = resolver_address;
    resolver->allowed = resolver_allowed;
    resolver->read = resolver_read;
}

/* ------------------------------------------------------------------ */
/* resolve_leaf: label, project: alias or absolute .md path             */
/* ------------------------------------------------------------------ */

/* One insertion, deletion, substitution or adjacent swap in the path stem.
 * Compare only the suffix after the first mismatch, even for long paths. */
static int nearby_stem(const char *a, size_t n, const char *b, size_t m)
{
    if (n > m)
        return nearby_stem(b, m, a, n);
    if (m - n > 1)
        return 0;
    size_t i = 0;
    while (i < n && a[i] == b[i])
        i++;
    if (m > n)
        return memcmp(a + i, b + i + 1, n - i) == 0;
    if (i == n)
        return 0;
    if (memcmp(a + i + 1, b + i + 1, n - i - 1) == 0)
        return 1;
    return i + 1 < n && a[i] == b[i + 1] && a[i + 1] == b[i] &&
           memcmp(a + i + 2, b + i + 2, n - i - 2) == 0;
}

/* Only explicit reads get hints. Reuse the exact lookup's root selection
 * and the search inventory; a miss must never open another leaf. */
static void missing_leaf(kt_query_session *session, const kt_strvec *roots,
                         const char *relative, char **error)
{
    kt_strbuf hints = KT_STRBUF_INIT;
    size_t count = 0;
    size_t len = strlen(relative) - (ends_with_md(relative) ? 3 : 0);

    for (size_t i = 0; len && i < roots->len && count < 3; i++) {
        kt_cache_inventory_t inventory;
        if (kt_cache_inventory(session->cache, roots->items[i], &inventory,
                               NULL) != 0)
            continue;
        size_t prefix = strlen(inventory.root);
        for (size_t j = 0; j < inventory.count && count < 3; j++) {
            const char *path = inventory.paths[j];
            const char *name = path + prefix;
            if (*name == '/')
                name++;
            if (!nearby_stem(relative, len, name, strlen(name) - 3) ||
                    !session_allows(session, path))
                continue;
            kt_leaf_error ignored;
            char *address = NULL;
            if (session_address_for(session, path, &address, &ignored) != KT_LEAF_OK)
                continue;
            if (!strpbrk(address, "\r\n\033") &&
                    kt_strbuf_appendf(&hints, "%s'%s'",
                                      count ? " or " : ". Did you mean ", address) == 0)
                count++;
            free(address);
        }
    }
    query_error(error, "kt: no such leaf%s%s", count ? hints.data : "",
                count ? "?" : "");
    kt_strbuf_free(&hints);
}

static int resolve_leaf(kt_query_session *session, const char *value, int suggest,
                        char **out, char **error)
{
    kt_roots_t allowed = { NULL, 0 };
    kt_strvec candidates = { NULL, 0, 0 };
    kt_strvec search = { NULL, 0, 0 };
    const char *relative = value;
    char *qualified_root = NULL;
    char *resolved = NULL;
    size_t index;
    int is_absolute;
    int status = -1;
    int access_denied = 0;

    *out = NULL;
    if (session_aliases(session, error) != 0)
        return -1;
    {
        const char *alias_root;
        const char *alias_relative;
        const char *colon = strchr(value, ':');
        /* An explicit address returned by a scoped search must work in a
         * fresh request, even when the root has no registered alias. */
        int qualified = longest_alias(&session->aliases, value, &alias_root,
                                      &alias_relative);
        if (!qualified && colon && value_is_absolute(value)) {
            char *selector = kt_strndup(value, (size_t)(colon - value));
            int selected;
            if (selector == NULL)
                return query_error(error, "kt: out of memory");
            selected = select_leaf_roots(session, 0, 0, selector, &allowed, error);
            free(selector);
            if (selected != 0) {
                access_denied = selected == KT_QUERY_ACCESS;
                goto done;
            }
            qualified = 1;
            alias_root = allowed.items[0].path;
            alias_relative = colon + 1;
        }
        if (qualified) {
            int require_status;
            qualified_root = kt_strdup(alias_root);
            relative = alias_relative;
            if (qualified_root == NULL) {
                query_error(error, "kt: out of memory");
                goto done;
            }
            require_status = session_require_root(session, qualified_root,
                                                  NULL, error);
            if (require_status != 0) {
                if (require_status == KT_QUERY_ACCESS)
                    access_denied = 1;
                goto done;
            }
            if (value_is_absolute(relative)) {
                query_error(error,
                            "leaf path must be relative to its selected root");
                goto done;
            }
        }
    }
    if (qualified_root == NULL) {
        is_absolute = value_is_absolute(value);
        if (!is_absolute && strchr(value, ':') != NULL) {
            query_error(error, "unknown root label");
            goto done;
        }
    } else {
        is_absolute = 0;
    }

    if (qualified_root == NULL && is_absolute) {
        kt_root_t owner;
        int found;
        resolved = kt_resolve_path(value, session->cwd);
        if (resolved == NULL) {
            query_error(error, "kt: out of memory");
            goto done;
        }
        found = session_owning_root(session, resolved, &owner, error);
        if (found < 0)
            goto done;
        if (found == 0) {
            query_error(error, "kt: leaf is outside configured knowledge roots");
            goto done;
        }
        {
            int require_status = session_require_root(session, owner.path,
                                                      owner.label, error);
            if (require_status != 0) {
                if (require_status == KT_QUERY_ACCESS)
                    access_denied = 1;
                free(owner.label);
                free(owner.path);
                goto done;
            }
        }
        free(owner.label);
        free(owner.path);
        if (ends_with_md(resolved)) {
            if (kt_strvec_push(&candidates, resolved) != 0) {
                query_error(error, "kt: out of memory");
                goto done;
            }
        }
        free(resolved);
        resolved = NULL;
    } else {
        if (qualified_root != NULL) {
            if (kt_strvec_push(&search, qualified_root) != 0) {
                query_error(error, "kt: out of memory");
                goto done;
            }
        } else {
            if (session_allowed_roots(session, &allowed, error) != 0)
                goto done;
            for (index = 0; index < allowed.count; index++) {
                if (kt_strvec_push(&search, allowed.items[index].path) != 0) {
                    query_error(error, "kt: out of memory");
                    goto done;
                }
            }
        }
        for (index = 0; index < search.len; index++) {
            const char *root = search.items[index];
            const char *suffixes[2] = { "", ".md" };
            size_t suffix_index;
            for (suffix_index = 0; suffix_index < 2; suffix_index++) {
                kt_strbuf raw = KT_STRBUF_INIT;
                char *joined;
                char *candidate;
                kt_root_t owner;
                int found;

                if (kt_strbuf_append(&raw, relative) != 0 ||
                        kt_strbuf_append(&raw, suffixes[suffix_index]) != 0) {
                    kt_strbuf_free(&raw);
                    query_error(error, "kt: out of memory");
                    goto done;
                }
                joined = kt_path_join(root, raw.data != NULL ? raw.data : "");
                kt_strbuf_free(&raw);
                if (joined == NULL) {
                    query_error(error, "kt: out of memory");
                    goto done;
                }
                candidate = kt_resolve_path(joined, NULL);
                free(joined);
                if (candidate == NULL)
                    continue;
                found = session_owning_root(session, candidate, &owner, error);
                if (found < 0) {
                    free(candidate);
                    goto done;
                }
                if (found == 1) {
                    int require_status =
                        session_require_root(session, owner.path, owner.label,
                                             error);
                    if (require_status != 0) {
                        if (require_status == KT_QUERY_ACCESS)
                            access_denied = 1;
                        free(owner.label);
                        free(owner.path);
                        free(candidate);
                        goto done;
                    }
                    free(owner.label);
                    free(owner.path);
                }
                if (!kt_path_is_relative_to(candidate, root) ||
                        !ends_with_md(candidate)) {
                    free(candidate);
                    continue;
                }
                if (kt_strvec_push_owned(&candidates, candidate) != 0) {
                    free(candidate);
                    query_error(error, "kt: out of memory");
                    goto done;
                }
            }
        }
    }
    for (index = 0; index < candidates.len; index++) {
        struct stat information;
        if (stat(candidates.items[index], &information) == 0 &&
                S_ISREG(information.st_mode)) {
            if (!session_allows(session, candidates.items[index])) {
                query_error(error,
                            "kt: leaf is inside a restricted registered root");
                access_denied = 1;
                goto done;
            }
            *out = kt_strdup(candidates.items[index]);
            if (*out == NULL) {
                query_error(error, "kt: out of memory");
                goto done;
            }
            status = 0;
            goto done;
        }
    }
    if (suggest)
        missing_leaf(session, &search, relative, error);
    else
        query_error(error, "kt: no such leaf");

done:
    free(qualified_root);
    free(resolved);
    kt_roots_free(&allowed);
    kt_strvec_free(&candidates);
    kt_strvec_free(&search);
    if (access_denied)
        return KT_QUERY_ACCESS;
    return status;
}

/* ------------------------------------------------------------------ */
/* Shared JSON helpers                                                 */
/* ------------------------------------------------------------------ */

static int json_set_string(kt_json_t *object, const char *key,
                           const char *value)
{
    kt_json_t *string = kt_json_string(value != NULL ? value : "");
    if (string == NULL)
        return -1;
    if (!kt_json_object_set(object, key, string)) {
        kt_json_free(string);
        return -1;
    }
    return 0;
}

static int json_set_int(kt_json_t *object, const char *key, int64_t value)
{
    kt_json_t *number = kt_json_int(value);
    if (number == NULL)
        return -1;
    if (!kt_json_object_set(object, key, number)) {
        kt_json_free(number);
        return -1;
    }
    return 0;
}

static int json_set_bool(kt_json_t *object, const char *key, int value)
{
    kt_json_t *boolean = kt_json_bool(value != 0);
    if (boolean == NULL)
        return -1;
    if (!kt_json_object_set(object, key, boolean)) {
        kt_json_free(boolean);
        return -1;
    }
    return 0;
}

static int json_append_string(kt_json_t *array, const char *value)
{
    kt_json_t *string = kt_json_string(value != NULL ? value : "");
    if (string == NULL)
        return -1;
    if (!kt_json_array_push(array, string)) {
        kt_json_free(string);
        return -1;
    }
    return 0;
}

static int json_inlines(kt_json_t *array, const kt_inline_record *records,
                        size_t count)
{
    size_t index;

    for (index = 0; index < count; index++) {
        kt_json_t *item = kt_json_object();
        if (item == NULL)
            return -1;
        if (json_set_string(item, "address", records[index].address) != 0 ||
                json_set_string(item, "revision", records[index].revision) != 0 ||
                !kt_json_array_push(array, item)) {
            kt_json_free(item);
            return -1;
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* dict                                                                */
/* ------------------------------------------------------------------ */

typedef struct {
    char **items;
    size_t count;
    size_t capacity;
    size_t *buckets;
    size_t bucket_count;
} kt_string_set;

static size_t string_hash(const char *text)
{
    size_t hash = (size_t)1469598103934665603ULL;
    const unsigned char *cursor = (const unsigned char *)text;

    while (*cursor != '\0') {
        hash ^= (size_t)*cursor++;
        hash *= (size_t)1099511628211ULL;
    }
    return hash;
}

static int string_set_rehash(kt_string_set *set, size_t bucket_count)
{
    size_t *buckets = calloc(bucket_count, sizeof(*buckets));
    size_t index;

    if (buckets == NULL)
        return -1;
    for (index = 0; index < set->count; index++) {
        size_t position = string_hash(set->items[index]) & (bucket_count - 1);
        while (buckets[position] != 0)
            position = (position + 1) & (bucket_count - 1);
        buckets[position] = index + 1;
    }
    free(set->buckets);
    set->buckets = buckets;
    set->bucket_count = bucket_count;
    return 0;
}

static int string_set_add(kt_string_set *set, const char *value)
{
    size_t position;

    if (set->bucket_count == 0 ||
            (set->count + 1) * 4 >= set->bucket_count * 3) {
        size_t target = set->bucket_count ? set->bucket_count * 2 : 32;
        if (string_set_rehash(set, target) != 0)
            return -1;
    }
    position = string_hash(value) & (set->bucket_count - 1);
    for (;;) {
        size_t slot = set->buckets[position];
        if (slot == 0)
            break;
        if (strcmp(set->items[slot - 1], value) == 0)
            return 0;
        position = (position + 1) & (set->bucket_count - 1);
    }
    if (set->count == set->capacity) {
        size_t capacity = set->capacity ? set->capacity * 2 : 32;
        char **grown = realloc(set->items, capacity * sizeof(*grown));
        if (grown == NULL)
            return -1;
        set->items = grown;
        set->capacity = capacity;
    }
    set->items[set->count] = kt_strdup(value);
    if (set->items[set->count] == NULL)
        return -1;
    set->buckets[position] = set->count + 1;
    set->count++;
    return 1;
}

static void string_set_free(kt_string_set *set)
{
    size_t index;

    for (index = 0; index < set->count; index++)
        free(set->items[index]);
    free(set->items);
    free(set->buckets);
    memset(set, 0, sizeof(*set));
}

static int compare_segments(const void *left, const void *right)
{
    const char *const *first = left;
    const char *const *second = right;
    int folded = strcasecmp(*first, *second);
    if (folded != 0)
        return folded;
    return strcmp(*first, *second);
}

static int segment_is_decimal(const char *value)
{
    const char *cursor = value;
    if (*cursor == '\0')
        return 0;
    while (*cursor != '\0') {
        if (!isdigit((unsigned char)*cursor))
            return 0;
        cursor++;
    }
    return 1;
}

static int root_is_nested_under(const kt_root_t *roots, size_t count,
                                const char *root, const char *path)
{
    size_t index;

    for (index = 0; index < count; index++) {
        if (strcmp(roots[index].path, root) == 0)
            continue;
        if (kt_path_is_relative_to(roots[index].path, root) &&
                kt_path_is_relative_to(path, roots[index].path))
            return 1;
    }
    return 0;
}

static int dict_impl(kt_query_session *session, const kt_strvec *roots_filter,
                     kt_strbuf *out, char **error)
{
    kt_roots_t selected = { NULL, 0 };
    kt_string_set segments;
    size_t index;
    int status = -1;
    int access_denied = 0;

    memset(&segments, 0, sizeof(segments));
    if (session_aliases(session, error) != 0)
        goto done;
    if (roots_filter != NULL && roots_filter->len > 0) {
        for (index = 0; index < roots_filter->len; index++) {
            const char *value = roots_filter->items[index];
            const char *root = NULL;
            char *candidate = NULL;
            const char *label = NULL;
            char *owned_label = NULL;
            size_t alias_index;
            size_t catalog_index;

            for (alias_index = 0; alias_index < session->aliases.count;
                 alias_index++) {
                if (strcmp(session->aliases.items[alias_index].label,
                           value) == 0) {
                    root = session->aliases.items[alias_index].path;
                    break;
                }
            }
            if (root == NULL) {
                candidate = kt_resolve_path(value, session->cwd);
                if (candidate != NULL) {
                    for (catalog_index = 0;
                         catalog_index < session->view->root_count;
                         catalog_index++) {
                        if (strcmp(session->view->roots[catalog_index].path,
                                   candidate) == 0) {
                            root = session->view->roots[catalog_index].path;
                            break;
                        }
                    }
                }
            }
            if (root == NULL) {
                query_error(error, "unknown knowledge root: %s", value);
                free(candidate);
                goto done;
            }
            for (catalog_index = 0;
                 catalog_index < session->view->root_count; catalog_index++) {
                if (strcmp(session->view->roots[catalog_index].path,
                           root) == 0) {
                    label = session->view->roots[catalog_index].label;
                    break;
                }
            }
            if (label == NULL) {
                owned_label = kt_root_identity(root, session->cwd);
                label = owned_label;
            }
            {
                int require_status = session_require_root(session, root, label,
                                                          error);
                if (require_status != 0) {
                    if (require_status == KT_QUERY_ACCESS)
                        access_denied = 1;
                    free(owned_label);
                    free(candidate);
                    goto done;
                }
            }
            {
                int duplicate = 0;
                size_t selected_index;
                for (selected_index = 0; selected_index < selected.count;
                     selected_index++) {
                    if (strcmp(selected.items[selected_index].path, root) == 0 &&
                            label != NULL &&
                            strcmp(selected.items[selected_index].label,
                                   label) == 0) {
                        duplicate = 1;
                        break;
                    }
                }
                if (!duplicate &&
                        roots_append(&selected, label, root) != 0) {
                    free(owned_label);
                    free(candidate);
                    query_error(error, "kt: out of memory");
                    goto done;
                }
            }
            free(owned_label);
            free(candidate);
        }
    } else {
        if (session_allowed_roots(session, &selected, error) != 0)
            goto done;
    }

    for (index = 0; index < selected.count; index++) {
        const char *root = selected.items[index].path;
        kt_cache_inventory_t inventory;
        size_t path_index;

        if (kt_cache_inventory(session->cache, root, &inventory, error) != 0)
            goto done;
        for (path_index = 0; path_index < inventory.count; path_index++) {
            const char *path = inventory.paths[path_index];
            char *relative;
            const char *parent = NULL;
            char *stem;
            size_t length;
            const char *candidates[2];
            size_t candidate_count = 0;
            size_t candidate_index;

            if (!session_allows_canonical(session, path))
                continue;
            if (root_is_nested_under(session->view->roots,
                                     session->view->root_count, root, path))
                continue;
            relative = path_relative(path, root);
            if (relative == NULL)
                continue;
            stem = kt_strdup(relative);
            if (stem == NULL) {
                free(relative);
                query_error(error, "kt: out of memory");
                goto done;
            }
            length = strlen(stem);
            if (length > 3)
                stem[length - 3] = '\0';
            {
                char *slash = strrchr(stem, '/');
                if (slash == NULL) {
                    candidates[candidate_count++] = stem;
                } else {
                    *slash = '\0';
                    parent = strrchr(stem, '/');
                    parent = parent != NULL ? parent + 1 : stem;
                    candidates[candidate_count++] = parent;
                    candidates[candidate_count++] = slash + 1;
                }
            }
            for (candidate_index = 0; candidate_index < candidate_count;
                 candidate_index++) {
                const char *segment = candidates[candidate_index];
                char *lower;
                int add;
                if (strlen(segment) <= 2 || segment_is_decimal(segment))
                    continue;
                lower = kt_strdup(segment);
                if (lower == NULL) {
                    free(stem);
                    free(relative);
                    query_error(error, "kt: out of memory");
                    goto done;
                }
                lowercase_bytes(lower);
                add = !is_dictionary_stopword(lower);
                free(lower);
                if (add) {
                    int added = string_set_add(&segments, segment);
                    if (added < 0) {
                        free(stem);
                        free(relative);
                        query_error(error, "kt: out of memory");
                        goto done;
                    }
                }
            }
            free(stem);
            free(relative);
        }
    }
    if (segments.count > 0) {
        qsort(segments.items, segments.count, sizeof(*segments.items),
              compare_segments);
        for (index = 0; index < segments.count; index++) {
            if (index > 0 && kt_strbuf_append(out, ", ") != 0) {
                query_error(error, "kt: out of memory");
                goto done;
            }
            if (kt_strbuf_append(out, segments.items[index]) != 0) {
                query_error(error, "kt: out of memory");
                goto done;
            }
        }
        if (kt_strbuf_append_char(out, '\n') != 0) {
            query_error(error, "kt: out of memory");
            goto done;
        }
    }
    status = 0;

done:
    string_set_free(&segments);
    kt_roots_free(&selected);
    if (access_denied)
        return KT_QUERY_ACCESS;
    return status == 0 ? KT_QUERY_OK : KT_QUERY_ERROR;
}

int kt_cmd_dict(const kt_query_options_t *options, const kt_strvec *roots,
                kt_strbuf *out, char **error)
{
    kt_query_session session;
    int status;

    if (out == NULL)
        return KT_ERROR_RESULT(error, "kt: output is required");
    if (session_begin(&session, options, error) != 0)
        return KT_QUERY_ERROR;
    status = dict_impl(&session, roots, out, error);
    session_end(&session);
    return status;
}

/* ------------------------------------------------------------------ */
/* find                                                                */
/* ------------------------------------------------------------------ */

static char *head_lower(const char *body, size_t max_lines)
{
    kt_strbuf buffer = KT_STRBUF_INIT;
    const char *cursor = body;
    size_t line = 0;

    while (*cursor != '\0' && line < max_lines) {
        const char *newline = strchr(cursor, '\n');
        size_t length = newline != NULL ? (size_t)(newline - cursor)
                                        : strlen(cursor);
        while (length > 0 && cursor[length - 1] == '\r')
            length--;
        if (line > 0 && kt_strbuf_append_char(&buffer, '\n') != 0)
            goto fail;
        if (kt_strbuf_append_len(&buffer, cursor, length) != 0)
            goto fail;
        line++;
        if (newline == NULL)
            break;
        cursor = newline + 1;
    }
    if (buffer.data != NULL)
        lowercase_bytes(buffer.data);
    return kt_strbuf_detach(&buffer);

fail:
    kt_strbuf_free(&buffer);
    return NULL;
}

static void collapse_whitespace(char *text)
{
    size_t read_index = 0;
    size_t write_index = 0;
    int pending_space = 0;

    while (isspace((unsigned char)text[read_index]))
        read_index++;
    for (; text[read_index] != '\0'; read_index++) {
        if (isspace((unsigned char)text[read_index])) {
            pending_space = 1;
            continue;
        }
        if (pending_space && write_index > 0)
            text[write_index++] = ' ';
        pending_space = 0;
        text[write_index++] = text[read_index];
    }
    text[write_index] = '\0';
}

static double coverage_ratio(const kt_strvec *terms, const char *haystack)
{
    size_t meaningful = 0;
    size_t matched = 0;
    size_t index;
    int has_grammatical_free = 0;

    for (index = 0; index < terms->len; index++) {
        if (!is_grammatical(terms->items[index])) {
            has_grammatical_free = 1;
            meaningful++;
            if (strstr(haystack, terms->items[index]) != NULL)
                matched++;
        }
    }
    if (!has_grammatical_free) {
        meaningful = terms->len;
        matched = 0;
        for (index = 0; index < terms->len; index++) {
            if (strstr(haystack, terms->items[index]) != NULL)
                matched++;
        }
    }
    if (meaningful == 0)
        return 1.0;
    return (double)matched / (double)meaningful;
}

/* Leave space for both omission marks. Prefer whole words, but keep
 * the match even inside an unbroken identifier or a long UTF-8 run. */
static int append_preview(kt_strbuf *best, const char *text, size_t offset,
                          size_t match_length)
{
    const size_t budget = 160 - 2 * strlen("… ");
    size_t length = strlen(text);
    size_t before, start, end, edge;

    if (length <= 160)
        return kt_strbuf_append(best, text);
    before = match_length < budget ? (budget - match_length) / 2 : 0;
    start = offset > before ? offset - before : 0;
    if (start > length - budget)
        start = length - budget;
    end = start + budget;
    while (((unsigned char)text[start] & 0xc0) == 0x80)
        start++;
    while (((unsigned char)text[end] & 0xc0) == 0x80)
        end--;
    if (start && text[start - 1] != ' ') {
        for (edge = start; edge < offset; edge++)
            if (text[edge] == ' ') {
                start = edge + 1;
                break;
            }
    }
    if (end < length && text[end] != ' ') {
        for (edge = end; edge > offset + match_length; edge--)
            if (text[edge - 1] == ' ') {
                end = edge - 1;
                break;
            }
    }
    if ((start && kt_strbuf_append(best, "… ") != 0) ||
        kt_strbuf_append_len(best, text + start, end - start) != 0 ||
        (end < length && kt_strbuf_append(best, " …") != 0))
        return -1;
    return 0;
}

static int excerpt_consider(kt_strbuf *best, int *best_score,
                            const kt_strvec *terms, const char *paragraph,
                            size_t length, int compact, int skip_grammar)
{
    char *copy;
    char *lower;
    int score = 0;
    size_t offset = 0, match_length = 0;
    size_t index;

    copy = kt_strndup(paragraph, length);
    if (copy == NULL)
        return -1;
    collapse_whitespace(copy);
    if (copy[0] == '\0') {
        free(copy);
        return 0;
    }
    lower = kt_strdup(copy);
    if (lower == NULL) {
        free(copy);
        return -1;
    }
    lowercase_bytes(lower);
    for (index = 0; index < terms->len; index++) {
        const char *term = terms->items[index];
        const char *hit;
        if (skip_grammar && is_grammatical(term))
            continue;
        hit = strstr(lower, term);
        if (hit == NULL)
            continue;
        if (!score || (size_t)(hit - lower) < offset) {
            offset = (size_t)(hit - lower);
            match_length = strlen(term);
        }
        score++;
    }
    free(lower);
    if (score > *best_score) {
        kt_strbuf_clear(best);
        if ((compact ? append_preview(best, copy, offset, match_length)
                     : kt_strbuf_append(best, copy)) != 0) {
            free(copy);
            return -1;
        }
        *best_score = score;
    }
    free(copy);
    return 0;
}

static char *best_excerpt(const char *body, const kt_strvec *terms, int compact)
{
    kt_strbuf paragraph = KT_STRBUF_INIT;
    kt_strbuf best = KT_STRBUF_INIT;
    const char *cursor = body;
    int best_score = -1;
    int skip_grammar = 0;

    /* Use the same meaningful terms as keyword coverage. */
    for (size_t i = 0; i < terms->len; i++)
        if (!is_grammatical(terms->items[i])) {
            skip_grammar = 1;
            break;
        }

    while (*cursor != '\0') {
        const char *newline = strchr(cursor, '\n');
        size_t length = newline != NULL ? (size_t)(newline - cursor)
                                        : strlen(cursor);
        int blank = 1;
        size_t index;

        while (length > 0 && cursor[length - 1] == '\r')
            length--;
        for (index = 0; index < length; index++) {
            if (!isspace((unsigned char)cursor[index])) {
                blank = 0;
                break;
            }
        }
        if (blank) {
            if (paragraph.len > 0) {
                if (excerpt_consider(&best, &best_score, terms,
                                     paragraph.data, paragraph.len, compact, skip_grammar) != 0)
                    goto fail;
                kt_strbuf_clear(&paragraph);
            }
        } else {
            if (paragraph.len > 0 &&
                    kt_strbuf_append_char(&paragraph, ' ') != 0)
                goto fail;
            if (kt_strbuf_append_len(&paragraph, cursor, length) != 0)
                goto fail;
        }
        if (newline == NULL)
            break;
        cursor = newline + 1;
    }
    if (paragraph.len > 0) {
        if (excerpt_consider(&best, &best_score, terms, paragraph.data,
                             paragraph.len, compact, skip_grammar) != 0)
            goto fail;
    }
    kt_strbuf_free(&paragraph);
    return kt_strbuf_detach(&best);

fail:
    kt_strbuf_free(&paragraph);
    kt_strbuf_free(&best);
    return NULL;
}

static char *shorten_text(const char *text, size_t width,
                          const char *placeholder)
{
    kt_strbuf collapsed = KT_STRBUF_INIT;
    kt_strbuf result = KT_STRBUF_INIT;
    const char *cursor = text;
    size_t placeholder_length = strlen(placeholder);

    while (*cursor != '\0') {
        if (isspace((unsigned char)*cursor)) {
            while (isspace((unsigned char)*cursor))
                cursor++;
            if (collapsed.len > 0 &&
                    kt_strbuf_append_char(&collapsed, ' ') != 0)
                goto fail;
            continue;
        }
        if (kt_strbuf_append_char(&collapsed, *cursor++) != 0)
            goto fail;
    }
    if (collapsed.len == 0) {
        kt_strbuf_free(&collapsed);
        return kt_strdup("");
    }
    if (collapsed.len <= width) {
        char *detached = kt_strbuf_detach(&collapsed);
        return detached;
    }
    {
        size_t available = width > placeholder_length
                         ? width - placeholder_length : 0;
        const char *word = collapsed.data;
        const char *end = collapsed.data + collapsed.len;
        size_t used = 0;

        while (word < end) {
            const char *word_end = word;
            size_t word_length;
            size_t needed;
            while (word_end < end && *word_end != ' ')
                word_end++;
            word_length = (size_t)(word_end - word);
            needed = used + (used > 0 ? 1 : 0) + word_length;
            if (needed > available)
                break;
            if (used > 0 && kt_strbuf_append_char(&result, ' ') != 0)
                goto fail;
            if (kt_strbuf_append_len(&result, word, word_length) != 0)
                goto fail;
            used = needed;
            word = word_end;
            while (word < end && *word == ' ')
                word++;
        }
    }
    if (kt_strbuf_append(&result, placeholder) != 0)
        goto fail;
    kt_strbuf_free(&collapsed);
    return kt_strbuf_detach(&result);

fail:
    kt_strbuf_free(&collapsed);
    kt_strbuf_free(&result);
    return NULL;
}

typedef struct {
    char *relative;
    const char *label;
    const char *status;
    char *excerpt;
    int score;
    size_t precedence;
    size_t sequence;
    double coverage;
} find_row;

typedef struct {
    kt_query_session *session;
    const kt_strvec *terms;
    int browse;
    size_t precedence;
    const char *label;
    find_row **rows;
    size_t *count;
    size_t *capacity;
    size_t *sequence;
} find_context;

typedef int (*leaf_visitor)(void *context, const char *root,
                            const char *branch, const char *path,
                            char **error);

typedef struct {
    const char *label;
    const char *root;
    const char *branch;
} find_branch;

static int visit_branch_leaves(kt_query_session *session, const char *root,
                               const char *branch, leaf_visitor visitor,
                               void *context, char **error)
{
    kt_cache_inventory_t inventory;
    size_t index;

    if (kt_cache_inventory(session->cache, root, &inventory, error) != 0)
        return -1;
    for (index = 0; index < inventory.count; index++) {
        const char *path = inventory.paths[index];
        int status;
        if (!kt_path_is_relative_to(path, branch))
            continue;
        if (!session_allows_canonical(session, path))
            continue;
        status = visitor(context, root, branch, path, error);
        if (status != 0)
            return status;
    }
    return 0;
}

static int find_row_push(find_context *context, find_row row)
{
    if (*context->count == *context->capacity) {
        size_t next = *context->capacity ? *context->capacity * 2 : 16;
        find_row *grown = realloc(*context->rows, next * sizeof(*grown));
        if (grown == NULL)
            return -1;
        *context->rows = grown;
        *context->capacity = next;
    }
    row.sequence = (*context->sequence)++;
    (*context->rows)[(*context->count)++] = row;
    return 0;
}

static int find_leaf(void *opaque, const char *root, const char *branch,
                     const char *path, char **error)
{
    find_context *context = opaque;
    (void)branch;
    kt_query_session *session = context->session;
    const kt_cache_leaf_t *entry = NULL;
    char *cache_error_message = NULL;
    char *relative;
    char *route;
    char *head;
    char *excerpt;
    char *haystack;
    kt_strvec route_words;
    const char *status;
    int score = 0;
    int status_code;
    size_t index;

    status_code = kt_cache_leaf_get(session->cache, path, &entry,
                                    &cache_error_message);
    if (status_code == 1) {
        free(cache_error_message);
        return 0;
    }
    if (status_code != 0) {
        free(cache_error_message);
        return query_error(error, "kt: out of memory");
    }
    free(cache_error_message);
    cache_error_message = NULL;
    relative = path_relative(path, root);
    if (relative == NULL)
        return 0;
    route = kt_strdup(relative);
    if (route == NULL)
        goto nomem;
    {
        size_t length = strlen(route);
        if (length > 3)
            route[length - 3] = '\0';
    }
    lowercase_bytes(route);
    head = head_lower(entry->body, 20);
    if (head == NULL)
        goto nomem;
    for (index = 0; index < context->terms->len; index++) {
        const char *term = context->terms->items[index];
        if (strstr(route, term) != NULL)
            score += 4;
        else if (strstr(head, term) != NULL)
            score += 2;
        else if (strstr(entry->lower_body, term) != NULL)
            score += 1;
    }
    if (score == 0 && !context->browse) {
        free(head);
        free(route);
        free(relative);
        return 0;
    }
    {
        int all = 1;
        for (index = 0; index < context->terms->len; index++) {
            if (strstr(route, context->terms->items[index]) == NULL) {
                all = 0;
                break;
            }
        }
        if (context->terms->len > 0 && all)
            score += 8;
    }
    if (words_from_text(route, &route_words) != 0)
        goto nomem_route;
    if (context->terms->len > 0 &&
            vectors_equal(&route_words, context->terms))
        score += 20;
    kt_strvec_free(&route_words);
    excerpt = best_excerpt(entry->body, context->terms, !session->pretty);
    if (excerpt == NULL)
        goto nomem_route;
    haystack = malloc(strlen(route) + strlen(entry->lower_body) + 2);
    if (haystack == NULL) {
        free(excerpt);
        goto nomem_route;
    }
    sprintf(haystack, "%s\n%s", route, entry->lower_body);
    status = kt_leaf_metadata_get(&entry->metadata, "status");
    if (status == NULL)
        status = "green";
    if (session->lean && has_nonspace(entry->raw)) {
        kt_leaf_health health;
        kt_leaf_error leaf_error;
        kt_leaf_health_init(&health);
        kt_leaf_error_clear(&leaf_error);
        if (kt_leaf_health_get(entry->raw, time(NULL), &health,
                               &leaf_error) != KT_LEAF_OK) {
            kt_leaf_health_free(&health);
            free(haystack);
            free(excerpt);
            goto nomem_route;
        }
        status = kt_leaf_state_name(health.state);
        kt_leaf_health_free(&health);
    }
    {
        find_row row;
        row.relative = relative;
        row.label = context->label;
        row.status = status;
        row.excerpt = excerpt;
        row.score = score;
        row.precedence = context->precedence;
        row.coverage = coverage_ratio(context->terms, haystack);
        if (find_row_push(context, row) != 0) {
            free(haystack);
            free(excerpt);
            free(relative);
            goto nomem_route;
        }
    }
    free(haystack);
    free(head);
    free(route);
    return 0;

nomem_route:
    free(head);
    free(route);
    free(relative);
    free(cache_error_message);
    return query_error(error, "kt: out of memory");

nomem:
    free(route);
    free(relative);
    return query_error(error, "kt: out of memory");
}

typedef struct {
    int browse;
    double min_coverage;
} find_sort_context;

static int compare_find_rows(const void *left, const void *right, void *opaque)
{
    const find_row *first = left;
    const find_row *second = right;
    const find_sort_context *context = opaque;
    int first_weak = !context->browse &&
                     first->coverage < context->min_coverage;
    int second_weak = !context->browse &&
                      second->coverage < context->min_coverage;

    if (first_weak != second_weak)
        return first_weak - second_weak;
    if (first->score != second->score)
        return first->score > second->score ? -1 : 1;
    if (first->precedence != second->precedence)
        return first->precedence < second->precedence ? -1 : 1;
    {
        int relative = strcmp(first->relative, second->relative);
        if (relative != 0)
            return relative;
    }
    if (first->sequence != second->sequence)
        return first->sequence < second->sequence ? -1 : 1;
    return 0;
}

static void free_find_rows(find_row *rows, size_t count)
{
    size_t index;
    for (index = 0; index < count; index++) {
        free(rows[index].relative);
        free(rows[index].excerpt);
    }
    free(rows);
}

static void append_wrapped(kt_strbuf *out, const char *text, size_t width,
                           const char *indent)
{
    size_t indent_length = strlen(indent);
    const char *cursor = text;

    (void)kt_strbuf_append(out, indent);
    while (*cursor != '\0') {
        const char *word_end = cursor;
        size_t word_length;
        while (*word_end != '\0' && !isspace((unsigned char)*word_end))
            word_end++;
        word_length = (size_t)(word_end - cursor);
        if (word_length > 0 && out->len > 0) {
            const char *last_newline = strrchr(out->data, '\n');
            size_t column = last_newline != NULL
                          ? out->len - (size_t)(last_newline - out->data) - 1
                          : out->len;
            if (column > indent_length &&
                    column + 1 + word_length > width) {
                (void)kt_strbuf_append_char(out, '\n');
                (void)kt_strbuf_append(out, indent);
            } else if (last_newline == NULL || column > indent_length) {
                (void)kt_strbuf_append_char(out, ' ');
            }
        }
        (void)kt_strbuf_append_len(out, cursor, word_length);
        cursor = word_end;
        while (isspace((unsigned char)*cursor))
            cursor++;
    }
    (void)kt_strbuf_append_char(out, '\n');
}

static int find_impl(kt_query_session *session, const kt_strvec *input_terms,
                     const kt_strvec *terms, int limit, kt_find_page *page,
                     double min_coverage,
                     const find_branch *branches, size_t branch_count,
                     int browse, int json, const char *branch_label,
                     kt_strbuf *out, char **error)
{
    find_row *rows = NULL;
    size_t row_count = 0;
    size_t row_capacity = 0;
    size_t sequence = 0;
    find_sort_context sort_context;
    size_t index;
    size_t start = page ? (size_t)page->offset : 0;
    size_t shown, end;
    size_t adequate_count;
    int adequate;
    int status = KT_QUERY_OK;

    for (index = 0; index < branch_count; index++) {
        find_context context;
        memset(&context, 0, sizeof(context));
        context.session = session;
        context.terms = terms;
        context.browse = browse;
        context.precedence = index;
        context.label = branches[index].label;
        context.rows = &rows;
        context.count = &row_count;
        context.capacity = &row_capacity;
        context.sequence = &sequence;
        if (visit_branch_leaves(session, branches[index].root,
                                branches[index].branch, find_leaf,
                                &context, error) != 0) {
            status = KT_QUERY_ERROR;
            goto done;
        }
    }
    sort_context.browse = browse;
    sort_context.min_coverage = min_coverage;
    if (row_count > 1)
        qsort_r(rows, row_count, sizeof(*rows), compare_find_rows,
                &sort_context);

    shown = start < row_count ? row_count - start : 0;
    if (shown > (size_t)limit)
        shown = (size_t)limit;
    end = start + shown;
    if (page) {
        page->found = row_count;
        page->printed = shown;
        page->adequate = 0;
    }
    if (row_count == 0 && !json) {
        if (!session->pretty) {
            if (kt_strbuf_append(out,
                                 "no_matches; retry synonyms/scoped paths; "
                                 "private roots excluded\n") != 0) {
                query_error(error, "kt: out of memory");
                status = KT_QUERY_ERROR;
                goto done;
            }
        } else {
            char *query = input_terms != NULL && input_terms->len > 0
                        ? join_vector(input_terms, " ") : NULL;
            (void)kt_strbuf_appendf(out, "No matches for '%s'.\n",
                                    query != NULL ? query : "");
            free(query);
            (void)kt_strbuf_append(
                out, "This is keyword search; a miss does not establish that "
                     "the answer is absent.\n"
                     "Check alternate terms and permitted scoped paths. "
                     "Private roots are excluded; use kt roots to inspect "
                     "policies.\n");
        }
        status = KT_QUERY_MISS;
        goto done;
    }
    adequate_count = 0;
    if (!browse) {
        for (index = 0; index < row_count; index++) {
            if (rows[index].coverage >= min_coverage)
                adequate_count++;
        }
    } else {
        adequate_count = row_count;
    }
    if (page)
        page->adequate = adequate_count;
    adequate = adequate_count > 0;
    if (json) {
        kt_json_t *document = kt_json_object();
        kt_json_t *results = kt_json_array();
        kt_strbuf summary = KT_STRBUF_INIT;

        if (document == NULL || results == NULL) {
            kt_json_free(document);
            kt_json_free(results);
            query_error(error, "kt: out of memory");
            status = KT_QUERY_ERROR;
            goto done;
        }
        if (kt_strbuf_appendf(&summary, "%s=%zu/%zu adequate=%zu",
                              browse ? "leaves" : "matches", shown, row_count,
                              adequate_count) != 0 ||
                (branch_label != NULL && branch_label[0] != '\0' &&
                 kt_strbuf_appendf(&summary, " branch=%s",
                                   branch_label) != 0) ||
                kt_strbuf_append(&summary, " coverage=lexical") != 0) {
            kt_strbuf_free(&summary);
            kt_json_free(document);
            kt_json_free(results);
            query_error(error, "kt: out of memory");
            status = KT_QUERY_ERROR;
            goto done;
        }
        if (json_set_string(document, "summary", summary.data) != 0 ||
                json_set_int(document, "offset", start) != 0 ||
                json_set_int(document, "found", row_count) != 0 ||
                json_set_int(document, "adequate", adequate_count) != 0 ||
                json_set_bool(document, "truncated", end < row_count) != 0 ||
                json_set_int(document, "printed", shown) != 0) {
            kt_strbuf_free(&summary);
            kt_json_free(document);
            kt_json_free(results);
            query_error(error, "kt: out of memory");
            status = KT_QUERY_ERROR;
            goto done;
        }
        kt_strbuf_free(&summary);
        for (index = start; index < end; index++) {
            const find_row *row = &rows[index];
            kt_json_t *item = kt_json_object();
            kt_json_t *coverage;
            kt_json_t *weak;
            kt_strbuf address = KT_STRBUF_INIT;
            if (item == NULL ||
                    kt_strbuf_appendf(&address, "%s:%s", row->label,
                                      row->relative) != 0) {
                kt_strbuf_free(&address);
                kt_json_free(item);
                kt_json_free(document);
                kt_json_free(results);
                query_error(error, "kt: out of memory");
                status = KT_QUERY_ERROR;
                goto done;
            }
            coverage = kt_json_double(row->coverage);
            weak = kt_json_bool(row->coverage < min_coverage);
            if (coverage == NULL || weak == NULL ||
                    json_set_string(item, "address", address.data) != 0 ||
                    json_set_string(item, "status", row->status) != 0 ||
                    json_set_string(item, "excerpt", row->excerpt) != 0) {
                kt_strbuf_free(&address);
                kt_json_free(coverage);
                kt_json_free(weak);
                kt_json_free(item);
                kt_json_free(document);
                kt_json_free(results);
                query_error(error, "kt: out of memory");
                status = KT_QUERY_ERROR;
                goto done;
            }
            kt_strbuf_free(&address);
            if (!kt_json_object_set(item, "coverage", coverage)) {
                kt_json_free(coverage);
                kt_json_free(weak);
                kt_json_free(item);
                kt_json_free(document);
                kt_json_free(results);
                query_error(error, "kt: out of memory");
                status = KT_QUERY_ERROR;
                goto done;
            }
            if (!kt_json_object_set(item, "weak", weak)) {
                kt_json_free(weak);
                kt_json_free(item);
                kt_json_free(document);
                kt_json_free(results);
                query_error(error, "kt: out of memory");
                status = KT_QUERY_ERROR;
                goto done;
            }
            if (!kt_json_array_push(results, item)) {
                kt_json_free(item);
                kt_json_free(document);
                kt_json_free(results);
                query_error(error, "kt: out of memory");
                status = KT_QUERY_ERROR;
                goto done;
            }
        }
        if (!kt_json_object_set(document, "results", results)) {
            kt_json_free(document);
            kt_json_free(results);
            query_error(error, "kt: out of memory");
            status = KT_QUERY_ERROR;
            goto done;
        }
        {
            char *text = kt_json_stringify(document, false);
            kt_json_free(document);
            if (text == NULL) {
                query_error(error, "kt: out of memory");
                status = KT_QUERY_ERROR;
                goto done;
            }
            (void)kt_strbuf_appendf(out, "%s\n", text);
            free(text);
        }
        status = adequate ? KT_QUERY_OK : KT_QUERY_MISS;
        goto done;
    }
    if (!session->pretty) {
        if (kt_strbuf_appendf(out, "%s=%zu/%zu adequate=%zu",
                              browse ? "leaves" : "matches", shown, row_count,
                              adequate_count) != 0) {
            query_error(error, "kt: out of memory");
            status = KT_QUERY_ERROR;
            goto done;
        }
        if (branch_label != NULL && branch_label[0] != '\0') {
            if (kt_strbuf_appendf(out, " branch=%s", branch_label) != 0) {
                query_error(error, "kt: out of memory");
                status = KT_QUERY_ERROR;
                goto done;
            }
        }
        if (kt_strbuf_append(out, " coverage=lexical") != 0 ||
                (start && kt_strbuf_appendf(out, " offset=%zu", start) != 0) ||
                (page && !branch_label && end < row_count &&
                 kt_strbuf_appendf(out, " next offset: %zu", end) != 0) ||
                kt_strbuf_append_char(out, '\n') != 0) {
            query_error(error, "kt: out of memory");
            status = KT_QUERY_ERROR;
            goto done;
        }
        for (index = start; index < end; index++) {
            const find_row *row = &rows[index];
            if (kt_strbuf_appendf(out, "%s:%s", row->label,
                                  row->relative) != 0)
                goto nomem_output;
            if (terms->len > 0) {
                if (kt_strbuf_appendf(out, "\tcoverage=%.0f%%%s",
                                      row->coverage * 100.0,
                                      row->coverage < min_coverage
                                          ? " weak" : "") != 0)
                    goto nomem_output;
            }
            if (strcmp(row->status, "green") != 0 || !session->lean) {
                if (kt_strbuf_appendf(out, "\t%s", row->status) != 0)
                    goto nomem_output;
            }
            if (row->excerpt[0] != '\0' &&
                kt_strbuf_appendf(out, "\t%s", row->excerpt) != 0)
                goto nomem_output;
            if (kt_strbuf_append_char(out, '\n') != 0)
                goto nomem_output;
        }
        status = adequate ? KT_QUERY_OK : KT_QUERY_MISS;
        goto done;
    }

    if (!adequate) {
        (void)kt_strbuf_append(
            out, "No sufficiently good matches; weak suggestions follow.\n\n");
    }
    {
        char *query = NULL;
        if (input_terms != NULL && input_terms->len > 0)
            query = join_vector(input_terms, " ");
        if (kt_strbuf_appendf(out, "%zu of %zu %s", shown, row_count,
                              browse ? "leaves" : "matches") != 0) {
            free(query);
            goto nomem_output;
        }
        if (query != NULL && query[0] != '\0') {
            if (kt_strbuf_appendf(out, " \xC2\xB7 %s", query) != 0) {
                free(query);
                goto nomem_output;
            }
        }
        free(query);
        if (page && !branch_label && end < row_count &&
                kt_strbuf_appendf(out, " (next page: --offset %zu)", end) != 0)
            goto nomem_output;
        if (kt_strbuf_append(out, "\n\n") != 0)
            goto nomem_output;
    }
    for (index = start; index < end; index++) {
        const find_row *row = &rows[index];
        if (kt_strbuf_appendf(out, "%zu. %s:%s  score %d\n", index + 1,
                              row->label, row->relative, row->score) != 0)
            goto nomem_output;
        if (terms->len > 0) {
            if (kt_strbuf_appendf(out, "   keyword coverage %.0f%%%s\n",
                                  row->coverage * 100.0,
                                  row->coverage < min_coverage
                                      ? " \xC2\xB7 weak suggestion" : "") != 0)
                goto nomem_output;
        }
        if (kt_strbuf_appendf(out, "   %s\n", row->status) != 0)
            goto nomem_output;
        if (row->excerpt[0] != '\0')
            append_wrapped(out, row->excerpt, 96, "   ");
        if (kt_strbuf_append_char(out, '\n') != 0)
            goto nomem_output;
    }
    (void)kt_strbuf_append(
        out, "Read complete leaf: kt open ROOT:<path> (local, global, or "
             "canonical root path)\n"
             "Check relevant proofs before relying on claims; search scores "
             "are not confidence.\n");
    if (!adequate) {
        (void)kt_strbuf_append(
            out, "Check alternate terms and scoped paths; if no leaf exists, "
                 "investigate and establish the answer.\n");
    }
    status = adequate ? KT_QUERY_OK : KT_QUERY_MISS;
    goto done;

nomem_output:
    query_error(error, "kt: out of memory");
    status = KT_QUERY_ERROR;

done:
    free_find_rows(rows, row_count);
    return status;
}

int kt_cmd_find(const kt_query_options_t *options, int local, int global,
                const char *root_value, const kt_strvec *terms,
                int limit, kt_find_page *page, double min_coverage,
                const char *branch_label,
                int browse, int json, kt_strbuf *out, char **error)
{
    kt_query_session session;
    kt_roots_t roots = { NULL, 0 };
    find_branch *branches = NULL;
    kt_strvec tokenized;
    char *joined;
    int status;

    if (out == NULL)
        return KT_ERROR_RESULT(error, "kt: output is required");
    if (page && page->offset < 0)
        return KT_ERROR_RESULT(error, "kt: --offset must be nonnegative");
    if (limit < 1)
        return KT_ERROR_RESULT(error, "kt: --limit must be positive");
    if (!(min_coverage > 0.0 && min_coverage <= 1.0))
        return KT_ERROR_RESULT(error,
                               "kt: --min-coverage must be greater than zero "
                               "and at most one");
    if (terms == NULL || terms->len == 0) {
        if (!browse)
            return KT_ERROR_RESULT(
                error, "kt: supply at least one word to search");
    }
    joined = terms != NULL ? join_vector(terms, " ") : kt_strdup("");
    if (joined == NULL)
        return KT_ERROR_RESULT(error, "kt: out of memory");
    if (words_from_text(joined, &tokenized) != 0) {
        free(joined);
        return KT_ERROR_RESULT(error, "kt: out of memory");
    }
    if (tokenized.len == 0 && !browse) {
        free(joined);
        kt_strvec_free(&tokenized);
        return KT_ERROR_RESULT(error, "kt: supply at least one word to search");
    }
    if (session_begin(&session, options, error) != 0) {
        free(joined);
        kt_strvec_free(&tokenized);
        return KT_QUERY_ERROR;
    }
    status = select_leaf_roots(&session, local, global, root_value, &roots, error);
    if (status != 0) {
        if (status != KT_QUERY_ACCESS)
            status = KT_QUERY_ERROR;
        goto done;
    }
    branches = calloc(roots.count, sizeof(*branches));
    if (branches == NULL) {
        query_error(error, "kt: out of memory");
        status = KT_QUERY_ERROR;
        goto done;
    }
    for (size_t i = 0; i < roots.count; i++) {
        branches[i].label = roots.items[i].label;
        branches[i].root = branches[i].branch = roots.items[i].path;
    }
    status = find_impl(&session, terms, &tokenized, limit, page, min_coverage,
                       branches, roots.count, browse, json, branch_label, out, error);
done:
    free(branches);
    kt_roots_free(&roots);
    session_end(&session);
    free(joined);
    kt_strvec_free(&tokenized);
    return status;
}

/* ------------------------------------------------------------------ */
/* grep                                                                */
/* ------------------------------------------------------------------ */

typedef struct {
    const char *start;
    size_t length;
    size_t match_offset;
} text_line;

static int split_lines(const char *text, size_t length, text_line **out,
                       size_t *count)
{
    text_line *lines = NULL;
    size_t capacity = 0;
    size_t used = 0;
    size_t start = 0;
    size_t index;

    *out = NULL;
    *count = 0;
    for (index = 0; index < length; index++) {
        if (text[index] != '\n')
            continue;
        if (used == capacity) {
            size_t next = capacity ? capacity * 2 : 16;
            text_line *grown = realloc(lines, next * sizeof(*grown));
            if (grown == NULL)
                return -1;
            lines = grown;
            capacity = next;
        }
        {
            size_t end = index;
            while (end > start && text[end - 1] == '\r')
                end--;
            lines[used].start = text + start;
            lines[used].length = end - start;
            used++;
        }
        start = index + 1;
    }
    if (start < length) {
        size_t end = length;
        while (end > start && text[end - 1] == '\r')
            end--;
        if (used == capacity) {
            size_t next = capacity ? capacity * 2 : 16;
            text_line *grown = realloc(lines, next * sizeof(*grown));
            if (grown == NULL) {
                free(lines);
                return -1;
            }
            lines = grown;
        }
        lines[used].start = text + start;
        lines[used].length = end - start;
        used++;
    }
    *out = lines;
    *count = used;
    return 0;
}

static int literal_match(const char *line, size_t length, const char *pattern,
                         int ignore_case, size_t *offset)
{
    size_t pattern_length = strlen(pattern);
    size_t index;
    size_t position;

    if (pattern_length == 0)
        return 1;
    if (pattern_length > length)
        return 0;
    for (index = 0; index + pattern_length <= length; index++) {
        for (position = 0; position < pattern_length; position++) {
            unsigned char first = (unsigned char)line[index + position];
            unsigned char second = (unsigned char)pattern[position];
            if (ignore_case) {
                if (first >= 'A' && first <= 'Z')
                    first = (unsigned char)(first - 'A' + 'a');
                if (second >= 'A' && second <= 'Z')
                    second = (unsigned char)(second - 'A' + 'a');
            }
            if (first != second)
                break;
        }
        if (position == pattern_length) {
            *offset = index;
            return 1;
        }
    }
    return 0;
}

static int regex_match(regex_t *regex, const char *line, size_t length,
                       size_t *offset)
{
    regmatch_t match;

    match.rm_so = 0;
    match.rm_eo = (regoff_t)length;
    if (regexec(regex, line, 1, &match, REG_STARTEND) != 0)
        return 0;
    *offset = (size_t)match.rm_so;
    return 1;
}

static char *context_text(const text_line *line)
{
    int has_text = 0;
    size_t index;

    /* Clip only the displayed text. Keep late matches visible even in a
     * single unbroken word, without splitting UTF-8 code points. */
    if (line->length > 240) {
        size_t start = line->match_offset > 64 ? line->match_offset - 64 : 0;
        size_t end = start + 232;
        kt_strbuf excerpt = KT_STRBUF_INIT;
        if (end > line->length)
            end = line->length;
        while (start < end && ((unsigned char)line->start[start] & 0xc0) == 0x80)
            start++;
        while (end < line->length && end > start &&
               ((unsigned char)line->start[end] & 0xc0) == 0x80)
            end--;
        if ((start && kt_strbuf_append(&excerpt, "… ") != 0) ||
            kt_strbuf_append_len(&excerpt, line->start + start, end - start) != 0 ||
            (end < line->length && kt_strbuf_append(&excerpt, " …") != 0)) {
            kt_strbuf_free(&excerpt);
            return NULL;
        }
        return kt_strbuf_detach(&excerpt);
    }
    for (index = 0; index < line->length; index++) {
        if (!isspace((unsigned char)line->start[index])) {
            has_text = 1;
            break;
        }
    }
    if (!has_text)
        return kt_strdup("");
    {
        char *copy = kt_strndup(line->start, line->length);
        char *text;
        if (copy == NULL)
            return NULL;
        text = shorten_text(copy, 240, " \xE2\x80\xA6");
        free(copy);
        return text;
    }
}

/* Translate the Python `re` escapes the reference accepts (notably \d, \w and
 * \s) into POSIX ERE bracket expressions. Other escapes pass through. */
static char *translate_regex(const char *pattern)
{
    kt_strbuf buffer = KT_STRBUF_INIT;
    size_t index;

    for (index = 0; pattern[index] != '\0'; index++) {
        if (pattern[index] == '\\' && pattern[index + 1] != '\0') {
            char escaped = pattern[++index];
            const char *replacement = NULL;
            switch (escaped) {
            case 'd': replacement = "[[:digit:]]"; break;
            case 'D': replacement = "[^[:digit:]]"; break;
            case 'w': replacement = "[[:alnum:]_]"; break;
            case 'W': replacement = "[^[:alnum:]_]"; break;
            case 's': replacement = "[[:space:]]"; break;
            case 'S': replacement = "[^[:space:]]"; break;
            default: break;
            }
            if (replacement != NULL) {
                if (kt_strbuf_append(&buffer, replacement) != 0)
                    goto fail;
            } else {
                if (kt_strbuf_append_len(&buffer, "\\", 1) != 0 ||
                    kt_strbuf_append_len(&buffer, &escaped, 1) != 0)
                    goto fail;
            }
        } else if (kt_strbuf_append_len(&buffer, &pattern[index], 1) != 0) {
            goto fail;
        }
    }
    return kt_strbuf_detach(&buffer);
fail:
    kt_strbuf_free(&buffer);
    return NULL;
}

int kt_cmd_grep(const kt_query_options_t *options, int local, int global,
                const char *root_value, const char *pattern,
                int regex_mode, int ignore_case, int files_only, int context,
                int limit, int offset, int json, kt_strbuf *out, char **error)
{
    kt_query_session session;
    kt_json_t *json_document = NULL;
    kt_json_t *json_matches = NULL;
    kt_roots_t allowed = { NULL, 0 };
    regex_t compiled;
    int have_regex = 0;
    size_t root_index;
    size_t found = 0;
    size_t printed = 0;
    int status = KT_QUERY_OK;

    if (out == NULL)
        return KT_ERROR_RESULT(error, "kt: output is required");
    if (pattern == NULL)
        return KT_ERROR_RESULT(error, "kt: pattern is required");
    if (limit < 1 || context < 0 || offset < 0)
        return KT_ERROR_RESULT(error,
                               "kt: --limit must be positive and --context and --offset "
                               "non-negative");
    if (regex_mode) {
        int flags = REG_EXTENDED | (ignore_case ? REG_ICASE : 0);
        char *translated = translate_regex(pattern);
        int result;
        if (translated == NULL)
            return KT_ERROR_RESULT(error, "kt: out of memory");
        result = regcomp(&compiled, translated, flags);
        free(translated);
        if (result != 0) {
            char message[256];
            regerror(result, &compiled, message, sizeof(message));
            return KT_ERROR_RESULT(error,
                                   "kt: invalid regular expression: %s",
                                   message);
        }
        have_regex = 1;
    }
    if (session_begin(&session, options, error) != 0) {
        if (have_regex)
            regfree(&compiled);
        return KT_QUERY_ERROR;
    }
    status = select_leaf_roots(&session, local, global, root_value, &allowed,
                               error);
    if (status != 0) {
        if (status != KT_QUERY_ACCESS)
            status = KT_QUERY_ERROR;
        goto done;
    }
    if (json) {
        json_document = kt_json_object();
        json_matches = kt_json_array();
        if (json_document == NULL || json_matches == NULL) {
            query_error(error, "kt: out of memory");
            status = KT_QUERY_ERROR;
            goto done;
        }
    }
    for (root_index = 0; root_index < allowed.count; root_index++) {
        const char *label = allowed.items[root_index].label;
        const char *root = allowed.items[root_index].path;
        kt_cache_inventory_t inventory;
        size_t path_index;

        if (kt_cache_inventory(session.cache, root, &inventory, error) != 0) {
            status = KT_QUERY_ERROR;
            goto done;
        }
        for (path_index = 0; path_index < inventory.count; path_index++) {
            const char *path = inventory.paths[path_index];
            const kt_cache_leaf_t *entry = NULL;
            char *cache_error_message = NULL;
            text_line *lines = NULL;
            size_t line_count = 0;
            size_t *hits = NULL;
            size_t hit_count = 0;
            size_t line_index;
            char *relative;
            kt_strbuf address = KT_STRBUF_INIT;

            if (!session_allows_canonical(&session, path))
                continue;
            if (kt_cache_leaf_get(session.cache, path, &entry,
                                  &cache_error_message) != 0) {
                free(cache_error_message);
                continue;
            }
            free(cache_error_message);
            if (split_lines(entry->raw, entry->raw_len, &lines,
                            &line_count) != 0) {
                query_error(error, "kt: out of memory");
                status = KT_QUERY_ERROR;
                goto done;
            }
            for (line_index = 0; line_index < line_count; line_index++) {
                text_line *line = &lines[line_index];
                line->match_offset = 0;
                int matched = have_regex
                    ? regex_match(&compiled, line->start, line->length,
                                  &line->match_offset)
                    : literal_match(line->start, line->length, pattern,
                                    ignore_case, &line->match_offset);
                if (!matched)
                    continue;
                {
                    size_t next = hit_count + 1;
                    size_t *grown = realloc(hits, next * sizeof(*grown));
                    if (grown == NULL) {
                        free(lines);
                        free(hits);
                        query_error(error, "kt: out of memory");
                        status = KT_QUERY_ERROR;
                        goto done;
                    }
                    hits = grown;
                    hits[hit_count++] = line_index;
                }
            }
            if (hit_count == 0) {
                free(lines);
                free(hits);
                continue;
            }
            relative = path_relative(path, root);
            if (relative == NULL) {
                free(lines);
                free(hits);
                continue;
            }
            if (kt_strbuf_appendf(&address, "%s:%s", label, relative) != 0) {
                free(relative);
                free(lines);
                free(hits);
                query_error(error, "kt: out of memory");
                status = KT_QUERY_ERROR;
                goto done;
            }
            if (files_only) {
                found++;
                if (found > (size_t)offset && printed < (size_t)limit) {
                    int emit_status = json
                        ? json_append_string(json_matches, address.data)
                        : (kt_strbuf_appendf(out, "%s\n", address.data) == 0
                               ? 0 : -1);
                    if (emit_status != 0) {
                        free(relative);
                        kt_strbuf_free(&address);
                        free(lines);
                        free(hits);
                        query_error(error, "kt: out of memory");
                        status = KT_QUERY_ERROR;
                        goto done;
                    }
                    printed++;
                }
            } else {
                /* Select the page before merging context windows. A later
                 * hit may already appear inside an earlier hit's context. */
                size_t first = found < (size_t)offset ? (size_t)offset - found : 0;
                size_t stop = first + ((size_t)limit - printed);
                size_t hit_index, next_line = 0, next_hit = first;
                if (stop > hit_count)
                    stop = hit_count;
                found += hit_count;
                for (hit_index = first; hit_index < stop; hit_index++) {
                    size_t hit = hits[hit_index];
                    size_t begin;
                    size_t end;
                    size_t line_number;

                    printed++;
                    begin = hit > (size_t)context ? hit - (size_t)context : 0;
                    end = hit + (size_t)context + 1;
                    if (end > line_count)
                        end = line_count;
                    if (begin < next_line)
                        begin = next_line;
                    next_line = end;
                    for (line_number = begin; line_number < end;
                         line_number++) {
                        char *text;
                        int emit_status = 0;
                        int is_hit = next_hit < stop && hits[next_hit] == line_number;
                        if (is_hit)
                            next_hit++;
                        text = context_text(&lines[line_number]);
                        if (text == NULL) {
                            emit_status = -1;
                        } else if (json) {
                            kt_json_t *item = kt_json_object();
                            if (item == NULL ||
                                    json_set_string(item, "address",
                                                    address.data) != 0 ||
                                    json_set_int(item, "line",
                                                 (int64_t)(line_number + 1))
                                        != 0 ||
                                    json_set_string(item, "text", text) != 0 ||
                                    json_set_bool(item, "hit",
                                                  is_hit) != 0 ||
                                    !kt_json_array_push(json_matches, item)) {
                                kt_json_free(item);
                                emit_status = -1;
                            }
                        } else if (kt_strbuf_appendf(
                                       out, "%s:%zu%c", address.data,
                                       line_number + 1,
                                       is_hit ? ':' : '-') != 0) {
                            emit_status = -1;
                        } else if (text[0] != '\0' &&
                                   kt_strbuf_appendf(out, " %s", text) != 0) {
                            emit_status = -1;
                        } else if (kt_strbuf_append_char(out, '\n') != 0) {
                            emit_status = -1;
                        }
                        free(text);
                        if (emit_status != 0) {
                            free(relative);
                            kt_strbuf_free(&address);
                            free(lines);
                            free(hits);
                            query_error(error, "kt: out of memory");
                            status = KT_QUERY_ERROR;
                            goto done;
                        }
                    }
                }
            }
            free(relative);
            kt_strbuf_free(&address);
            free(lines);
            free(hits);
        }
    }
    if (json) {
        if (json_set_int(json_document, "found", (int64_t)found) != 0 ||
                json_set_int(json_document, "printed", (int64_t)printed) != 0 ||
                json_set_int(json_document, "offset", offset) != 0 ||
                json_set_bool(json_document, "files_only", files_only) != 0 ||
                !kt_json_object_set(json_document,
                                    files_only ? "files" : "matches",
                                    json_matches)) {
            query_error(error, "kt: out of memory");
            status = KT_QUERY_ERROR;
            goto done;
        }
        json_matches = NULL;
        {
            char *text = kt_json_stringify(json_document, false);
            kt_json_free(json_document);
            json_document = NULL;
            if (text == NULL) {
                query_error(error, "kt: out of memory");
                status = KT_QUERY_ERROR;
                goto done;
            }
            (void)kt_strbuf_appendf(out, "%s\n", text);
            free(text);
        }
        status = found == 0 ? KT_QUERY_MISS : KT_QUERY_OK;
        goto done;
    }
    if (found == 0) {
        (void)kt_strbuf_append(
            out, "no_matches; grep is literal or regex text search, not "
                 "semantic; private roots excluded\n");
        status = KT_QUERY_MISS;
        goto done;
    }
    if (printed == 0) {
        (void)kt_strbuf_appendf(out, "(offset %d exhausted; %zu total)\n", offset, found);
    } else if (found > (size_t)offset + printed) {
        (void)kt_strbuf_appendf(
            out, "(showing %zu of %zu; next offset: %zu)\n",
            printed, found, (size_t)offset + printed);
    }
    status = KT_QUERY_OK;

done:
    kt_json_free(json_document);
    kt_json_free(json_matches);
    if (have_regex)
        regfree(&compiled);
    kt_roots_free(&allowed);
    session_end(&session);
    return status;
}

/* ------------------------------------------------------------------ */
/* question lookup                                                     */
/* ------------------------------------------------------------------ */

typedef struct {
    char *label;
    char *root;
    char *branch;
    size_t consumed;
} lookup_walk;

typedef struct {
    kt_query_session *session;
    const kt_strvec *terms;
    double min_coverage;
    int relevant;
} lookup_relevance;

static int lookup_relevance_leaf(void *opaque, const char *root,
                                 const char *branch, const char *path,
                                 char **error)
{
    lookup_relevance *context = opaque;
    const kt_cache_leaf_t *entry = NULL;
    char *cache_error_message = NULL;
    char *relative;
    char *haystack;
    double ratio;
    int status;

    status = kt_cache_leaf_get(context->session->cache, path, &entry,
                               &cache_error_message);
    if (status == 1) {
        free(cache_error_message);
        return 0;
    }
    if (status != 0) {
        free(cache_error_message);
        return query_error(error, "kt: out of memory");
    }
    free(cache_error_message);
    (void)root;
    relative = path_relative(path, branch);
    if (relative == NULL)
        return 0;
    haystack = malloc(strlen(relative) + strlen(entry->lower_body) + 2);
    if (haystack == NULL) {
        free(relative);
        return query_error(error, "kt: out of memory");
    }
    sprintf(haystack, "%s\n%s", relative, entry->lower_body);
    ratio = coverage_ratio(context->terms, haystack);
    free(haystack);
    free(relative);
    if (ratio >= context->min_coverage)
        context->relevant = 1;
    return 0;
}

static char *components_prefix(const kt_strvec *components, size_t depth)
{
    kt_strbuf buffer = KT_STRBUF_INIT;
    size_t index;

    for (index = 0; index < depth; index++) {
        if (index > 0 && kt_strbuf_append_char(&buffer, '/') != 0)
            goto fail;
        if (kt_strbuf_append(&buffer, components->items[index]) != 0)
            goto fail;
    }
    return kt_strbuf_detach(&buffer);

fail:
    kt_strbuf_free(&buffer);
    return NULL;
}

int kt_cmd_lookup(const kt_query_options_t *options, int local, int global,
                  const char *root_value, const kt_strvec *question,
                  int limit, double min_coverage, kt_find_page *page,
                  kt_strbuf *out,
                  kt_strbuf *err, char **error)
{
    kt_query_session session;
    kt_roots_t allowed = { NULL, 0 };
    kt_strvec components;
    kt_strvec terms;
    char *joined_question = NULL;
    lookup_walk *walked = NULL;
    size_t walked_count = 0;
    size_t depth = 0;
    int browse;
    int status = KT_QUERY_ERROR;
    size_t index;

    if (out == NULL)
        return KT_ERROR_RESULT(error, "kt: output is required");
    if (limit < 1)
        return KT_ERROR_RESULT(error, "kt: --limit must be positive");
    if (!(min_coverage > 0.0 && min_coverage <= 1.0))
        return KT_ERROR_RESULT(error,
                               "kt: --min-coverage must be greater than zero "
                               "and at most one");
    memset(&components, 0, sizeof(components));
    memset(&terms, 0, sizeof(terms));
    joined_question = question != NULL ? join_vector(question, " ")
                                       : kt_strdup("");
    if (joined_question == NULL)
        return KT_ERROR_RESULT(error, "kt: out of memory");
    if (components_from_text(joined_question, &components) != 0) {
        free(joined_question);
        return KT_ERROR_RESULT(error, "kt: out of memory");
    }
    free(joined_question);
    for (index = 0; index + 1 < components.len; index++) {
        if (strcmp(components.items[index], "_") == 0) {
            kt_strvec_free(&components);
            return KT_ERROR_RESULT(
                error, "kt: _ is a terminal branch-listing placeholder");
        }
    }
    browse = components.len > 0 &&
             strcmp(components.items[components.len - 1], "_") == 0;
    if (browse) {
        free(components.items[components.len - 1]);
        components.len--;
    }
    if (session_begin(&session, options, error) != 0) {
        kt_strvec_free(&components);
        return KT_QUERY_ERROR;
    }
    status = select_leaf_roots(&session, local, global, root_value, &allowed,
                               error);
    if (status != 0) {
        if (status != KT_QUERY_ACCESS)
            status = KT_QUERY_ERROR;
        goto done;
    }

    /* Full-sentence path without scanning anything. */
    if (components.len > 0 && !browse) {
        char *path_part = components_prefix(&components, components.len);
        if (path_part == NULL) {
            query_error(error, "kt: out of memory");
            goto done;
        }
        for (index = 0; index < allowed.count; index++) {
            kt_strbuf candidate_buffer = KT_STRBUF_INIT;
            char *candidate;
            char *resolved;
            char *relative;
            struct stat information;
            const kt_cache_leaf_t *entry = NULL;
            char *cache_error_message = NULL;
            kt_leaf_resolver resolver;
            kt_resolver_context resolver_context;
            char *shown = NULL;
            kt_leaf_error leaf_error;

            if (kt_strbuf_appendf(&candidate_buffer, "%s/%s.md",
                                  allowed.items[index].path, path_part) != 0) {
                kt_strbuf_free(&candidate_buffer);
                free(path_part);
                query_error(error, "kt: out of memory");
                goto done;
            }
            candidate = candidate_buffer.data;
            if (lstat(candidate, &information) != 0 ||
                    !S_ISREG(information.st_mode)) {
                kt_strbuf_free(&candidate_buffer);
                continue;
            }
            resolved = kt_resolve_path(candidate, NULL);
            if (resolved == NULL ||
                    !kt_path_is_relative_to(resolved,
                                            allowed.items[index].path) ||
                    !session_allows(&session, resolved)) {
                free(resolved);
                kt_strbuf_free(&candidate_buffer);
                continue;
            }
            free(resolved);
            relative = path_relative(candidate, allowed.items[index].path);
            if (relative == NULL) {
                kt_strbuf_free(&candidate_buffer);
                query_error(error, "kt: out of memory");
                free(path_part);
                goto done;
            }
            if (err != NULL) {
                (void)kt_strbuf_appendf(err, "kt: exact %s:%s%s\n",
                                        allowed.items[index].label,
                                        relative,
                                        session.lean ? "" :
                                        "; check relevant proofs before "
                                        "reliance");
            }
            if (kt_cache_leaf_get(session.cache, candidate, &entry,
                                  &cache_error_message) != 0) {
                free(cache_error_message);
                free(relative);
                kt_strbuf_free(&candidate_buffer);
                query_error(error, "kt: cannot read leaf");
                free(path_part);
                goto done;
            }
            free(cache_error_message);
            if (err != NULL)
                (void)kt_strbuf_appendf(err, "Revision: %s\n",
                                        entry->revision);
            resolver_init(&resolver, &resolver_context, &session);
            kt_leaf_error_clear(&leaf_error);
            if (kt_leaf_show(&resolver, candidate, entry->raw, session.lean,
                             &shown, &leaf_error) != KT_LEAF_OK) {
                query_error(error, "%s",
                            leaf_error.message[0] != '\0'
                                ? leaf_error.message : "kt: cannot render leaf");
                free(relative);
                kt_strbuf_free(&candidate_buffer);
                free(path_part);
                goto done;
            }
            append_stdout(out, shown);
            free(shown);
            free(relative);
            kt_strbuf_free(&candidate_buffer);
            status = KT_QUERY_OK;
            free(path_part);
            goto done;
        }
        free(path_part);
    }

    /* Consume directories word by word. */
    walked = calloc(allowed.count ? allowed.count : 1, sizeof(*walked));
    if (walked == NULL) {
        query_error(error, "kt: out of memory");
        goto done;
    }
    for (index = 0; index < allowed.count; index++) {
        char *branch = kt_strdup(allowed.items[index].path);
        size_t consumed = 0;
        size_t component_index;

        if (branch == NULL) {
            query_error(error, "kt: out of memory");
            goto done;
        }
        for (component_index = 0; component_index < components.len;
             component_index++) {
            char *child = kt_path_join(branch,
                                       components.items[component_index]);
            struct stat information;
            if (child == NULL) {
                free(branch);
                query_error(error, "kt: out of memory");
                goto done;
            }
            if (lstat(child, &information) != 0 ||
                    !S_ISDIR(information.st_mode)) {
                free(child);
                break;
            }
            free(branch);
            branch = child;
            consumed++;
        }
        walked[walked_count].label = kt_strdup(allowed.items[index].label);
        walked[walked_count].root = kt_strdup(allowed.items[index].path);
        walked[walked_count].branch = branch;
        walked[walked_count].consumed = consumed;
        if (walked[walked_count].label == NULL ||
                walked[walked_count].root == NULL) {
            free(walked[walked_count].label);
            free(walked[walked_count].root);
            free(branch);
            query_error(error, "kt: out of memory");
            goto done;
        }
        walked_count++;
        if (consumed > depth)
            depth = consumed;
    }

    {
        char *remaining = NULL;
        if (components.len > depth)
            remaining = components_prefix(&components, components.len);
        if (remaining != NULL && depth > 0) {
            /* components_prefix returned the full path; take the suffix. */
            char *prefix = components_prefix(&components, depth);
            const char *suffix;
            char *terms_text;
            if (prefix == NULL) {
                free(remaining);
                query_error(error, "kt: out of memory");
                goto done;
            }
            suffix = remaining + strlen(prefix);
            if (*suffix == '/')
                suffix++;
            terms_text = kt_strdup(suffix);
            free(prefix);
            free(remaining);
            if (terms_text == NULL) {
                query_error(error, "kt: out of memory");
                goto done;
            }
            if (words_from_text(terms_text, &terms) != 0) {
                free(terms_text);
                query_error(error, "kt: out of memory");
                goto done;
            }
            free(terms_text);
        } else if (remaining != NULL && depth == 0) {
            if (words_from_text(remaining, &terms) != 0) {
                free(remaining);
                query_error(error, "kt: out of memory");
                goto done;
            }
            free(remaining);
        }
    }

    for (;;) {
        find_branch *branches;
        size_t branch_count = 0;
        int relevant;
        char *prefix;

        branches = calloc(walked_count ? walked_count : 1,
                          sizeof(*branches));
        if (branches == NULL) {
            query_error(error, "kt: out of memory");
            goto done;
        }
        prefix = components_prefix(&components, depth);
        if (prefix == NULL) {
            free(branches);
            query_error(error, "kt: out of memory");
            goto done;
        }
        for (index = 0; index < walked_count; index++) {
            char *branch;
            if (walked[index].consumed < depth)
                continue;
            if (depth == 0) {
                branch = kt_strdup(walked[index].root);
            } else {
                kt_strbuf buffer = KT_STRBUF_INIT;
                char *base = prefix;
                if (kt_strbuf_appendf(&buffer, "%s/%s", walked[index].root,
                                      base) != 0) {
                    kt_strbuf_free(&buffer);
                    free(prefix);
                    free(branches);
                    query_error(error, "kt: out of memory");
                    goto done;
                }
                branch = kt_strbuf_detach(&buffer);
            }
            if (branch == NULL) {
                free(prefix);
                free(branches);
                query_error(error, "kt: out of memory");
                goto done;
            }
            branches[branch_count].label = walked[index].label;
            branches[branch_count].root = walked[index].root;
            branches[branch_count].branch = branch;
            branch_count++;
        }
        relevant = browse || terms.len == 0;
        if (!relevant) {
            for (index = 0; index < branch_count && !relevant; index++) {
                lookup_relevance relevance;
                relevance.session = &session;
                relevance.terms = &terms;
                relevance.min_coverage = min_coverage;
                relevance.relevant = 0;
                if (visit_branch_leaves(&session, branches[index].root,
                                        branches[index].branch,
                                        lookup_relevance_leaf, &relevance,
                                        error) != 0) {
                    size_t free_index;
                    for (free_index = 0; free_index < branch_count;
                         free_index++)
                        free((char *)branches[free_index].branch);
                    free(branches);
                    free(prefix);
                    goto done;
                }
                if (relevance.relevant)
                    relevant = 1;
            }
        }
        if (relevant || depth == 0) {
            char *label;
            int result;
            if (prefix[0] != '\0')
                label = prefix;
            else
                label = kt_strdup("(whole roots)");
            if (label == NULL) {
                size_t free_index;
                for (free_index = 0; free_index < branch_count; free_index++)
                    free((char *)branches[free_index].branch);
                free(branches);
                free(prefix);
                query_error(error, "kt: out of memory");
                goto done;
            }
            if (session.pretty)
                (void)kt_strbuf_appendf(out, "Search branch: %s\n\n", label);
            result = find_impl(&session, &terms, &terms, limit, page, min_coverage,
                               branches, branch_count, browse || terms.len == 0,
                               0, label, out, error);
            if (label != prefix)
                free(label);
            {
                size_t free_index;
                for (free_index = 0; free_index < branch_count; free_index++)
                    free((char *)branches[free_index].branch);
            }
            free(branches);
            free(prefix);
            status = result;
            goto done;
        }
        {
            size_t free_index;
            for (free_index = 0; free_index < branch_count; free_index++)
                free((char *)branches[free_index].branch);
        }
        free(branches);
        free(prefix);
        depth--;
        if (session.pretty && err != NULL) {
            char *next = components_prefix(&components, depth);
            (void)kt_strbuf_appendf(
                err, "kt: weak keyword coverage; widening to %s\n",
                next != NULL && next[0] != '\0' ? next : "whole roots");
            free(next);
        }
    }
    status = KT_QUERY_MISS;

done:
    if (walked != NULL) {
        for (index = 0; index < walked_count; index++) {
            free(walked[index].label);
            free(walked[index].root);
            free(walked[index].branch);
        }
        free(walked);
    }
    kt_strvec_free(&terms);
    kt_strvec_free(&components);
    kt_roots_free(&allowed);
    session_end(&session);
    return status;
}

/* ------------------------------------------------------------------ */
/* Root selection shared by find, grep, lookup, status and audit       */
/* ------------------------------------------------------------------ */

/* Returns 0, KT_QUERY_ACCESS, or -1 with *error set. */
static int select_leaf_roots(kt_query_session *session, int local, int global,
                             const char *root_value, kt_roots_t *out,
                             char **error)
{
    int selected = (local ? 1 : 0) + (global ? 1 : 0) +
                   (root_value != NULL ? 1 : 0);

    memset(out, 0, sizeof(*out));
    if (selected > 1) {
        query_error(error, "kt: select only one of --local, --global, or "
                           "--root");
        return -1;
    }
    if (local) {
        char *root = kt_local_root(session->cwd);
        int status;
        if (root == NULL)
            return query_error(error, "kt: out of memory");
        if (!kt_path_is_dir(root)) {
            free(root);
            query_error(error, "kt: no local knowledge root in the current "
                               "directory");
            return KT_QUERY_ACCESS;
        }
        status = session_require_root(session, root, "local", error);
        if (status == 0) {
            if (roots_append(out, "local", root) != 0) {
                query_error(error, "kt: out of memory");
                status = -1;
            } else {
                status = 0;
            }
        }
        free(root);
        return status;
    }
    if (global) {
        char *root = kt_global_knowledge_root();
        int status;
        if (root == NULL)
            return query_error(error, "kt: out of memory");
        status = session_require_root(session, root, "global", error);
        if (status == 0) {
            if (roots_append(out, "global", root) != 0) {
                query_error(error, "kt: out of memory");
                status = -1;
            }
        }
        free(root);
        return status;
    }
    if (root_value != NULL) {
        char *root = NULL;
        char *label = NULL;
        kt_roots_t available = { NULL, 0 };
        char *identity;
        int status;

        if (session_config(session, error) != 0)
            return -1;
        if (kt_resolve_access_root(&session->config, root_value, &root, &label,
                                   &available, error) != 0) {
            kt_roots_free(&available);
            free(root);
            free(label);
            return -1;
        }
        status = session_require_root(session, root, label, error);
        if (status == 0) {
            identity = kt_root_identity(root, session->cwd);
            /* Keep ownership and aliases query-local. Nested catalog roots
             * still win the deepest-owner check; default discovery is intact. */
            if (identity == NULL ||
                    (!kt_access_view_decision(session->view, root) &&
                     (session_discovered(session, error) != 0 ||
                      session_aliases(session, error) != 0 ||
                      roots_append(&session->discovered, identity, root) != 0 ||
                      roots_append(&session->aliases, root, root) != 0)) ||
                    roots_append(out, identity, root) != 0) {
                free(identity);
                query_error(error, "kt: out of memory");
                status = -1;
            } else {
                free(identity);
                session->authorized_selector = root;
                root = NULL;
            }
        }
        kt_roots_free(&available);
        free(root);
        free(label);
        return status;
    }
    if (session_allowed_roots(session, out, error) != 0)
        return -1;
    if (out->count == 0) {
        kt_roots_free(out);
        query_error(error, "kt: no accessible knowledge roots; review kt "
                           "access policies");
        return KT_QUERY_ACCESS;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* status                                                              */
/* ------------------------------------------------------------------ */

typedef struct {
    int not_brown;
    char *address;
    const char *state;
    char *reason;
    size_t sequence;
} status_row;

static int compare_status_rows(const void *left, const void *right,
                               void *opaque)
{
    const status_row *first = left;
    const status_row *second = right;
    int result;

    (void)opaque;
    if (first->not_brown != second->not_brown)
        return first->not_brown - second->not_brown;
    result = strcmp(first->address, second->address);
    if (result != 0)
        return result;
    result = strcmp(first->state, second->state);
    if (result != 0)
        return result;
    result = strcmp(first->reason, second->reason);
    if (result != 0)
        return result;
    if (first->sequence != second->sequence)
        return first->sequence < second->sequence ? -1 : 1;
    return 0;
}

static void free_status_rows(status_row *rows, size_t count)
{
    size_t index;
    for (index = 0; index < count; index++) {
        free(rows[index].address);
        free(rows[index].reason);
    }
    free(rows);
}

int kt_cmd_status(const kt_query_options_t *options, int local, int global,
                  const char *root, int json, kt_strbuf *out, char **error)
{
    kt_query_session session;
    kt_roots_t roots = { NULL, 0 };
    status_row *rows = NULL;
    size_t row_count = 0;
    size_t row_capacity = 0;
    size_t counts[3] = { 0, 0, 0 };
    size_t sequence = 0;
    time_t now = time(NULL);
    size_t root_index;
    int status = KT_QUERY_ERROR;

    if (out == NULL)
        return KT_ERROR_RESULT(error, "kt: output is required");
    if (session_begin(&session, options, error) != 0)
        return KT_QUERY_ERROR;
    status = select_leaf_roots(&session, local, global, root, &roots, error);
    if (status != 0) {
        session_end(&session);
        return status == KT_QUERY_ACCESS ? KT_QUERY_ACCESS : KT_QUERY_ERROR;
    }
    for (root_index = 0; root_index < roots.count; root_index++) {
        const char *label = roots.items[root_index].label;
        const char *root_path = roots.items[root_index].path;
        kt_cache_inventory_t inventory;
        size_t path_index;

        if (kt_cache_inventory(session.cache, root_path, &inventory,
                               error) != 0)
            goto done;
        for (path_index = 0; path_index < inventory.count; path_index++) {
            const char *path = inventory.paths[path_index];
            const kt_cache_leaf_t *entry = NULL;
            char *cache_error_message = NULL;
            kt_leaf_health health;
            kt_leaf_error leaf_error;
            char *relative;
            kt_strbuf address = KT_STRBUF_INIT;
            char *reason = NULL;
            status_row row;

            if (!session_allows_canonical(&session, path))
                continue;
            if (kt_cache_leaf_get(session.cache, path, &entry,
                                  &cache_error_message) != 0) {
                free(cache_error_message);
                continue;
            }
            free(cache_error_message);
            if (!has_nonspace(entry->raw))
                continue;
            kt_leaf_health_init(&health);
            kt_leaf_error_clear(&leaf_error);
            if (kt_leaf_health_get(entry->raw, now, &health,
                                   &leaf_error) != KT_LEAF_OK) {
                kt_leaf_health_free(&health);
                query_error(error, "kt: out of memory");
                goto done;
            }
            counts[(size_t)health.state]++;
            if (health.state == KT_LEAF_GREEN) {
                kt_leaf_health_free(&health);
                continue;
            }
            relative = path_relative(path, root_path);
            if (relative == NULL) {
                kt_leaf_health_free(&health);
                continue;
            }
            if (kt_strbuf_appendf(&address, "%s:%s", label,
                                  relative) != 0) {
                free(relative);
                kt_leaf_health_free(&health);
                query_error(error, "kt: out of memory");
                goto done;
            }
            free(relative);
            if (health.kind == KT_LEAF_HEALTH_MALFORMED) {
                reason = malloc(strlen(health.detail != NULL
                                           ? health.detail : "") + 32);
                if (reason == NULL) {
                    kt_strbuf_free(&address);
                    kt_leaf_health_free(&health);
                    query_error(error, "kt: out of memory");
                    goto done;
                }
                sprintf(reason, "malformed metadata: %s",
                        health.detail != NULL ? health.detail : "");
            } else if (health.kind == KT_LEAF_HEALTH_FALSIFIED) {
                reason = kt_strdup(
                    "brown: priority-one incident; report it to the user, "
                    "diagnose, repair, then re-check before other work");
            } else if (health.kind == KT_LEAF_HEALTH_DUE) {
                size_t needed = strlen(health.detail != NULL
                                           ? health.detail : "") + 96;
                reason = malloc(needed);
                if (reason != NULL)
                    snprintf(reason, needed,
                             "expired or due for re-verification (%s); review "
                             "the whole answer, then kt renew",
                             health.detail != NULL ? health.detail : "");
            } else {
                reason = kt_strdup(
                    "marked yellow for re-verification; review the whole "
                    "answer, then kt renew");
            }
            if (reason == NULL) {
                kt_strbuf_free(&address);
                kt_leaf_health_free(&health);
                query_error(error, "kt: out of memory");
                goto done;
            }
            if (row_count == row_capacity) {
                size_t next = row_capacity ? row_capacity * 2 : 16;
                status_row *grown = realloc(rows, next * sizeof(*grown));
                if (grown == NULL) {
                    free(reason);
                    kt_strbuf_free(&address);
                    kt_leaf_health_free(&health);
                    query_error(error, "kt: out of memory");
                    goto done;
                }
                rows = grown;
                row_capacity = next;
            }
            row.not_brown = health.state != KT_LEAF_BROWN;
            row.address = kt_strbuf_detach(&address);
            row.state = kt_leaf_state_name(health.state);
            row.reason = reason;
            row.sequence = sequence++;
            rows[row_count++] = row;
            kt_leaf_health_free(&health);
        }
    }
    if (row_count > 1)
        qsort_r(rows, row_count, sizeof(*rows), compare_status_rows, NULL);

    if (json) {
        kt_json_t *document = kt_json_object();
        kt_json_t *count_object = kt_json_object();
        kt_json_t *leaves = kt_json_array();
        size_t index;
        char *text;

        if (document == NULL || count_object == NULL || leaves == NULL) {
            kt_json_free(document);
            kt_json_free(count_object);
            kt_json_free(leaves);
            query_error(error, "kt: out of memory");
            goto done;
        }
        if (json_set_int(count_object, "green", (int64_t)counts[0]) != 0 ||
                json_set_int(count_object, "yellow", (int64_t)counts[1]) != 0 ||
                json_set_int(count_object, "brown", (int64_t)counts[2]) != 0 ||
                !kt_json_object_set(document, "counts", count_object)) {
            count_object = NULL;
            kt_json_free(document);
            kt_json_free(leaves);
            query_error(error, "kt: out of memory");
            goto done;
        }
        count_object = NULL;
        for (index = 0; index < row_count; index++) {
            kt_json_t *item = kt_json_object();
            if (item == NULL ||
                    json_set_string(item, "status", rows[index].state) != 0 ||
                    json_set_string(item, "address", rows[index].address) != 0 ||
                    json_set_string(item, "reason", rows[index].reason) != 0 ||
                    !kt_json_array_push(leaves, item)) {
                kt_json_free(item);
                kt_json_free(document);
                kt_json_free(leaves);
                query_error(error, "kt: out of memory");
                goto done;
            }
        }
        if (!kt_json_object_set(document, "leaves", leaves)) {
            kt_json_free(document);
            kt_json_free(leaves);
            query_error(error, "kt: out of memory");
            goto done;
        }
        text = kt_json_stringify(document, false);
        kt_json_free(document);
        if (text == NULL) {
            query_error(error, "kt: out of memory");
            goto done;
        }
        (void)kt_strbuf_appendf(out, "%s\n", text);
        free(text);
    } else {
        size_t index;
        for (index = 0; index < row_count; index++) {
            if (kt_strbuf_appendf(out, "%s\t%s\t%s\n", rows[index].state,
                                  rows[index].address,
                                  rows[index].reason) != 0) {
                query_error(error, "kt: out of memory");
                goto done;
            }
        }
        if (!counts[0] && !counts[1] && !counts[2] &&
                kt_strbuf_append(out, "No readable nonempty leaves in the selected scope.\n") != 0) {
            query_error(error, "kt: out of memory");
            goto done;
        }
        if (kt_strbuf_appendf(out, "green=%zu yellow=%zu brown=%zu\n",
                              counts[0], counts[1], counts[2]) != 0) {
            query_error(error, "kt: out of memory");
            goto done;
        }
    }
    status = KT_QUERY_OK;

done:
    free_status_rows(rows, row_count);
    kt_roots_free(&roots);
    session_end(&session);
    return status;
}

/* ------------------------------------------------------------------ */
/* audit                                                               */
/* ------------------------------------------------------------------ */

typedef struct {
    int not_quite;
    char *address;
    char *line;
    size_t sequence;
} audit_row;

static int compare_audit_rows(const void *left, const void *right,
                              void *opaque)
{
    const audit_row *first = left;
    const audit_row *second = right;
    int result;

    (void)opaque;
    if (first->not_quite != second->not_quite)
        return first->not_quite - second->not_quite;
    result = strcmp(first->address, second->address);
    if (result != 0)
        return result;
    result = strcmp(first->line, second->line);
    if (result != 0)
        return result;
    if (first->sequence != second->sequence)
        return first->sequence < second->sequence ? -1 : 1;
    return 0;
}

static void free_audit_rows(audit_row *rows, size_t count)
{
    size_t index;
    for (index = 0; index < count; index++) {
        free(rows[index].address);
        free(rows[index].line);
    }
    free(rows);
}

static kt_json_t *audit_json_item(const audit_row *row)
{
    kt_json_t *item = kt_json_object();
    kt_json_t *examples = NULL;
    char *copy = kt_strdup(row->line);
    char *fields[8];
    size_t field_count = 0;
    char *cursor = copy;

    if (item == NULL || copy == NULL) {
        kt_json_free(item);
        free(copy);
        return NULL;
    }
    while (cursor != NULL && field_count < 8) {
        char *tab = strchr(cursor, '\t');
        fields[field_count++] = cursor;
        if (tab == NULL) {
            cursor = NULL;
        } else {
            *tab = '\0';
            cursor = tab + 1;
        }
    }
    if (json_set_string(item, "line", row->line) != 0)
        goto fail;
    if (field_count >= 1 &&
            json_set_string(item, "severity", fields[0]) != 0)
        goto fail;
    if (field_count >= 2 &&
            json_set_string(item, "address", fields[1]) != 0)
        goto fail;
    {
        size_t index;
        for (index = 2; index < field_count; index++) {
            if (strncmp(fields[index], "words=", 6) == 0) {
                if (json_set_int(item, "words",
                                 strtoll(fields[index] + 6, NULL, 10)) != 0)
                    goto fail;
            } else if (strncmp(fields[index], "dates=", 6) == 0) {
                if (json_set_int(item, "dates",
                                 strtoll(fields[index] + 6, NULL, 10)) != 0)
                    goto fail;
            } else if (strncmp(fields[index], "examples=", 9) == 0) {
                const char *example = fields[index] + 9;
                examples = kt_json_array();
                if (examples == NULL)
                    goto fail;
                for (;;) {
                    const char *separator = strstr(example, " | ");
                    size_t length = separator != NULL
                                  ? (size_t)(separator - example)
                                  : strlen(example);
                    char *value = kt_strndup(example, length);
                    if (value == NULL ||
                            json_append_string(examples, value) != 0) {
                        free(value);
                        goto fail;
                    }
                    free(value);
                    if (separator == NULL)
                        break;
                    example = separator + 3;
                }
            }
        }
    }
    if (examples != NULL) {
        if (!kt_json_object_set(item, "examples", examples))
            goto fail;
        examples = NULL;
    }
    free(copy);
    return item;

fail:
    kt_json_free(examples);
    kt_json_free(item);
    free(copy);
    return NULL;
}

int kt_cmd_audit(const kt_query_options_t *options, int local, int global,
                 const char *root, int json, kt_strbuf *out, char **error)
{
    kt_query_session session;
    kt_roots_t roots = { NULL, 0 };
    kt_string_set seen;
    audit_row *rows = NULL;
    size_t row_count = 0;
    size_t row_capacity = 0;
    size_t scanned = 0;
    size_t suspect = 0;
    size_t quite = 0;
    size_t sequence = 0;
    size_t root_index;
    int status = KT_QUERY_ERROR;

    if (out == NULL)
        return KT_ERROR_RESULT(error, "kt: output is required");
    memset(&seen, 0, sizeof(seen));
    if (session_begin(&session, options, error) != 0)
        return KT_QUERY_ERROR;
    status = select_leaf_roots(&session, local, global, root, &roots, error);
    if (status != 0) {
        session_end(&session);
        return status == KT_QUERY_ACCESS ? KT_QUERY_ACCESS : KT_QUERY_ERROR;
    }
    for (root_index = 0; root_index < roots.count; root_index++) {
        const char *label = roots.items[root_index].label;
        const char *root_path = roots.items[root_index].path;
        kt_cache_inventory_t inventory;
        size_t path_index;

        if (kt_cache_inventory(session.cache, root_path, &inventory,
                               error) != 0)
            goto done;
        for (path_index = 0; path_index < inventory.count; path_index++) {
            const char *path = inventory.paths[path_index];
            const kt_cache_leaf_t *entry = NULL;
            char *cache_error_message = NULL;
            char *relative;
            kt_leaf_audit_result audit;
            kt_leaf_error leaf_error;
            int added;
            const char *severity;
            kt_strbuf address = KT_STRBUF_INIT;
            kt_strbuf line = KT_STRBUF_INIT;
            size_t example_index;

            if (!session_allows_canonical(&session, path))
                continue;
            if (kt_cache_leaf_get(session.cache, path, &entry,
                                  &cache_error_message) != 0) {
                free(cache_error_message);
                continue;
            }
            free(cache_error_message);
            if (!has_nonspace(entry->raw))
                continue;
            relative = path_relative(path, root_path);
            if (relative == NULL)
                continue;
            kt_leaf_audit_result_init(&audit);
            kt_leaf_error_clear(&leaf_error);
            if (kt_leaf_audit(relative, entry->body, &audit,
                              &leaf_error) != KT_LEAF_OK) {
                free(relative);
                kt_leaf_audit_result_free(&audit);
                query_error(error, "kt: out of memory");
                goto done;
            }
            free(relative);
            if (audit.exempt) {
                kt_leaf_audit_result_free(&audit);
                continue;
            }
            added = string_set_add(&seen, path);
            if (added < 0) {
                kt_leaf_audit_result_free(&audit);
                query_error(error, "kt: out of memory");
                goto done;
            }
            if (added == 0) {
                kt_leaf_audit_result_free(&audit);
                continue;
            }
            scanned++;
            if (audit.severity == KT_LEAF_AUDIT_CLEAN) {
                kt_leaf_audit_result_free(&audit);
                continue;
            }
            severity = kt_leaf_audit_severity_name(audit.severity);
            relative = path_relative(path, root_path);
            if (relative == NULL) {
                kt_leaf_audit_result_free(&audit);
                continue;
            }
            if (kt_strbuf_appendf(&address, "%s:%s", label,
                                  relative) != 0) {
                free(relative);
                kt_leaf_audit_result_free(&audit);
                query_error(error, "kt: out of memory");
                goto done;
            }
            free(relative);
            if (kt_strbuf_appendf(&line, "%s\t%s\twords=%zu\tdates=%zu",
                                  severity, address.data, audit.word_count,
                                  audit.date_count) != 0) {
                kt_strbuf_free(&address);
                kt_leaf_audit_result_free(&audit);
                query_error(error, "kt: out of memory");
                goto done;
            }
            if (audit.example_count > 0) {
                if (kt_strbuf_append(&line, "\texamples=") != 0)
                    goto audit_nomem;
                for (example_index = 0; example_index < audit.example_count;
                     example_index++) {
                    if (example_index > 0 &&
                            kt_strbuf_append(&line, " | ") != 0)
                        goto audit_nomem;
                    if (kt_strbuf_append(&line,
                                         audit.examples[example_index]) != 0)
                        goto audit_nomem;
                }
            }
            if (row_count == row_capacity) {
                size_t next = row_capacity ? row_capacity * 2 : 16;
                audit_row *grown = realloc(rows, next * sizeof(*grown));
                if (grown == NULL)
                    goto audit_nomem;
                rows = grown;
                row_capacity = next;
            }
            rows[row_count].not_quite =
                audit.severity != KT_LEAF_AUDIT_QUITE_SUSPECT;
            rows[row_count].address = kt_strbuf_detach(&address);
            rows[row_count].line = kt_strbuf_detach(&line);
            rows[row_count].sequence = sequence++;
            if (audit.severity == KT_LEAF_AUDIT_SUSPECT)
                suspect++;
            else
                quite++;
            row_count++;
            kt_leaf_audit_result_free(&audit);
            continue;

audit_nomem:
            kt_strbuf_free(&address);
            kt_strbuf_free(&line);
            kt_leaf_audit_result_free(&audit);
            query_error(error, "kt: out of memory");
            goto done;
        }
    }
    if (row_count > 1)
        qsort_r(rows, row_count, sizeof(*rows), compare_audit_rows, NULL);
    if (json) {
        kt_json_t *document = kt_json_object();
        kt_json_t *leaves = kt_json_array();
        size_t index;
        char *text;

        if (document == NULL || leaves == NULL) {
            kt_json_free(document);
            kt_json_free(leaves);
            query_error(error, "kt: out of memory");
            goto done;
        }
        if (json_set_int(document, "scanned", (int64_t)scanned) != 0 ||
                json_set_int(document, "suspect", (int64_t)suspect) != 0 ||
                json_set_int(document, "quite-suspect",
                             (int64_t)quite) != 0) {
            kt_json_free(document);
            kt_json_free(leaves);
            query_error(error, "kt: out of memory");
            goto done;
        }
        for (index = 0; index < row_count; index++) {
            kt_json_t *item = audit_json_item(&rows[index]);
            if (item == NULL || !kt_json_array_push(leaves, item)) {
                kt_json_free(item);
                kt_json_free(document);
                kt_json_free(leaves);
                query_error(error, "kt: out of memory");
                goto done;
            }
        }
        if (!kt_json_object_set(document, "leaves", leaves)) {
            kt_json_free(document);
            kt_json_free(leaves);
            query_error(error, "kt: out of memory");
            goto done;
        }
        text = kt_json_stringify(document, false);
        kt_json_free(document);
        if (text == NULL) {
            query_error(error, "kt: out of memory");
            goto done;
        }
        (void)kt_strbuf_appendf(out, "%s\n", text);
        free(text);
    } else {
        size_t index;
        for (index = 0; index < row_count; index++) {
            if (kt_strbuf_appendf(out, "%s\n", rows[index].line) != 0) {
                query_error(error, "kt: out of memory");
                goto done;
            }
        }
        if (kt_strbuf_appendf(out,
                              "scanned=%zu suspect=%zu quite-suspect=%zu\n",
                              scanned, suspect, quite) != 0) {
            query_error(error, "kt: out of memory");
            goto done;
        }
    }
    status = KT_QUERY_OK;

done:
    free_audit_rows(rows, row_count);
    string_set_free(&seen);
    kt_roots_free(&roots);
    session_end(&session);
    return status;
}

/* ------------------------------------------------------------------ */
/* open                                                                */
/* ------------------------------------------------------------------ */

static int copy_inline_records(const kt_inline_record *records, size_t count,
                               kt_inline_record **out)
{
    kt_inline_record *copied;
    size_t index;

    *out = NULL;
    if (count == 0)
        return 0;
    copied = calloc(count, sizeof(*copied));
    if (copied == NULL)
        return -1;
    for (index = 0; index < count; index++) {
        copied[index].address = kt_strdup(records[index].address != NULL
                                              ? records[index].address : "");
        copied[index].revision = kt_strdup(records[index].revision != NULL
                                               ? records[index].revision : "");
        if (copied[index].address == NULL || copied[index].revision == NULL) {
            size_t free_index;
            for (free_index = 0; free_index <= index; free_index++) {
                free(copied[free_index].address);
                free(copied[free_index].revision);
            }
            free(copied);
            return -1;
        }
    }
    *out = copied;
    return 0;
}

static void free_inline_records(kt_inline_record *records, size_t count)
{
    size_t index;
    for (index = 0; index < count; index++) {
        free(records[index].address);
        free(records[index].revision);
    }
    free(records);
}

static int open_json_output(kt_strbuf *out, const char *address,
                            const kt_cache_leaf_t *entry, const char *rendered,
                            const kt_inline_record *inlines,
                            size_t inline_count,
                            const kt_leaf_expansion *expansion,
                            int with_references, char **error)
{
    kt_json_t *document = kt_json_object();
    kt_json_t *inline_array = kt_json_array();
    char *text;

    if (document == NULL || inline_array == NULL) {
        kt_json_free(document);
        kt_json_free(inline_array);
        return query_error(error, "kt: out of memory");
    }
    if (json_set_string(document, "address", address) != 0 ||
            json_set_string(document, "stored", entry->raw) != 0 ||
            json_set_string(document, "source", entry->body) != 0 ||
            json_set_string(document, "rendered", rendered) != 0 ||
            json_set_string(document, "revision", entry->revision) != 0 ||
            json_inlines(inline_array, inlines, inline_count) != 0 ||
            !kt_json_object_set(document, "inlines", inline_array)) {
        kt_json_free(document);
        kt_json_free(inline_array);
        return query_error(error, "kt: out of memory");
    }
    inline_array = NULL;
    if (with_references && expansion != NULL) {
        kt_json_t *references = kt_json_array();
        kt_json_t *omitted = kt_json_array();
        size_t index;
        if (references == NULL || omitted == NULL) {
            kt_json_free(references);
            kt_json_free(omitted);
            kt_json_free(document);
            return query_error(error, "kt: out of memory");
        }
        for (index = 0; index < expansion->included_count; index++) {
            kt_json_t *item = kt_json_object();
            if (item == NULL ||
                    json_set_string(item, "address",
                                    expansion->included[index].address) != 0 ||
                    json_set_string(item, "revision",
                                    expansion->included[index].revision) != 0 ||
                    json_set_int(item, "depth",
                                 expansion->included[index].depth) != 0 ||
                    !kt_json_array_push(references, item)) {
                kt_json_free(item);
                kt_json_free(references);
                kt_json_free(omitted);
                kt_json_free(document);
                return query_error(error, "kt: out of memory");
            }
        }
        for (index = 0; index < expansion->omitted_count; index++) {
            if (json_append_string(omitted, expansion->omitted[index]) != 0) {
                kt_json_free(references);
                kt_json_free(omitted);
                kt_json_free(document);
                return query_error(error, "kt: out of memory");
            }
        }
        if (!kt_json_object_set(document, "references", references)) {
            kt_json_free(references);
            kt_json_free(omitted);
            kt_json_free(document);
            return query_error(error, "kt: out of memory");
        }
        if (!kt_json_object_set(document, "omitted", omitted)) {
            kt_json_free(omitted);
            kt_json_free(document);
            return query_error(error, "kt: out of memory");
        }
    }
    text = kt_json_stringify(document, false);
    kt_json_free(document);
    if (text == NULL)
        return query_error(error, "kt: out of memory");
    if (kt_strbuf_appendf(out, "%s\n", text) != 0) {
        free(text);
        return query_error(error, "kt: out of memory");
    }
    free(text);
    return 0;
}

int kt_cmd_open(const kt_query_options_t *options, const char *address,
                int raw, int json, int refs, size_t budget, kt_strbuf *out,
                kt_strbuf *err, char **error)
{
    kt_query_session session;
    kt_leaf_resolver resolver;
    kt_resolver_context resolver_context;
    kt_leaf_error leaf_error;
    const kt_cache_leaf_t *entry = NULL;
    char *cache_error_message = NULL;
    char *path = NULL;
    char *leaf_address = NULL;
    int status = KT_QUERY_ERROR;

    if (out == NULL)
        return KT_ERROR_RESULT(error, "kt: output is required");
    if (refs != 0 && raw)
        return KT_ERROR_RESULT(error,
                               "kt: --refs expands references and cannot be "
                               "combined with --raw");
    if (refs < 0 || refs > KT_LEAF_REFS_MAX_DEPTH)
        return KT_ERROR_RESULT(error, "kt: --refs must be between 0 and %d",
                               KT_LEAF_REFS_MAX_DEPTH);
    if (budget < 1 || budget > KT_LEAF_REFS_MAX_BUDGET)
        return KT_ERROR_RESULT(
            error, "kt: --refs-budget must be between 1 and %u bytes",
            (unsigned)KT_LEAF_REFS_MAX_BUDGET);
    if (session_begin(&session, options, error) != 0)
        return KT_QUERY_ERROR;
    {
        int resolve_status = resolve_leaf(&session, address, 1, &path, error);
        if (resolve_status != 0) {
            status = resolve_status == KT_QUERY_ACCESS
                   ? KT_QUERY_ACCESS : KT_QUERY_ERROR;
            goto done;
        }
    }
    {
        int leaf_status = kt_cache_leaf_get(session.cache, path, &entry,
                                            &cache_error_message);
        if (leaf_status != 0) {
            free(cache_error_message);
            query_error(error, "kt: cannot read leaf");
            goto done;
        }
        free(cache_error_message);
        cache_error_message = NULL;
    }
    resolver_init(&resolver, &resolver_context, &session);
    kt_leaf_error_clear(&leaf_error);
    if (session_address_for(&session, path, &leaf_address,
                            &leaf_error) != KT_LEAF_OK) {
        query_error(error, "%s",
                    leaf_error.message[0] != '\0'
                        ? leaf_error.message : "kt: cannot address leaf");
        goto done;
    }

    if (refs > 0) {
        kt_render_state *state;
        kt_leaf_expansion expansion;
        char *rendered = NULL;
        const kt_inline_record *inline_view = NULL;
        size_t inline_view_count = 0;
        kt_inline_record *inlines = NULL;
        size_t inline_count = 0;
        kt_strbuf final = KT_STRBUF_INIT;

        kt_leaf_expansion_init(&expansion);
        state = kt_leaf_render_state_new(&leaf_error);
        if (state == NULL) {
            query_error(error, "kt: out of memory");
            goto done;
        }
        if (kt_leaf_render(&resolver, path, entry->raw,
                           session.lean || json, state, &rendered,
                           &leaf_error) != KT_LEAF_OK) {
            kt_leaf_render_state_free(state);
            query_error(error, "%s",
                        leaf_error.message[0] != '\0'
                            ? leaf_error.message : "kt: cannot render leaf");
            goto done;
        }
        inline_view = kt_leaf_render_state_inlines(state, &inline_view_count);
        if (copy_inline_records(inline_view, inline_view_count,
                                &inlines) != 0) {
            free(rendered);
            kt_leaf_render_state_free(state);
            query_error(error, "kt: out of memory");
            goto done;
        }
        inline_count = inline_view_count;
        kt_leaf_render_state_free(state);
        kt_leaf_error_clear(&leaf_error);
        if (kt_leaf_expand_references(&resolver, path, entry->raw, inlines,
                                      inline_count, refs, budget, &expansion,
                                      &leaf_error) != KT_LEAF_OK) {
            free_inline_records(inlines, inline_count);
            free(rendered);
            kt_leaf_expansion_free(&expansion);
            query_error(error, "%s",
                        leaf_error.message[0] != '\0'
                            ? leaf_error.message
                            : "kt: cannot expand references");
            goto done;
        }
        if (expansion.appendix != NULL && expansion.appendix[0] != '\0') {
            strip_trailing_newlines(rendered);
            if (kt_strbuf_append(&final, rendered) != 0 ||
                    kt_strbuf_append_char(&final, '\n') != 0 ||
                    kt_strbuf_append(&final, expansion.appendix) != 0) {
                free_inline_records(inlines, inline_count);
                free(rendered);
                kt_leaf_expansion_free(&expansion);
                kt_strbuf_free(&final);
                query_error(error, "kt: out of memory");
                goto done;
            }
            free(rendered);
            rendered = kt_strbuf_detach(&final);
            if (rendered == NULL) {
                free_inline_records(inlines, inline_count);
                kt_leaf_expansion_free(&expansion);
                query_error(error, "kt: out of memory");
                goto done;
            }
        } else {
            kt_strbuf_free(&final);
        }
        if (json) {
            if (open_json_output(out, leaf_address, entry, rendered, inlines,
                                 inline_count, &expansion, 1, error) != 0) {
                free_inline_records(inlines, inline_count);
                free(rendered);
                kt_leaf_expansion_free(&expansion);
                goto done;
            }
        } else {
            if (err != NULL)
                (void)kt_strbuf_appendf(err, "Revision: %s\n",
                                        entry->revision);
            append_stdout(out, rendered);
        }
        free_inline_records(inlines, inline_count);
        free(rendered);
        kt_leaf_expansion_free(&expansion);
        status = KT_QUERY_OK;
        goto done;
    }

    if (json) {
        char *rendered = NULL;
        kt_inline_record *inlines = NULL;
        size_t inline_count = 0;

        if (raw) {
            if (kt_leaf_lean(entry->raw, leaf_address, &rendered,
                             &leaf_error) != KT_LEAF_OK) {
                query_error(error, "%s",
                            leaf_error.message[0] != '\0'
                                ? leaf_error.message
                                : "kt: cannot render leaf");
                goto done;
            }
        } else {
            kt_render_state *state =
                kt_leaf_render_state_new(&leaf_error);
            const kt_inline_record *inline_view = NULL;
            if (state == NULL) {
                query_error(error, "kt: out of memory");
                goto done;
            }
            if (kt_leaf_render(&resolver, path, entry->raw, 1, state,
                               &rendered, &leaf_error) != KT_LEAF_OK) {
                kt_leaf_render_state_free(state);
                query_error(error, "%s",
                            leaf_error.message[0] != '\0'
                                ? leaf_error.message
                                : "kt: cannot render leaf");
                goto done;
            }
            inline_view = kt_leaf_render_state_inlines(state, &inline_count);
            if (copy_inline_records(inline_view, inline_count,
                                    &inlines) != 0) {
                free(rendered);
                kt_leaf_render_state_free(state);
                query_error(error, "kt: out of memory");
                goto done;
            }
            kt_leaf_render_state_free(state);
        }
        if (open_json_output(out, leaf_address, entry, rendered, inlines,
                             inline_count, NULL, 0, error) != 0) {
            free(rendered);
            free_inline_records(inlines, inline_count);
            goto done;
        }
        free(rendered);
        free_inline_records(inlines, inline_count);
        status = KT_QUERY_OK;
        goto done;
    }

    if (err != NULL)
        (void)kt_strbuf_appendf(err, "Revision: %s\n", entry->revision);
    if (raw) {
        if (session.lean) {
            char *lean = NULL;
            if (kt_leaf_lean(entry->raw, leaf_address, &lean,
                             &leaf_error) != KT_LEAF_OK) {
                query_error(error, "%s",
                            leaf_error.message[0] != '\0'
                                ? leaf_error.message
                                : "kt: cannot render leaf");
                goto done;
            }
            append_stdout(out, lean);
            free(lean);
        } else {
            append_stdout(out, entry->raw);
        }
    } else {
        char *shown = NULL;
        if (kt_leaf_show(&resolver, path, entry->raw, session.lean, &shown,
                         &leaf_error) != KT_LEAF_OK) {
            query_error(error, "%s",
                        leaf_error.message[0] != '\0'
                            ? leaf_error.message : "kt: cannot render leaf");
            goto done;
        }
        append_stdout(out, shown);
        free(shown);
    }
    status = KT_QUERY_OK;

done:
    free(path);
    free(leaf_address);
    session_end(&session);
    return status;
}

/* ------------------------------------------------------------------ */
/* info                                                                */
/* ------------------------------------------------------------------ */

static int info_show_leaf(kt_query_session *session, kt_leaf_resolver *resolver,
                          const char *path, const char *address,
                          const char *text, kt_strbuf *out, char **error)
{
    char *shown = NULL;
    kt_leaf_error leaf_error;

    kt_leaf_error_clear(&leaf_error);
    if (kt_leaf_show(resolver, path, text, session->lean, &shown,
                     &leaf_error) != KT_LEAF_OK) {
        return query_error(error, "%s",
                           leaf_error.message[0] != '\0'
                               ? leaf_error.message
                               : "kt: cannot render leaf");
    }
    append_stdout(out, shown);
    free(shown);
    (void)address;
    return 0;
}

int kt_cmd_info(const kt_query_options_t *options, int no_prove, int tool_args,
                kt_strbuf *out, kt_strbuf *err, char **error)
{
    kt_query_session session;
    kt_leaf_resolver resolver;
    kt_resolver_context resolver_context;
    char *local_root = NULL;
    char *procedure = NULL;
    int has_root = 0;
    int printed = 0;
    int status = KT_QUERY_ERROR;
    size_t index;

    if (out == NULL)
        return KT_ERROR_RESULT(error, "kt: output is required");
    if (session_begin(&session, options, error) != 0)
        return KT_QUERY_ERROR;
    resolver_init(&resolver, &resolver_context, &session);
    local_root = kt_local_root(session.cwd);
    if (local_root == NULL) {
        query_error(error, "kt: out of memory");
        goto done;
    }
    has_root = kt_path_is_dir(local_root);
    if (has_root) {
        kt_access_t policy;
        if (session_root_policy(&session, local_root, "local", &policy, error) != 0)
            goto done;
        has_root = policy == KT_ACCESS_ALLOW;
    }
    {
        int resolve_status = resolve_leaf(&session,
                                          "global:how/to/use/knowledgetrees.md",
                                          0, &procedure, error);
        const kt_cache_leaf_t *entry = NULL;
        char *cache_error_message = NULL;
        if (resolve_status != 0) {
            status = resolve_status == KT_QUERY_ACCESS
                   ? KT_QUERY_ACCESS : KT_QUERY_ERROR;
            goto done;
        }
        if (kt_cache_leaf_get(session.cache, procedure, &entry,
                              &cache_error_message) != 0) {
            free(cache_error_message);
            query_error(error, "kt: cannot read leaf");
            goto done;
        }
        free(cache_error_message);
        if (kt_strbuf_append(
                out, "=== global:how/to/use/knowledgetrees.md ===\n") != 0) {
            query_error(error, "kt: out of memory");
            goto done;
        }
        if (info_show_leaf(&session, &resolver, procedure,
                           "global:how/to/use/knowledgetrees.md", entry->raw,
                           out, error) != 0)
            goto done;
    }
    {
        kt_roots_t orientations;
        if (session_config(&session, error) != 0)
            goto done;
        orientations = kt_ancestor_orientation_roots(&session.config,
                                                     session.cwd);
        for (index = 0; index < orientations.count; index++) {
            const char *label = orientations.items[index].label;
            const char *root = orientations.items[index].path;
            char *orientation_path = kt_path_join(root, "where/am/i.md");
            const kt_cache_leaf_t *entry = NULL;
            char *cache_error_message = NULL;
            if (orientation_path == NULL) {
                kt_roots_free(&orientations);
                query_error(error, "kt: out of memory");
                goto done;
            }
            if (!kt_path_is_file(orientation_path)) {
                if (kt_strbuf_appendf(
                        out, "=== kt note: %s knowledge root has no "
                             "where/am/i.md ===\n", label) != 0) {
                    free(orientation_path);
                    kt_roots_free(&orientations);
                    query_error(error, "kt: out of memory");
                    goto done;
                }
                free(orientation_path);
                continue;
            }
            if (kt_cache_leaf_get(session.cache, orientation_path, &entry,
                                  &cache_error_message) != 0) {
                free(cache_error_message);
                free(orientation_path);
                continue;
            }
            free(cache_error_message);
            if (kt_strbuf_appendf(out, "=== %s:where/am/i.md ===\n",
                                  label) != 0 ||
                    info_show_leaf(&session, &resolver, orientation_path,
                                   "", entry->raw, out, error) != 0) {
                free(orientation_path);
                kt_roots_free(&orientations);
                if (error != NULL && *error == NULL)
                    query_error(error, "kt: out of memory");
                goto done;
            }
            free(orientation_path);
            printed = 1;
        }
        kt_roots_free(&orientations);
    }
    if (!printed) {
        const char *reason =
            has_root
                ? "local knowledge root has no where/am/i.md (add one to "
                  "orient this project)"
                : "no accessible ancestor .knowledge orientation from ~ to "
                  "the current directory";
        char *global_orientation = NULL;
        int resolve_status;
        if (kt_strbuf_appendf(out, "=== kt note: %s; using the global root "
                                   "only ===\n", reason) != 0) {
            query_error(error, "kt: out of memory");
            goto done;
        }
        resolve_status = resolve_leaf(&session, "global:where/am/i.md",
                                      0, &global_orientation, error);
        if (resolve_status != 0) {
            (void)kt_strbuf_appendf(out,
                                    "=== global orientation unavailable: %s "
                                    "===\n",
                                    error != NULL && *error != NULL
                                        ? *error : "unavailable");
            if (error != NULL) {
                free(*error);
                *error = NULL;
            }
        } else {
            const kt_cache_leaf_t *entry = NULL;
            char *cache_error_message = NULL;
            if (kt_cache_leaf_get(session.cache, global_orientation, &entry,
                                  &cache_error_message) == 0 &&
                    kt_strbuf_append(
                        out, "=== global:where/am/i.md ===\n") == 0 &&
                    info_show_leaf(&session, &resolver, global_orientation,
                                   "global:where/am/i.md", entry->raw, out,
                                   error) == 0)
                printed = 1;
            free(cache_error_message);
        }
        free(global_orientation);
    }
    if (kt_strbuf_append(out, "=== kt dict ===\n") != 0) {
        query_error(error, "kt: out of memory");
        goto done;
    }
    if (dict_impl(&session, NULL, out, error) != 0)
        goto done;
    if (tool_args && (kt_strbuf_append_char(out, '\n') != 0 ||
                      kt_append_tool_reference(out) != 0 ||
                      kt_strbuf_append_char(out, '\n') != 0)) {
        query_error(error, "kt: cannot render tool signatures");
        goto done;
    }
    if (no_prove) {
        status = KT_QUERY_OK;
        goto done;
    }
    {
        const char *scope = has_root ? "--local" : "--global";
        if (kt_strbuf_appendf(out, "=== kt prove %s ===\n", scope) != 0) {
            query_error(error, "kt: out of memory");
            goto done;
        }
        if (session.options->prove != NULL) {
            status = session.options->prove(session.options->prove_context,
                                            scope, out, err, error);
            goto done;
        }
    }
    status = KT_QUERY_OK;

done:
    free(local_root);
    free(procedure);
    session_end(&session);
    return status;
}
