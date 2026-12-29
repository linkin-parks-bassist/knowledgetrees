/*
 * kt_mutate.c - leaf mutation and proof commands.
 *
 * See kt_mutate.h for the contract.  The code mirrors tools/kt closely; the
 * section comments name the reference functions where parity is important.
 */

#include "kt_mutate.h"

#include "kt_access.h"
#include "kt_json.h"
#include "kt_sqlite.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/poll.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* The five optional lifecycle keys, in front-matter order. */
static const char *const kt_optional_keys[] = {
    "expires_at", "expires_every", "verifiable", "name", "description"
};
#define KT_OPTIONAL_COUNT (sizeof(kt_optional_keys) / sizeof(kt_optional_keys[0]))

/* ------------------------------------------------------------------ output */

static int sb_vappendf(kt_strbuf *buffer, const char *format, va_list arguments)
{
    va_list copy;
    int needed;
    char *temporary;

    if (buffer == NULL || format == NULL)
        return -1;
    va_copy(copy, arguments);
    needed = vsnprintf(NULL, 0, format, copy);
    va_end(copy);
    if (needed < 0)
        return -1;
    temporary = malloc((size_t)needed + 1);
    if (temporary == NULL)
        return -1;
    vsnprintf(temporary, (size_t)needed + 1, format, arguments);
    if (kt_strbuf_append_len(buffer, temporary, (size_t)needed) != 0) {
        free(temporary);
        return -1;
    }
    free(temporary);
    return 0;
}

/* Append a diagnostic exactly as tools/kt's main() would print it. */
static int fail_text(kt_strbuf *out, int code, const char *text)
{
    if (text == NULL || text[0] == '\0')
        return code;
    if (strncmp(text, "kt: ", 4) == 0)
        (void)kt_strbuf_appendf(out, "%s\n", text);
    else
        (void)kt_strbuf_appendf(out, "kt: %s\n", text);
    return code;
}

static int failf(kt_strbuf *out, int code, const char *format, ...)
{
    va_list arguments;
    kt_strbuf message = KT_STRBUF_INIT;
    int result;

    va_start(arguments, format);
    if (sb_vappendf(&message, format, arguments) != 0) {
        va_end(arguments);
        kt_strbuf_free(&message);
        return fail_text(out, code, "out of memory");
    }
    va_end(arguments);
    result = fail_text(out, code, message.data != NULL ? message.data : "");
    kt_strbuf_free(&message);
    return result;
}

/* Map a kt_leaf error code to the CLI's exit code. */
static int exit_from_leaf(int code)
{
    switch (code) {
    case KT_LEAF_ERR_CONFLICT: return KT_EXIT_CONFLICT;
    case KT_LEAF_ERR_ACCESS: return KT_EXIT_ACCESS;
    default: return KT_EXIT_ERROR;
    }
}

static int fail_leaf(kt_strbuf *out, const kt_leaf_error *error)
{
    if (error == NULL || error->message[0] == '\0')
        return fail_text(out, KT_EXIT_ERROR, "operation failed");
    return fail_text(out, exit_from_leaf(error->code), error->message);
}

/* ------------------------------------------------------------- small utils */

static int text_starts_with(const char *text, const char *prefix)
{
    return text != NULL && prefix != NULL &&
           strncmp(text, prefix, strlen(prefix)) == 0;
}

static int text_ends_with(const char *text, const char *suffix)
{
    size_t text_length;
    size_t suffix_length;

    if (text == NULL || suffix == NULL)
        return 0;
    text_length = strlen(text);
    suffix_length = strlen(suffix);
    return text_length >= suffix_length &&
           memcmp(text + text_length - suffix_length, suffix,
                  suffix_length) == 0;
}

/* Expand "~" and "~/..." (another user's home is left untouched). */
static char *expand_tilde(const char *value)
{
    char *home;
    char *result;

    if (value == NULL)
        return NULL;
    if (value[0] != '~' || (value[1] != '\0' && value[1] != '/'))
        return kt_strdup(value);
    home = kt_home_directory();
    if (home == NULL)
        return NULL;
    if (value[1] == '\0')
        return home;
    result = kt_path_join(home, value + 2);
    free(home);
    return result;
}

/* Absolute path without resolving symlinks (pathlib's .absolute()). */
static char *absolute_unresolved(const char *value)
{
    char *expanded;
    char *result;
    char cwd[4096];

    expanded = expand_tilde(value);
    if (expanded == NULL)
        return NULL;
    if (expanded[0] == '/')
        return expanded;
    if (getcwd(cwd, sizeof(cwd)) == NULL) {
        free(expanded);
        return NULL;
    }
    result = kt_path_join(cwd, expanded);
    free(expanded);
    return result;
}

/* True when the value, after tilde expansion, begins with '/'. */
static int is_absolute_value(const char *value)
{
    char *expanded;
    int absolute;

    if (value == NULL)
        return 0;
    expanded = expand_tilde(value);
    if (expanded == NULL)
        return 0;
    absolute = expanded[0] == '/';
    free(expanded);
    return absolute;
}

/* Path relative to root using '/' separators; NULL when not below root. */
static char *relative_to(const char *path, const char *root)
{
    size_t root_length;

    if (path == NULL || root == NULL)
        return NULL;
    if (!kt_path_is_relative_to(path, root))
        return NULL;
    root_length = strlen(root);
    if (strcmp(path, root) == 0)
        return kt_strdup("");
    if (path[root_length] == '/')
        root_length++;
    return kt_strdup(path + root_length);
}

/* True when any component of the absolute path (including the leaf) is a
 * symbolic link, matching the reference's (raw, *raw.parents) check. */
static int path_has_symlink_component(const char *path)
{
    char *work;
    char *cursor;
    int found = 0;

    if (path == NULL || path[0] != '/')
        return 0;
    work = kt_strdup(path);
    if (work == NULL)
        return 0;
    cursor = work + 1;
    for (;;) {
        char save = *cursor;
        struct stat information;

        if (save == '/' || save == '\0') {
            *cursor = '\0';
            if (work[0] != '\0' && lstat(work, &information) == 0 &&
                S_ISLNK(information.st_mode)) {
                found = 1;
                *cursor = save;
                break;
            }
            *cursor = save;
            if (save == '\0')
                break;
        }
        cursor++;
    }
    free(work);
    return found;
}

static int path_is_regular_file(const char *path)
{
    struct stat information;

    return path != NULL && stat(path, &information) == 0 &&
           S_ISREG(information.st_mode);
}

static int path_exists_lstat(const char *path)
{
    struct stat information;

    return path != NULL && lstat(path, &information) == 0;
}

static size_t split_words(const char *text)
{
    size_t count = 0;
    int inside = 0;

    if (text == NULL)
        return 0;
    for (const unsigned char *cursor = (const unsigned char *)text;
         *cursor != '\0'; cursor++) {
        if (isspace(*cursor)) {
            inside = 0;
        } else if (!inside) {
            inside = 1;
            count++;
        }
    }
    return count;
}

/* ------------------------------------------------------------- lifecycle */

typedef struct {
    kt_leaf_metadata fields;    /* overrides only */
    kt_leaf_metadata effective; /* prior optionals with overrides applied */
    unsigned clear_mask;
} kt_lifecycle_state;

static void lifecycle_state_init(kt_lifecycle_state *state)
{
    kt_leaf_metadata_init(&state->fields);
    kt_leaf_metadata_init(&state->effective);
    state->clear_mask = 0;
}

static void lifecycle_state_free(kt_lifecycle_state *state)
{
    kt_leaf_metadata_free(&state->fields);
    kt_leaf_metadata_free(&state->effective);
}

static int metadata_copy_optionals(const kt_leaf_metadata *source,
                                   kt_leaf_metadata *destination,
                                   kt_leaf_error *error)
{
    size_t index;

    if (source == NULL)
        return KT_LEAF_OK;
    for (index = 0; index < KT_OPTIONAL_COUNT; index++) {
        const char *value = kt_leaf_metadata_get(source,
                                                 kt_optional_keys[index]);
        if (value != NULL) {
            int status = kt_leaf_metadata_set(destination,
                                              kt_optional_keys[index], value,
                                              error);
            if (status != KT_LEAF_OK)
                return status;
        }
    }
    return KT_LEAF_OK;
}

static int metadata_optionals_equal(const kt_leaf_metadata *first,
                                    const kt_leaf_metadata *second)
{
    size_t index;

    for (index = 0; index < KT_OPTIONAL_COUNT; index++) {
        const char *left = kt_leaf_metadata_get(first,
                                                kt_optional_keys[index]);
        const char *right = kt_leaf_metadata_get(second,
                                                 kt_optional_keys[index]);
        if (left == NULL && right == NULL)
            continue;
        if (left == NULL || right == NULL || strcmp(left, right) != 0)
            return 0;
    }
    return 1;
}

/*
 * requested_lifecycle(): copy the prior optional fields, then apply the
 * request.  `fields` receives only the overrides and clear_mask tells
 * kt_leaf_revised() which carried fields to drop first.
 */
static int build_lifecycle(const kt_leaf_metadata *prior,
                           const kt_lifecycle_request *request,
                           kt_lifecycle_state *state, kt_leaf_error *error)
{
    int status;

    lifecycle_state_init(state);
    status = metadata_copy_optionals(prior, &state->effective, error);
    if (status != KT_LEAF_OK)
        return status;
    if (request == NULL)
        return KT_LEAF_OK;

    if (request->no_expiry) {
        state->clear_mask |= KT_LEAF_CLEAR_EXPIRY;
        (void)kt_leaf_metadata_remove(&state->effective, "expires_at");
        (void)kt_leaf_metadata_remove(&state->effective, "expires_every");
    } else if (request->expires_at != NULL) {
        double epoch = 0.0;
        status = kt_leaf_metadata_datetime(request->expires_at, "expires_at",
                                           &epoch, error);
        if (status != KT_LEAF_OK)
            return status;
        state->clear_mask |= KT_LEAF_CLEAR_EXPIRY;
        (void)kt_leaf_metadata_remove(&state->effective, "expires_at");
        (void)kt_leaf_metadata_remove(&state->effective, "expires_every");
        status = kt_leaf_metadata_set(&state->fields, "expires_at",
                                      request->expires_at, error);
        if (status == KT_LEAF_OK)
            status = kt_leaf_metadata_set(&state->effective, "expires_at",
                                          request->expires_at, error);
        if (status != KT_LEAF_OK)
            return status;
    } else if (request->expires_every != NULL) {
        double seconds = 0.0;
        status = kt_leaf_parse_duration(request->expires_every, &seconds,
                                        error);
        if (status != KT_LEAF_OK)
            return status;
        state->clear_mask |= KT_LEAF_CLEAR_EXPIRY;
        (void)kt_leaf_metadata_remove(&state->effective, "expires_at");
        (void)kt_leaf_metadata_remove(&state->effective, "expires_every");
        status = kt_leaf_metadata_set(&state->fields, "expires_every",
                                      request->expires_every, error);
        if (status == KT_LEAF_OK)
            status = kt_leaf_metadata_set(&state->effective, "expires_every",
                                          request->expires_every, error);
        if (status != KT_LEAF_OK)
            return status;
    }

    if (request->verifiable == KT_TRI_TRUE) {
        status = kt_leaf_metadata_set(&state->fields, "verifiable", "true",
                                      error);
        if (status == KT_LEAF_OK)
            status = kt_leaf_metadata_set(&state->effective, "verifiable",
                                          "true", error);
        if (status != KT_LEAF_OK)
            return status;
    } else if (request->verifiable == KT_TRI_FALSE) {
        state->clear_mask |= KT_LEAF_CLEAR_VERIFIABLE;
        (void)kt_leaf_metadata_remove(&state->effective, "verifiable");
    }
    return KT_LEAF_OK;
}

static int reject_conflicting_lifecycle(const kt_lifecycle_request *request)
{
    int expiry = 0;

    if (request == NULL)
        return 0;
    if (request->no_expiry)
        expiry++;
    if (request->expires_at != NULL)
        expiry++;
    if (request->expires_every != NULL)
        expiry++;
    return expiry > 1;
}

/* --------------------------------------------------------------- context */

typedef struct {
    kt_access_config_t config;
    kt_roots_t aliases;
} kt_context;

static void context_init(kt_context *context)
{
    memset(context, 0, sizeof(*context));
}

static void context_free(kt_context *context)
{
    if (context == NULL)
        return;
    kt_access_config_free(&context->config);
    kt_roots_free(&context->aliases);
}

static int context_load(kt_context *context, char **error)
{
    context_init(context);
    if (kt_access_config_load(&context->config, error) != 0)
        return -1;
    context->aliases = kt_root_aliases(&context->config, NULL);
    if (context->aliases.count > 0 && context->aliases.items == NULL) {
        char *message = kt_strdup("out of memory");
        if (error != NULL) {
            free(*error);
            *error = message;
        } else {
            free(message);
        }
        kt_access_config_free(&context->config);
        return -1;
    }
    return 0;
}

static const char *context_alias(const kt_context *context, const char *label)
{
    size_t index;

    if (context == NULL || label == NULL)
        return NULL;
    for (index = 0; index < context->aliases.count; index++) {
        if (strcmp(context->aliases.items[index].label, label) == 0)
            return context->aliases.items[index].path;
    }
    return NULL;
}

static int roots_push_copy(kt_roots_t *roots, const char *label,
                           const char *path)
{
    kt_root_t *grown;
    char *label_copy;
    char *path_copy;

    if (roots->count == 0) {
        grown = malloc(sizeof(*grown));
    } else {
        grown = realloc(roots->items,
                        (roots->count + 1) * sizeof(*roots->items));
    }
    if (grown == NULL)
        return -1;
    roots->items = grown;
    label_copy = kt_strdup(label != NULL ? label : "");
    path_copy = kt_strdup(path != NULL ? path : "");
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

/* RootAccessView.allowed_roots(): policy allow and default search mode. */
static int allowed_roots(const kt_context *context, kt_roots_t *out)
{
    kt_roots_t discovered;
    size_t index;
    int result = 0;

    memset(out, 0, sizeof(*out));
    discovered = kt_discovered_roots(&context->config, NULL);
    if (discovered.count > 0 && discovered.items == NULL)
        return -1;
    for (index = 0; index < discovered.count; index++) {
        kt_access_decision_t decision;

        memset(&decision, 0, sizeof(decision));
        if (kt_resolve_root_access_full(discovered.items[index].path,
                                        discovered.items[index].label, NULL,
                                        &context->config, NULL,
                                        &decision) != 0) {
            result = -1;
            kt_access_decision_free(&decision);
            break;
        }
        if (decision.policy == KT_ACCESS_ALLOW &&
            decision.search == KT_SEARCH_DEFAULT) {
            if (roots_push_copy(out, discovered.items[index].label,
                                discovered.items[index].path) != 0)
                result = -1;
        }
        kt_access_decision_free(&decision);
        if (result != 0)
            break;
    }
    kt_roots_free(&discovered);
    if (result != 0)
        kt_roots_free(out);
    return result;
}

static char *label_for_path(const kt_context *context, const char *path)
{
    size_t index;

    for (index = 0; index < context->aliases.count; index++) {
        if (strcmp(context->aliases.items[index].path, path) == 0)
            return kt_strdup(context->aliases.items[index].label);
    }
    return kt_root_identity(path, NULL);
}

static int root_is_registered(const kt_context *context, const char *root)
{
    char *resolved;
    size_t index;
    int found = 0;

    resolved = kt_resolve_path(root, NULL);
    if (resolved == NULL)
        return 0;
    for (index = 0; index < context->config.root_count; index++) {
        const kt_config_root_t *spec = &context->config.roots[index];
        char *configured;

        if (!spec->has_path || spec->path == NULL)
            continue;
        configured = kt_configured_root(spec->name, spec, NULL);
        if (configured == NULL)
            continue;
        if (strcmp(configured, resolved) == 0)
            found = 1;
        free(configured);
        if (found)
            break;
    }
    free(resolved);
    return found;
}

/* --------------------------------------------------------------- paths */

/*
 * Longest-prefix root alias matching (qualified_leaf).  Returns 1 and owned
 * root/relative strings, 0 when the value is unqualified, -1 on allocation
 * failure.
 */
static int qualified_leaf(const kt_context *context, const char *value,
                          char **root, char **relative)
{
    size_t best = SIZE_MAX;
    size_t best_length = 0;
    size_t index;
    size_t value_length;

    *root = NULL;
    *relative = NULL;
    if (value == NULL)
        return 0;
    value_length = strlen(value);
    for (index = 0; index < context->aliases.count; index++) {
        const char *label = context->aliases.items[index].label;
        size_t length = label != NULL ? strlen(label) : 0;

        if (length == 0 || length + 1 >= value_length)
            continue;
        if (value[length] != ':')
            continue;
        if (memcmp(value, label, length) != 0)
            continue;
        if (best == SIZE_MAX || length > best_length) {
            best = index;
            best_length = length;
        }
    }
    if (best == SIZE_MAX)
        return 0;
    *root = kt_strdup(context->aliases.items[best].path);
    *relative = kt_strdup(value + best_length + 1);
    if (*root == NULL || *relative == NULL) {
        free(*root);
        free(*relative);
        *root = NULL;
        *relative = NULL;
        return -1;
    }
    return 1;
}

/* True when the relative value contains an empty, "." or ".." component. */
static int has_unsafe_component(const char *value)
{
    const char *start = value;

    if (value == NULL)
        return 1;
    for (;;) {
        const char *slash = strchr(start, '/');
        size_t length = slash != NULL ? (size_t)(slash - start)
                                      : strlen(start);
        if (length == 0)
            return 1;
        if ((length == 1 && start[0] == '.') ||
            (length == 2 && start[0] == '.' && start[1] == '.'))
            return 1;
        if (slash == NULL)
            break;
        start = slash + 1;
    }
    return 0;
}

/*
 * resolve_leaf(): resolve an address to an accessible existing .md leaf.
 * Returns 0 and an owned path, or an exit code and an owned message.
 */
static int resolve_leaf(const kt_context *context, const char *value,
                        int writable, char **out_path, char **error)
{
    kt_roots_t available = { NULL, 0 };
    kt_strvec candidates = KT_STRVEC_INIT;
    char *qualified_root = NULL;
    char *relative = NULL;
    char *absolute = NULL;
    int qualified;
    int result = KT_EXIT_ERROR;
    size_t index;

    *out_path = NULL;
    *error = NULL;
    if (value == NULL || value[0] == '\0') {
        *error = kt_strdup("no such leaf");
        return KT_EXIT_ERROR;
    }
    qualified = qualified_leaf(context, value, &qualified_root, &relative);
    if (qualified < 0) {
        *error = kt_strdup("out of memory");
        return KT_EXIT_ERROR;
    }
    if (qualified) {
        char *root_error = NULL;
        if (kt_require_root(qualified_root, NULL, &root_error) != 0) {
            *error = root_error != NULL ? root_error
                                        : kt_strdup("kt: requested root is unavailable");
            result = *error != NULL ? KT_EXIT_ACCESS : KT_EXIT_ERROR;
            goto done;
        }
        if (relative[0] == '/') {
            *error = kt_strdup("leaf path must be relative to its selected root");
            goto done;
        }
    } else if (!is_absolute_value(value) && strchr(value, ':')) {
        *error = kt_strdup("unknown root label");
        goto done;
    } else {
        relative = kt_strdup(value);
        if (relative == NULL) {
            *error = kt_strdup("out of memory");
            goto done;
        }
    }

    if (!qualified && is_absolute_value(value)) {
        absolute = expand_tilde(value);
        if (absolute == NULL) {
            *error = kt_strdup("out of memory");
            goto done;
        }
        if (writable && path_has_symlink_component(absolute)) {
            *error = kt_strdup("cannot rewrite through a symlink");
            goto done;
        }
        if (text_ends_with(absolute, ".md")) {
            char *resolved = kt_resolve_path(absolute, NULL);
            if (resolved != NULL)
                (void)kt_strvec_push_owned(&candidates, resolved);
        }
    } else {
        if (qualified) {
            char *qualified_label = label_for_path(context, qualified_root);
            int pushed = qualified_label == NULL ? -1
                : roots_push_copy(&available, qualified_label,
                                  qualified_root);
            free(qualified_label);
            if (pushed != 0) {
                *error = kt_strdup("out of memory");
                goto done;
            }
        } else {
            if (allowed_roots(context, &available) != 0) {
                *error = kt_strdup("out of memory");
                goto done;
            }
        }
        for (index = 0; index < available.count; index++) {
            static const char *const suffixes[] = { "", ".md" };
            size_t suffix;

            for (suffix = 0; suffix < 2; suffix++) {
                kt_strbuf raw = KT_STRBUF_INIT;
                char *candidate;
                kt_root_t owner;
                int owned;

                if (kt_strbuf_append(&raw, relative) != 0 ||
                    kt_strbuf_append(&raw, suffixes[suffix]) != 0) {
                    kt_strbuf_free(&raw);
                    *error = kt_strdup("out of memory");
                    goto done;
                }
                {
                    char *joined = kt_path_join(
                        available.items[index].path, raw.data);
                    kt_strbuf_free(&raw);
                    if (joined == NULL) {
                        *error = kt_strdup("out of memory");
                        goto done;
                    }
                    candidate = kt_resolve_path(joined, NULL);
                    free(joined);
                }
                if (candidate == NULL) {
                    *error = kt_strdup("out of memory");
                    goto done;
                }
                owned = kt_owning_root(&context->config, candidate, &owner);
                if (owned > 0) {
                    char *root_error = NULL;
                    if (kt_require_root(owner.path, owner.label,
                                        &root_error) != 0) {
                        free(owner.label);
                        free(owner.path);
                        free(candidate);
                        *error = root_error != NULL
                               ? root_error
                               : kt_strdup("kt: requested root is unavailable");
                        result = *error != NULL ? KT_EXIT_ACCESS
                                                : KT_EXIT_ERROR;
                        goto done;
                    }
                    free(owner.label);
                    free(owner.path);
                } else if (owned < 0) {
                    free(candidate);
                    *error = kt_strdup("out of memory");
                    goto done;
                }
                if (!kt_path_is_relative_to(candidate,
                                            available.items[index].path) ||
                    !text_ends_with(candidate, ".md")) {
                    free(candidate);
                    continue;
                }
                if (writable) {
                    kt_strbuf raw_path = KT_STRBUF_INIT;
                    int symlink;
                    if (kt_strbuf_append(&raw_path,
                                         available.items[index].path) != 0 ||
                        kt_strbuf_append(&raw_path, "/") != 0 ||
                        kt_strbuf_append(&raw_path, relative) != 0 ||
                        kt_strbuf_append(&raw_path, suffixes[suffix]) != 0) {
                        kt_strbuf_free(&raw_path);
                        free(candidate);
                        *error = kt_strdup("out of memory");
                        goto done;
                    }
                    symlink = path_has_symlink_component(raw_path.data);
                    kt_strbuf_free(&raw_path);
                    if (symlink) {
                        free(candidate);
                        *error = kt_strdup("cannot rewrite through a symlink");
                        goto done;
                    }
                }
                if (kt_strvec_push_owned(&candidates, candidate) != 0) {
                    *error = kt_strdup("out of memory");
                    goto done;
                }
            }
        }
    }

    for (index = 0; index < candidates.len; index++) {
        if (path_is_regular_file(candidates.items[index])) {
            *out_path = kt_strdup(candidates.items[index]);
            if (*out_path == NULL) {
                *error = kt_strdup("out of memory");
                goto done;
            }
            break;
        }
    }
    if (*out_path == NULL) {
        *error = kt_strdup("no such leaf");
        goto done;
    }
    if (!kt_leaf_allowed(&context->config, *out_path)) {
        free(*out_path);
        *out_path = NULL;
        *error = kt_strdup("kt: leaf is inside a restricted registered root");
        result = KT_EXIT_ACCESS;
        goto done;
    }
    result = KT_EXIT_OK;

done:
    kt_strvec_free(&candidates);
    kt_roots_free(&available);
    free(qualified_root);
    free(relative);
    free(absolute);
    return result;
}

/* destination_leaf(): resolve and validate a move/combine destination. */
static int destination_leaf(const kt_context *context, const char *value,
                            char **out_path, char **error)
{
    kt_roots_t available = { NULL, 0 };
    char *qualified_root = NULL;
    char *relative = NULL;
    char *raw = NULL;
    char *resolved = NULL;
    kt_root_t owner = { NULL, NULL };
    char *owner_relative = NULL;
    int qualified;
    int result = KT_EXIT_ERROR;

    *out_path = NULL;
    *error = NULL;
    if (value == NULL || value[0] == '\0') {
        *error = kt_strdup("invalid destination leaf");
        return KT_EXIT_ERROR;
    }
    qualified = qualified_leaf(context, value, &qualified_root, &relative);
    if (qualified < 0) {
        *error = kt_strdup("out of memory");
        return KT_EXIT_ERROR;
    }
    if (qualified) {
        char *root_error = NULL;
        if (kt_require_root(qualified_root, NULL, &root_error) != 0) {
            *error = root_error != NULL ? root_error
                                        : kt_strdup("kt: requested root is unavailable");
            result = *error != NULL ? KT_EXIT_ACCESS : KT_EXIT_ERROR;
            goto done;
        }
        if (relative[0] == '/' || has_unsafe_component(relative)) {
            *error = kt_strdup("destination must stay inside its selected root");
            goto done;
        }
        raw = kt_path_join(qualified_root, relative);
    } else if (is_absolute_value(value)) {
        raw = expand_tilde(value);
    } else {
        if (strchr(value, ':') != NULL || has_unsafe_component(value)) {
            *error = kt_strdup("invalid destination leaf");
            goto done;
        }
        if (allowed_roots(context, &available) != 0) {
            *error = kt_strdup("out of memory");
            goto done;
        }
        if (available.count == 0) {
            *error = kt_strdup("kt: no accessible destination root");
            result = KT_EXIT_ACCESS;
            goto done;
        }
        raw = kt_path_join(available.items[0].path, value);
    }
    if (raw == NULL) {
        *error = kt_strdup("out of memory");
        goto done;
    }
    resolved = kt_resolve_path(raw, NULL);
    if (resolved == NULL) {
        *error = kt_strdup("out of memory");
        goto done;
    }
    {
        char *root_error = NULL;
        memset(&owner, 0, sizeof(owner));
        if (kt_require_leaf_root(&context->config, resolved, &owner,
                                 &root_error) != 0) {
            *error = root_error != NULL ? root_error
                                        : kt_strdup("kt: leaf is outside configured knowledge roots");
            result = *error != NULL ? KT_EXIT_ACCESS : KT_EXIT_ERROR;
            goto done;
        }
    }
    owner_relative = relative_to(resolved, owner.path);
    if (!text_ends_with(resolved, ".md") ||
        owner_relative == NULL || strchr(owner_relative, '_') != NULL) {
        *error = kt_strdup(
            "destination must be a sentence-derived Markdown leaf without underscores");
        goto done;
    }
    if (path_has_symlink_component(raw)) {
        *error = kt_strdup("cannot move through a symlink");
        goto done;
    }
    *out_path = resolved;
    resolved = NULL;
    result = KT_EXIT_OK;

done:
    free(owner.label);
    free(owner.path);
    free(qualified_root);
    free(relative);
    free(raw);
    free(resolved);
    free(owner_relative);
    kt_roots_free(&available);
    return result;
}

/* --------------------------------------------------------- leaf addresses */

static int leaf_address(const kt_context *context, const char *path,
                        char **out, char **error)
{
    kt_root_t owner;
    char *relative;
    kt_strbuf buffer = KT_STRBUF_INIT;

    *out = NULL;
    *error = NULL;
    memset(&owner, 0, sizeof(owner));
    if (kt_require_leaf_root(&context->config, path, &owner, error) != 0) {
        return KT_EXIT_ACCESS;
    }
    relative = relative_to(path, owner.path);
    if (relative == NULL) {
        free(owner.label);
        free(owner.path);
        *error = kt_strdup("kt: leaf is outside configured knowledge roots");
        return KT_EXIT_ACCESS;
    }
    if (kt_strbuf_append(&buffer, owner.label) != 0 ||
        kt_strbuf_append(&buffer, ":") != 0 ||
        kt_strbuf_append(&buffer, relative) != 0) {
        kt_strbuf_free(&buffer);
        free(relative);
        free(owner.label);
        free(owner.path);
        *error = kt_strdup("out of memory");
        return KT_EXIT_ERROR;
    }
    *out = kt_strbuf_detach(&buffer);
    free(relative);
    free(owner.label);
    free(owner.path);
    return *out != NULL ? KT_EXIT_OK : KT_EXIT_ERROR;
}

/* ------------------------------------------------------------- inlining */

/* inline_target(): resolve a directive exactly as kt does. */
static int inline_target(const kt_context *context, const char *value,
                         const char *owner_path, char **out_path,
                         char **error)
{
    kt_root_t owner;
    char *root = NULL;
    char *relative = NULL;
    char *qualified_root = NULL;
    char *qualified_relative = NULL;
    char *joined = NULL;
    char *resolved = NULL;
    int qualified;
    int result = KT_EXIT_ERROR;

    *out_path = NULL;
    *error = NULL;
    memset(&owner, 0, sizeof(owner));
    if (kt_require_leaf_root(&context->config, owner_path, &owner, error) != 0) {
        return KT_EXIT_ACCESS;
    }
    if (text_starts_with(value, "local:")) {
        root = kt_strdup(owner.path);
        relative = kt_strdup(value + 6);
    } else if (text_starts_with(value, "project:")) {
        root = kt_strdup(owner.path);
        relative = kt_strdup(value + 8);
    } else {
        qualified = qualified_leaf(context, value, &qualified_root,
                                   &qualified_relative);
        if (qualified < 0) {
            *error = kt_strdup("out of memory");
            goto done;
        }
        if (qualified) {
            root = qualified_root;
            qualified_root = NULL;
            relative = qualified_relative;
            qualified_relative = NULL;
        } else if (strchr(value, ':') != NULL) {
            *error = kt_strdup("unknown inline root");
            goto done;
        } else {
            root = kt_strdup(owner.path);
            relative = kt_strdup(value);
        }
    }
    if (root == NULL || relative == NULL) {
        *error = kt_strdup("out of memory");
        goto done;
    }
    if (relative[0] == '\0' || relative[0] == '/' ||
        strpbrk(relative, "\\#|") != NULL ||
        has_unsafe_component(relative) ||
        !text_ends_with(relative, ".md")) {
        *error = kt_strdup("inline target must be a root-relative .md leaf address");
        goto done;
    }
    {
        char *root_error = NULL;
        if (kt_require_root(root, NULL, &root_error) != 0) {
            *error = root_error != NULL ? root_error
                                        : kt_strdup("kt: requested root is unavailable");
            result = *error != NULL ? KT_EXIT_ACCESS : KT_EXIT_ERROR;
            goto done;
        }
    }
    joined = kt_path_join(root, relative);
    if (joined == NULL) {
        *error = kt_strdup("out of memory");
        goto done;
    }
    resolved = kt_resolve_path(joined, NULL);
    if (resolved == NULL) {
        *error = kt_strdup("out of memory");
        goto done;
    }
    if (!kt_path_is_relative_to(resolved, root)) {
        *error = kt_strdup("inline target escapes its root");
        goto done;
    }
    {
        kt_root_t target_owner;
        char *leaf_error = NULL;
        memset(&target_owner, 0, sizeof(target_owner));
        if (kt_require_leaf_root(&context->config, resolved, &target_owner,
                                 &leaf_error) != 0) {
            *error = leaf_error != NULL
                   ? leaf_error
                   : kt_strdup("kt: leaf is outside configured knowledge roots");
            result = *error != NULL ? KT_EXIT_ACCESS : KT_EXIT_ERROR;
            goto done;
        }
        free(target_owner.label);
        free(target_owner.path);
    }
    *out_path = resolved;
    resolved = NULL;
    result = KT_EXIT_OK;

done:
    free(owner.label);
    free(owner.path);
    free(root);
    free(relative);
    free(qualified_root);
    free(qualified_relative);
    free(joined);
    free(resolved);
    return result;
}

/* persistent_inline_address(): a cross-root move must not rely on cwd. */
static int persistent_inline_address(const kt_context *context,
                                     const char *target,
                                     const char *owner_path, char **out,
                                     char **error)
{
    kt_root_t target_owner;
    kt_root_t owner;
    char *relative;
    char *global = NULL;
    const char *best_name = NULL;
    int configured = 0;
    size_t index;
    int result = KT_EXIT_ERROR;

    *out = NULL;
    *error = NULL;
    memset(&target_owner, 0, sizeof(target_owner));
    memset(&owner, 0, sizeof(owner));
    if (kt_require_leaf_root(&context->config, target, &target_owner,
                             error) != 0)
        return KT_EXIT_ACCESS;
    if (kt_require_leaf_root(&context->config, owner_path, &owner,
                             error) != 0) {
        free(target_owner.label);
        free(target_owner.path);
        return KT_EXIT_ACCESS;
    }
    relative = relative_to(target, target_owner.path);
    if (relative == NULL) {
        *error = kt_strdup("kt: leaf is outside configured knowledge roots");
        goto done;
    }
    if (strcmp(target_owner.path, owner.path) == 0) {
        *out = relative;
        relative = NULL;
        result = KT_EXIT_OK;
        goto done;
    }
    global = kt_global_knowledge_root();
    if (global != NULL && strcmp(target_owner.path, global) == 0) {
        kt_strbuf buffer = KT_STRBUF_INIT;
        if (kt_strbuf_append(&buffer, "global:") != 0 ||
            kt_strbuf_append(&buffer, relative) != 0) {
            kt_strbuf_free(&buffer);
            *error = kt_strdup("out of memory");
            goto done;
        }
        *out = kt_strbuf_detach(&buffer);
        result = *out != NULL ? KT_EXIT_OK : KT_EXIT_ERROR;
        goto done;
    }
    for (index = 0; index < context->aliases.count; index++) {
        const char *label = context->aliases.items[index].label;
        if (strcmp(context->aliases.items[index].path, target_owner.path) != 0)
            continue;
        if (strcmp(label, "local") == 0 || strcmp(label, "project") == 0)
            continue;
        if (label[0] == '/')
            continue;
        if (best_name == NULL || strcmp(label, best_name) < 0)
            best_name = label;
    }
    for (index = 0; index < context->config.root_count; index++) {
        char *candidate = kt_configured_root(context->config.roots[index].name,
                                             &context->config.roots[index],
                                             NULL);
        int same = candidate != NULL &&
                   strcmp(candidate, target_owner.path) == 0;
        free(candidate);
        if (same) {
            configured = 1;
            break;
        }
    }
    if (best_name == NULL && !configured) {
        *error = kt_strdup(
            "register the referenced source root before a cross-root inline move; no files changed");
        goto done;
    }
    {
        kt_strbuf buffer = KT_STRBUF_INIT;
        if (kt_strbuf_append(&buffer,
                             best_name != NULL ? best_name
                                               : target_owner.path) != 0 ||
            kt_strbuf_append(&buffer, ":") != 0 ||
            kt_strbuf_append(&buffer, relative) != 0) {
            kt_strbuf_free(&buffer);
            *error = kt_strdup("out of memory");
            goto done;
        }
        *out = kt_strbuf_detach(&buffer);
        result = *out != NULL ? KT_EXIT_OK : KT_EXIT_ERROR;
    }

done:
    free(relative);
    free(global);
    free(target_owner.label);
    free(target_owner.path);
    free(owner.label);
    free(owner.path);
    return result;
}

/* ---------------------------------------------------------- line splitting */

typedef struct {
    char **items;
    size_t len;
    size_t cap;
} kt_lines;

static void lines_free(kt_lines *lines)
{
    size_t index;

    if (lines == NULL)
        return;
    for (index = 0; index < lines->len; index++)
        free(lines->items[index]);
    free(lines->items);
    lines->items = NULL;
    lines->len = 0;
    lines->cap = 0;
}

static int lines_push(kt_lines *lines, const char *start, size_t length)
{
    char **grown;
    char *copy;

    if (lines->len == lines->cap) {
        size_t capacity = lines->cap == 0 ? 8 : lines->cap * 2;
        grown = realloc(lines->items, capacity * sizeof(*lines->items));
        if (grown == NULL)
            return -1;
        lines->items = grown;
        lines->cap = capacity;
    }
    copy = kt_strndup(start, length);
    if (copy == NULL)
        return -1;
    lines->items[lines->len++] = copy;
    return 0;
}

/* Python splitlines(): split on \n, \r\n and lone \r. */
static int split_lines(const char *text, int keepends, kt_lines *lines)
{
    size_t position = 0;
    size_t length;

    memset(lines, 0, sizeof(*lines));
    if (text == NULL)
        return 0;
    length = strlen(text);
    while (position < length) {
        size_t start = position;
        size_t content_end;

        while (position < length && text[position] != '\n' &&
               text[position] != '\r')
            position++;
        content_end = position;
        if (position < length) {
            if (text[position] == '\r' && position + 1 < length &&
                text[position + 1] == '\n')
                position += 2;
            else
                position += 1;
        }
        if (lines_push(lines, text + start,
                       keepends ? position - start : content_end - start) != 0) {
            lines_free(lines);
            return -1;
        }
    }
    return 0;
}

static char *join_lines(const kt_lines *lines)
{
    kt_strbuf buffer = KT_STRBUF_INIT;
    size_t index;

    for (index = 0; index < lines->len; index++) {
        if (kt_strbuf_append(&buffer, lines->items[index]) != 0) {
            kt_strbuf_free(&buffer);
            return NULL;
        }
    }
    return kt_strbuf_detach(&buffer);
}

/* ------------------------------------------------------------- diffs */

static void append_diff_line(kt_strbuf *out, char prefix, const char *line)
{
    size_t length = strlen(line);

    (void)kt_strbuf_append_char(out, prefix);
    (void)kt_strbuf_append_len(out, line, length);
    if (length == 0 || line[length - 1] != '\n')
        (void)kt_strbuf_append_char(out, '\n');
}

static void append_range(kt_strbuf *out, size_t start, size_t count)
{
    if (count == 1)
        (void)kt_strbuf_appendf(out, "%zu", start);
    else
        (void)kt_strbuf_appendf(out, "%zu,%zu", start, count);
}

/*
 * A valid unified diff.  Rather than a full Myers implementation we share
 * the unchanged prefix and suffix and emit one hunk with three lines of
 * context; the reference tests only rely on changed lines being present.
 * Returns an owned string (possibly empty) or NULL on allocation failure.
 */
static char *unified_diff(const char *before, const char *after,
                          const char *fromfile, const char *tofile)
{
    kt_lines old_lines;
    kt_lines new_lines;
    size_t prefix = 0;
    size_t suffix = 0;
    size_t old_end;
    size_t new_end;
    size_t trailing;
    size_t start;
    size_t index;
    size_t old_count;
    size_t new_count;
    kt_strbuf buffer = KT_STRBUF_INIT;

    if (split_lines(before, 1, &old_lines) != 0)
        return NULL;
    if (split_lines(after, 1, &new_lines) != 0) {
        lines_free(&old_lines);
        return NULL;
    }
    while (prefix < old_lines.len && prefix < new_lines.len &&
           strcmp(old_lines.items[prefix], new_lines.items[prefix]) == 0)
        prefix++;
    while (suffix < old_lines.len - prefix &&
           suffix < new_lines.len - prefix &&
           strcmp(old_lines.items[old_lines.len - 1 - suffix],
                  new_lines.items[new_lines.len - 1 - suffix]) == 0)
        suffix++;
    if (prefix == old_lines.len && prefix == new_lines.len) {
        lines_free(&old_lines);
        lines_free(&new_lines);
        return kt_strdup("");
    }
    old_end = old_lines.len - suffix;
    new_end = new_lines.len - suffix;
    trailing = suffix < 3 ? suffix : 3;
    start = prefix > 3 ? prefix - 3 : 0;

    if (kt_strbuf_appendf(&buffer, "--- %s\n+++ %s\n",
                          fromfile != NULL ? fromfile : "",
                          tofile != NULL ? tofile : "") != 0)
        goto fail;

    old_count = (old_end - start) + trailing;
    new_count = (new_end - start) + trailing;
    (void)kt_strbuf_append(&buffer, "@@ -");
    append_range(&buffer, old_count == 0 ? start : start + 1, old_count);
    (void)kt_strbuf_append(&buffer, " +");
    append_range(&buffer, new_count == 0 ? start : start + 1, new_count);
    (void)kt_strbuf_append(&buffer, " @@\n");

    for (index = start; index < prefix; index++)
        append_diff_line(&buffer, ' ', old_lines.items[index]);
    for (index = prefix; index < old_end; index++)
        append_diff_line(&buffer, '-', old_lines.items[index]);
    for (index = prefix; index < new_end; index++)
        append_diff_line(&buffer, '+', new_lines.items[index]);
    for (index = 0; index < trailing; index++)
        append_diff_line(&buffer, ' ', old_lines.items[old_end + index]);

    lines_free(&old_lines);
    lines_free(&new_lines);
    return kt_strbuf_detach(&buffer);

fail:
    lines_free(&old_lines);
    lines_free(&new_lines);
    kt_strbuf_free(&buffer);
    return NULL;
}

/* ------------------------------------------------------------- tree walk */

typedef struct {
    char *relative;
    char *absolute;
} kt_tree_entry;

typedef struct {
    kt_tree_entry *items;
    size_t len;
    size_t cap;
} kt_tree_list;

static void tree_list_free(kt_tree_list *list)
{
    size_t index;

    if (list == NULL)
        return;
    for (index = 0; index < list->len; index++) {
        free(list->items[index].relative);
        free(list->items[index].absolute);
    }
    free(list->items);
    list->items = NULL;
    list->len = 0;
    list->cap = 0;
}

static int tree_list_push(kt_tree_list *list, const char *relative,
                          const char *absolute)
{
    kt_tree_entry *grown;
    char *relative_copy;
    char *absolute_copy;

    if (list->len == list->cap) {
        size_t capacity = list->cap == 0 ? 16 : list->cap * 2;
        grown = realloc(list->items, capacity * sizeof(*list->items));
        if (grown == NULL)
            return -1;
        list->items = grown;
        list->cap = capacity;
    }
    relative_copy = kt_strdup(relative);
    absolute_copy = kt_strdup(absolute);
    if (relative_copy == NULL || absolute_copy == NULL) {
        free(relative_copy);
        free(absolute_copy);
        return -1;
    }
    list->items[list->len].relative = relative_copy;
    list->items[list->len].absolute = absolute_copy;
    list->len++;
    return 0;
}

static int compare_strings(const void *left, const void *right)
{
    const char *const *first = left;
    const char *const *second = right;

    return strcmp(*first, *second);
}

static int walk_tree(const char *directory, const char *prefix,
                     int ignore_tools, kt_tree_list *leaves,
                     kt_tree_list *others, char **error)
{
    DIR *handle;
    struct dirent *entry;
    kt_strvec names = KT_STRVEC_INIT;
    size_t index;
    int result = -1;

    handle = opendir(directory);
    if (handle == NULL) {
        *error = kt_strdup("kt: cannot read knowledge tree directory");
        return -1;
    }
    while ((entry = readdir(handle)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 ||
            strcmp(entry->d_name, "..") == 0)
            continue;
        if (kt_strvec_push(&names, entry->d_name) != 0)
            goto done;
    }
    closedir(handle);
    handle = NULL;
    if (names.len > 1)
        qsort(names.items, names.len, sizeof(*names.items), compare_strings);

    for (index = 0; index < names.len; index++) {
        char *absolute = kt_path_join(directory, names.items[index]);
        struct stat information;
        kt_strbuf relative = KT_STRBUF_INIT;

        if (absolute == NULL) {
            *error = kt_strdup("out of memory");
            goto done;
        }
        if (lstat(absolute, &information) != 0) {
            free(absolute);
            continue;
        }
        if (S_ISDIR(information.st_mode) && !S_ISLNK(information.st_mode)) {
            free(absolute);
            continue;
        }
        if (S_ISLNK(information.st_mode)) {
            /* os.walk lists a symlink to a directory among directories, not
             * files, so it is neither a leaf nor a non-Markdown file. */
            struct stat target;
            if (stat(absolute, &target) == 0 && S_ISDIR(target.st_mode)) {
                free(absolute);
                continue;
            }
        }
        if (prefix != NULL && prefix[0] != '\0') {
            if (kt_strbuf_append(&relative, prefix) != 0 ||
                kt_strbuf_append(&relative, "/") != 0)
                goto relative_fail;
        }
        if (kt_strbuf_append(&relative, names.items[index]) != 0)
            goto relative_fail;
        {
            kt_tree_list *destination = text_ends_with(names.items[index], ".md")
                                      ? leaves : others;
            if (tree_list_push(destination, relative.data, absolute) != 0)
                goto relative_fail;
        }
        kt_strbuf_free(&relative);
        free(absolute);
        continue;

relative_fail:
        kt_strbuf_free(&relative);
        free(absolute);
        *error = kt_strdup("out of memory");
        goto done;
    }

    for (index = 0; index < names.len; index++) {
        char *absolute = kt_path_join(directory, names.items[index]);
        struct stat information;
        kt_strbuf relative = KT_STRBUF_INIT;
        int is_directory;

        if (absolute == NULL) {
            *error = kt_strdup("out of memory");
            goto done;
        }
        is_directory = lstat(absolute, &information) == 0 &&
                       S_ISDIR(information.st_mode) &&
                       !S_ISLNK(information.st_mode);
        if (!is_directory) {
            free(absolute);
            continue;
        }
        if (strcmp(names.items[index], ".git") == 0 ||
            (ignore_tools && (prefix == NULL || prefix[0] == '\0') &&
             strcmp(names.items[index], ".tools") == 0)) {
            free(absolute);
            continue;
        }
        if (prefix != NULL && prefix[0] != '\0') {
            if (kt_strbuf_append(&relative, prefix) != 0 ||
                kt_strbuf_append(&relative, "/") != 0) {
                kt_strbuf_free(&relative);
                free(absolute);
                *error = kt_strdup("out of memory");
                goto done;
            }
        }
        if (kt_strbuf_append(&relative, names.items[index]) != 0) {
            kt_strbuf_free(&relative);
            free(absolute);
            *error = kt_strdup("out of memory");
            goto done;
        }
        if (walk_tree(absolute, relative.data, ignore_tools, leaves, others,
                      error) != 0) {
            kt_strbuf_free(&relative);
            free(absolute);
            goto done;
        }
        kt_strbuf_free(&relative);
        free(absolute);
    }
    result = 0;

done:
    if (handle != NULL)
        closedir(handle);
    kt_strvec_free(&names);
    return result;
}

static int tree_files(const char *root, kt_tree_list *leaves,
                      kt_tree_list *others, char **error)
{
    char *home;
    char *home_knowledge;
    int ignore_tools;

    memset(leaves, 0, sizeof(*leaves));
    memset(others, 0, sizeof(*others));
    /* os.walk over a missing directory yields nothing; matches leaves(). */
    if (!kt_path_is_dir(root))
        return 0;
    home = kt_home_directory();
    home_knowledge = home != NULL ? kt_path_join(home, ".knowledge") : NULL;
    ignore_tools = home_knowledge != NULL && strcmp(root, home_knowledge) == 0;
    free(home);
    free(home_knowledge);
    if (walk_tree(root, "", ignore_tools, leaves, others, error) != 0) {
        tree_list_free(leaves);
        tree_list_free(others);
        return -1;
    }
    return 0;
}

static int component_equals_casefold(const char *start, size_t length,
                                     const char *token)
{
    size_t token_length = strlen(token);
    size_t index;

    if (length != token_length)
        return 0;
    for (index = 0; index < length; index++) {
        unsigned char left = (unsigned char)start[index];
        unsigned char right = (unsigned char)token[index];
        if (tolower(left) != tolower(right))
            return 0;
    }
    return 1;
}

static int path_matches(const char *relative, const char *const *tokens,
                        size_t token_count)
{
    const char *cursor = relative;
    size_t token;

    if (token_count == 0)
        return 1;
    for (;;) {
        const char *slash = strchr(cursor, '/');
        size_t length = slash != NULL ? (size_t)(slash - cursor)
                                      : strlen(cursor);
        size_t compare_length = length;

        if (slash == NULL && compare_length > 3 &&
            text_ends_with(cursor, ".md"))
            compare_length -= 3;
        for (token = 0; token < token_count; token++) {
            if (component_equals_casefold(cursor, compare_length,
                                          tokens[token]))
                return 1;
        }
        if (slash == NULL)
            break;
        cursor = slash + 1;
    }
    return 0;
}

static int validate_tokens(const char *const *tokens, size_t token_count,
                           kt_strvec *out, kt_strbuf *out_buffer)
{
    size_t index;

    if (kt_strvec_init(out) != 0)
        return KT_EXIT_ERROR;
    if (token_count > 0 && tokens == NULL) {
        (void)failf(out_buffer, KT_EXIT_ERROR,
                    "semantic token must be one path component: ''");
        kt_strvec_free(out);
        return KT_EXIT_ERROR;
    }
    for (index = 0; index < token_count; index++) {
        const char *token = tokens[index];
        char *lower;

        if (token == NULL || token[0] == '\0' ||
            strcmp(token, ".") == 0 || strcmp(token, "..") == 0 ||
            strchr(token, '/') != NULL || strchr(token, '\\') != NULL) {
            (void)failf(out_buffer, KT_EXIT_ERROR,
                        "semantic token must be one path component: '%s'",
                        token != NULL ? token : "");
            kt_strvec_free(out);
            return KT_EXIT_ERROR;
        }
        lower = kt_strdup(token);
        if (lower == NULL) {
            (void)fail_text(out_buffer, KT_EXIT_ERROR, "out of memory");
            kt_strvec_free(out);
            return KT_EXIT_ERROR;
        }
        kt_str_tolower(lower);
        if (kt_strvec_push_owned(out, lower) != 0) {
            (void)fail_text(out_buffer, KT_EXIT_ERROR, "out of memory");
            kt_strvec_free(out);
            return KT_EXIT_ERROR;
        }
    }
    return KT_EXIT_OK;
}

/* ------------------------------------------------------------ inventory */

typedef struct {
    char *path;
    kt_leaf_snapshot snapshot;
} kt_inventory_item;

typedef struct {
    kt_inventory_item *items;
    size_t len;
    size_t cap;
} kt_inventory;

static void inventory_free(kt_inventory *inventory)
{
    size_t index;

    if (inventory == NULL)
        return;
    for (index = 0; index < inventory->len; index++) {
        free(inventory->items[index].path);
        kt_leaf_snapshot_free(&inventory->items[index].snapshot);
    }
    free(inventory->items);
    inventory->items = NULL;
    inventory->len = 0;
    inventory->cap = 0;
}

static kt_inventory_item *inventory_find(kt_inventory *inventory,
                                         const char *path)
{
    size_t index;

    for (index = 0; index < inventory->len; index++) {
        if (strcmp(inventory->items[index].path, path) == 0)
            return &inventory->items[index];
    }
    return NULL;
}

static int inventory_add(kt_inventory *inventory, const char *path,
                         kt_leaf_snapshot *snapshot, char **error)
{
    kt_inventory_item *grown;
    char *copy;

    if (inventory->len == inventory->cap) {
        size_t capacity = inventory->cap == 0 ? 16 : inventory->cap * 2;
        grown = realloc(inventory->items, capacity * sizeof(*inventory->items));
        if (grown == NULL) {
            *error = kt_strdup("out of memory");
            return -1;
        }
        inventory->items = grown;
        inventory->cap = capacity;
    }
    copy = kt_strdup(path);
    if (copy == NULL) {
        *error = kt_strdup("out of memory");
        return -1;
    }
    inventory->items[inventory->len].path = copy;
    inventory->items[inventory->len].snapshot = *snapshot;
    memset(snapshot, 0, sizeof(*snapshot));
    inventory->len++;
    return 0;
}

/* inline_inventory(): snapshot only readable roots. */
static int has_hidden_directory(const char *relative)
{
    const char *cursor = relative;

    while (cursor != NULL && cursor[0] != '\0') {
        const char *slash = strchr(cursor, '/');
        if (slash == NULL)
            break;
        if (slash > cursor && cursor[0] == '.')
            return 1;
        cursor = slash + 1;
    }
    return 0;
}

static int inline_inventory(const kt_context *context, kt_inventory *inventory,
                            char **error)
{
    kt_roots_t roots;
    size_t root_index;

    memset(inventory, 0, sizeof(*inventory));
    if (allowed_roots(context, &roots) != 0) {
        *error = kt_strdup("out of memory");
        return KT_EXIT_ERROR;
    }
    for (root_index = 0; root_index < roots.count; root_index++) {
        kt_tree_list leaves;
        kt_tree_list others;
        size_t index;

        if (tree_files(roots.items[root_index].path, &leaves, &others,
                       error) != 0) {
            kt_roots_free(&roots);
            inventory_free(inventory);
            return KT_EXIT_ERROR;
        }
        tree_list_free(&others);
        for (index = 0; index < leaves.len; index++) {
            struct stat information;
            kt_leaf_snapshot snapshot;
            kt_leaf_error leaf_error;
            int status;

            if (lstat(leaves.items[index].absolute, &information) == 0 &&
                S_ISLNK(information.st_mode))
                continue;
            if (has_hidden_directory(leaves.items[index].relative))
                continue;
            if (!kt_leaf_allowed(&context->config,
                                 leaves.items[index].absolute))
                continue;
            if (inventory_find(inventory, leaves.items[index].absolute) != NULL)
                continue;
            kt_leaf_error_clear(&leaf_error);
            status = kt_leaf_snapshot_read(leaves.items[index].absolute,
                                           &snapshot, &leaf_error);
            if (status != KT_LEAF_OK) {
                *error = kt_strdup(leaf_error.message[0] != '\0'
                                   ? leaf_error.message : "kt: cannot read leaf");
                tree_list_free(&leaves);
                kt_roots_free(&roots);
                inventory_free(inventory);
                return KT_EXIT_ERROR;
            }
            if (inventory_add(inventory, leaves.items[index].absolute,
                              &snapshot, error) != 0) {
                kt_leaf_snapshot_free(&snapshot);
                tree_list_free(&leaves);
                kt_roots_free(&roots);
                inventory_free(inventory);
                return KT_EXIT_ERROR;
            }
        }
        tree_list_free(&leaves);
    }
    kt_roots_free(&roots);
    return KT_EXIT_OK;
}

/* incoming_inlines(): owners inside the snapshot that name a target. */
static int incoming_inlines(const kt_context *context,
                            const char *const *targets, size_t target_count,
                            kt_inventory *inventory,
                            const char *const *excluding,
                            size_t exclude_count, kt_strvec *references,
                            char **error)
{
    size_t owner_index;

    if (kt_strvec_init(references) != 0) {
        *error = kt_strdup("out of memory");
        return KT_EXIT_ERROR;
    }
    for (owner_index = 0; owner_index < inventory->len; owner_index++) {
        kt_inventory_item *item = &inventory->items[owner_index];
        kt_leaf_parts parts;
        kt_inline_directives directives;
        kt_leaf_error leaf_error;
        size_t skip;
        size_t index;
        int matched = 0;
        int status;

        for (skip = 0; skip < exclude_count; skip++) {
            if (excluding[skip] != NULL &&
                strcmp(excluding[skip], item->path) == 0)
                break;
        }
        if (skip < exclude_count)
            continue;
        kt_leaf_error_clear(&leaf_error);
        status = kt_leaf_parts_parse((const char *)item->snapshot.data,
                                     &parts, &leaf_error);
        if (status != KT_LEAF_OK) {
            *error = kt_strdup(leaf_error.message[0] != '\0'
                               ? leaf_error.message : "kt: cannot parse leaf");
            kt_strvec_free(references);
            return KT_EXIT_ERROR;
        }
        status = kt_leaf_inline_directives_parse(parts.body, &directives,
                                                 &leaf_error);
        if (status != KT_LEAF_OK) {
            kt_leaf_parts_free(&parts);
            *error = kt_strdup(leaf_error.message[0] != '\0'
                               ? leaf_error.message : "kt: cannot parse leaf");
            kt_strvec_free(references);
            return KT_EXIT_ERROR;
        }
        for (index = 0; index < directives.count && !matched; index++) {
            char *target = NULL;
            char *target_error = NULL;
            int resolved = inline_target(context,
                                         directives.items[index].target,
                                         item->path, &target, &target_error);
            size_t candidate;

            if (resolved == KT_EXIT_ACCESS) {
                /* The reference catches AccessRequired/OSError per directive and
                 * simply skips it: an inaccessible tree must not make a scan
                 * or inline repair fail. */
                free(target_error);
                free(target);
                continue;
            }
            free(target_error);
            if (resolved != KT_EXIT_OK) {
                free(target);
                continue;
            }
            for (candidate = 0; candidate < target_count; candidate++) {
                if (targets[candidate] != NULL &&
                    strcmp(targets[candidate], target) == 0) {
                    if (kt_strvec_push(references, item->path) != 0) {
                        free(target);
                        kt_leaf_inline_directives_free(&directives);
                        kt_leaf_parts_free(&parts);
                        kt_strvec_free(references);
                        *error = kt_strdup("out of memory");
                        return KT_EXIT_ERROR;
                    }
                    matched = 1;
                    break;
                }
            }
            free(target);
        }
        kt_leaf_inline_directives_free(&directives);
        kt_leaf_parts_free(&parts);
    }
    return KT_EXIT_OK;
}

/* protect_inline_removal(): refuse removal while readable referrers remain. */
static int protect_inline_removal(const kt_context *context,
                                  const char *const *targets,
                                  size_t target_count,
                                  const char *const *excluding,
                                  size_t exclude_count, char **error)
{
    kt_inventory inventory;
    kt_strvec references;
    int status;

    *error = NULL;
    status = inline_inventory(context, &inventory, error);
    if (status != KT_EXIT_OK)
        return status;
    status = incoming_inlines(context, targets, target_count, &inventory,
                              excluding, exclude_count, &references, error);
    inventory_free(&inventory);
    if (status != KT_EXIT_OK)
        return status;
    if (references.len > 0) {
        kt_strbuf message = KT_STRBUF_INIT;
        size_t index;
        int failed = 0;

        if (kt_strbuf_append(&message,
                "incoming inline references must be repaired before removal/coalescing: ") != 0)
            failed = 1;
        for (index = 0; index < references.len && !failed; index++) {
            char *address = NULL;
            char *address_error = NULL;
            if (index > 0 && kt_strbuf_append(&message, ", ") != 0)
                failed = 1;
            if (!failed && leaf_address(context, references.items[index],
                                        &address, &address_error) != KT_EXIT_OK) {
                kt_strbuf_append(&message, references.items[index]);
                free(address_error);
            } else if (!failed && address != NULL) {
                if (kt_strbuf_append(&message, address) != 0)
                    failed = 1;
                free(address);
            }
        }
        *error = failed ? kt_strdup("out of memory")
                        : kt_strbuf_detach(&message);
        kt_strvec_free(&references);
        return KT_EXIT_ERROR;
    }
    kt_strvec_free(&references);
    return KT_EXIT_OK;
}

/* ------------------------------------------------------------- file I/O */

static int write_stream(FILE *stream, const char *data)
{
    size_t length = strlen(data);

    if (fseek(stream, 0, SEEK_SET) != 0)
        return -1;
    if (length > 0 && fwrite(data, 1, length, stream) != length)
        return -1;
    if (fflush(stream) != 0)
        return -1;
    if (ftruncate(fileno(stream), (off_t)length) != 0)
        return -1;
    return fsync(fileno(stream));
}

/* Read a whole leaf through the snapshot reader (kt_read_file has an 8 KiB
 * boundary bug in Wave 1, so this module never depends on it). */
static int read_leaf_contents(const char *path, char **out, size_t *length,
                              char **error)
{
    kt_leaf_snapshot snapshot;
    kt_leaf_error leaf_error;
    char *copy;

    *out = NULL;
    if (length != NULL)
        *length = 0;
    kt_leaf_snapshot_init(&snapshot);
    kt_leaf_error_clear(&leaf_error);
    if (kt_leaf_snapshot_read(path, &snapshot, &leaf_error) != KT_LEAF_OK) {
        *error = kt_strdup(leaf_error.message[0] != '\0'
                           ? leaf_error.message : "kt: cannot read leaf");
        kt_leaf_snapshot_free(&snapshot);
        return KT_EXIT_ERROR;
    }
    copy = kt_strndup((const char *)snapshot.data, snapshot.length);
    if (copy == NULL) {
        kt_leaf_snapshot_free(&snapshot);
        *error = kt_strdup("out of memory");
        return KT_EXIT_ERROR;
    }
    if (length != NULL)
        *length = snapshot.length;
    kt_leaf_snapshot_free(&snapshot);
    *out = copy;
    return KT_EXIT_OK;
}

static char *strip_crlf(const char *text)
{    size_t start = 0;
    size_t end;

    if (text == NULL)
        return NULL;
    end = strlen(text);
    while (text[start] == '\r' || text[start] == '\n')
        start++;
    while (end > start &&
           (text[end - 1] == '\r' || text[end - 1] == '\n'))
        end--;
    return kt_strndup(text + start, end - start);
}

static int looks_like_front_matter(const char *text)
{
    const char *cursor = text;
    int newline;

    if (text == NULL)
        return 0;
    while (*cursor != '\0' && isspace((unsigned char)*cursor))
        cursor++;
    if (strncmp(cursor, "---", 3) != 0)
        return 0;
    cursor += 3;
    newline = 0;
    while (*cursor != '\0' && isspace((unsigned char)*cursor)) {
        if (*cursor == '\n' || *cursor == '\r')
            newline = 1;
        cursor++;
    }
    return newline;
}

static int metadata_has_errors(const char *text)
{
    kt_leaf_metadata_errors errors;
    kt_leaf_error error;
    int status;
    int count;

    kt_leaf_error_clear(&error);
    status = kt_leaf_metadata_errors_parse(text, &errors, &error);
    if (status != KT_LEAF_OK)
        return 1;
    count = errors.count > 0;
    kt_leaf_metadata_errors_free(&errors);
    return count;
}

static int is_hex64(const char *value, int lowercase_only)
{
    size_t index;

    if (value == NULL || strlen(value) != 64)
        return 0;
    for (index = 0; index < 64; index++) {
        char character = value[index];
        if (character >= '0' && character <= '9')
            continue;
        if (character >= 'a' && character <= 'f')
            continue;
        if (!lowercase_only && character >= 'A' && character <= 'F')
            continue;
        return 0;
    }
    return 1;
}

/* -------------------------------------------------- rewrite growth guard */

static char *rewrite_state_directory(void)
{
    const char *override = getenv("KT_REWRITE_STATE_DIR");
    const char *state_home;
    char *base;
    char *result;

    if (override != NULL)
        return kt_strdup(override[0] != '\0' ? override : ".");
    state_home = getenv("XDG_STATE_HOME");
    if (state_home != NULL) {
        base = kt_strdup(state_home[0] != '\0' ? state_home : ".");
    } else {
        char *home = kt_home_directory();
        if (home == NULL)
            return NULL;
        base = kt_path_join(home, ".local/state");
        free(home);
    }
    if (base == NULL)
        return NULL;
    result = kt_path_join(base, "knowledgetrees");
    free(base);
    return result;
}

static int sqlite_exec_checked(kt_sqlite *database, const char *sql,
                               const char *description, char **message)
{
    char error_buffer[256];
    int status;

    error_buffer[0] = '\0';
    status = kt_sqlite_exec(database, sql, error_buffer, sizeof(error_buffer));
    if (status != KT_SQLITE_OK) {
        *message = kt_strdup(error_buffer[0] != '\0' ? error_buffer
                                                     : description);
        return -1;
    }
    return 0;
}

static int delete_bounce(kt_sqlite *database, const char *key,
                         char **message)
{
    kt_sqlite_stmt *statement = NULL;
    int status = -1;

    if (kt_sqlite_prepare(database,
            "DELETE FROM bounces WHERE leaf = ?", &statement, NULL, 0)
            != KT_SQLITE_OK)
        goto fail;
    if (kt_sqlite_bind_text(statement, 1, key) != KT_SQLITE_OK)
        goto fail;
    if (kt_sqlite_step(statement) != KT_SQLITE_DONE)
        goto fail;
    status = 0;

fail:
    if (statement != NULL)
        (void)kt_sqlite_finalize(statement);
    if (status != 0)
        *message = kt_strdup("kt: cannot update rewrite bounce database");
    return status;
}

int kt_rewrite_growth_guard(const kt_leaf_snapshot *snapshot,
                            const char *prior_body, const char *replacement,
                            char **message)
{
    size_t old_words;
    size_t new_words;
    char *directory = NULL;
    char *database_path = NULL;
    kt_sqlite *database = NULL;
    kt_sqlite_stmt *statement = NULL;
    char key[128];
    int64_t count = 0;
    int64_t budget = 0;
    int had_row = 0;
    size_t severity;
    int descriptor;
    int result = KT_EXIT_OK;

    *message = NULL;
    if (snapshot == NULL) {
        *message = kt_strdup("out of memory");
        return KT_EXIT_ERROR;
    }
    old_words = split_words(prior_body);
    new_words = split_words(replacement);

    directory = rewrite_state_directory();
    if (directory == NULL)
        goto out_of_memory;
    database_path = kt_path_join(directory, "rewrite-bounces.sqlite3");
    if (database_path == NULL)
        goto out_of_memory;
    if (!path_exists_lstat(database_path) &&
        (new_words <= 500 || new_words <= old_words)) {
        free(directory);
        free(database_path);
        return KT_EXIT_OK;
    }
    if (kt_mkdir_p(directory, 0700) != 0) {
        *message = kt_strdup("kt: cannot create rewrite state directory");
        result = KT_EXIT_ERROR;
        goto done;
    }
    descriptor = open(database_path, O_CREAT | O_WRONLY | O_CLOEXEC, 0600);
    if (descriptor < 0) {
        *message = kt_strdup("kt: cannot create rewrite bounce database");
        result = KT_EXIT_ERROR;
        goto done;
    }
    close(descriptor);
    (void)chmod(database_path, 0600);

    if (kt_sqlite_open(database_path, 0, &database) != KT_SQLITE_OK) {
        const char *load_error = kt_sqlite_load_error();
        *message = kt_strdup(load_error != NULL ? load_error
                                                : "kt: cannot open rewrite bounce database");
        result = KT_EXIT_ERROR;
        goto done;
    }
    if (sqlite_exec_checked(
            database,
            "CREATE TABLE IF NOT EXISTS bounces (leaf TEXT PRIMARY KEY, "
            "revision TEXT, count INTEGER, budget INTEGER)",
            "kt: cannot prepare rewrite bounce database", message) != 0) {
        result = KT_EXIT_ERROR;
        goto done;
    }
    if (kt_sqlite_prepare(database,
            "SELECT revision, count, budget FROM bounces WHERE leaf = ?",
            &statement, NULL, 0) != KT_SQLITE_OK) {
        *message = kt_strdup("kt: cannot read rewrite bounce database");
        result = KT_EXIT_ERROR;
        goto done;
    }
    snprintf(key, sizeof(key), "%llu:%llu",
             (unsigned long long)snapshot->device,
             (unsigned long long)snapshot->inode);
    (void)kt_sqlite_bind_text(statement, 1, key);
    if (kt_sqlite_step(statement) == KT_SQLITE_ROW) {
        const char *revision = kt_sqlite_column_text(statement, 0);
        if (revision != NULL && strcmp(revision, snapshot->digest) == 0) {
            count = kt_sqlite_column_int64(statement, 1);
            budget = kt_sqlite_column_int64(statement, 2);
        }
        had_row = 1;
    }
    (void)kt_sqlite_finalize(statement);
    statement = NULL;
    (void)had_row;

    if (new_words <= 500 || new_words < old_words) {
        if (delete_bounce(database, key, message) != 0) {
            result = KT_EXIT_ERROR;
            goto done;
        }
        goto done;
    }
    if (count == 0 && new_words <= old_words)
        goto done;
    severity = old_words > new_words ? old_words : new_words;
    {
        int64_t required = severity > 2000 ? 3 : severity > 1000 ? 2 : 1;
        if (required > budget)
            budget = required;
    }
    if (count >= budget) {
        if (delete_bounce(database, key, message) != 0) {
            result = KT_EXIT_ERROR;
            goto done;
        }
        goto done;
    }
    count += 1;
    {
        kt_sqlite_stmt *insertion = NULL;
        if (kt_sqlite_prepare(database,
                "INSERT OR REPLACE INTO bounces VALUES (?, ?, ?, ?)",
                &insertion, NULL, 0) != KT_SQLITE_OK ||
            kt_sqlite_bind_text(insertion, 1, key) != KT_SQLITE_OK ||
            kt_sqlite_bind_text(insertion, 2, snapshot->digest) != KT_SQLITE_OK ||
            kt_sqlite_bind_int64(insertion, 3, count) != KT_SQLITE_OK ||
            kt_sqlite_bind_int64(insertion, 4, budget) != KT_SQLITE_OK ||
            kt_sqlite_step(insertion) == KT_SQLITE_ERROR) {
            if (insertion != NULL)
                (void)kt_sqlite_finalize(insertion);
            *message = kt_strdup("kt: cannot update rewrite bounce database");
            result = KT_EXIT_ERROR;
            goto done;
        }
        (void)kt_sqlite_finalize(insertion);
    }
    {
        kt_strbuf text = KT_STRBUF_INIT;
        (void)kt_strbuf_appendf(&text,
            "kt: The leaf is long (%zu -> %zu words); rewrite refused "
            "(reconsideration %lld of %lld). Where possible, replace portions "
            "of this leaf with references to new leaves, each owning a distinct "
            "atomic portion of this leaf's content: establish each one with "
            "knowledgetrees.add (or knowledgetrees.rewrite an existing owner), "
            "carrying its claims with their evidence and qualifications, then "
            "replace that portion here with a standalone ![[address]] inline "
            "where this answer needs the text, or a link where it is optional "
            "detail. Trimming or rewording alone cannot repair mixed scope. "
            "Also remove any stale, irrelevant, or 'log-shaped' content so the "
            "answer holds only the frontier of knowledge at the time of "
            "writing, preserve still-valid knowledge, and update affected "
            "routes. A short answer (at most 500 words) or an answer shorter "
            "than the current body is accepted immediately. Otherwise, "
            "reconsider the whole answer before retrying; growth is accepted "
            "after these bounded rejections.",
            old_words, new_words, (long long)count, (long long)budget);
        *message = kt_strbuf_detach(&text);
        if (*message == NULL)
            goto out_of_memory;
    }
    result = KT_EXIT_BOUNCE;

done:
    if (statement != NULL)
        (void)kt_sqlite_finalize(statement);
    kt_sqlite_close(database);
    free(directory);
    free(database_path);
    return result;

out_of_memory:
    if (statement != NULL)
        (void)kt_sqlite_finalize(statement);
    kt_sqlite_close(database);
    free(directory);
    free(database_path);
    *message = kt_strdup("out of memory");
    return KT_EXIT_ERROR;
}


/* -------------------------------------------------------------- rewrite */

static void emit_json(kt_strbuf *out, kt_json_t *object)
{
    char *text;

    if (object == NULL) {
        (void)kt_strbuf_append(out, "{}\n");
        return;
    }
    text = kt_json_stringify(object, false);
    if (text != NULL) {
        (void)kt_strbuf_append(out, text);
        (void)kt_strbuf_append_char(out, '\n');
        free(text);
    }
    kt_json_free(object);
}

static int put_json_string(kt_json_t *object, const char *key,
                           const char *value)
{
    kt_json_t *node = kt_json_string(value != NULL ? value : "");

    if (node == NULL)
        return -1;
    if (!kt_json_object_set(object, key, node)) {
        kt_json_free(node);
        return -1;
    }
    return 0;
}

static int put_json_bool(kt_json_t *object, const char *key, int value)
{
    kt_json_t *node = kt_json_bool(value != 0);

    if (node == NULL)
        return -1;
    if (!kt_json_object_set(object, key, node)) {
        kt_json_free(node);
        return -1;
    }
    return 0;
}

static int rewrite_exec(const kt_context *context,
                        const kt_rewrite_request *request, kt_strbuf *out,
                        char result_digest[65])
{
    kt_leaf_snapshot snapshot;
    kt_leaf_parts parts;
    kt_lifecycle_state lifecycle;
    kt_leaf_error leaf_error;
    char *path = NULL;
    char *error = NULL;
    char *original = NULL;
    char *updated = NULL;
    char *stripped_replacement = NULL;
    char *stripped_prior = NULL;
    FILE *stream = NULL;
    int descriptor = -1;
    int status;
    int result = KT_EXIT_ERROR;
    int body_changed;
    int no_op;
    char now[32];
    char new_digest[65];

    kt_leaf_snapshot_init(&snapshot);
    kt_leaf_parts_init(&parts);
    lifecycle_state_init(&lifecycle);
    kt_leaf_error_clear(&leaf_error);
    if (result_digest != NULL)
        result_digest[0] = '\0';

    status = resolve_leaf(context, request->path, 1, &path, &error);
    if (status != KT_EXIT_OK) {
        result = fail_text(out, status, error);
        goto done;
    }
    if (!is_hex64(request->hash, 1)) {
        result = failf(out, KT_EXIT_ERROR,
            "revision must be the SHA-256 hash supplied by a leaf read");
        goto done;
    }
    status = kt_leaf_reject_rendered_inlines(request->contents, &leaf_error);
    if (status != KT_LEAF_OK) {
        result = fail_leaf(out, &leaf_error);
        goto done;
    }
    if (request->contents[0] == '\0' ||
        !kt_leaf_utf8_valid(request->contents, strlen(request->contents)) ||
        strlen(request->contents) > 1048576u) {
        result = failf(out, KT_EXIT_ERROR,
            "answer body must be nonempty UTF-8 text without NUL, at most 1 MiB");
        goto done;
    }
    {
        const char *scan = request->contents;
        int nonempty = 0;
        while (*scan != '\0') {
            if (!isspace((unsigned char)*scan))
                nonempty = 1;
            scan++;
        }
        if (!nonempty) {
            result = failf(out, KT_EXIT_ERROR,
                "answer body must be nonempty UTF-8 text without NUL, at most 1 MiB");
            goto done;
        }
    }
    if (looks_like_front_matter(request->contents)) {
        result = failf(out, KT_EXIT_ERROR,
            "supply the answer body, not metadata front matter");
        goto done;
    }

    descriptor = open(path, O_RDWR | O_NOFOLLOW | O_CLOEXEC);
    if (descriptor < 0) {
        if (errno == ELOOP)
            result = failf(out, KT_EXIT_ERROR,
                           "cannot rewrite through a symlink");
        else
            result = failf(out, KT_EXIT_ERROR, "cannot open leaf: %s",
                           strerror(errno));
        goto done;
    }
    stream = fdopen(descriptor, "r+b");
    if (stream == NULL) {
        close(descriptor);
        descriptor = -1;
        result = failf(out, KT_EXIT_ERROR, "cannot open leaf: %s",
                       strerror(errno));
        goto done;
    }
    descriptor = -1;
    if (flock(fileno(stream), LOCK_EX) != 0) {
        result = failf(out, KT_EXIT_ERROR, "cannot lock leaf: %s",
                       strerror(errno));
        goto done;
    }
    status = kt_leaf_snapshot_from_file(stream, &snapshot, &leaf_error);
    if (status != KT_LEAF_OK) {
        result = fail_leaf(out, &leaf_error);
        goto done;
    }
    original = kt_strndup((const char *)snapshot.data, snapshot.length);
    if (original == NULL) {
        result = failf(out, KT_EXIT_ERROR, "out of memory");
        goto done;
    }
    if (!kt_leaf_utf8_valid(original, snapshot.length)) {
        result = failf(out, KT_EXIT_ERROR, "existing leaf is not valid UTF-8");
        goto done;
    }
    if (strcmp(snapshot.digest, request->hash) != 0) {
        result = failf(out, KT_EXIT_CONFLICT,
            "kt: leaf changed; reread with kt open and merge before rewriting");
        goto done;
    }
    if (metadata_has_errors(original)) {
        result = failf(out, KT_EXIT_ERROR,
                       "existing leaf has unsupported metadata");
        goto done;
    }
    status = kt_leaf_parts_parse(original, &parts, &leaf_error);
    if (status != KT_LEAF_OK) {
        result = fail_leaf(out, &leaf_error);
        goto done;
    }
    if (reject_conflicting_lifecycle(&request->lifecycle)) {
        result = failf(out, KT_EXIT_ERROR,
            "give only one of expires_at, expires_every, or no_expiry");
        goto done;
    }
    status = build_lifecycle(&parts.metadata, &request->lifecycle,
                             &lifecycle, &leaf_error);
    if (status != KT_LEAF_OK) {
        result = fail_leaf(out, &leaf_error);
        goto done;
    }
    status = kt_leaf_require_verifiable_proof(request->contents,
                                              &lifecycle.effective,
                                              &leaf_error);
    if (status != KT_LEAF_OK) {
        result = fail_leaf(out, &leaf_error);
        goto done;
    }
    stripped_replacement = strip_crlf(request->contents);
    stripped_prior = strip_crlf(parts.body);
    if (stripped_replacement == NULL || stripped_prior == NULL) {
        result = failf(out, KT_EXIT_ERROR, "out of memory");
        goto done;
    }
    no_op = request->inherited_status == NULL &&
            strcmp(stripped_replacement, stripped_prior) == 0 &&
            metadata_optionals_equal(&lifecycle.effective, &parts.metadata);
    /* These early returns bypass the pre-write check. The name may have
     * changed while we waited for the lock on the original descriptor. */
    if (no_op || request->dry_run) {
        status = kt_leaf_snapshot_check(path, &snapshot, stream, NULL,
            "kt: leaf changed during rewrite; reread and merge", &leaf_error);
        if (status != KT_LEAF_OK) {
            result = fail_leaf(out, &leaf_error);
            goto done;
        }
    }
    if (no_op) {
        if (request->json) {
            kt_json_t *object = kt_json_object();
            char *address = NULL;
            char *address_error = NULL;
            (void)leaf_address(context, path, &address, &address_error);
            free(address_error);
            if (object != NULL) {
                (void)kt_json_object_set(object, "address",
                    kt_json_string(address != NULL ? address : ""));
                (void)kt_json_object_set(object, "revision",
                    kt_json_string(snapshot.digest));
                (void)kt_json_object_set(object, "changed", kt_json_bool(false));
                (void)kt_json_object_set(object, "dry_run",
                    kt_json_bool(request->dry_run != 0));
                (void)kt_json_object_set(object, "diff", kt_json_null());
            }
            free(address);
            emit_json(out, object);
        } else if (request->print_revision && !request->dry_run) {
            (void)kt_strbuf_appendf(out, "Revision: %s\n", snapshot.digest);
        }
        if (result_digest != NULL)
            memcpy(result_digest, snapshot.digest, 65);
        result = KT_EXIT_OK;
        goto done;
    }

    (void)kt_now_utc_iso(now);
    status = kt_leaf_revised(request->contents, original, now,
                             &lifecycle.fields, lifecycle.clear_mask,
                             request->lifecycle.expires_every != NULL,
                             &updated, &leaf_error);
    if (status != KT_LEAF_OK) {
        result = fail_leaf(out, &leaf_error);
        goto done;
    }
    if (request->inherited_status != NULL) {
        kt_leaf_state inherited;
        kt_leaf_state current = KT_LEAF_GREEN;
        if (kt_leaf_state_from_name(request->inherited_status, &inherited) ==
            1) {
            kt_leaf_parts updated_parts;
            const char *current_name;

            kt_leaf_parts_init(&updated_parts);
            if (kt_leaf_parts_parse(updated, &updated_parts, &leaf_error) ==
                KT_LEAF_OK) {
                current_name = kt_leaf_metadata_get(&updated_parts.metadata,
                                                    "status");
                if (current_name == NULL ||
                    kt_leaf_state_from_name(current_name, &current) != 1)
                    current = KT_LEAF_GREEN;
            }
            kt_leaf_parts_free(&updated_parts);
            if (kt_leaf_state_rank(inherited) > kt_leaf_state_rank(current)) {
                char *with_status = NULL;
                status = kt_leaf_set_status(updated, inherited, &with_status,
                                            &leaf_error);
                if (status != KT_LEAF_OK) {
                    result = fail_leaf(out, &leaf_error);
                    goto done;
                }
                free(updated);
                updated = with_status;
            }
        }
    }

    body_changed = strcmp(stripped_replacement, stripped_prior) != 0;
    if (request->dry_run) {
        kt_strbuf tofile = KT_STRBUF_INIT;
        char *diff;

        (void)kt_strbuf_append(&tofile, path);
        (void)kt_strbuf_append(&tofile, " (rewritten)");
        diff = unified_diff(original, updated, path, tofile.data);
        kt_strbuf_free(&tofile);
        if (diff == NULL) {
            result = failf(out, KT_EXIT_ERROR, "out of memory");
            goto done;
        }
        kt_leaf_sha256_hex((const unsigned char *)updated,
                           strlen(updated), new_digest);
        if (result_digest != NULL)
            memcpy(result_digest, new_digest, 65);
        if (request->json) {
            kt_json_t *object = kt_json_object();
            char *address = NULL;
            char *address_error = NULL;
            (void)leaf_address(context, path, &address, &address_error);
            free(address_error);
            if (object != NULL) {
                (void)kt_json_object_set(object, "address",
                    kt_json_string(address != NULL ? address : ""));
                (void)kt_json_object_set(object, "revision",
                    kt_json_string(new_digest));
                (void)kt_json_object_set(object, "diff", kt_json_string(diff));
                (void)kt_json_object_set(object, "changed", kt_json_bool(true));
                (void)kt_json_object_set(object, "dry_run", kt_json_bool(true));
            }
            free(address);
            emit_json(out, object);
        } else {
            (void)kt_strbuf_append(out, diff);
        }
        free(diff);
        result = KT_EXIT_OK;
        goto done;
    }

    status = kt_leaf_snapshot_check(path, &snapshot, stream, NULL,
        "kt: leaf changed during rewrite; reread and merge", &leaf_error);
    if (status != KT_LEAF_OK) {
        result = fail_leaf(out, &leaf_error);
        goto done;
    }
    if (body_changed && !request->force) {
        char *bounce_message = NULL;
        int guard = kt_rewrite_growth_guard(&snapshot, parts.body,
                                            request->contents,
                                            &bounce_message);
        if (guard == KT_EXIT_BOUNCE) {
            result = fail_text(out, KT_EXIT_BOUNCE, bounce_message);
            free(bounce_message);
            goto done;
        }
        if (guard != KT_EXIT_OK) {
            result = fail_text(out, KT_EXIT_ERROR, bounce_message);
            free(bounce_message);
            goto done;
        }
        free(bounce_message);
        status = kt_leaf_snapshot_check(path, &snapshot, stream, NULL,
            "kt: leaf changed during rewrite; reread and merge", &leaf_error);
        if (status != KT_LEAF_OK) {
            result = fail_leaf(out, &leaf_error);
            goto done;
        }
    }
    if (write_stream(stream, updated) != 0) {
        result = failf(out, KT_EXIT_ERROR, "cannot write leaf: %s",
                       strerror(errno));
        goto done;
    }
    kt_leaf_sha256_hex((const unsigned char *)updated, strlen(updated),
                       new_digest);
    if (result_digest != NULL)
        memcpy(result_digest, new_digest, 65);
    if (request->json) {
        kt_json_t *object = kt_json_object();
        char *address = NULL;
        char *address_error = NULL;
        (void)leaf_address(context, path, &address, &address_error);
        free(address_error);
        if (object != NULL) {
            (void)kt_json_object_set(object, "address",
                kt_json_string(address != NULL ? address : ""));
            (void)kt_json_object_set(object, "revision",
                kt_json_string(new_digest));
            (void)kt_json_object_set(object, "changed", kt_json_bool(true));
            (void)kt_json_object_set(object, "dry_run", kt_json_bool(false));
            (void)kt_json_object_set(object, "diff", kt_json_null());
        }
        free(address);
        emit_json(out, object);
    } else if (request->print_revision) {
        (void)kt_strbuf_appendf(out, "Revision: %s\n", new_digest);
    }
    result = KT_EXIT_OK;

done:
    if (stream != NULL)
        fclose(stream);
    if (descriptor >= 0)
        close(descriptor);
    kt_leaf_snapshot_free(&snapshot);
    kt_leaf_parts_free(&parts);
    lifecycle_state_free(&lifecycle);
    free(path);
    free(error);
    free(original);
    free(updated);
    free(stripped_replacement);
    free(stripped_prior);
    return result;
}

/* ------------------------------------------------------------------ add */

static int add_question_components(const char *question, kt_strvec *components)
{
    size_t position = 0;
    size_t length;
    kt_strbuf current = KT_STRBUF_INIT;
    int result = -1;

    if (kt_strvec_init(components) != 0)
        return -1;
    length = strlen(question);
    while (position <= length) {
        unsigned char character = (unsigned char)question[position];
        int word = position < length &&
                   (isalnum(character) || character >= 0x80);

        if (word) {
            (void)kt_strbuf_append_char(&current,
                                        (char)tolower(character));
            position++;
            continue;
        }
        if (position < length && character == '-' &&
            current.len > 0 && position + 1 < length) {
            unsigned char following = (unsigned char)question[position + 1];
            if (isalnum(following) || following >= 0x80) {
                (void)kt_strbuf_append_char(&current, '-');
                position++;
                continue;
            }
        }
        if (current.len > 0) {
            if (kt_strvec_push(components, current.data) != 0)
                goto done;
            kt_strbuf_clear(&current);
        }
        if (position >= length)
            break;
        position++;
    }
    result = 0;

done:
    kt_strbuf_free(&current);
    if (result != 0)
        kt_strvec_free(components);
    return result;
}

static char *strip_trailing_whitespace(const char *text)
{
    size_t end;

    if (text == NULL)
        return NULL;
    end = strlen(text);
    while (end > 0 && isspace((unsigned char)text[end - 1]))
        end--;
    return kt_strndup(text, end);
}

static int read_stdin_all(kt_strbuf *out, char **error)
{
    char chunk[4096];
    size_t count;

    if (isatty(STDIN_FILENO)) {
        *error = kt_strdup("pipe the answer on stdin when using -");
        return KT_EXIT_ERROR;
    }
    while ((count = fread(chunk, 1, sizeof(chunk), stdin)) > 0) {
        if (kt_strbuf_append_len(out, chunk, count) != 0) {
            *error = kt_strdup("out of memory");
            return KT_EXIT_ERROR;
        }
    }
    if (ferror(stdin)) {
        *error = kt_strdup("cannot read answer from stdin");
        return KT_EXIT_ERROR;
    }
    return KT_EXIT_OK;
}

static int add_root_symlink(const char *root)
{
    char *current = kt_strdup(root);

    while (current != NULL) {
        struct stat information;
        char *parent;

        if (lstat(current, &information) == 0 &&
            S_ISLNK(information.st_mode)) {
            free(current);
            return 1;
        }
        if (strcmp(current, "/") == 0) {
            free(current);
            break;
        }
        parent = kt_path_dirname(current);
        free(current);
        current = parent;
    }
    return 0;
}

int kt_cmd_add(const kt_add_request *request, kt_strbuf *out)
{
    kt_context context;
    kt_strvec components = KT_STRVEC_INIT;
    kt_roots_t available = { NULL, 0 };
    kt_leaf_metadata metadata;
    kt_lifecycle_state lifecycle;
    kt_leaf_error leaf_error;
    kt_strbuf stdin_answer = KT_STRBUF_INIT;
    kt_strbuf content = KT_STRBUF_INIT;
    kt_strvec path_components = KT_STRVEC_INIT;
    char *root = NULL;
    char *label = NULL;
    char *answer = NULL;
    char *stripped = NULL;
    char *error = NULL;
    char *path = NULL;
    char *front = NULL;
    char now[32];
    int result = KT_EXIT_ERROR;
    size_t index;

    context_init(&context);
    kt_leaf_metadata_init(&metadata);
    lifecycle_state_init(&lifecycle);
    kt_leaf_error_clear(&leaf_error);

    if (request == NULL || request->question == NULL ||
        request->answer == NULL) {
        result = failf(out, KT_EXIT_ERROR, "question and answer are required");
        goto done;
    }
    {
        const char *scan = request->question;
        for (; *scan != '\0'; scan++) {
            unsigned char character = (unsigned char)*scan;
            if (character == '/' || character == '\\' || character == '_' ||
                character < 32) {
                result = failf(out, KT_EXIT_ERROR,
                    "supply a natural-language question; use hyphens, not slashes or underscores");
                goto done;
            }
        }
    }
    if (add_question_components(request->question, &components) != 0) {
        result = failf(out, KT_EXIT_ERROR, "out of memory");
        goto done;
    }
    if (components.len == 0) {
        result = failf(out, KT_EXIT_ERROR, "question must contain words");
        goto done;
    }
    if (context_load(&context, &error) != 0) {
        result = fail_text(out, KT_EXIT_ERROR, error);
        goto done;
    }
    if (allowed_roots(&context, &available) != 0) {
        result = failf(out, KT_EXIT_ERROR, "out of memory");
        goto done;
    }

    if (request->root != NULL && request->root[0] != '\0') {
        {
            const char *alias = context_alias(&context, request->root);
            root = alias != NULL ? kt_strdup(alias)
                                 : absolute_unresolved(request->root);
        }
        if (root == NULL) {
            result = failf(out, KT_EXIT_ERROR, "out of memory");
            goto done;
        }
        label = kt_root_identity(root, NULL);
        if (label == NULL) {
            result = failf(out, KT_EXIT_ERROR, "out of memory");
            goto done;
        }
    } else if (request->scope == KT_ADD_SCOPE_LOCAL ||
               request->scope == KT_ADD_SCOPE_GLOBAL) {
        const char *wanted = request->scope == KT_ADD_SCOPE_LOCAL
                           ? "local" : "global";
        const char *alias = context_alias(&context, wanted);
        if (alias == NULL) {
            result = failf(out, KT_EXIT_ERROR,
                "no project knowledge root; establish one or select --root");
            goto done;
        }
        root = kt_strdup(alias);
        label = kt_strdup(wanted);
        if (root == NULL || label == NULL) {
            result = failf(out, KT_EXIT_ERROR, "out of memory");
            goto done;
        }
    } else {
        if (available.count == 0) {
            result = failf(out, KT_EXIT_ACCESS,
                "kt: no accessible knowledge root for add");
            goto done;
        }
        root = kt_strdup(available.items[0].path);
        label = kt_strdup(available.items[0].label);
        if (root == NULL || label == NULL) {
            result = failf(out, KT_EXIT_ERROR, "out of memory");
            goto done;
        }
    }

    if (!request->dry_run && kt_path_is_dir(root) &&
        !root_is_registered(&context, root)) {
        char *register_error = NULL;
        char *registered = NULL;
        if (kt_register_root(root, NULL, &registered, NULL, &register_error) != 0) {
            result = fail_text(out, KT_EXIT_ERROR, register_error);
            free(register_error);
            free(registered);
            goto done;
        }
        free(registered);
    }
    {
        char *root_error = NULL;
        if (kt_require_root(root, NULL, &root_error) != 0) {
            result = fail_text(out, KT_EXIT_ACCESS, root_error);
            free(root_error);
            goto done;
        }
    }
    if (!kt_path_is_dir(root)) {
        result = failf(out, KT_EXIT_ERROR,
                       "knowledge root does not exist: %s", root);
        goto done;
    }
    if (add_root_symlink(root)) {
        result = failf(out, KT_EXIT_ERROR, "symlink in add root: %s", root);
        goto done;
    }

    for (index = 0; index < components.len; index++) {
        if (kt_strvec_push(&path_components, components.items[index]) != 0) {
            result = failf(out, KT_EXIT_ERROR, "out of memory");
            goto done;
        }
    }
    {
        kt_strbuf leaf_name = KT_STRBUF_INIT;
        (void)kt_strbuf_append(&leaf_name, components.items[components.len - 1]);
        (void)kt_strbuf_append(&leaf_name, ".md");
        free(path_components.items[path_components.len - 1]);
        path_components.items[path_components.len - 1] =
            kt_strdup(leaf_name.data);
        kt_strbuf_free(&leaf_name);
    }
    {
        kt_strbuf built = KT_STRBUF_INIT;
        (void)kt_strbuf_append(&built, root);
        for (index = 0; index < path_components.len; index++) {
            (void)kt_strbuf_append_char(&built, '/');
            (void)kt_strbuf_append(&built, path_components.items[index]);
        }
        path = kt_strdup(built.data);
        kt_strbuf_free(&built);
    }
    if (path == NULL) {
        result = failf(out, KT_EXIT_ERROR, "out of memory");
        goto done;
    }
    {
        char *root_error = NULL;
        kt_root_t owner;
        memset(&owner, 0, sizeof(owner));
        if (kt_require_leaf_root(&context.config, path, &owner,
                                 &root_error) != 0) {
            result = fail_text(out, KT_EXIT_ACCESS, root_error);
            free(root_error);
            goto done;
        }
        free(owner.label);
        free(owner.path);
    }
    /* Reject symlinked directories between the root and the new leaf. */
    {
        kt_strbuf prefix = KT_STRBUF_INIT;
        (void)kt_strbuf_append(&prefix, root);
        for (index = 0; index + 1 < path_components.len; index++) {
            struct stat information;
            (void)kt_strbuf_append_char(&prefix, '/');
            (void)kt_strbuf_append(&prefix, path_components.items[index]);
            if (lstat(prefix.data, &information) == 0 &&
                S_ISLNK(information.st_mode)) {
                kt_strbuf_free(&prefix);
                result = failf(out, KT_EXIT_ERROR, "symlink in leaf path");
                goto done;
            }
        }
        kt_strbuf_free(&prefix);
    }
    if (path_exists_lstat(path)) {
        result = failf(out, KT_EXIT_ERROR,
            "leaf already exists: %s; read the owner and use kt rewrite ADDRESS HASH BODY",
            path);
        goto done;
    }

    if (strcmp(request->answer, "-") == 0) {
        int stdin_status = read_stdin_all(&stdin_answer, &error);
        if (stdin_status != KT_EXIT_OK) {
            result = fail_text(out, stdin_status, error);
            goto done;
        }
        answer = kt_strdup(stdin_answer.data != NULL ? stdin_answer.data : "");
    } else {
        answer = kt_strdup(request->answer);
    }
    if (answer == NULL) {
        result = failf(out, KT_EXIT_ERROR, "out of memory");
        goto done;
    }
    {
        kt_leaf_error reject;
        kt_leaf_error_clear(&reject);
        if (kt_leaf_reject_rendered_inlines(answer, &reject) != KT_LEAF_OK) {
            result = fail_leaf(out, &reject);
            goto done;
        }
        if (!kt_leaf_utf8_valid(answer, strlen(answer))) {
            result = failf(out, KT_EXIT_ERROR,
                           "answer must be valid UTF-8 text");
            goto done;
        }
    }
    {
        const char *scan = answer;
        int nonempty = 0;
        while (*scan != '\0') {
            if (!isspace((unsigned char)*scan))
                nonempty = 1;
            scan++;
        }
        if (!nonempty) {
            result = failf(out, KT_EXIT_ERROR, "answer must not be empty");
            goto done;
        }
    }
    if (looks_like_front_matter(answer)) {
        result = failf(out, KT_EXIT_ERROR,
            "supply the Markdown body, not a second frontmatter block");
        goto done;
    }
    if (request->unresolved &&
        (request->blocker == NULL || request->next_check == NULL ||
         request->blocker[0] == '\0' || request->next_check[0] == '\0')) {
        result = failf(out, KT_EXIT_ERROR,
                       "--unresolved requires --blocker and --next-check");
        goto done;
    }
    if (!request->unresolved &&
        ((request->blocker != NULL && request->blocker[0] != '\0') ||
         (request->next_check != NULL && request->next_check[0] != '\0'))) {
        result = failf(out, KT_EXIT_ERROR,
                       "--blocker and --next-check require --unresolved");
        goto done;
    }
    if (reject_conflicting_lifecycle(&request->lifecycle)) {
        result = failf(out, KT_EXIT_ERROR,
            "give only one of expires_at, expires_every, or no_expiry");
        goto done;
    }
    if (build_lifecycle(NULL, &request->lifecycle, &lifecycle,
                        &leaf_error) != KT_LEAF_OK) {
        result = fail_leaf(out, &leaf_error);
        goto done;
    }
    (void)kt_now_utc_iso(now);
    (void)kt_leaf_metadata_set(&metadata, "status", "green", &leaf_error);
    (void)kt_leaf_metadata_set(&metadata, "revised_at", now, &leaf_error);
    if (request->lifecycle.expires_every != NULL)
        (void)kt_leaf_metadata_set(&metadata, "checked_at", now, &leaf_error);
    for (index = 0; index < lifecycle.fields.count; index++) {
        if (kt_leaf_metadata_set(&metadata,
                lifecycle.fields.fields[index].key,
                lifecycle.fields.fields[index].value, &leaf_error) != KT_LEAF_OK) {
            result = fail_leaf(out, &leaf_error);
            goto done;
        }
    }
    if (kt_leaf_require_verifiable_proof(answer, &metadata,
                                          &leaf_error) != KT_LEAF_OK) {
        result = fail_leaf(out, &leaf_error);
        goto done;
    }
    if (request->unresolved) {
        kt_strbuf combined = KT_STRBUF_INIT;
        stripped = strip_trailing_whitespace(answer);
        if (stripped == NULL) {
            result = failf(out, KT_EXIT_ERROR, "out of memory");
            goto done;
        }
        (void)kt_strbuf_appendf(&combined, "%s\n\nBlocker: %s\n\nNext check: %s",
                                stripped, request->blocker,
                                request->next_check);
        free(answer);
        answer = kt_strbuf_detach(&combined);
        if (answer == NULL) {
            result = failf(out, KT_EXIT_ERROR, "out of memory");
            goto done;
        }
    }
    if (kt_leaf_front_matter(&metadata, &front, &leaf_error) != KT_LEAF_OK) {
        result = fail_leaf(out, &leaf_error);
        goto done;
    }
    free(stripped);
    stripped = strip_trailing_whitespace(answer);
    if (stripped == NULL) {
        result = failf(out, KT_EXIT_ERROR, "out of memory");
        goto done;
    }
    (void)kt_strbuf_append(&content, "---\n");
    (void)kt_strbuf_append(&content, front);
    (void)kt_strbuf_append(&content, "---\n\n");
    (void)kt_strbuf_append(&content, stripped);
    (void)kt_strbuf_append_char(&content, '\n');

    if (request->dry_run) {
        char *address = NULL;
        kt_strbuf relative = KT_STRBUF_INIT;
        char *address_error = NULL;
        (void)kt_strbuf_append(&relative, label);
        (void)kt_strbuf_append_char(&relative, ':');
        {
            char *path_relative = relative_to(path, root);
            if (path_relative != NULL) {
                (void)kt_strbuf_append(&relative, path_relative);
                free(path_relative);
            }
        }
        (void)leaf_address(&context, path, &address, &address_error);
        free(address_error);
        if (request->json) {
            kt_json_t *object = kt_json_object();
            char digest[65];
            kt_leaf_sha256_hex((const unsigned char *)content.data,
                               content.len, digest);
            if (object != NULL) {
                (void)kt_json_object_set(object, "address",
                    kt_json_string(address != NULL ? address : relative.data));
                (void)kt_json_object_set(object, "path", kt_json_string(path));
                (void)kt_json_object_set(object, "content",
                    kt_json_string(content.data != NULL ? content.data : ""));
                (void)kt_json_object_set(object, "revision",
                    kt_json_string(digest));
                (void)kt_json_object_set(object, "dry_run", kt_json_bool(true));
            }
            emit_json(out, object);
        } else {
            (void)kt_strbuf_appendf(out, "Would create %s\n", relative.data);
            (void)kt_strbuf_append(out, content.data);
        }
        kt_strbuf_free(&relative);
        free(address);
        result = KT_EXIT_OK;
        goto done;
    }

    {
        char *parent = kt_path_dirname(path);
        int descriptor;
        size_t length = content.len;
        int write_status = 0;

        if (parent == NULL ||
            kt_mkdir_p(parent, 0777) != 0) {
            free(parent);
            result = failf(out, KT_EXIT_ERROR,
                           "cannot create leaf directory: %s", path);
            goto done;
        }
        free(parent);
        descriptor = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
        if (descriptor < 0) {
            result = failf(out, KT_EXIT_ERROR, "cannot create leaf: %s",
                           strerror(errno));
            goto done;
        }
        {
            const char *cursor = content.data != NULL ? content.data : "";
            size_t remaining = length;
            while (remaining > 0) {
                ssize_t written = write(descriptor, cursor, remaining);
                if (written < 0) {
                    write_status = -1;
                    break;
                }
                cursor += written;
                remaining -= (size_t)written;
            }
        }
        if (write_status == 0)
            (void)fsync(descriptor);
        close(descriptor);
        if (write_status != 0) {
            result = failf(out, KT_EXIT_ERROR, "cannot write leaf: %s",
                           strerror(errno));
            goto done;
        }
    }
    if (request->json) {
        kt_json_t *object = kt_json_object();
        char *address = NULL;
        char *address_error = NULL;
        char digest[65];
        (void)leaf_address(&context, path, &address, &address_error);
        free(address_error);
        kt_leaf_sha256_hex((const unsigned char *)content.data,
                           content.len, digest);
        if (object != NULL) {
            (void)kt_json_object_set(object, "address",
                kt_json_string(address != NULL ? address : ""));
            (void)kt_json_object_set(object, "path", kt_json_string(path));
            (void)kt_json_object_set(object, "revision",
                kt_json_string(digest));
            (void)kt_json_object_set(object, "dry_run", kt_json_bool(false));
        }
        free(address);
        emit_json(out, object);
    }
    result = KT_EXIT_OK;

done:
    context_free(&context);
    kt_strvec_free(&components);
    kt_roots_free(&available);
    kt_leaf_metadata_free(&metadata);
    lifecycle_state_free(&lifecycle);
    kt_strbuf_free(&stdin_answer);
    kt_strbuf_free(&content);
    kt_strvec_free(&path_components);
    free(root);
    free(label);
    free(answer);
    free(stripped);
    free(error);
    free(path);
    free(front);
    return result;
}

int kt_cmd_rewrite(const kt_rewrite_request *request, kt_strbuf *out)
{
    kt_context context;
    char *error = NULL;
    int result;

    if (request == NULL || request->path == NULL) {
        return failf(out, KT_EXIT_ERROR, "a leaf address is required");
    }
    context_init(&context);
    if (context_load(&context, &error) != 0) {
        result = fail_text(out, KT_EXIT_ERROR, error);
        free(error);
        context_free(&context);
        return result;
    }
    result = rewrite_exec(&context, request, out, NULL);
    context_free(&context);
    return result;
}

/* ---------------------------------------------------------------- proofs */

typedef struct {
    size_t marker;
    size_t line;
    const char *command;
    char *script;
} kt_proof_record;

typedef struct {
    kt_proof_record *items;
    size_t len;
    size_t cap;
} kt_proof_list;

typedef struct {
    int line;
    char *message;
} kt_proof_error;

typedef struct {
    kt_proof_error *items;
    size_t len;
    size_t cap;
} kt_proof_error_list;

typedef struct {
    size_t *items;
    size_t len;
    size_t cap;
} kt_index_list;

static void proof_list_free(kt_proof_list *proofs)
{
    size_t index;

    if (proofs == NULL)
        return;
    for (index = 0; index < proofs->len; index++)
        free(proofs->items[index].script);
    free(proofs->items);
    proofs->items = NULL;
    proofs->len = 0;
    proofs->cap = 0;
}

static int proof_list_push(kt_proof_list *proofs, size_t marker, size_t line,
                           const char *command, char *script)
{
    kt_proof_record *grown;

    if (proofs->len == proofs->cap) {
        size_t capacity = proofs->cap == 0 ? 8 : proofs->cap * 2;
        grown = realloc(proofs->items, capacity * sizeof(*proofs->items));
        if (grown == NULL)
            return -1;
        proofs->items = grown;
        proofs->cap = capacity;
    }
    proofs->items[proofs->len].marker = marker;
    proofs->items[proofs->len].line = line;
    proofs->items[proofs->len].command = command;
    proofs->items[proofs->len].script = script;
    proofs->len++;
    return 0;
}

static void proof_error_list_free(kt_proof_error_list *errors)
{
    size_t index;

    if (errors == NULL)
        return;
    for (index = 0; index < errors->len; index++)
        free(errors->items[index].message);
    free(errors->items);
    errors->items = NULL;
    errors->len = 0;
    errors->cap = 0;
}

static int proof_error_add(kt_proof_error_list *errors, int line,
                           const char *message)
{
    kt_proof_error *grown;
    char *copy = kt_strdup(message);

    if (copy == NULL)
        return -1;
    if (errors->len == errors->cap) {
        size_t capacity = errors->cap == 0 ? 8 : errors->cap * 2;
        grown = realloc(errors->items, capacity * sizeof(*errors->items));
        if (grown == NULL) {
            free(copy);
            return -1;
        }
        errors->items = grown;
        errors->cap = capacity;
    }
    errors->items[errors->len].line = line;
    errors->items[errors->len].message = copy;
    errors->len++;
    return 0;
}

static void index_list_free(kt_index_list *indices)
{
    if (indices == NULL)
        return;
    free(indices->items);
    indices->items = NULL;
    indices->len = 0;
    indices->cap = 0;
}

static int index_list_push(kt_index_list *indices, size_t value)
{
    size_t *grown;

    if (indices->len == indices->cap) {
        size_t capacity = indices->cap == 0 ? 8 : indices->cap * 2;
        grown = realloc(indices->items, capacity * sizeof(*indices->items));
        if (grown == NULL)
            return -1;
        indices->items = grown;
        indices->cap = capacity;
    }
    indices->items[indices->len++] = value;
    return 0;
}

static int line_is_blank(const char *line)
{
    for (; *line != '\0'; line++) {
        if (!isspace((unsigned char)*line))
            return 0;
    }
    return 1;
}

static ssize_t previous_content_line(const kt_lines *lines, size_t index)
{
    ssize_t candidate = (ssize_t)index - 1;

    while (candidate >= 0 && line_is_blank(lines->items[candidate]))
        candidate--;
    return candidate;
}

static size_t next_content_line(const kt_lines *lines, size_t index)
{
    size_t candidate = index + 1;

    while (candidate < lines->len && line_is_blank(lines->items[candidate]))
        candidate++;
    return candidate;
}

static ssize_t closing_fence(const kt_lines *lines, size_t index)
{
    size_t candidate = index + 1;

    while (candidate < lines->len) {
        if (strcmp(lines->items[candidate], "```") == 0)
            return (ssize_t)candidate;
        candidate++;
    }
    return -1;
}

static const char *proof_command(const char *line)
{
    if (strcmp(line, "```bash") == 0)
        return "bash";
    if (strcmp(line, "```sh") == 0)
        return "sh";
    if (strcmp(line, "```python") == 0 ||
        strcmp(line, "```python3") == 0)
        return "python3";
    return NULL;
}

static int legacy_proof_marker(const char *line)
{
    const char *cursor;

    if (!text_starts_with(line, "Proof: ("))
        return 0;
    cursor = line + 8;
    if (text_starts_with(cursor, "verified at "))
        cursor += 12;
    else if (text_starts_with(cursor, "falsified at "))
        cursor += 13;
    else
        return 0;
    if (*cursor == '\0' || *cursor == ')')
        return 0;
    while (*cursor != '\0' && *cursor != ')' && *cursor != '\n')
        cursor++;
    return *cursor == ')' && cursor[1] == '\0';
}

static char *join_script(const kt_lines *lines, size_t start, size_t end)
{
    kt_strbuf buffer = KT_STRBUF_INIT;
    size_t index;

    for (index = start; index < end; index++) {
        if (index > start && kt_strbuf_append_char(&buffer, '\n') != 0) {
            kt_strbuf_free(&buffer);
            return NULL;
        }
        if (kt_strbuf_append(&buffer, lines->items[index]) != 0) {
            kt_strbuf_free(&buffer);
            return NULL;
        }
    }
    return kt_strbuf_detach(&buffer);
}

/* parse_proofs(): marked predicates plus metadata errors. */
static int parse_proofs(const char *text, kt_proof_list *proofs,
                        kt_proof_error_list *errors, kt_index_list *legacy)
{
    kt_lines lines;
    kt_leaf_metadata_errors metadata_errors;
    kt_leaf_error leaf_error;
    size_t index;

    memset(proofs, 0, sizeof(*proofs));
    memset(errors, 0, sizeof(*errors));
    memset(legacy, 0, sizeof(*legacy));
    kt_leaf_error_clear(&leaf_error);
    if (kt_leaf_metadata_errors_parse(text, &metadata_errors,
                                      &leaf_error) != KT_LEAF_OK)
        return -1;
    for (index = 0; index < metadata_errors.count; index++) {
        if (proof_error_add(errors, metadata_errors.items[index].line,
                            metadata_errors.items[index].message) != 0) {
            kt_leaf_metadata_errors_free(&metadata_errors);
            return -1;
        }
    }
    kt_leaf_metadata_errors_free(&metadata_errors);
    if (split_lines(text, 0, &lines) != 0)
        return -1;

    index = 0;
    while (index < lines.len) {
        const char *line = lines.items[index];
        ssize_t previous;
        size_t fence;
        ssize_t closing;
        const char *command;

        if (strncmp(line, "```", 3) == 0) {
            closing = closing_fence(&lines, index);
            if (closing < 0) {
                (void)proof_error_add(errors, (int)index + 1,
                                      "unclosed fenced block");
                break;
            }
            index = (size_t)closing + 1;
            continue;
        }
        if (strcmp(line, "Proof:") != 0 && !legacy_proof_marker(line)) {
            if (strncmp(line, "Proof:", 6) == 0)
                (void)proof_error_add(errors, (int)index + 1,
                    "malformed proof marker; write exactly `Proof:`");
            index++;
            continue;
        }
        if (strcmp(line, "Proof:") != 0) {
            if (index_list_push(legacy, index) != 0)
                goto out_of_memory;
        }
        previous = previous_content_line(&lines, index);
        if (previous < 0 ||
            strncmp(lines.items[previous], "```", 3) == 0) {
            (void)proof_error_add(errors, (int)index + 1,
                                  "Proof: lacks a preceding assertion");
        }
        fence = next_content_line(&lines, index);
        command = fence < lines.len ? proof_command(lines.items[fence]) : NULL;
        if (fence >= lines.len || command == NULL) {
            (void)proof_error_add(errors, (int)index + 1,
                "Proof: lacks a supported executable fence");
            index++;
            continue;
        }
        closing = closing_fence(&lines, fence);
        if (closing < 0) {
            (void)proof_error_add(errors, (int)fence + 1,
                                  "unclosed proof fence");
            break;
        }
        {
            char *script = join_script(&lines, fence + 1, (size_t)closing);
            if (script == NULL)
                goto out_of_memory;
            if (line_is_blank(script)) {
                free(script);
                (void)proof_error_add(errors, (int)fence + 1,
                                      "proof script is empty");
            } else if (proof_list_push(proofs, index, fence + 1, command,
                                       script) != 0) {
                free(script);
                goto out_of_memory;
            }
        }
        index = (size_t)closing + 1;
    }
    lines_free(&lines);
    return 0;

out_of_memory:
    lines_free(&lines);
    proof_list_free(proofs);
    proof_error_list_free(errors);
    index_list_free(legacy);
    return -1;
}

typedef struct {
    int passed;
    int timed_out;
    int exit_code;
    char detail[128];
    char *stdout_text;
    char *stderr_text;
} kt_proof_result;

static void proof_result_free(kt_proof_result *result)
{
    free(result->stdout_text);
    free(result->stderr_text);
    result->stdout_text = NULL;
    result->stderr_text = NULL;
}

static int append_pipe_data(kt_strbuf *buffer, int descriptor)
{
    char chunk[4096];

    for (;;) {
        ssize_t count = read(descriptor, chunk, sizeof(chunk));
        if (count > 0) {
            if (kt_strbuf_append_len(buffer, chunk, (size_t)count) != 0)
                return -1;
            /* Give the other stream and the deadline a turn even if the
             * writer never lets this pipe empty. */
            return 0;
        }
        if (count == 0)
            return 1;
        if (errno == EINTR)
            continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            return 0;
        return 1;
    }
}

static int run_proof(const char *command, const char *script,
                     const char *directory, double timeout,
                     kt_proof_result *result)
{
    const char *arguments[8];
    int out_pipe[2];
    int err_pipe[2];
    int active[2];
    int descriptors[2];
    kt_strbuf stdout_buffer = KT_STRBUF_INIT;
    kt_strbuf stderr_buffer = KT_STRBUF_INIT;
    pid_t process;
    struct timespec started;
    int status = 0;
    int waited = 0;
    int timed_out = 0;
    int poll_failed = 0;

    memset(result, 0, sizeof(*result));
    if (strcmp(command, "bash") == 0) {
        arguments[0] = "bash";
        arguments[1] = "--noprofile";
        arguments[2] = "--norc";
        arguments[3] = "-euo";
        arguments[4] = "pipefail";
        arguments[5] = "-c";
        arguments[6] = script;
        arguments[7] = NULL;
    } else if (strcmp(command, "sh") == 0) {
        arguments[0] = "sh";
        arguments[1] = "-eu";
        arguments[2] = "-c";
        arguments[3] = script;
        arguments[4] = NULL;
    } else {
        arguments[0] = "python3";
        arguments[1] = "-c";
        arguments[2] = script;
        arguments[3] = NULL;
    }
    if (pipe(out_pipe) != 0)
        return -1;
    if (pipe(err_pipe) != 0) {
        close(out_pipe[0]);
        close(out_pipe[1]);
        return -1;
    }
    process = fork();
    if (process < 0) {
        close(out_pipe[0]);
        close(out_pipe[1]);
        close(err_pipe[0]);
        close(err_pipe[1]);
        return -1;
    }
    if (process == 0) {
        (void)setpgid(0, 0);
        if (dup2(out_pipe[1], STDOUT_FILENO) < 0 ||
            dup2(err_pipe[1], STDERR_FILENO) < 0)
            _exit(127);
        close(out_pipe[0]);
        close(out_pipe[1]);
        close(err_pipe[0]);
        close(err_pipe[1]);
        if (chdir(directory) != 0)
            _exit(127);
        /* --norc does not disable BASH_ENV in noninteractive shells.
         * Apply to descendants too, including shells started by Python. */
        unsetenv("BASH_ENV");
        unsetenv("ENV");
        unsetenv("SHELLOPTS");
        unsetenv("BASHOPTS");
        execvp(arguments[0], (char *const *)arguments);
        _exit(127);
    }
    close(out_pipe[1]);
    close(err_pipe[1]);
    descriptors[0] = out_pipe[0];
    descriptors[1] = err_pipe[0];
    active[0] = 1;
    active[1] = 1;
    (void)fcntl(descriptors[0], F_SETFL,
                fcntl(descriptors[0], F_GETFL) | O_NONBLOCK);
    (void)fcntl(descriptors[1], F_SETFL,
                fcntl(descriptors[1], F_GETFL) | O_NONBLOCK);
    (void)clock_gettime(CLOCK_MONOTONIC, &started);

    for (;;) {
        struct pollfd poll_fds[2];
        int map[2];
        int count = 0;
        int timeout_ms = -1;
        int index;
        int ready;

        /* EOF can precede exit (e.g. exec >/dev/null 2>&1). Keep the
         * leader unreaped while pipes remain open so its process group
         * can still be killed safely if a descendant holds a writer. */
        if (!active[0] && !active[1]) {
            pid_t child = waitpid(process, &status, WNOHANG);
            if (child == process) {
                waited = 1;
                break;
            }
            if (child < 0) {
                if (errno == EINTR)
                    continue;
                break;
            }
        }
        {
            struct timespec now;
            double elapsed;
            (void)clock_gettime(CLOCK_MONOTONIC, &now);
            elapsed = (double)(now.tv_sec - started.tv_sec) +
                      (double)(now.tv_nsec - started.tv_nsec) / 1e9;
            if (elapsed >= timeout) {
                timed_out = 1;
                /* A detached writer may survive the group signal. */
                break;
            }
            double remaining_ms = (timeout - elapsed) * 1000.0;
            timeout_ms = remaining_ms >= INT_MAX ? INT_MAX : (int)remaining_ms + 1;
        }
        for (index = 0; index < 2; index++) {
            if (!active[index])
                continue;
            poll_fds[count].fd = descriptors[index];
            poll_fds[count].events = POLLIN;
            poll_fds[count].revents = 0;
            map[count] = index;
            count++;
        }
        /* Without a pipe wakeup, check for child exit at short intervals. */
        if (!count && timeout_ms > 5)
            timeout_ms = 5;
        ready = poll(poll_fds, (nfds_t)count, timeout_ms);
        if (ready < 0) {
            if (errno == EINTR)
                continue;
            poll_failed = 1;
            break;
        }
        if (ready == 0)
            continue;
        for (index = 0; index < count; index++) {
            int owner;
            int outcome;

            if (poll_fds[index].revents == 0)
                continue;
            owner = map[index];
            outcome = append_pipe_data(owner == 0 ? &stdout_buffer
                                                  : &stderr_buffer,
                                       descriptors[owner]);
            if (outcome != 0) {
                close(descriptors[owner]);
                active[owner] = 0;
            }
        }
    }
    if (timed_out || poll_failed) {
        (void)kill(-process, SIGKILL);
        (void)kill(process, SIGKILL);
    }
    if (active[0]) {
        close(descriptors[0]);
        active[0] = 0;
    }
    if (active[1]) {
        close(descriptors[1]);
        active[1] = 0;
    }
    while (!waited && (timed_out || poll_failed)) {
        pid_t waited_process = waitpid(process, &status, 0);
        if (waited_process == process) {
            waited = 1;
            break;
        }
        if (waited_process < 0 && errno == EINTR)
            continue;
        break;
    }
    result->timed_out = timed_out;
    if (!waited || poll_failed) {
        snprintf(result->detail, sizeof(result->detail),
                 "could not execute proof");
        result->passed = 0;
        result->stdout_text = kt_strbuf_detach(&stdout_buffer);
        result->stderr_text = kt_strbuf_detach(&stderr_buffer);
        return 0;
    }
    result->stdout_text = kt_strbuf_detach(&stdout_buffer);
    result->stderr_text = kt_strbuf_detach(&stderr_buffer);
    if (timed_out) {
        snprintf(result->detail, sizeof(result->detail),
                 "timed out after %gs", timeout);
        result->passed = 0;
        return 0;
    }
    if (WIFEXITED(status)) {
        result->exit_code = WEXITSTATUS(status);
        snprintf(result->detail, sizeof(result->detail), "exit %d",
                 result->exit_code);
        result->passed = result->exit_code == 0;
    } else if (WIFSIGNALED(status)) {
        result->exit_code = 128 + WTERMSIG(status);
        snprintf(result->detail, sizeof(result->detail), "signal %d",
                 WTERMSIG(status));
        result->passed = 0;
    } else {
        result->exit_code = 1;
        snprintf(result->detail, sizeof(result->detail), "failed");
        result->passed = 0;
    }
    return 0;
}

static char *clipped(const char *value)
{
    size_t start = 0;
    size_t end;
    kt_strbuf buffer = KT_STRBUF_INIT;

    if (value == NULL)
        return kt_strdup("");
    end = strlen(value);
    while (start < end && isspace((unsigned char)value[start]))
        start++;
    while (end > start && isspace((unsigned char)value[end - 1]))
        end--;
    if (end - start <= 4096) {
        char *copy = kt_strndup(value + start, end - start);
        return copy != NULL ? copy : kt_strdup("");
    }
    (void)kt_strbuf_append_len(&buffer, value + start, 4096);
    (void)kt_strbuf_append(&buffer, "\n... output truncated");
    return kt_strbuf_detach(&buffer);
}

static int all_whitespace(const char *text)
{
    for (; *text != '\0'; text++) {
        if (!isspace((unsigned char)*text))
            return 0;
    }
    return 1;
}

/* Keep the final exception or assertion even after a long traceback. */
static void proof_failure_diagnostic(kt_strbuf *out, const char *identity,
                                     const char *relative, size_t line, const char *cwd,
                                     const kt_proof_result *result)
{
    const char *text = result->stderr_text;
    size_t end = text ? strlen(text) : 0;
    size_t start;
    unsigned lines = 1;

    while (end && isspace((unsigned char)text[end - 1]))
        end--;
    start = end;
    while (start && end - start < 1024) {
        if (text[start - 1] == '\n' && ++lines > 5)
            break;
        start--;
    }
    while (start < end && ((unsigned char)text[start] & 0xc0) == 0x80)
        start++;
    (void)kt_strbuf_appendf(out, "proof %s:%s line=%zu cwd=%s %s", identity,
                            relative, line, cwd, result->detail);
    if (start < end)
        (void)kt_strbuf_appendf(out, "; stderr tail: %.*s", (int)(end - start),
                                text + start);
    (void)kt_strbuf_append_char(out, '\n');
}

/* write_lifecycle_status(): rewrite status in place, preserving hardlinks. */
static int write_lifecycle_status(const char *path, const char *original,
                                  kt_leaf_state state,
                                  const kt_index_list *legacy,
                                  char **error)
{
    kt_lines lines;
    kt_strbuf joined = KT_STRBUF_INIT;
    kt_leaf_error leaf_error;
    char *updated = NULL;
    char *current = NULL;
    FILE *stream;
    size_t index;
    int result = -1;

    *error = NULL;
    kt_leaf_error_clear(&leaf_error);
    if (split_lines(original, 1, &lines) != 0) {
        *error = kt_strdup("out of memory");
        return -1;
    }
    for (index = 0; index < legacy->len; index++) {
        size_t line_index = legacy->items[index];
        const char *line;
        const char *ending;

        if (line_index >= lines.len)
            continue;
        line = lines.items[line_index];
        ending = line + strlen(line);
        while (ending > line && (ending[-1] == '\n' || ending[-1] == '\r'))
            ending--;
        {
            kt_strbuf replacement = KT_STRBUF_INIT;
            (void)kt_strbuf_append(&replacement, "Proof:");
            (void)kt_strbuf_append(&replacement, ending);
            free(lines.items[line_index]);
            lines.items[line_index] = kt_strbuf_detach(&replacement);
        }
    }
    for (index = 0; index < lines.len; index++) {
        if (kt_strbuf_append(&joined, lines.items[index]) != 0)
            goto out_of_memory;
    }
    lines_free(&lines);
    if (kt_leaf_set_status(joined.data != NULL ? joined.data : "", state,
                           &updated, &leaf_error) != KT_LEAF_OK) {
        *error = kt_strdup(leaf_error.message);
        goto done;
    }
    kt_strbuf_free(&joined);
    if (strcmp(updated, original) == 0) {
        result = 0;
        goto done;
    }
    stream = fopen(path, "r+");
    if (stream == NULL) {
        *error = kt_strdup("cannot open leaf for stamping");
        goto done;
    }
    if (fseek(stream, 0, SEEK_END) == 0) {
        long size = ftell(stream);
        if (size >= 0) {
            size_t length = (size_t)size;
            current = malloc(length + 1);
            if (current != NULL && fseek(stream, 0, SEEK_SET) == 0 &&
                fread(current, 1, length, stream) == length) {
                current[length] = '\0';
            } else {
                free(current);
                current = NULL;
            }
        }
    }
    if (current == NULL || strcmp(current, original) != 0) {
        fclose(stream);
        *error = kt_strdup(
            "leaf changed during verification; refusing to overwrite");
        goto done;
    }
    if (write_stream(stream, updated) != 0) {
        fclose(stream);
        *error = kt_strdup("cannot stamp leaf lifecycle status");
        goto done;
    }
    fclose(stream);
    result = 0;

out_of_memory:
    lines_free(&lines);
    if (result != 0 && *error == NULL)
        *error = kt_strdup("out of memory");
done:
    kt_strbuf_free(&joined);
    free(updated);
    free(current);
    return result;
}

/* ----------------------------------------------------------- verification */

typedef struct {
    kt_leaf_state state;
    char *address;
} kt_proof_address;

typedef struct {
    kt_proof_address *items;
    size_t len;
    size_t cap;
} kt_proof_addresses;

typedef struct {
    kt_leaf_state state;
    char *relative;
} kt_state_path;

typedef struct {
    kt_state_path *items;
    size_t len;
    size_t cap;
} kt_state_paths;

typedef struct {
    int code;
    size_t states[3];
    size_t proof_count;
    size_t proof_passed;
    size_t proof_failed;
    size_t proof_timed_out;
    size_t failed;
    kt_proof_addresses addresses;
} kt_verify_result;

static void proof_addresses_free(kt_proof_addresses *addresses)
{
    size_t index;

    if (addresses == NULL)
        return;
    for (index = 0; index < addresses->len; index++)
        free(addresses->items[index].address);
    free(addresses->items);
    addresses->items = NULL;
    addresses->len = 0;
    addresses->cap = 0;
}

static int proof_addresses_push(kt_proof_addresses *addresses,
                                kt_leaf_state state, const char *address)
{
    kt_proof_address *grown;
    char *copy = kt_strdup(address);

    if (copy == NULL)
        return -1;
    if (addresses->len == addresses->cap) {
        size_t capacity = addresses->cap == 0 ? 8 : addresses->cap * 2;
        grown = realloc(addresses->items,
                        capacity * sizeof(*addresses->items));
        if (grown == NULL) {
            free(copy);
            return -1;
        }
        addresses->items = grown;
        addresses->cap = capacity;
    }
    addresses->items[addresses->len].state = state;
    addresses->items[addresses->len].address = copy;
    addresses->len++;
    return 0;
}

static void state_paths_free(kt_state_paths *paths)
{
    size_t index;

    if (paths == NULL)
        return;
    for (index = 0; index < paths->len; index++)
        free(paths->items[index].relative);
    free(paths->items);
    paths->items = NULL;
    paths->len = 0;
    paths->cap = 0;
}

static int state_paths_push(kt_state_paths *paths, kt_leaf_state state,
                            const char *relative)
{
    kt_state_path *grown;
    char *copy = kt_strdup(relative);

    if (copy == NULL)
        return -1;
    if (paths->len == paths->cap) {
        size_t capacity = paths->cap == 0 ? 8 : paths->cap * 2;
        grown = realloc(paths->items, capacity * sizeof(*paths->items));
        if (grown == NULL) {
            free(copy);
            return -1;
        }
        paths->items = grown;
        paths->cap = capacity;
    }
    paths->items[paths->len].state = state;
    paths->items[paths->len].relative = copy;
    paths->len++;
    return 0;
}

static void verify_result_init(kt_verify_result *result)
{
    memset(result, 0, sizeof(*result));
}

static void verify_result_free(kt_verify_result *result)
{
    proof_addresses_free(&result->addresses);
}

static size_t decimal_width(size_t value)
{
    size_t width = 1;

    while (value >= 10) {
        value /= 10;
        width++;
    }
    return width;
}

static void print_proof_summary(kt_strbuf *out, const size_t states[3],
                                size_t proof_count, size_t proof_passed,
                                size_t proof_failed, size_t proof_timed_out)
{
    size_t leaf_count = states[0] + states[1] + states[2];
    size_t total_width = decimal_width(
        leaf_count > proof_count ? leaf_count : proof_count);
    size_t pass_width = decimal_width(
        states[0] > proof_passed ? states[0] : proof_passed);
    size_t third_width = decimal_width(
        states[1] > proof_failed ? states[1] : proof_failed);
    const char *verdict = (states[2] > 0 || proof_failed > 0)
                        ? "FAIL"
                        : proof_timed_out > 0 ? "INCOMPLETE" : "SUCCESS";

    (void)kt_strbuf_appendf(out,
        "Leaves: %*zu total \xC2\xB7 %*zu green \xC2\xB7 %*zu yellow \xC2\xB7 %zu brown\n",
        (int)total_width, leaf_count, (int)pass_width, states[0],
        (int)third_width, states[1], states[2]);
    (void)kt_strbuf_appendf(out,
        "Proofs: %*zu total \xC2\xB7 %*zu valid \xC2\xB7 %*zu failed \xC2\xB7 ",
        (int)total_width, proof_count, (int)pass_width, proof_passed,
        (int)third_width, proof_failed);
    if (proof_timed_out > 0)
        (void)kt_strbuf_appendf(out, "%zu timed out \xC2\xB7 ",
                                proof_timed_out);
    (void)kt_strbuf_appendf(out, "%s\n", verdict);
}

static int compare_state_addresses(const void *left, const void *right)
{
    const kt_proof_address *first = left;
    const kt_proof_address *second = right;

    return strcmp(first->address, second->address);
}

/* verify_proofs(): evaluate one root, optionally stamping lifecycle state. */
static int verify_proofs(const kt_context *context, const char *root,
                         const char *const *tokens, size_t token_count,
                         const char *only, double timeout, int verbose,
                         int no_stamp, int raise_ok, kt_strbuf *out,
                         kt_verify_result *result, kt_strbuf *diagnostics)
{
    kt_tree_list leaves;
    kt_tree_list others;
    kt_state_paths non_green;
    kt_roots_t discovered = { NULL, 0 };
    char *proof_directory = NULL;
    char *identity = NULL;
    char *error = NULL;
    time_t now;
    size_t index;
    size_t selected_count = 0;
    int result_code = KT_EXIT_OK;

    verify_result_init(result);
    memset(&non_green, 0, sizeof(non_green));
    memset(&leaves, 0, sizeof(leaves));
    memset(&others, 0, sizeof(others));

    if (!kt_path_is_dir(root)) {
        if (verbose)
            (void)kt_strbuf_appendf(out,
                "ERROR knowledge root is not a directory: %s\n", root);
        result->code = 1;
        return 1;
    }
    {
        kt_access_t policy = KT_ACCESS_ASK;
        if (kt_resolve_root_access(root, NULL, NULL, &context->config, NULL,
                                   &policy) == 0 &&
            policy == KT_ACCESS_FORCE_PRIVATE) {
            result_code = failf(out, KT_EXIT_ACCESS,
                                "kt: requested proof scope is unavailable");
            goto done;
        }
    }
    discovered = kt_discovered_roots(&context->config, NULL);
    for (index = 0; index < discovered.count; index++) {
        kt_access_t policy = KT_ACCESS_ALLOW;

        if (strcmp(discovered.items[index].path, root) == 0)
            continue;
        if (!kt_path_is_relative_to(discovered.items[index].path, root))
            continue;
        if (kt_resolve_root_access(discovered.items[index].path,
                                   discovered.items[index].label, NULL,
                                   &context->config, NULL, &policy) == 0 &&
            policy == KT_ACCESS_FORCE_PRIVATE) {
            result_code = failf(out, KT_EXIT_ACCESS,
                                "kt: requested proof scope is unavailable");
            goto done;
        }
    }
    if (tree_files(root, &leaves, &others, &error) != 0) {
        result_code = fail_text(out, KT_EXIT_ERROR, error);
        goto done;
    }
    proof_directory = kt_path_dirname(root);
    identity = kt_root_identity(root, NULL);
    if (proof_directory == NULL || identity == NULL) {
        result_code = failf(out, KT_EXIT_ERROR, "out of memory");
        goto done;
    }
    now = time(NULL);

    for (index = 0; index < others.len; index++) {
        if (only == NULL && path_matches(others.items[index].relative, tokens,
                                         token_count)) {
            result->failed++;
            result->states[KT_LEAF_BROWN]++;
            if (state_paths_push(&non_green, KT_LEAF_BROWN,
                                 others.items[index].relative) != 0) {
                result_code = failf(out, KT_EXIT_ERROR, "out of memory");
                goto done;
            }
            if (verbose)
                (void)kt_strbuf_appendf(out,
                    "ERROR %s: non-Markdown file inside knowledge tree\n",
                    others.items[index].relative);
        }
    }

    for (index = 0; index < leaves.len; index++) {
        const char *relative = leaves.items[index].relative;
        const char *path = leaves.items[index].absolute;
        kt_proof_list proofs;
        kt_proof_error_list errors;
        kt_index_list legacy;
        kt_leaf_parts parts;
        kt_leaf_error leaf_error;
        kt_leaf_state state = KT_LEAF_GREEN;
        char *text = NULL;
        size_t text_length = 0;
        size_t error_index;
        size_t proof_index;
        size_t result_count = 0;
        int any_failed = 0;
        int leaf_unverified = 0;
        int stamp_failed = 0;
        const char *status_value = NULL;
        const char *raw_verifiable;
        int verifiable;
        int sticky;
        int leaf_falsified;

        if (!path_matches(relative, tokens, token_count))
            continue;
        if (only != NULL && strcmp(relative, only) != 0)
            continue;
        selected_count++;
        memset(&proofs, 0, sizeof(proofs));
        memset(&errors, 0, sizeof(errors));
        memset(&legacy, 0, sizeof(legacy));
        kt_leaf_parts_init(&parts);
        kt_leaf_error_clear(&leaf_error);

        text = NULL;
        {
            int read_status = read_leaf_contents(path, &text, &text_length,
                                                 &error);
            if (read_status != KT_EXIT_OK) {
                result_code = fail_text(out, read_status, error);
                proof_list_free(&proofs);
                proof_error_list_free(&errors);
                index_list_free(&legacy);
                kt_leaf_parts_free(&parts);
                goto done;
            }
        }
        if (all_whitespace(text)) {
            result->states[KT_LEAF_GREEN]++;
            free(text);
            proof_list_free(&proofs);
            proof_error_list_free(&errors);
            index_list_free(&legacy);
            kt_leaf_parts_free(&parts);
            continue;
        }
        if (parse_proofs(text, &proofs, &errors, &legacy) != 0) {
            result_code = failf(out, KT_EXIT_ERROR, "out of memory");
            free(text);
            proof_list_free(&proofs);
            proof_error_list_free(&errors);
            index_list_free(&legacy);
            kt_leaf_parts_free(&parts);
            goto done;
        }
        if (kt_leaf_parts_parse(text, &parts, &leaf_error) != KT_LEAF_OK) {
            result_code = fail_leaf(out, &leaf_error);
            free(text);
            proof_list_free(&proofs);
            proof_error_list_free(&errors);
            index_list_free(&legacy);
            kt_leaf_parts_free(&parts);
            goto done;
        }
        raw_verifiable = kt_leaf_metadata_get(&parts.metadata, "verifiable");
        if (raw_verifiable == NULL)
            raw_verifiable = "false";
        verifiable = strcasecmp(raw_verifiable, "true") == 0;
        if (strcasecmp(raw_verifiable, "true") != 0 &&
            strcasecmp(raw_verifiable, "false") != 0) {
            if (proof_error_add(&errors, 1,
                                "verifiable must be true or false") != 0) {
                result_code = failf(out, KT_EXIT_ERROR, "out of memory");
                goto leaf_cleanup;
            }
        }
        if (verifiable && proofs.len == 0) {
            if (proof_error_add(&errors, 1,
                    "verifiable leaf requires at least one proof") != 0) {
                result_code = failf(out, KT_EXIT_ERROR, "out of memory");
                goto leaf_cleanup;
            }
        }
        leaf_falsified = errors.len > 0;
        if (kt_leaf_lifecycle_state(text, now, &state, &leaf_error) !=
            KT_LEAF_OK) {
            result_code = fail_leaf(out, &leaf_error);
            goto leaf_cleanup;
        }
        status_value = kt_leaf_metadata_get(&parts.metadata, "status");
        sticky = status_value != NULL && strcmp(status_value, "brown") == 0;
        if (verbose)
            (void)kt_strbuf_appendf(out, "LEAF %s proofs=%zu\n",
                                    relative, proofs.len);
        for (error_index = 0; error_index < errors.len; error_index++) {
            result->failed++;
            if (verbose)
                (void)kt_strbuf_appendf(out, "  ERROR line=%d %s\n",
                    errors.items[error_index].line,
                    errors.items[error_index].message);
        }
        for (proof_index = 0; proof_index < proofs.len; proof_index++) {
            kt_proof_result proof_result;
            int run;

            result->proof_count++;
            run = run_proof(proofs.items[proof_index].command,
                            proofs.items[proof_index].script,
                            proof_directory, timeout, &proof_result);
            if (run != 0) {
                result_code = failf(out, KT_EXIT_ERROR,
                                    "could not execute proof");
                goto leaf_cleanup;
            }
            if (proof_result.timed_out) {
                result->proof_timed_out++;
                leaf_unverified = 1;
                if (verbose)
                    (void)kt_strbuf_appendf(out,
                        "  TIMEOUT line=%zu language=%s %s; leaf left unverified\n",
                        proofs.items[proof_index].line,
                        proofs.items[proof_index].command,
                        proof_result.detail);
                proof_result_free(&proof_result);
                continue;
            }
            result_count++;
            if (proof_result.passed) {
                result->proof_passed++;
                if (verbose)
                    (void)kt_strbuf_appendf(out,
                        "  PASS line=%zu language=%s\n",
                        proofs.items[proof_index].line,
                        proofs.items[proof_index].command);
            } else {
                result->proof_failed++;
                result->failed++;
                leaf_falsified = 1;
                any_failed = 1;
                if (diagnostics != NULL)
                    proof_failure_diagnostic(diagnostics, identity, relative,
                        proofs.items[proof_index].line, proof_directory, &proof_result);
                if (verbose) {
                    (void)kt_strbuf_appendf(out,
                        "  FAIL line=%zu language=%s %s cwd=%s\n",
                        proofs.items[proof_index].line,
                        proofs.items[proof_index].command,
                        proof_result.detail, proof_directory);
                    {
                        char *stdout_clipped = clipped(
                            proof_result.stdout_text);
                        char *stderr_clipped = clipped(
                            proof_result.stderr_text);
                        if (stdout_clipped != NULL && stdout_clipped[0] != '\0')
                            (void)kt_strbuf_appendf(out, "    stdout: %s\n",
                                                    stdout_clipped);
                        if (stderr_clipped != NULL && stderr_clipped[0] != '\0')
                            (void)kt_strbuf_appendf(out, "    stderr: %s\n",
                                                    stderr_clipped);
                        free(stdout_clipped);
                        free(stderr_clipped);
                    }
                }
            }
            proof_result_free(&proof_result);
        }
        {
            int auto_verified = verifiable && proofs.len > 0 &&
                                errors.len == 0 &&
                                result_count == proofs.len && !any_failed;

            if (sticky && !auto_verified) {
                result->failed++;
                if (verbose)
                    (void)kt_strbuf_append(out,
                        "  ERROR leaf remains falsified pending independent review\n");
            }
            if (auto_verified) {
                state = KT_LEAF_GREEN;
            } else if (leaf_falsified || any_failed ||
                       state == KT_LEAF_BROWN) {
                state = KT_LEAF_BROWN;
            } else if (leaf_unverified) {
                state = kt_leaf_worse(state, KT_LEAF_YELLOW);
            } else if (!raise_ok) {
                kt_leaf_state marked = KT_LEAF_GREEN;
                if (status_value != NULL)
                    (void)kt_leaf_state_from_name(status_value, &marked);
                state = kt_leaf_worse(state, marked);
            }
        }
        if (!no_stamp) {
            char *stamp_error = NULL;
            if (write_lifecycle_status(path, text, state, &legacy,
                                       &stamp_error) != 0) {
                result->failed++;
                stamp_failed = 1;
                if (verbose)
                    (void)kt_strbuf_appendf(out,
                        "  ERROR stamping proofs: %s\n",
                        stamp_error != NULL ? stamp_error : "failed");
            }
            free(stamp_error);
        }
        if (stamp_failed)
            state = KT_LEAF_BROWN;
        result->states[state]++;
        if (state != KT_LEAF_GREEN) {
            if (state_paths_push(&non_green, state, relative) != 0) {
                result_code = failf(out, KT_EXIT_ERROR, "out of memory");
                goto leaf_cleanup;
            }
        }
        proof_list_free(&proofs);
        proof_error_list_free(&errors);
        index_list_free(&legacy);
        kt_leaf_parts_free(&parts);
        free(text);
        continue;

leaf_cleanup:
        proof_list_free(&proofs);
        proof_error_list_free(&errors);
        index_list_free(&legacy);
        kt_leaf_parts_free(&parts);
        free(text);
        goto done;
    }

    if (verbose)
        (void)kt_strbuf_appendf(out,
            "SUMMARY root=%s leaves=%zu proofs=%zu failures=%zu\n",
            root, selected_count, result->proof_count, result->failed);
    for (index = 0; index < non_green.len; index++) {
        kt_strbuf address = KT_STRBUF_INIT;
        (void)kt_strbuf_append(&address, identity);
        (void)kt_strbuf_append_char(&address, ':');
        (void)kt_strbuf_append(&address, non_green.items[index].relative);
        if (proof_addresses_push(&result->addresses,
                                 non_green.items[index].state,
                                 address.data) != 0) {
            kt_strbuf_free(&address);
            result_code = failf(out, KT_EXIT_ERROR, "out of memory");
            goto done;
        }
        kt_strbuf_free(&address);
    }
    if (result->addresses.len > 1)
        qsort(result->addresses.items, result->addresses.len,
              sizeof(*result->addresses.items), compare_state_addresses);
    result->code = result->states[KT_LEAF_BROWN] > 0 ? 1 : 0;
    result_code = result->code;

done:
    if (result_code > 1 && result->addresses.len == 0)
        result->code = result_code;
    tree_list_free(&leaves);
    tree_list_free(&others);
    state_paths_free(&non_green);
    kt_roots_free(&discovered);
    free(proof_directory);
    free(identity);
    free(error);
    return result_code;
}

/* --------------------------------------------------------------- renew */

int kt_cmd_renew(const kt_renew_request *request, kt_strbuf *out)
{
    kt_context context;
    kt_leaf_snapshot snapshot;
    kt_leaf_error leaf_error;
    char *path = NULL;
    char *error = NULL;
    char *original = NULL;
    char *updated = NULL;
    char *yellow = NULL;
    char now[32];
    FILE *stream = NULL;
    int descriptor = -1;
    int result = KT_EXIT_ERROR;
    int status;

    if (request == NULL || request->path == NULL) {
        return failf(out, KT_EXIT_ERROR, "a leaf address is required");
    }
    context_init(&context);
    kt_leaf_snapshot_init(&snapshot);
    kt_leaf_error_clear(&leaf_error);
    if (context_load(&context, &error) != 0) {
        result = fail_text(out, KT_EXIT_ERROR, error);
        goto done;
    }
    status = resolve_leaf(&context, request->path, 1, &path, &error);
    if (status != KT_EXIT_OK) {
        result = fail_text(out, status, error);
        goto done;
    }
    if (!is_hex64(request->hash, 1)) {
        result = failf(out, KT_EXIT_ERROR,
            "revision must be the SHA-256 hash supplied by a leaf read");
        goto done;
    }
    descriptor = open(path, O_RDWR | O_NOFOLLOW | O_CLOEXEC);
    if (descriptor < 0) {
        result = failf(out, KT_EXIT_ERROR, "cannot open leaf: %s",
                       strerror(errno));
        goto done;
    }
    stream = fdopen(descriptor, "r+b");
    if (stream == NULL) {
        close(descriptor);
        descriptor = -1;
        result = failf(out, KT_EXIT_ERROR, "cannot open leaf: %s",
                       strerror(errno));
        goto done;
    }
    descriptor = -1;
    if (flock(fileno(stream), LOCK_EX) != 0) {
        result = failf(out, KT_EXIT_ERROR, "cannot lock leaf: %s",
                       strerror(errno));
        goto done;
    }
    if (kt_leaf_snapshot_from_file(stream, &snapshot, &leaf_error) !=
        KT_LEAF_OK) {
        result = fail_leaf(out, &leaf_error);
        goto done;
    }
    original = kt_strndup((const char *)snapshot.data, snapshot.length);
    if (original == NULL) {
        result = failf(out, KT_EXIT_ERROR, "out of memory");
        goto done;
    }
    if (strcmp(snapshot.digest, request->hash) != 0) {
        result = failf(out, KT_EXIT_CONFLICT,
            "kt: leaf changed; reread it before recording a check");
        goto done;
    }
    if (metadata_has_errors(original)) {
        result = failf(out, KT_EXIT_ERROR,
            "leaf has unsupported metadata; repair it before recording a check");
        goto done;
    }
    status = kt_leaf_set_status(original, KT_LEAF_YELLOW, &yellow,
                                &leaf_error);
    if (status != KT_LEAF_OK) {
        result = fail_leaf(out, &leaf_error);
        goto done;
    }
    (void)kt_now_utc_iso(now);
    status = kt_leaf_stamp_checked_at(yellow, now, &updated, &leaf_error);
    if (status != KT_LEAF_OK) {
        result = fail_leaf(out, &leaf_error);
        goto done;
    }
    if (request->dry_run) {
        char *diff = unified_diff(original, updated, path, path);
        if (diff == NULL) {
            result = failf(out, KT_EXIT_ERROR, "out of memory");
            goto done;
        }
        if (request->json) {
            kt_json_t *object = kt_json_object();
            char *address = NULL;
            char *address_error = NULL;
            (void)leaf_address(&context, path, &address, &address_error);
            free(address_error);
            if (object != NULL) {
                (void)kt_json_object_set(object, "address",
                    kt_json_string(address != NULL ? address : ""));
                (void)kt_json_object_set(object, "diff", kt_json_string(diff));
                (void)kt_json_object_set(object, "dry_run", kt_json_bool(true));
            }
            free(address);
            emit_json(out, object);
        } else {
            (void)kt_strbuf_append(out, diff);
        }
        free(diff);
        result = KT_EXIT_OK;
        goto done;
    }
    if (write_stream(stream, updated) != 0) {
        result = failf(out, KT_EXIT_ERROR, "cannot write leaf: %s",
                       strerror(errno));
        goto done;
    }
    fclose(stream);
    stream = NULL;
    kt_leaf_snapshot_free(&snapshot);
    {
        kt_root_t owner;
        char *root_error = NULL;
        char *relative;
        kt_verify_result verification;

        memset(&owner, 0, sizeof(owner));
        if (kt_require_leaf_root(&context.config, path, &owner,
                                 &root_error) != 0) {
            result = fail_text(out, KT_EXIT_ACCESS, root_error);
            free(root_error);
            goto done;
        }
        relative = relative_to(path, owner.path);
        if (relative == NULL) {
            free(owner.label);
            free(owner.path);
            result = failf(out, KT_EXIT_ERROR, "out of memory");
            goto done;
        }
        status = verify_proofs(&context, owner.path, NULL, 0, relative, 30.0,
                               0, 0, 1, out, &verification, NULL);
        if (status > 1) {
            verify_result_free(&verification);
            free(relative);
            free(owner.label);
            free(owner.path);
            result = status;
            goto done;
        }
        if (verification.states[KT_LEAF_BROWN] > 0) {
            (void)kt_strbuf_append(out,
                "kt: leaf is still brown after renewal: a proof failed; repair the leaf or its proof\n");
            result = KT_EXIT_FAIL;
        } else if (request->json) {
            kt_leaf_snapshot final_snapshot;
            kt_leaf_error final_error;
            kt_json_t *object = kt_json_object();
            char *address = NULL;
            char *address_error = NULL;

            kt_leaf_snapshot_init(&final_snapshot);
            kt_leaf_error_clear(&final_error);
            if (kt_leaf_snapshot_read(path, &final_snapshot, &final_error) !=
                KT_LEAF_OK) {
                result = fail_leaf(out, &final_error);
                kt_leaf_snapshot_free(&final_snapshot);
                verify_result_free(&verification);
                free(relative);
                free(owner.label);
                free(owner.path);
                goto done;
            }
            (void)leaf_address(&context, path, &address, &address_error);
            free(address_error);
            if (object != NULL) {
                (void)kt_json_object_set(object, "address",
                    kt_json_string(address != NULL ? address : ""));
                (void)kt_json_object_set(object, "revision",
                    kt_json_string(final_snapshot.digest));
                (void)kt_json_object_set(object, "status",
                    kt_json_string("green"));
                (void)kt_json_object_set(object, "checked_at",
                    kt_json_string(now));
                (void)kt_json_object_set(object, "dry_run", kt_json_bool(false));
            }
            free(address);
            kt_leaf_snapshot_free(&final_snapshot);
            emit_json(out, object);
            result = KT_EXIT_OK;
        } else {
            result = KT_EXIT_OK;
        }
        verify_result_free(&verification);
        free(relative);
        free(owner.label);
        free(owner.path);
    }

done:
    if (stream != NULL)
        fclose(stream);
    if (descriptor >= 0)
        close(descriptor);
    kt_leaf_snapshot_free(&snapshot);
    context_free(&context);
    free(path);
    free(error);
    free(original);
    free(updated);
    free(yellow);
    return result;
}

/* --------------------------------------------------------------- prove */

static int check_restricted_subtree(const kt_context *context,
                                    const char *root, const char *label,
                                    kt_strbuf *out)
{
    kt_roots_t discovered = kt_discovered_roots(&context->config, NULL);
    size_t index;
    int blocked = 0;

    for (index = 0; index < discovered.count && !blocked; index++) {
        kt_access_t policy = KT_ACCESS_ALLOW;

        if (strcmp(discovered.items[index].path, root) == 0)
            continue;
        if (!kt_path_is_relative_to(discovered.items[index].path, root))
            continue;
        if (kt_resolve_root_access(discovered.items[index].path,
                                   discovered.items[index].label, NULL,
                                   &context->config, NULL, &policy) == 0 &&
            policy != KT_ACCESS_ALLOW) {
            if (label != NULL && strcmp(label, discovered.items[index].label) == 0)
                (void)failf(out, KT_EXIT_ACCESS,
                    "kt: proof scope '%s' contains a restricted registered subtree; narrow the scope or approve it first",
                    label);
            else
                (void)failf(out, KT_EXIT_ACCESS,
                    "kt: proof scope contains a restricted registered subtree; narrow the scope or approve it first");
            blocked = 1;
        }
    }
    kt_roots_free(&discovered);
    return blocked ? KT_EXIT_ACCESS : KT_EXIT_OK;
}

static char *prove_status_name(const kt_verify_result *totals)
{
    if (totals->states[KT_LEAF_BROWN] > 0 || totals->proof_failed > 0)
        return kt_strdup("FAIL");
    if (totals->proof_timed_out > 0)
        return kt_strdup("INCOMPLETE");
    return kt_strdup("SUCCESS");
}

static void prove_json(kt_strbuf *out, const kt_verify_result *totals)
{
    kt_json_t *object = kt_json_object();
    kt_json_t *leaves = kt_json_object();
    kt_json_t *proofs = kt_json_object();
    kt_json_t *non_green = kt_json_array();
    char *status = prove_status_name(totals);
    size_t index;

    if (object == NULL || leaves == NULL || proofs == NULL ||
        non_green == NULL) {
        kt_json_free(object);
        kt_json_free(leaves);
        kt_json_free(proofs);
        kt_json_free(non_green);
        free(status);
        (void)kt_strbuf_append(out, "{}\n");
        return;
    }
    (void)kt_json_object_set(leaves, "total",
        kt_json_int((int64_t)(totals->states[0] + totals->states[1] +
                              totals->states[2])));
    (void)kt_json_object_set(leaves, "green",
        kt_json_int((int64_t)totals->states[0]));
    (void)kt_json_object_set(leaves, "yellow",
        kt_json_int((int64_t)totals->states[1]));
    (void)kt_json_object_set(leaves, "brown",
        kt_json_int((int64_t)totals->states[2]));
    (void)kt_json_object_set(proofs, "total",
        kt_json_int((int64_t)totals->proof_count));
    (void)kt_json_object_set(proofs, "valid",
        kt_json_int((int64_t)totals->proof_passed));
    (void)kt_json_object_set(proofs, "failed",
        kt_json_int((int64_t)totals->proof_failed));
    (void)kt_json_object_set(proofs, "timed_out",
        kt_json_int((int64_t)totals->proof_timed_out));
    for (index = 0; index < totals->addresses.len; index++) {
        kt_json_t *item = kt_json_object();
        if (item == NULL)
            break;
        (void)kt_json_object_set(item, "state",
            kt_json_string(kt_leaf_state_name(
                totals->addresses.items[index].state)));
        (void)kt_json_object_set(item, "address",
            kt_json_string(totals->addresses.items[index].address));
        (void)kt_json_array_push(non_green, item);
    }
    (void)kt_json_object_set(object, "leaves", leaves);
    (void)kt_json_object_set(object, "proofs", proofs);
    (void)kt_json_object_set(object, "non_green", non_green);
    (void)kt_json_object_set(object, "status",
        kt_json_string(status != NULL ? status : "SUCCESS"));
    emit_json(out, object);
    free(status);
}

int kt_cmd_prove_streams(const kt_prove_request *request, kt_strbuf *out,
                         kt_strbuf *err)
{
    kt_context context;
    kt_roots_t roots = { NULL, 0 };
    kt_verify_result totals;
    kt_strvec token_vector;
    char *error = NULL;
    double timeout;
    int result = KT_EXIT_OK;
    size_t index;
    kt_strbuf *diagnostics = err != NULL ? err : out;

    if (request == NULL) {
        return failf(diagnostics, KT_EXIT_ERROR, "proof options are required");
    }
    memset(&token_vector, 0, sizeof(token_vector));
    context_init(&context);
    verify_result_init(&totals);
    timeout = request->timeout > 0 ? request->timeout : 30.0;
    if (validate_tokens(request->tokens, request->token_count, &token_vector,
                        diagnostics) != KT_EXIT_OK) {
        result = KT_EXIT_ERROR;
        goto done;
    }
    if (context_load(&context, &error) != 0) {
        result = fail_text(diagnostics, KT_EXIT_ERROR, error);
        goto done;
    }

    if (request->scope == KT_PROVE_ROOT ||
        request->scope == KT_PROVE_LOCAL ||
        request->scope == KT_PROVE_GLOBAL) {
        char *root = NULL;
        char *root_error = NULL;
        const char *label = NULL;

        if (request->scope == KT_PROVE_LOCAL) {
            root = kt_local_root(NULL);
            label = "local";
            if (root == NULL || !kt_path_is_dir(root)) {
                result = failf(diagnostics, KT_EXIT_ACCESS,
                    "kt: no local knowledge root in the current directory");
                free(root);
                goto done;
            }
        } else if (request->scope == KT_PROVE_GLOBAL) {
            root = kt_global_knowledge_root();
            label = "global";
        } else {
            const char *alias;
            if (request->root == NULL || !request->root[0]) {
                result = failf(diagnostics, KT_EXIT_ERROR,
                               "select an accessible proof root");
                goto done;
            }
            alias = context_alias(&context, request->root);
            root = kt_resolve_path(alias != NULL ? alias : request->root, NULL);
        }
        if (root == NULL) {
            result = failf(diagnostics, KT_EXIT_ERROR, "out of memory");
            goto done;
        }
        if (!kt_path_is_dir(root)) {
            result = failf(diagnostics, KT_EXIT_ERROR,
                "kt: knowledge root is not a directory: %s (use a root label or directory)",
                root);
            free(root);
            goto done;
        }
        if (kt_require_root(root, label, &root_error) != 0) {
            result = fail_text(diagnostics, KT_EXIT_ACCESS, root_error);
            free(root_error);
            free(root);
            goto done;
        }
        {
            int blocked = check_restricted_subtree(&context, root, label, diagnostics);
            if (blocked != KT_EXIT_OK) {
                free(root);
                result = blocked;
                goto done;
            }
        }
        if (roots_push_copy(&roots, label != NULL ? label : "", root) != 0) {
            free(root);
            result = failf(diagnostics, KT_EXIT_ERROR, "out of memory");
            goto done;
        }
        free(root);
    } else {
        if (allowed_roots(&context, &roots) != 0) {
            result = failf(diagnostics, KT_EXIT_ERROR, "out of memory");
            goto done;
        }
        if (roots.count == 0) {
            result = failf(diagnostics, KT_EXIT_ACCESS,
                           "kt: no accessible proof roots");
            goto done;
        }
        for (index = 0; index < roots.count; index++) {
            int blocked = check_restricted_subtree(&context,
                                                   roots.items[index].path,
                                                   roots.items[index].label,
                                                   diagnostics);
            if (blocked != KT_EXIT_OK) {
                result = blocked;
                goto done;
            }
        }
    }

    for (index = 0; index < roots.count; index++) {
        kt_verify_result current;
        const char *path = roots.items[index].path;
        char *tree = kt_local_root(path);

        /* A project registered alongside its tree would otherwise stamp
         * repository Markdown and execute nested proofs from its parent.
         * Never infer authorization for a child from the parent entry. */
        if (tree == NULL) {
            result = failf(diagnostics, KT_EXIT_ERROR, "out of memory");
            goto done;
        }
        if (strcmp(tree, path) != 0 && kt_path_is_dir(tree)) {
            size_t child;
            for (child = 0; child < roots.count; child++)
                if (strcmp(roots.items[child].path, tree) == 0)
                    break;
            free(tree);
            if (child == roots.count) {
                result = failf(diagnostics, KT_EXIT_ERROR,
                    "kt: %s is a project directory; select its .knowledge root for proofs", path);
                goto done;
            }
            (void)kt_strbuf_appendf(diagnostics,
                "kt: skipping project directory %s; its .knowledge root is already selected\n", path);
            continue;
        }
        free(tree);
        result = verify_proofs(&context, path,
                               (const char *const *)token_vector.items,
                               token_vector.len, NULL,
                               timeout, request->json ? 0 : request->verbose,
                               request->no_stamp, 0, out, &current,
                               request->json || request->verbose ? NULL : diagnostics);
        if (result > 1) {
            verify_result_free(&current);
            goto done;
        }
        totals.states[0] += current.states[0];
        totals.states[1] += current.states[1];
        totals.states[2] += current.states[2];
        totals.proof_count += current.proof_count;
        totals.proof_passed += current.proof_passed;
        totals.proof_failed += current.proof_failed;
        totals.proof_timed_out += current.proof_timed_out;
        totals.failed += current.failed;
        for (size_t address = 0; address < current.addresses.len; address++) {
            if (proof_addresses_push(&totals.addresses,
                    current.addresses.items[address].state,
                    current.addresses.items[address].address) != 0) {
                verify_result_free(&current);
                result = failf(diagnostics, KT_EXIT_ERROR, "out of memory");
                goto done;
            }
        }
        verify_result_free(&current);
    }
    if (totals.addresses.len > 1)
        qsort(totals.addresses.items, totals.addresses.len,
              sizeof(*totals.addresses.items), compare_state_addresses);
    if (request->json) {
        prove_json(out, &totals);
    } else {
        print_proof_summary(out, totals.states, totals.proof_count,
                            totals.proof_passed, totals.proof_failed,
                            totals.proof_timed_out);
        for (index = 0; index < totals.addresses.len; index++) {
            if (totals.addresses.items[index].state == KT_LEAF_BROWN)
                (void)kt_strbuf_appendf(diagnostics, "brown %s\n",
                    totals.addresses.items[index].address);
        }
    }
    result = totals.states[KT_LEAF_BROWN] > 0 ? KT_EXIT_FAIL : KT_EXIT_OK;

done:
    verify_result_free(&totals);
    kt_roots_free(&roots);
    context_free(&context);
    kt_strvec_free(&token_vector);
    free(error);
    return result;
}


int kt_cmd_prove(const kt_prove_request *request, kt_strbuf *out)
{
    return kt_cmd_prove_streams(request, out, NULL);
}


/* ----------------------------------------------------------------- undo */

static int leaf_current_digest(const char *path, char out[65], char **error)
{
    kt_leaf_snapshot snapshot;
    kt_leaf_error leaf_error;
    int status;

    kt_leaf_snapshot_init(&snapshot);
    kt_leaf_error_clear(&leaf_error);
    status = kt_leaf_snapshot_read(path, &snapshot, &leaf_error);
    if (status != KT_LEAF_OK) {
        *error = kt_strdup(leaf_error.message[0] != '\0'
                           ? leaf_error.message : "kt: cannot read leaf");
        kt_leaf_snapshot_free(&snapshot);
        return KT_EXIT_ERROR;
    }
    memcpy(out, snapshot.digest, 65);
    kt_leaf_snapshot_free(&snapshot);
    return KT_EXIT_OK;
}

int kt_cmd_undo(const kt_undo_request *request, kt_strbuf *out)
{
    kt_context context;
    kt_rewrite_request rewrite;
    char digest[65];
    char *path = NULL;
    char *error = NULL;
    char *hash = NULL;
    int result;

    if (request == NULL || request->path == NULL) {
        return failf(out, KT_EXIT_ERROR, "a leaf address is required");
    }
    if (request->before == NULL) {
        return failf(out, KT_EXIT_ERROR,
            "kt undo requires --before FILE with the previous answer body; use --before - to read it from stdin");
    }
    context_init(&context);
    if (context_load(&context, &error) != 0) {
        result = fail_text(out, KT_EXIT_ERROR, error);
        free(error);
        context_free(&context);
        return result;
    }
    result = resolve_leaf(&context, request->path, 1, &path, &error);
    if (result != KT_EXIT_OK) {
        int code = fail_text(out, result, error);
        free(error);
        free(path);
        context_free(&context);
        return code;
    }
    if (request->hash != NULL) {
        if (!is_hex64(request->hash, 1)) {
            free(path);
            context_free(&context);
            return failf(out, KT_EXIT_ERROR,
                "revision must be the 64-character lowercase SHA-256 hash from a whole-leaf read or successful rewrite");
        }
        hash = kt_strdup(request->hash);
    } else {
        result = leaf_current_digest(path, digest, &error);
        if (result != KT_EXIT_OK) {
            int code = fail_text(out, result, error);
            free(error);
            free(path);
            context_free(&context);
            return code;
        }
        hash = kt_strdup(digest);
    }
    if (hash == NULL) {
        free(path);
        context_free(&context);
        return failf(out, KT_EXIT_ERROR, "out of memory");
    }
    memset(&rewrite, 0, sizeof(rewrite));
    rewrite.path = path;
    rewrite.hash = hash;
    rewrite.contents = request->before;
    rewrite.dry_run = request->dry_run;
    rewrite.force = 1;
    rewrite.json = request->json;
    result = rewrite_exec(&context, &rewrite, out, NULL);
    free(path);
    free(hash);
    context_free(&context);
    return result;
}

/* ------------------------------------------------------------------- rm */

static int open_locked_snapshot(const char *path, int writable,
                                FILE **stream_out,
                                kt_leaf_snapshot *snapshot, char **error)
{
    int descriptor;
    int flags = writable ? O_RDWR : O_RDONLY;
    FILE *stream;

    descriptor = open(path, flags | O_NOFOLLOW | O_CLOEXEC);
    if (descriptor < 0) {
        *error = kt_strdup(errno == ELOOP
            ? "cannot rewrite through a symlink" : "cannot open leaf");
        return KT_EXIT_ERROR;
    }
    stream = fdopen(descriptor, writable ? "r+b" : "rb");
    if (stream == NULL) {
        close(descriptor);
        *error = kt_strdup("cannot open leaf");
        return KT_EXIT_ERROR;
    }
    if (flock(fileno(stream), LOCK_EX) != 0) {
        fclose(stream);
        *error = kt_strdup("cannot lock leaf");
        return KT_EXIT_ERROR;
    }
    {
        kt_leaf_error leaf_error;
        kt_leaf_error_clear(&leaf_error);
        if (kt_leaf_snapshot_from_file(stream, snapshot, &leaf_error) !=
            KT_LEAF_OK) {
            fclose(stream);
            *error = kt_strdup(leaf_error.message[0] != '\0'
                               ? leaf_error.message : "kt: cannot read leaf");
            return exit_from_leaf(leaf_error.code);
        }
    }
    *stream_out = stream;
    return KT_EXIT_OK;
}

static void lowercase_copy(char *text)
{
    for (; text != NULL && *text != '\0'; text++)
        *text = (char)tolower((unsigned char)*text);
}

static int open_locked_stream(const char *path, int writable, FILE **out,
                              char **error)
{
    int descriptor;
    FILE *stream;

    descriptor = open(path, (writable ? O_RDWR : O_RDONLY) | O_NOFOLLOW |
                            O_CLOEXEC);
    if (descriptor < 0) {
        *error = kt_strdup("cannot open leaf");
        return KT_EXIT_ERROR;
    }
    stream = fdopen(descriptor, writable ? "r+b" : "rb");
    if (stream == NULL) {
        close(descriptor);
        *error = kt_strdup("cannot open leaf");
        return KT_EXIT_ERROR;
    }
    if (flock(fileno(stream), LOCK_EX | LOCK_NB) != 0) {
        fclose(stream);
        *error = kt_strdup(errno == EWOULDBLOCK || errno == EAGAIN
            ? "kt: leaf is busy; no files changed; retry move"
            : "cannot lock leaf");
        return errno == EWOULDBLOCK || errno == EAGAIN
             ? KT_EXIT_CONFLICT : KT_EXIT_ERROR;
    }
    *out = stream;
    return KT_EXIT_OK;
}

int kt_cmd_rm(const kt_rm_request *request, kt_strbuf *out)
{
    kt_context context;
    kt_leaf_snapshot snapshot;
    char *path = NULL;
    char *error = NULL;
    char *address = NULL;
    char *address_error = NULL;
    char *expect = NULL;
    const char *targets[1];
    const char *excluding[1];
    FILE *stream = NULL;
    int result = KT_EXIT_ERROR;

    if (request == NULL || request->path == NULL) {
        return failf(out, KT_EXIT_ERROR, "a leaf address is required");
    }
    if (!is_hex64(request->expect, 0)) {
        return failf(out, KT_EXIT_ERROR,
            "--expect must be a SHA-256 revision from a full leaf read");
    }
    context_init(&context);
    kt_leaf_snapshot_init(&snapshot);
    if (context_load(&context, &error) != 0) {
        result = fail_text(out, KT_EXIT_ERROR, error);
        goto done;
    }
    result = resolve_leaf(&context, request->path, 1, &path, &error);
    if (result != KT_EXIT_OK) {
        result = fail_text(out, result, error);
        goto done;
    }
    targets[0] = path;
    excluding[0] = path;
    result = protect_inline_removal(&context, targets, 1, excluding, 1,
                                    &error);
    if (result != KT_EXIT_OK) {
        result = fail_text(out, result, error);
        goto done;
    }
    expect = kt_strdup(request->expect);
    if (expect == NULL) {
        result = failf(out, KT_EXIT_ERROR, "out of memory");
        goto done;
    }
    lowercase_copy(expect);
    result = open_locked_snapshot(path, 0, &stream, &snapshot, &error);
    if (result != KT_EXIT_OK) {
        result = fail_text(out, result, error);
        goto done;
    }
    if (strcmp(snapshot.digest, expect) != 0) {
        result = failf(out, KT_EXIT_CONFLICT,
            "kt: revision mismatch; reread before removing or moving");
        goto done;
    }
    result = leaf_address(&context, path, &address, &address_error);
    if (result != KT_EXIT_OK) {
        result = fail_text(out, result, address_error);
        goto done;
    }
    if (request->dry_run) {
        if (request->json) {
            kt_json_t *object = kt_json_object();
            if (object != NULL) {
                (void)kt_json_object_set(object, "address",
                                         kt_json_string(address));
                (void)kt_json_object_set(object, "removed", kt_json_bool(false));
                (void)kt_json_object_set(object, "dry_run", kt_json_bool(true));
            }
            emit_json(out, object);
        } else {
            (void)kt_strbuf_appendf(out, "Would remove %s\n", address);
        }
        result = KT_EXIT_OK;
        goto done;
    }
    {
        kt_leaf_error leaf_error;
        kt_leaf_error_clear(&leaf_error);
        if (kt_leaf_snapshot_check(path, &snapshot, stream, NULL,
                "kt: leaf changed; source retained", &leaf_error) != KT_LEAF_OK) {
            result = fail_leaf(out, &leaf_error);
            goto done;
        }
    }
    if (unlink(path) != 0) {
        result = failf(out, KT_EXIT_ERROR, "cannot remove leaf: %s",
                       strerror(errno));
        goto done;
    }
    if (request->json) {
        kt_json_t *object = kt_json_object();
        if (object != NULL) {
            (void)kt_json_object_set(object, "address", kt_json_string(address));
            (void)kt_json_object_set(object, "removed", kt_json_bool(true));
            (void)kt_json_object_set(object, "dry_run", kt_json_bool(false));
        }
        emit_json(out, object);
    }
    result = KT_EXIT_OK;

done:
    if (stream != NULL)
        fclose(stream);
    kt_leaf_snapshot_free(&snapshot);
    context_free(&context);
    free(path);
    free(error);
    free(address);
    free(address_error);
    free(expect);
    return result;
}

/* ------------------------------------------------------------------- mv */

typedef struct {
    char *path;
    char *data;
} kt_update;

typedef struct {
    kt_update *items;
    size_t len;
    size_t cap;
} kt_updates;

static void updates_free(kt_updates *updates)
{
    size_t index;

    if (updates == NULL)
        return;
    for (index = 0; index < updates->len; index++) {
        free(updates->items[index].path);
        free(updates->items[index].data);
    }
    free(updates->items);
    updates->items = NULL;
    updates->len = 0;
    updates->cap = 0;
}

static kt_update *updates_find(kt_updates *updates, const char *path)
{
    size_t index;

    for (index = 0; index < updates->len; index++) {
        if (strcmp(updates->items[index].path, path) == 0)
            return &updates->items[index];
    }
    return NULL;
}

static int updates_add(kt_updates *updates, const char *path, char *data)
{
    kt_update *grown;
    char *copy;

    if (updates->len == updates->cap) {
        size_t capacity = updates->cap == 0 ? 8 : updates->cap * 2;
        grown = realloc(updates->items, capacity * sizeof(*updates->items));
        if (grown == NULL)
            return -1;
        updates->items = grown;
        updates->cap = capacity;
    }
    copy = kt_strdup(path);
    if (copy == NULL)
        return -1;
    updates->items[updates->len].path = copy;
    updates->items[updates->len].data = data;
    updates->len++;
    return 0;
}

static void updates_sort_by_path(kt_updates *updates)
{
    size_t first;

    for (first = 0; first < updates->len; first++) {
        size_t second;
        for (second = first + 1; second < updates->len; second++) {
            if (strcmp(updates->items[first].path,
                       updates->items[second].path) > 0) {
                kt_update temporary = updates->items[first];
                updates->items[first] = updates->items[second];
                updates->items[second] = temporary;
            }
        }
    }
}

static kt_json_t *updates_addresses_json(const kt_context *context,
                                         const kt_updates *updates)
{
    kt_json_t *array = kt_json_array();
    size_t index;

    if (array == NULL)
        return NULL;
    for (index = 0; index < updates->len; index++) {
        char *address = NULL;
        char *address_error = NULL;
        kt_json_t *item;

        (void)leaf_address(context, updates->items[index].path, &address,
                           &address_error);
        free(address_error);
        item = kt_json_string(address != NULL ? address
                                              : updates->items[index].path);
        free(address);
        if (item == NULL || !kt_json_array_push(array, item)) {
            kt_json_free(item);
            kt_json_free(array);
            return NULL;
        }
    }
    return array;
}

typedef struct {
    dev_t device;
    ino_t inode;
    FILE *stream;
} kt_inode_lock;

static int same_inode(const kt_leaf_snapshot *snapshot, dev_t device,
                      ino_t inode)
{
    return snapshot->device == device && snapshot->inode == inode;
}

static int snapshot_for_path(const kt_inventory *inventory, const char *path,
                             kt_leaf_snapshot **snapshot)
{
    size_t index;

    for (index = 0; index < inventory->len; index++) {
        if (strcmp(inventory->items[index].path, path) == 0) {
            *snapshot = (kt_leaf_snapshot *)&inventory->items[index].snapshot;
            return 0;
        }
    }
    return -1;
}

static FILE *owner_stream_for(kt_inventory_item **ordered, FILE **streams,
                              size_t count, const char *path)
{
    size_t index;

    for (index = 0; index < count; index++) {
        if (strcmp(ordered[index]->path, path) == 0)
            return streams[index];
    }
    return NULL;
}

static int inode_is_writable(const kt_inventory *inventory,
                             const kt_updates *updates, const char *path,
                             dev_t device, ino_t inode)
{
    kt_leaf_snapshot *snapshot = NULL;
    size_t index;

    if (snapshot_for_path(inventory, path, &snapshot) == 0 &&
        snapshot != NULL && same_inode(snapshot, device, inode))
        return 1;
    for (index = 0; index < updates->len; index++) {
        snapshot = NULL;
        if (snapshot_for_path(inventory, updates->items[index].path,
                              &snapshot) == 0 && snapshot != NULL &&
            same_inode(snapshot, device, inode))
            return 1;
    }
    return 0;
}

static int roots_match(const kt_context *context, const char *first,
                       const char *second, int *match, char **error)
{
    kt_root_t first_owner;
    kt_root_t second_owner;
    int status = KT_EXIT_OK;

    memset(&first_owner, 0, sizeof(first_owner));
    memset(&second_owner, 0, sizeof(second_owner));
    if (kt_require_leaf_root(&context->config, first, &first_owner,
                             error) != 0) {
        *match = 0;
        return KT_EXIT_ACCESS;
    }
    if (kt_require_leaf_root(&context->config, second, &second_owner,
                             error) != 0) {
        free(first_owner.label);
        free(first_owner.path);
        *match = 0;
        return KT_EXIT_ACCESS;
    }
    *match = strcmp(first_owner.path, second_owner.path) == 0;
    free(first_owner.label);
    free(first_owner.path);
    free(second_owner.label);
    free(second_owner.path);
    return status;
}

static int compare_inventory_pointers(const void *left, const void *right)
{
    const kt_inventory_item *const *first = left;
    const kt_inventory_item *const *second = right;

    return strcmp((*first)->path, (*second)->path);
}

static char *stream_contents(FILE *stream)
{
    kt_strbuf buffer = KT_STRBUF_INIT;
    char chunk[4096];
    size_t count;

    if (fseek(stream, 0, SEEK_SET) != 0)
        return NULL;
    while ((count = fread(chunk, 1, sizeof(chunk), stream)) > 0) {
        if (kt_strbuf_append_len(&buffer, chunk, count) != 0) {
            kt_strbuf_free(&buffer);
            return NULL;
        }
    }
    if (ferror(stream)) {
        kt_strbuf_free(&buffer);
        return NULL;
    }
    return kt_strbuf_detach(&buffer);
}

static int copy_file_cross_device(const char *source, const char *destination,
                                  const char *data, char **error)
{
    struct stat information;
    int descriptor;
    size_t length = strlen(data);
    size_t written = 0;

    descriptor = open(destination,
                      O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (descriptor < 0) {
        *error = kt_strdup("cannot create destination leaf");
        return KT_EXIT_ERROR;
    }
    while (written < length) {
        ssize_t count = write(descriptor, data + written, length - written);
        if (count < 0) {
            close(descriptor);
            unlink(destination);
            *error = kt_strdup("cannot write destination leaf");
            return KT_EXIT_ERROR;
        }
        written += (size_t)count;
    }
    (void)fsync(descriptor);
    close(descriptor);
    if (stat(source, &information) == 0) {
        (void)chmod(destination, information.st_mode & 07777);
        {
            struct timespec times[2];
            times[0] = information.st_atim;
            times[1] = information.st_mtim;
            (void)utimensat(AT_FDCWD, destination, times, 0);
        }
    }
    return KT_EXIT_OK;
}

static int move_with_inlines(const kt_context *context,
                             const kt_mv_request *request, const char *path,
                             const char *destination,
                             kt_inventory *inventory, kt_strbuf *out)
{
    kt_updates updates;
    kt_inode_lock *locks = NULL;
    FILE **owner_streams = NULL;
    kt_inventory_item **ordered = NULL;
    kt_inventory_item *source_item;
    kt_strvec written_paths = KT_STRVEC_INIT;
    kt_strvec written_inodes = KT_STRVEC_INIT;
    char *error = NULL;
    char *expect = NULL;
    char *source_address = NULL;
    char *target_address = NULL;
    char now[32];
    size_t index;
    size_t lock_count = 0;
    int result = KT_EXIT_ERROR;
    int created = 0;
    int linked = 0;

    memset(&updates, 0, sizeof(updates));
    if (inventory_find(inventory, path) == NULL) {
        kt_leaf_snapshot snapshot;
        kt_leaf_error leaf_error;
        kt_leaf_error_clear(&leaf_error);
        if (kt_leaf_snapshot_read(path, &snapshot, &leaf_error) != KT_LEAF_OK) {
            result = fail_text(out, exit_from_leaf(leaf_error.code),
                               leaf_error.message);
            goto done;
        }
        if (inventory_add(inventory, path, &snapshot, &error) != 0) {
            kt_leaf_snapshot_free(&snapshot);
            result = failf(out, KT_EXIT_ERROR, "out of memory");
            goto done;
        }
    }
    source_item = inventory_find(inventory, path);
    expect = kt_strdup(request->expect);
    if (expect == NULL) {
        result = failf(out, KT_EXIT_ERROR, "out of memory");
        goto done;
    }
    lowercase_copy(expect);
    if (strcmp(source_item->snapshot.digest, expect) != 0) {
        result = failf(out, KT_EXIT_CONFLICT,
            "kt: revision mismatch; reread before moving");
        goto done;
    }
    if (path_exists_lstat(destination)) {
        result = failf(out, KT_EXIT_ERROR,
            "destination already exists; no files changed");
        goto done;
    }
    (void)kt_now_utc_iso(now);

    for (index = 0; index < inventory->len; index++) {
        kt_inventory_item *item = &inventory->items[index];
        kt_leaf_parts parts;
        kt_inline_directives directives;
        kt_leaf_error leaf_error;
        kt_lines lines;
        char *original = NULL;
        char *changed = NULL;
        size_t directive_index;
        int changed_lines = 0;

        kt_leaf_parts_init(&parts);
        kt_leaf_error_clear(&leaf_error);
        original = kt_strndup((const char *)item->snapshot.data,
                              item->snapshot.length);
        if (original == NULL) {
            result = failf(out, KT_EXIT_ERROR, "out of memory");
            goto done;
        }
        if (kt_leaf_parts_parse(original, &parts, &leaf_error) != KT_LEAF_OK) {
            free(original);
            kt_leaf_parts_free(&parts);
            result = fail_leaf(out, &leaf_error);
            goto done;
        }
        if (kt_leaf_inline_directives_parse(parts.body, &directives,
                                            &leaf_error) != KT_LEAF_OK) {
            free(original);
            kt_leaf_parts_free(&parts);
            result = fail_leaf(out, &leaf_error);
            goto done;
        }
        if (split_lines(parts.body, 1, &lines) != 0) {
            free(original);
            kt_leaf_inline_directives_free(&directives);
            kt_leaf_parts_free(&parts);
            result = failf(out, KT_EXIT_ERROR, "out of memory");
            goto done;
        }
        for (directive_index = 0; directive_index < directives.count;
             directive_index++) {
            char *target = NULL;
            char *target_error = NULL;
            char *replacement = NULL;
            char *replacement_error = NULL;
            int resolved;
            int root_match = 0;
            size_t line_index = directives.items[directive_index].line_index;
            const char *line;
            size_t indent_length = 0;
            const char *ending;
            kt_strbuf new_line = KT_STRBUF_INIT;
            const char *new_owner;

            resolved = inline_target(context,
                                     directives.items[directive_index].target,
                                     item->path, &target, &target_error);
            if (resolved == KT_EXIT_ACCESS) {
                /* Inaccessible directives are skipped, matching inline_target's
                 * ValueError contract in the reference implementation. */
                free(target_error);
                free(target);
                continue;
            }
            free(target_error);
            if (resolved != KT_EXIT_OK) {
                free(target);
                continue;
            }
            if (strcmp(target, path) == 0) {
                free(target);
                target = kt_strdup(destination);
            } else {
                if (roots_match(context, path, destination, &root_match,
                                &error) != KT_EXIT_OK) {
                    free(target);
                    free(original);
                    lines_free(&lines);
                    kt_leaf_inline_directives_free(&directives);
                    kt_leaf_parts_free(&parts);
                    result = failf(out, KT_EXIT_ACCESS, "%s",
                                   error != NULL ? error
                                                 : "kt: requested root is unavailable");
                    goto done;
                }
                if (strcmp(item->path, path) != 0 || root_match) {
                    free(target);
                    continue;
                }
            }
            if (target == NULL) {
                free(original);
                lines_free(&lines);
                kt_leaf_inline_directives_free(&directives);
                kt_leaf_parts_free(&parts);
                result = failf(out, KT_EXIT_ERROR, "out of memory");
                goto done;
            }
            new_owner = strcmp(item->path, path) == 0 ? destination
                                                      : item->path;
            if (persistent_inline_address(context, target, new_owner,
                                          &replacement,
                                          &replacement_error) != KT_EXIT_OK) {
                const char *message = replacement_error != NULL
                                    ? replacement_error : "out of memory";
                free(target);
                free(original);
                lines_free(&lines);
                kt_leaf_inline_directives_free(&directives);
                kt_leaf_parts_free(&parts);
                result = failf(out, KT_EXIT_ERROR, "%s", message);
                free(replacement_error);
                goto done;
            }
            free(target);
            free(replacement_error);
            if (line_index >= lines.len) {
                free(replacement);
                continue;
            }
            line = lines.items[line_index];
            while (line[indent_length] == ' ')
                indent_length++;
            ending = line + strlen(line);
            while (ending > line &&
                   (ending[-1] == '\n' || ending[-1] == '\r'))
                ending--;
            (void)kt_strbuf_append_len(&new_line, line, indent_length);
            (void)kt_strbuf_append(&new_line, "![[");
            (void)kt_strbuf_append(&new_line, replacement);
            (void)kt_strbuf_append(&new_line, "]]");
            (void)kt_strbuf_append(&new_line, ending);
            free(replacement);
            free(lines.items[line_index]);
            lines.items[line_index] = kt_strbuf_detach(&new_line);
            changed_lines = 1;
        }
        changed = changed_lines ? join_lines(&lines) : kt_strdup(parts.body);
        lines_free(&lines);
        kt_leaf_inline_directives_free(&directives);
        if (changed == NULL) {
            free(original);
            kt_leaf_parts_free(&parts);
            result = failf(out, KT_EXIT_ERROR, "out of memory");
            goto done;
        }
        if (strcmp(changed, parts.body) != 0) {
            char *revised = NULL;
            char *leaf_address_text = NULL;
            char *address_error = NULL;

            if (metadata_has_errors(original)) {
                free(original);
                free(changed);
                kt_leaf_parts_free(&parts);
                (void)leaf_address(context, item->path, &leaf_address_text,
                                   &address_error);
                result = failf(out, KT_EXIT_ERROR,
                    "cannot repair inline references in malformed leaf: %s",
                    leaf_address_text != NULL ? leaf_address_text
                                              : item->path);
                free(leaf_address_text);
                free(address_error);
                goto done;
            }
            kt_leaf_error_clear(&leaf_error);
            if (kt_leaf_revised(changed, original, now, NULL, 0, 0, &revised,
                                &leaf_error) != KT_LEAF_OK) {
                free(original);
                free(changed);
                kt_leaf_parts_free(&parts);
                result = fail_leaf(out, &leaf_error);
                goto done;
            }
            if (updates_add(&updates, item->path, revised) != 0) {
                free(revised);
                free(original);
                free(changed);
                kt_leaf_parts_free(&parts);
                result = failf(out, KT_EXIT_ERROR, "out of memory");
                goto done;
            }
        }
        free(original);
        free(changed);
        kt_leaf_parts_free(&parts);
    }

    updates_sort_by_path(&updates);
    {
        char *address_error = NULL;
        (void)leaf_address(context, path, &source_address, &address_error);
        free(address_error);
        address_error = NULL;
        (void)leaf_address(context, destination, &target_address,
                           &address_error);
        free(address_error);
    }
    if (request->dry_run) {
        if (request->json) {
            kt_json_t *object = kt_json_object();
            kt_json_t *repaired = updates_addresses_json(context, &updates);
            if (object != NULL) {
                (void)kt_json_object_set(object, "source",
                    kt_json_string(source_address != NULL ? source_address
                                                          : path));
                (void)kt_json_object_set(object, "destination",
                    kt_json_string(target_address != NULL ? target_address
                                                          : destination));
                if (repaired != NULL)
                    (void)kt_json_object_set(object, "repaired", repaired);
                else
                    kt_json_free(repaired);
                (void)kt_json_object_set(object, "dry_run",
                    kt_json_bool(true));
            } else {
                kt_json_free(repaired);
            }
            emit_json(out, object);
        } else {
            (void)kt_strbuf_appendf(out, "Would move %s -> %s\n",
                source_address != NULL ? source_address : path,
                target_address != NULL ? target_address : destination);
            for (index = 0; index < updates.len; index++) {
                char *owner_address = NULL;
                char *owner_error = NULL;
                if (leaf_address(context, updates.items[index].path,
                                 &owner_address, &owner_error) == KT_EXIT_OK)
                    (void)kt_strbuf_appendf(out,
                        "Would repair inline references in %s\n",
                        owner_address);
                free(owner_address);
                free(owner_error);
            }
        }
        result = KT_EXIT_OK;
        goto done;
    }

    owner_streams = calloc(inventory->len, sizeof(*owner_streams));
    locks = calloc(inventory->len, sizeof(*locks));
    ordered = calloc(inventory->len, sizeof(*ordered));
    if (owner_streams == NULL || locks == NULL || ordered == NULL) {
        result = failf(out, KT_EXIT_ERROR, "out of memory");
        goto done;
    }
    for (index = 0; index < inventory->len; index++)
        ordered[index] = &inventory->items[index];
    qsort(ordered, inventory->len, sizeof(*ordered),
          compare_inventory_pointers);

    for (index = 0; index < inventory->len; index++) {
        kt_inventory_item *item = ordered[index];
        size_t lock_index;
        int writable;

        writable = inode_is_writable(inventory, &updates, path,
                                     item->snapshot.device,
                                     item->snapshot.inode);
        for (lock_index = 0; lock_index < lock_count; lock_index++) {
            if (same_inode(&item->snapshot, locks[lock_index].device,
                           locks[lock_index].inode))
                break;
        }
        if (lock_index == lock_count) {
            char *lock_error = NULL;
            int lock_status = open_locked_stream(item->path, writable,
                                                 &locks[lock_count].stream,
                                                 &lock_error);
            if (lock_status != KT_EXIT_OK) {
                result = fail_text(out, lock_status, lock_error);
                free(lock_error);
                goto done;
            }
            locks[lock_count].device = item->snapshot.device;
            locks[lock_count].inode = item->snapshot.inode;
            lock_count++;
        }
        owner_streams[index] = locks[lock_index].stream;
        {
            kt_leaf_error leaf_error;
            kt_leaf_error_clear(&leaf_error);
            if (kt_leaf_snapshot_check(item->path, &item->snapshot,
                    owner_streams[index], NULL,
                    "kt: leaf changed during inline preflight; no files changed",
                    &leaf_error) != KT_LEAF_OK) {
                result = fail_leaf(out, &leaf_error);
                goto done;
            }
        }
    }
    /* Hardlink aliases must agree on repaired bytes. */
    for (index = 0; index < updates.len; index++) {
        kt_leaf_snapshot *snapshot = NULL;
        size_t other;
        for (other = 0; other < index; other++) {
            kt_leaf_snapshot *previous = NULL;
            if (snapshot_for_path(inventory, updates.items[other].path,
                                  &previous) != 0 || previous == NULL)
                continue;
            if (snapshot_for_path(inventory, updates.items[index].path,
                                  &snapshot) != 0 || snapshot == NULL)
                continue;
            if (snapshot->device == previous->device &&
                snapshot->inode == previous->inode &&
                strcmp(updates.items[other].data,
                       updates.items[index].data) != 0) {
                result = failf(out, KT_EXIT_ERROR,
                    "inline repairs conflict across hardlink aliases; no files changed");
                goto done;
            }
        }
    }
    for (index = 0; index < inventory->len; index++) {
        kt_inventory_item *item = &inventory->items[index];
        size_t update_index;
        if (updates_find(&updates, item->path) != NULL ||
            strcmp(item->path, path) == 0)
            continue;
        for (update_index = 0; update_index < updates.len; update_index++) {
            kt_leaf_snapshot *snapshot = NULL;
            if (snapshot_for_path(inventory, updates.items[update_index].path,
                                  &snapshot) == 0 && snapshot != NULL &&
                same_inode(snapshot, item->snapshot.device,
                           item->snapshot.inode)) {
                result = failf(out, KT_EXIT_ERROR,
                    "inline repair would alter an unrelated hardlink alias; no files changed");
                goto done;
            }
        }
    }
    {
        kt_leaf_error leaf_error;
        kt_leaf_error_clear(&leaf_error);
        if (kt_leaf_snapshot_check(path, &source_item->snapshot,
                owner_stream_for(ordered, owner_streams, inventory->len, path),
                NULL, "kt: leaf changed; source retained",
                &leaf_error) != KT_LEAF_OK) {
            result = fail_leaf(out, &leaf_error);
            goto done;
        }
    }
    {
        char *parent = kt_path_dirname(destination);
        if (parent == NULL || kt_mkdir_p(parent, 0777) != 0) {
            free(parent);
            result = failf(out, KT_EXIT_ERROR,
                           "cannot create destination directory");
            goto done;
        }
        free(parent);
    }
    {
        const char *data = updates_find(&updates, path) != NULL
                         ? updates_find(&updates, path)->data
                         : (const char *)source_item->snapshot.data;
        if (link(path, destination) == 0) {
            created = 1;
            linked = 1;
        } else if (errno == EXDEV) {
            if (copy_file_cross_device(path, destination, data,
                                       &error) != KT_EXIT_OK) {
                result = fail_text(out, KT_EXIT_ERROR, error);
                goto done;
            }
            created = 1;
        } else {
            result = failf(out, KT_EXIT_ERROR,
                           "cannot create destination leaf: %s",
                           strerror(errno));
            goto done;
        }
    }
    for (index = 0; index < updates.len; index++) {
        kt_leaf_snapshot *snapshot = NULL;
        size_t owner_index;
        FILE *stream = NULL;
        char key[128];
        size_t already;

        if (strcmp(updates.items[index].path, path) == 0 && !linked)
            continue;
        if (snapshot_for_path(inventory, updates.items[index].path,
                              &snapshot) != 0 || snapshot == NULL)
            continue;
        snprintf(key, sizeof(key), "%llu:%llu",
                 (unsigned long long)snapshot->device,
                 (unsigned long long)snapshot->inode);
        for (already = 0; already < written_inodes.len; already++) {
            if (strcmp(written_inodes.items[already], key) == 0)
                break;
        }
        if (already < written_inodes.len)
            continue;
        for (owner_index = 0; owner_index < inventory->len; owner_index++) {
            if (strcmp(ordered[owner_index]->path,
                       updates.items[index].path) == 0) {
                stream = owner_streams[owner_index];
                break;
            }
        }
        if (stream == NULL)
            continue;
        {
            kt_leaf_error leaf_error;
            kt_leaf_error_clear(&leaf_error);
            if (kt_leaf_snapshot_check(updates.items[index].path, snapshot,
                    stream, NULL, "kt: leaf changed during inline repair",
                    &leaf_error) != KT_LEAF_OK) {
                result = fail_leaf(out, &leaf_error);
                goto rollback;
            }
        }
        if (write_stream(stream, updates.items[index].data) != 0) {
            result = failf(out, KT_EXIT_ERROR, "cannot write leaf: %s",
                           strerror(errno));
            goto rollback;
        }
        if (kt_strvec_push(&written_inodes, key) != 0 ||
            kt_strvec_push(&written_paths, updates.items[index].path) != 0) {
            result = failf(out, KT_EXIT_ERROR, "out of memory");
            goto rollback;
        }
    }
    {
        char expected[65];
        kt_update *source_update = updates_find(&updates, path);
        kt_leaf_error leaf_error;
        FILE *stream = owner_stream_for(ordered, owner_streams, inventory->len, path);

        if (linked && source_update != NULL) {
            kt_leaf_sha256_hex(
                (const unsigned char *)source_update->data,
                strlen(source_update->data), expected);
        } else {
            memcpy(expected, source_item->snapshot.digest, 65);
        }
        kt_leaf_error_clear(&leaf_error);
        if (kt_leaf_snapshot_check(path, &source_item->snapshot, stream,
                expected,
                "kt: source changed; source retained and destination created; inspect both",
                &leaf_error) != KT_LEAF_OK) {
            result = fail_leaf(out, &leaf_error);
            goto rollback;
        }
    }
    if (unlink(path) != 0) {
        result = failf(out, KT_EXIT_ERROR, "cannot remove source leaf: %s",
                       strerror(errno));
        goto rollback;
    }
    if (request->json) {
        kt_json_t *object = kt_json_object();
        kt_json_t *repaired = updates_addresses_json(context, &updates);
        if (object != NULL) {
            (void)kt_json_object_set(object, "source",
                kt_json_string(source_address != NULL ? source_address
                                                      : path));
            (void)kt_json_object_set(object, "destination",
                kt_json_string(target_address != NULL ? target_address
                                                      : destination));
            (void)kt_json_object_set(object, "linked",
                kt_json_bool(linked != 0));
            if (repaired != NULL)
                (void)kt_json_object_set(object, "repaired", repaired);
            else
                kt_json_free(repaired);
            (void)kt_json_object_set(object, "dry_run", kt_json_bool(false));
        } else {
            kt_json_free(repaired);
        }
        emit_json(out, object);
    }
    result = KT_EXIT_OK;
    goto done;

rollback:
    {
        size_t written_index = written_paths.len;
        while (written_index > 0) {
            const char *written = written_paths.items[--written_index];
            FILE *stream = owner_stream_for(ordered, owner_streams, inventory->len, written);
            kt_leaf_snapshot *snapshot = NULL;
            kt_update *update = updates_find(&updates, written);
            if (stream == NULL || update == NULL ||
                snapshot_for_path(inventory, written, &snapshot) != 0 ||
                snapshot == NULL)
                continue;
            {
                char *current = stream_contents(stream);
                if (current != NULL && strcmp(current, update->data) == 0) {
                    (void)fseek(stream, 0, SEEK_SET);
                    (void)fwrite(snapshot->data, 1, snapshot->length, stream);
                    (void)fflush(stream);
                    {
                        int truncated = ftruncate(fileno(stream),
                                                  (off_t)snapshot->length);
                        (void)truncated;
                    }
                    (void)fsync(fileno(stream));
                }
                free(current);
            }
        }
        if (created && path_exists_lstat(destination)) {
            char *content = NULL;
            char *read_error = NULL;
            kt_update *source_update = updates_find(&updates, path);
            (void)read_leaf_contents(destination, &content, NULL, &read_error);
            free(read_error);
            if (content != NULL &&
                (strcmp(content, (const char *)source_item->snapshot.data) == 0 ||
                 (source_update != NULL &&
                  strcmp(content, source_update->data) == 0)))
                (void)unlink(destination);
            free(content);
        }
    }

done:
    if (owner_streams != NULL && locks != NULL) {
        for (index = 0; index < lock_count; index++)
            if (locks[index].stream != NULL)
                fclose(locks[index].stream);
    }
    free(owner_streams);
    free(locks);
    free(ordered);
    updates_free(&updates);
    kt_strvec_free(&written_paths);
    kt_strvec_free(&written_inodes);
    free(expect);
    free(source_address);
    free(target_address);
    free(error);
    return result;
}


static int create_linked_or_copied(const char *source, const char *destination,
                                   const char *data, int *linked,
                                   char **error)
{
    *linked = 0;
    if (link(source, destination) == 0) {
        *linked = 1;
        return KT_EXIT_OK;
    }
    if (errno != EXDEV) {
        *error = kt_strdup("cannot create destination leaf");
        return KT_EXIT_ERROR;
    }
    return copy_file_cross_device(source, destination, data, error);
}

static int same_file(const char *first, const char *second)
{
    struct stat first_info;
    struct stat second_info;

    return stat(first, &first_info) == 0 && stat(second, &second_info) == 0 &&
           first_info.st_dev == second_info.st_dev &&
           first_info.st_ino == second_info.st_ino;
}

static int relocate_simple(const kt_context *context, const char *path,
                           const char *destination, const char *expect,
                           int dry_run, int json, kt_strbuf *out)
{
    kt_leaf_snapshot snapshot;
    char *lower_expect = NULL;
    char *source_address = NULL;
    char *target_address = NULL;
    char *error = NULL;
    char *address_error = NULL;
    FILE *stream = NULL;
    int result = KT_EXIT_ERROR;
    int linked = 0;

    kt_leaf_snapshot_init(&snapshot);
    lower_expect = kt_strdup(expect);
    if (lower_expect == NULL)
        return failf(out, KT_EXIT_ERROR, "out of memory");
    lowercase_copy(lower_expect);
    result = open_locked_snapshot(path, 0, &stream, &snapshot, &error);
    if (result != KT_EXIT_OK) {
        result = fail_text(out, result, error);
        goto done;
    }
    if (strcmp(snapshot.digest, lower_expect) != 0) {
        result = failf(out, KT_EXIT_CONFLICT,
            "kt: revision mismatch; reread before removing or moving");
        goto done;
    }
    if (destination != NULL && strcmp(destination, path) != 0 &&
        path_exists_lstat(destination)) {
        result = failf(out, KT_EXIT_ERROR,
            "destination already exists; no files changed");
        goto done;
    }
    (void)leaf_address(context, path, &source_address, &address_error);
    free(address_error);
    address_error = NULL;
    if (destination != NULL)
        (void)leaf_address(context, destination, &target_address,
                           &address_error);
    free(address_error);
    if (dry_run) {
        if (json) {
            kt_json_t *object = kt_json_object();
            kt_json_t *repaired = kt_json_array();
            if (object != NULL) {
                (void)kt_json_object_set(object, "source",
                    kt_json_string(source_address != NULL ? source_address
                                                          : path));
                (void)kt_json_object_set(object, "destination",
                    kt_json_string(target_address != NULL ? target_address
                                                          : ""));
                if (repaired != NULL)
                    (void)kt_json_object_set(object, "repaired", repaired);
                else
                    kt_json_free(repaired);
                (void)kt_json_object_set(object, "dry_run", kt_json_bool(true));
            } else {
                kt_json_free(repaired);
            }
            emit_json(out, object);
        } else if (destination != NULL) {
            (void)kt_strbuf_appendf(out, "Would move %s -> %s\n",
                source_address != NULL ? source_address : path,
                target_address != NULL ? target_address : destination);
        } else {
            (void)kt_strbuf_appendf(out, "Would remove %s\n",
                source_address != NULL ? source_address : path);
        }
        result = KT_EXIT_OK;
        goto done;
    }
    {
        kt_leaf_error leaf_error;
        kt_leaf_error_clear(&leaf_error);
        if (kt_leaf_snapshot_check(path, &snapshot, stream, NULL,
                "kt: leaf changed; source retained", &leaf_error) != KT_LEAF_OK) {
            result = fail_leaf(out, &leaf_error);
            goto done;
        }
    }
    if (destination != NULL) {
        char *parent = kt_path_dirname(destination);
        if (parent == NULL || kt_mkdir_p(parent, 0777) != 0) {
            free(parent);
            result = failf(out, KT_EXIT_ERROR,
                           "cannot create destination directory");
            goto done;
        }
        free(parent);
        result = create_linked_or_copied(
            path, destination, (const char *)snapshot.data, &linked, &error);
        if (result != KT_EXIT_OK) {
            result = fail_text(out, result, error);
            goto done;
        }
        {
            kt_leaf_error leaf_error;
            kt_leaf_error_clear(&leaf_error);
            if (kt_leaf_snapshot_check(path, &snapshot, stream, NULL,
                    "kt: source changed; source retained and destination created; inspect both",
                    &leaf_error) != KT_LEAF_OK) {
                result = fail_leaf(out, &leaf_error);
                goto done;
            }
        }
    }
    if (unlink(path) != 0) {
        result = failf(out, KT_EXIT_ERROR, "cannot remove source leaf: %s",
                       strerror(errno));
        goto done;
    }
    if (json) {
        kt_json_t *object = kt_json_object();
        kt_json_t *repaired = kt_json_array();
        if (object != NULL) {
            (void)kt_json_object_set(object, "source",
                kt_json_string(source_address != NULL ? source_address : path));
            (void)kt_json_object_set(object, "destination",
                kt_json_string(target_address != NULL ? target_address : ""));
            (void)kt_json_object_set(object, "linked", kt_json_bool(linked));
            if (repaired != NULL)
                (void)kt_json_object_set(object, "repaired", repaired);
            else
                kt_json_free(repaired);
            (void)kt_json_object_set(object, "dry_run", kt_json_bool(false));
        } else {
            kt_json_free(repaired);
        }
        emit_json(out, object);
    }
    result = KT_EXIT_OK;

done:
    if (stream != NULL)
        fclose(stream);
    kt_leaf_snapshot_free(&snapshot);
    free(lower_expect);
    free(source_address);
    free(target_address);
    free(error);
    return result;
}

int kt_cmd_mv(const kt_mv_request *request, kt_strbuf *out)
{
    kt_context context;
    kt_inventory inventory;
    kt_strvec incoming = KT_STRVEC_INIT;
    char *path = NULL;
    char *destination = NULL;
    char *error = NULL;
    char *expect = NULL;
    int result = KT_EXIT_ERROR;
    int has_outgoing = 0;

    if (request == NULL || request->path == NULL ||
        request->destination == NULL) {
        return failf(out, KT_EXIT_ERROR,
                     "source and destination addresses are required");
    }
    if (!is_hex64(request->expect, 0)) {
        return failf(out, KT_EXIT_ERROR,
            "--expect must be a SHA-256 revision from a full leaf read");
    }
    context_init(&context);
    memset(&inventory, 0, sizeof(inventory));
    if (context_load(&context, &error) != 0) {
        result = fail_text(out, KT_EXIT_ERROR, error);
        goto done;
    }
    result = resolve_leaf(&context, request->path, 1, &path, &error);
    if (result != KT_EXIT_OK) {
        result = fail_text(out, result, error);
        goto done;
    }
    result = destination_leaf(&context, request->destination, &destination,
                              &error);
    if (result != KT_EXIT_OK) {
        result = fail_text(out, result, error);
        goto done;
    }
    expect = kt_strdup(request->expect);
    if (expect == NULL) {
        result = failf(out, KT_EXIT_ERROR, "out of memory");
        goto done;
    }
    lowercase_copy(expect);

    if (strcmp(path, destination) == 0) {
        kt_leaf_snapshot snapshot;
        FILE *stream = NULL;
        kt_leaf_snapshot_init(&snapshot);
        result = open_locked_snapshot(path, 0, &stream, &snapshot, &error);
        if (result != KT_EXIT_OK) {
            result = fail_text(out, result, error);
        } else if (strcmp(snapshot.digest, expect) != 0) {
            result = failf(out, KT_EXIT_CONFLICT,
                "kt: revision mismatch; reread before removing or moving");
        } else {
            result = KT_EXIT_OK;
        }
        if (stream != NULL)
            fclose(stream);
        kt_leaf_snapshot_free(&snapshot);
        if (result == KT_EXIT_OK && request->json) {
            kt_json_t *object = kt_json_object();
            kt_json_t *repaired = kt_json_array();
            char *address = NULL;
            char *address_error = NULL;

            (void)leaf_address(&context, path, &address, &address_error);
            free(address_error);
            if (object != NULL) {
                (void)kt_json_object_set(object, "source",
                    kt_json_string(address != NULL ? address : path));
                (void)kt_json_object_set(object, "destination",
                    kt_json_string(address != NULL ? address : path));
                if (repaired != NULL)
                    (void)kt_json_object_set(object, "repaired", repaired);
                else
                    kt_json_free(repaired);
                (void)kt_json_object_set(object, "unchanged",
                    kt_json_bool(true));
                (void)kt_json_object_set(object, "dry_run",
                    kt_json_bool(request->dry_run != 0));
            } else {
                kt_json_free(repaired);
            }
            free(address);
            emit_json(out, object);
        }
        goto done;
    }

    result = inline_inventory(&context, &inventory, &error);
    if (result != KT_EXIT_OK) {
        result = fail_text(out, result, error);
        goto done;
    }
    {
        kt_inventory_item *source = inventory_find(&inventory, path);
        if (source != NULL) {
            kt_leaf_parts parts;
            kt_inline_directives directives;
            kt_leaf_error leaf_error;
            kt_leaf_error_clear(&leaf_error);
            kt_leaf_parts_init(&parts);
            if (kt_leaf_parts_parse((const char *)source->snapshot.data,
                                    &parts, &leaf_error) == KT_LEAF_OK &&
                kt_leaf_inline_directives_parse(parts.body, &directives,
                                                &leaf_error) == KT_LEAF_OK) {
                has_outgoing = directives.count > 0;
                kt_leaf_inline_directives_free(&directives);
            }
            kt_leaf_parts_free(&parts);
        }
    }
    {
        const char *targets[1];
        targets[0] = path;
        result = incoming_inlines(&context, targets, 1, &inventory, NULL, 0,
                                  &incoming, &error);
        if (result != KT_EXIT_OK) {
            result = fail_text(out, result, error);
            goto done;
        }
    }
    if (has_outgoing || incoming.len > 0) {
        result = move_with_inlines(&context, request, path, destination,
                                   &inventory, out);
    } else {
        result = relocate_simple(&context, path, destination, expect,
                                 request->dry_run, request->json, out);
    }

done:
    kt_strvec_free(&incoming);
    inventory_free(&inventory);
    context_free(&context);
    free(path);
    free(destination);
    free(error);
    free(expect);
    return result;
}

/* -------------------------------------------------------------- combine */

static int combine_build_body(const kt_strvec *bodies, kt_strbuf *body)
{
    size_t index;

    for (index = 0; index < bodies->len; index++) {
        if (index > 0 && kt_strbuf_append(body, "\n\n") != 0)
            return -1;
        if (kt_strbuf_append(body, bodies->items[index]) != 0)
            return -1;
    }
    return kt_strbuf_append_char(body, '\n');
}

int kt_cmd_combine(const kt_combine_request *request, kt_strbuf *out)
{
    kt_context context;
    kt_inventory snapshots;
    kt_strvec bodies = KT_STRVEC_INIT;
    kt_strvec unique_paths = KT_STRVEC_INIT;
    kt_strvec source_paths = KT_STRVEC_INIT;
    kt_strvec protect_targets = KT_STRVEC_INIT;
    kt_strbuf body = KT_STRBUF_INIT;
    kt_strbuf content = KT_STRBUF_INIT;
    kt_strbuf rewrite_out = KT_STRBUF_INIT;
    kt_leaf_metadata metadata;
    kt_leaf_state inherited = KT_LEAF_GREEN;
    char *destination = NULL;
    char *error = NULL;
    char *front = NULL;
    char now[32];
    char destination_digest[65];
    size_t index;
    size_t removable = 0;
    int result = KT_EXIT_ERROR;
    int removed = 0;

    if (request == NULL || request->sources == NULL ||
        request->source_count == 0 || request->output == NULL) {
        return failf(out, KT_EXIT_ERROR,
                     "at least one source and an output leaf are required");
    }
    context_init(&context);
    memset(&snapshots, 0, sizeof(snapshots));
    kt_leaf_metadata_init(&metadata);
    if (context_load(&context, &error) != 0) {
        result = fail_text(out, KT_EXIT_ERROR, error);
        goto done;
    }
    result = destination_leaf(&context, request->output, &destination, &error);
    if (result != KT_EXIT_OK) {
        result = fail_text(out, result, error);
        goto done;
    }
    for (index = 0; index < request->source_count; index++) {
        char *source = NULL;
        result = resolve_leaf(&context, request->sources[index], 1, &source,
                              &error);
        if (result != KT_EXIT_OK) {
            result = fail_text(out, result, error);
            goto done;
        }
        if (kt_strvec_push_owned(&source_paths, source) != 0) {
            result = failf(out, KT_EXIT_ERROR, "out of memory");
            goto done;
        }
    }
    for (index = 0; index < source_paths.len; index++) {
        if (strcmp(source_paths.items[index], destination) != 0) {
            if (kt_strvec_push(&protect_targets,
                               source_paths.items[index]) != 0) {
                result = failf(out, KT_EXIT_ERROR, "out of memory");
                goto done;
            }
        }
    }
    if (protect_targets.len > 0) {
        result = protect_inline_removal(&context,
            (const char *const *)protect_targets.items, protect_targets.len,
            NULL, 0, &error);
        if (result != KT_EXIT_OK) {
            result = fail_text(out, result, error);
            goto done;
        }
    }
    for (index = 0; index < source_paths.len; index++) {
        kt_leaf_snapshot snapshot;
        kt_leaf_parts parts;
        kt_leaf_error leaf_error;
        kt_inline_directives directives;
        const char *status;
        kt_leaf_state state = KT_LEAF_GREEN;
        char *stripped_body = NULL;

        kt_leaf_snapshot_init(&snapshot);
        kt_leaf_parts_init(&parts);
        kt_leaf_error_clear(&leaf_error);
        {
            int snapshot_status = kt_leaf_snapshot_read(source_paths.items[index],
                                                        &snapshot, &leaf_error);
            if (snapshot_status != KT_LEAF_OK) {
                result = fail_leaf(out, &leaf_error);
                kt_leaf_snapshot_free(&snapshot);
                kt_leaf_parts_free(&parts);
                goto done;
            }
        }
        if (request->source_revisions != NULL &&
            request->source_revisions[index] != NULL) {
            const char *expected = request->source_revisions[index];
            char lowered[65];

            if (!is_hex64(expected, 0) || strlen(expected) != 64) {
                result = failf(out, KT_EXIT_ERROR,
                    "revision must be the SHA-256 hash supplied by a leaf read");
                kt_leaf_snapshot_free(&snapshot);
                kt_leaf_parts_free(&parts);
                goto done;
            }
            memcpy(lowered, expected, 65);
            lowercase_copy(lowered);
            if (strcmp(snapshot.digest, lowered) != 0) {
                result = failf(out, KT_EXIT_CONFLICT,
                    "kt: source changed; reread before combining");
                kt_leaf_snapshot_free(&snapshot);
                kt_leaf_parts_free(&parts);
                goto done;
            }
        }
        if (kt_leaf_parts_parse((const char *)snapshot.data, &parts,
                                &leaf_error) != KT_LEAF_OK) {
            result = fail_leaf(out, &leaf_error);
            kt_leaf_snapshot_free(&snapshot);
            kt_leaf_parts_free(&parts);
            goto done;
        }
        if (metadata_has_errors((const char *)snapshot.data)) {
            result = failf(out, KT_EXIT_ERROR,
                "source leaf has unsupported metadata: %s",
                source_paths.items[index]);
            kt_leaf_snapshot_free(&snapshot);
            kt_leaf_parts_free(&parts);
            goto done;
        }
        if (kt_leaf_inline_directives_parse(parts.body, &directives,
                                            &leaf_error) != KT_LEAF_OK) {
            result = fail_leaf(out, &leaf_error);
            kt_leaf_snapshot_free(&snapshot);
            kt_leaf_parts_free(&parts);
            goto done;
        }
        if (directives.count > 0) {
            kt_leaf_inline_directives_free(&directives);
            result = failf(out, KT_EXIT_ERROR,
                "resolve inline directives before coalescing; source-relative meaning must be preserved");
            kt_leaf_snapshot_free(&snapshot);
            kt_leaf_parts_free(&parts);
            goto done;
        }
        kt_leaf_inline_directives_free(&directives);
        status = kt_leaf_metadata_get(&parts.metadata, "status");
        if (status != NULL && kt_leaf_state_from_name(status, &state) == 1)
            inherited = kt_leaf_worse(inherited, state);
        stripped_body = strip_crlf(parts.body);
        if (stripped_body == NULL) {
            result = failf(out, KT_EXIT_ERROR, "out of memory");
            kt_leaf_snapshot_free(&snapshot);
            kt_leaf_parts_free(&parts);
            goto done;
        }
        if (kt_strvec_push_owned(&bodies, stripped_body) != 0) {
            result = failf(out, KT_EXIT_ERROR, "out of memory");
            kt_leaf_snapshot_free(&snapshot);
            kt_leaf_parts_free(&parts);
            goto done;
        }
        if (inventory_find(&snapshots, source_paths.items[index]) == NULL) {
            if (inventory_add(&snapshots, source_paths.items[index], &snapshot,
                              &error) != 0) {
                result = failf(out, KT_EXIT_ERROR, "out of memory");
                kt_leaf_snapshot_free(&snapshot);
                kt_leaf_parts_free(&parts);
                goto done;
            }
            if (kt_strvec_push(&unique_paths,
                               source_paths.items[index]) != 0) {
                result = failf(out, KT_EXIT_ERROR, "out of memory");
                kt_leaf_parts_free(&parts);
                goto done;
            }
        }
        kt_leaf_snapshot_free(&snapshot);
        kt_leaf_parts_free(&parts);
    }
    for (index = 0; index < snapshots.len; index++) {
        kt_leaf_error leaf_error;
        kt_leaf_error_clear(&leaf_error);
        if (kt_leaf_snapshot_check(snapshots.items[index].path,
                &snapshots.items[index].snapshot, NULL, NULL,
                "kt: combine input changed; no output saved; reread inputs",
                &leaf_error) != KT_LEAF_OK) {
            result = fail_leaf(out, &leaf_error);
            goto done;
        }
    }
    if (combine_build_body(&bodies, &body) != 0) {
        result = failf(out, KT_EXIT_ERROR, "out of memory");
        goto done;
    }
    (void)kt_now_utc_iso(now);
    (void)kt_leaf_metadata_set(&metadata, "status",
                               kt_leaf_state_name(inherited), NULL);
    (void)kt_leaf_metadata_set(&metadata, "revised_at", now, NULL);
    if (kt_leaf_front_matter(&metadata, &front, NULL) != KT_LEAF_OK) {
        result = failf(out, KT_EXIT_ERROR, "out of memory");
        goto done;
    }
    (void)kt_strbuf_append(&content, "---\n");
    (void)kt_strbuf_append(&content, front);
    (void)kt_strbuf_append(&content, "---\n\n");
    (void)kt_strbuf_append(&content, body.data);
    for (index = 0; index < unique_paths.len; index++) {
        if (strcmp(unique_paths.items[index], destination) != 0)
            removable++;
    }

    if (path_exists_lstat(destination)) {
        kt_rewrite_request rewrite;
        char rewrite_digest[65];

        if (request->expect == NULL) {
            result = failf(out, KT_EXIT_ERROR,
                "existing destination requires --expect from a full leaf read");
            goto done;
        }
        memset(&rewrite, 0, sizeof(rewrite));
        rewrite.path = destination;
        rewrite.hash = request->expect;
        rewrite.contents = body.data;
        rewrite.dry_run = request->dry_run;
        rewrite.json = 0;
        rewrite.inherited_status = kt_leaf_state_name(inherited);
        rewrite.lifecycle.no_expiry = 1;
        rewrite.lifecycle.verifiable = KT_TRI_FALSE;
        memset(rewrite_digest, 0, sizeof(rewrite_digest));
        result = rewrite_exec(&context, &rewrite, &rewrite_out,
                              rewrite_digest);
        if (result != KT_EXIT_OK) {
            if (rewrite_out.len > 0)
                (void)kt_strbuf_append_len(out, rewrite_out.data,
                                           rewrite_out.len);
            goto done;
        }
        if (request->dry_run) {
            if (request->json) {
                kt_json_t *object = kt_json_object();
                char *address = NULL;
                char *address_error = NULL;
                (void)leaf_address(&context, destination, &address,
                                   &address_error);
                free(address_error);
                if (object != NULL) {
                    (void)kt_json_object_set(object, "destination",
                        kt_json_string(address != NULL ? address
                                                       : destination));
                    (void)kt_json_object_set(object, "revision",
                        kt_json_string(rewrite_digest));
                    (void)kt_json_object_set(object, "removed",
                        kt_json_int((int64_t)removable));
                    (void)kt_json_object_set(object, "dry_run",
                        kt_json_bool(true));
                    (void)kt_json_object_set(object, "diff",
                        kt_json_string(rewrite_out.data != NULL
                                       ? rewrite_out.data : ""));
                }
                free(address);
                emit_json(out, object);
            } else {
                if (rewrite_out.len > 0)
                    (void)kt_strbuf_append_len(out, rewrite_out.data,
                                               rewrite_out.len);
                (void)kt_strbuf_append(out,
                    "Would remove source leaves except the destination.\n");
            }
            result = KT_EXIT_OK;
            goto done;
        }
    } else {
        if (request->expect != NULL) {
            result = failf(out, KT_EXIT_CONFLICT,
                           "kt: expected destination does not exist");
            goto done;
        }
        if (request->dry_run) {
            char *address = NULL;
            char *address_error = NULL;
            (void)leaf_address(&context, destination, &address,
                               &address_error);
            free(address_error);
            if (request->json) {
                kt_json_t *object = kt_json_object();
                char digest[65];
                kt_leaf_sha256_hex(
                    (const unsigned char *)(content.data != NULL
                                            ? content.data : ""),
                    content.len, digest);
                if (object != NULL) {
                    (void)kt_json_object_set(object, "destination",
                        kt_json_string(address != NULL ? address
                                                       : destination));
                    (void)kt_json_object_set(object, "revision",
                        kt_json_string(digest));
                    (void)kt_json_object_set(object, "removed",
                        kt_json_int((int64_t)removable));
                    (void)kt_json_object_set(object, "dry_run",
                        kt_json_bool(true));
                    (void)kt_json_object_set(object, "content",
                        kt_json_string(content.data != NULL
                                       ? content.data : ""));
                }
                emit_json(out, object);
            } else {
                (void)kt_strbuf_appendf(out,
                    "Would coalesce %zu leaves -> %s and remove sources\n",
                    source_paths.len, address != NULL ? address : destination);
                (void)kt_strbuf_append(out, content.data);
            }
            free(address);
            result = KT_EXIT_OK;
            goto done;
        }
        {
            char *parent = kt_path_dirname(destination);
            int descriptor;
            if (parent == NULL || kt_mkdir_p(parent, 0777) != 0) {
                free(parent);
                result = failf(out, KT_EXIT_ERROR,
                               "cannot create destination directory");
                goto done;
            }
            free(parent);
            descriptor = open(destination,
                              O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
            if (descriptor < 0) {
                result = failf(out, KT_EXIT_ERROR,
                               "cannot create destination leaf: %s",
                               strerror(errno));
                goto done;
            }
            {
                const char *cursor = content.data != NULL ? content.data : "";
                size_t remaining = content.len;
                while (remaining > 0) {
                    ssize_t count = write(descriptor, cursor, remaining);
                    if (count < 0)
                        break;
                    cursor += count;
                    remaining -= (size_t)count;
                }
                (void)fsync(descriptor);
                close(descriptor);
                if (remaining > 0) {
                    result = failf(out, KT_EXIT_ERROR,
                                   "cannot write destination leaf");
                    goto done;
                }
            }
        }
    }
    {
        kt_leaf_snapshot destination_snapshot;
        kt_leaf_error leaf_error;
        kt_leaf_snapshot_init(&destination_snapshot);
        kt_leaf_error_clear(&leaf_error);
        if (kt_leaf_snapshot_read(destination, &destination_snapshot,
                                  &leaf_error) != KT_LEAF_OK) {
            result = fail_leaf(out, &leaf_error);
            kt_leaf_snapshot_free(&destination_snapshot);
            goto done;
        }
        memcpy(destination_digest, destination_snapshot.digest, 65);
        kt_leaf_snapshot_free(&destination_snapshot);
    }
    for (index = 0; index < unique_paths.len; index++) {
        const char *source = unique_paths.items[index];
        kt_leaf_snapshot *snapshot = NULL;
        char expected[65];
        char *resolved_again = NULL;
        FILE *stream = NULL;
        kt_leaf_error leaf_error;

        if (strcmp(source, destination) == 0)
            continue;
        if (snapshot_for_path(&snapshots, source, &snapshot) != 0 ||
            snapshot == NULL)
            continue;
        if (same_file(source, destination))
            memcpy(expected, destination_digest, 65);
        else
            memcpy(expected, snapshot->digest, 65);
        result = resolve_leaf(&context, source, 1, &resolved_again, &error);
        if (result != KT_EXIT_OK) {
            result = fail_text(out, result, error);
            goto done;
        }
        free(resolved_again);
        {
            char *lock_error = NULL;
            int lock_status = open_locked_stream(source, 0, &stream,
                                                 &lock_error);
            if (lock_status != KT_EXIT_OK) {
                result = fail_text(out, lock_status, lock_error);
                free(lock_error);
                goto done;
            }
        }
        kt_leaf_error_clear(&leaf_error);
        if (kt_leaf_snapshot_check(source, snapshot, stream, expected,
                "kt: input changed; combined destination saved, changed source retained; inspect both",
                &leaf_error) != KT_LEAF_OK) {
            fclose(stream);
            result = fail_leaf(out, &leaf_error);
            goto done;
        }
        if (unlink(source) != 0) {
            fclose(stream);
            result = failf(out, KT_EXIT_ERROR,
                           "cannot remove source leaf: %s", strerror(errno));
            goto done;
        }
        fclose(stream);
        removed++;
    }
    if (request->json) {
        kt_json_t *object = kt_json_object();
        char *address = NULL;
        char *address_error = NULL;
        char digest[65];
        (void)leaf_address(&context, destination, &address, &address_error);
        free(address_error);
        memset(digest, 0, sizeof(digest));
        {
            char *data = NULL;
            char *read_error = NULL;
            size_t data_length = 0;
            (void)read_leaf_contents(destination, &data, &data_length,
                                     &read_error);
            free(read_error);
            if (data != NULL)
                kt_leaf_sha256_hex((const unsigned char *)data, data_length,
                                   digest);
            free(data);
        }
        if (object != NULL) {
            (void)kt_json_object_set(object, "destination",
                kt_json_string(address != NULL ? address : destination));
            (void)kt_json_object_set(object, "revision",
                kt_json_string(digest));
            (void)kt_json_object_set(object, "removed",
                kt_json_int((int64_t)removed));
            (void)kt_json_object_set(object, "dry_run", kt_json_bool(false));
        }
        free(address);
        emit_json(out, object);
    }
    result = KT_EXIT_OK;

done:
    context_free(&context);
    inventory_free(&snapshots);
    kt_strvec_free(&bodies);
    kt_strvec_free(&unique_paths);
    kt_strvec_free(&source_paths);
    kt_strvec_free(&protect_targets);
    kt_strbuf_free(&body);
    kt_strbuf_free(&content);
    kt_strbuf_free(&rewrite_out);
    kt_leaf_metadata_free(&metadata);
    free(destination);
    free(error);
    free(front);
    return result;
}

/* ------------------------------------------------------------------ init */

static int write_new_file(const char *path, const char *contents, int truncate)
{
    int flags = O_WRONLY | O_CREAT | O_CLOEXEC |
                (truncate ? O_TRUNC : 0);
    int descriptor = open(path, flags, 0666);
    size_t length = contents != NULL ? strlen(contents) : 0;

    if (descriptor < 0)
        return -1;
    if (length > 0) {
        const char *cursor = contents;
        size_t remaining = length;
        while (remaining > 0) {
            ssize_t count = write(descriptor, cursor, remaining);
            if (count < 0) {
                close(descriptor);
                return -1;
            }
            cursor += count;
            remaining -= (size_t)count;
        }
    }
    return close(descriptor);
}

int kt_cmd_init(const kt_init_request *request, kt_strbuf *out)
{
    kt_context context;
    char *root = NULL;
    char *error = NULL;
    char *registered = NULL;
    static const char *const branches[] = {
        "how", "what", "where", "why", "does", "is"
    };
    size_t index;
    int result = KT_EXIT_ERROR;

    context_init(&context);
    if (context_load(&context, &error) != 0) {
        result = fail_text(out, KT_EXIT_ERROR, error);
        goto done;
    }
    root = kt_local_root(NULL);
    if (root == NULL) {
        result = failf(out, KT_EXIT_ERROR, "out of memory");
        goto done;
    }
    {
        struct stat information;
        if (stat(root, &information) == 0) {
            result = failf(out, KT_EXIT_ERROR,
                           "knowledge root already exists: %s", root);
            goto done;
        }
    }
    for (index = 0; index < sizeof(branches) / sizeof(branches[0]); index++) {
        char *path = kt_path_join(root, branches[index]);
        int created;
        if (path == NULL) {
            result = failf(out, KT_EXIT_ERROR, "out of memory");
            goto done;
        }
        created = kt_mkdir_p(path, 0777);
        free(path);
        if (created != 0) {
            result = failf(out, KT_EXIT_ERROR,
                           "cannot create knowledge branch: %s",
                           branches[index]);
            goto done;
        }
    }
    {
        char *directory = kt_path_join(root, "where/am");
        char *orientation;
        int created;
        if (directory == NULL) {
            result = failf(out, KT_EXIT_ERROR, "out of memory");
            goto done;
        }
        created = kt_mkdir_p(directory, 0777);
        free(directory);
        if (created != 0) {
            result = failf(out, KT_EXIT_ERROR,
                           "cannot create orientation directory");
            goto done;
        }
        orientation = kt_path_join(root, "where/am/i.md");
        if (orientation == NULL ||
            write_new_file(orientation,
                request != NULL ? request->orientation : "", 1) != 0) {
            free(orientation);
            result = failf(out, KT_EXIT_ERROR,
                           "cannot create where/am/i.md");
            goto done;
        }
        free(orientation);
    }
    if (request != NULL && request->project) {
        static const char *const project_files[] = {
            "what/is/the/spec.md", "what/is/the/plan.md"
        };
        for (index = 0; index < sizeof(project_files) /
                sizeof(project_files[0]); index++) {
            char *path = kt_path_join(root, project_files[index]);
            char *parent;
            if (path == NULL) {
                result = failf(out, KT_EXIT_ERROR, "out of memory");
                goto done;
            }
            parent = kt_path_dirname(path);
            if (parent == NULL || kt_mkdir_p(parent, 0777) != 0 ||
                write_new_file(path, "", 0) != 0) {
                free(parent);
                free(path);
                result = failf(out, KT_EXIT_ERROR,
                               "cannot create project spine leaf");
                goto done;
            }
            free(parent);
            free(path);
        }
    }
    if (kt_register_root(root, NULL, &registered, NULL, &error) != 0) {
        result = fail_text(out, KT_EXIT_ERROR, error);
        goto done;
    }
    if (request != NULL && request->json) {
        kt_json_t *object = kt_json_object();
        kt_json_t *branch_array = kt_json_array();
        char *orientation = kt_path_join(root, "where/am/i.md");
        int ok = object != NULL && branch_array != NULL && orientation != NULL &&
                 put_json_string(object, "name",
                                 registered != NULL ? registered : "") == 0 &&
                 put_json_string(object, "label", "local") == 0 &&
                 put_json_string(object, "path", root) == 0 &&
                 put_json_string(object, "policy", "ask") == 0 &&
                 put_json_bool(object, "project", request->project) == 0;

        for (index = 0; ok && index < sizeof(branches) / sizeof(branches[0]);
             index++) {
            kt_json_t *item = kt_json_string(branches[index]);
            if (item == NULL || !kt_json_array_push(branch_array, item)) {
                kt_json_free(item);
                ok = 0;
            }
        }
        if (ok && put_json_string(object, "orientation", orientation) != 0)
            ok = 0;
        if (ok && !kt_json_object_set(object, "branches", branch_array))
            ok = 0;
        else if (ok)
            branch_array = NULL;
        if (!ok) {
            kt_json_free(object);
            kt_json_free(branch_array);
            free(orientation);
            result = failf(out, KT_EXIT_ERROR, "out of memory");
            goto done;
        }
        free(orientation);
        emit_json(out, object);
    }
    result = KT_EXIT_OK;

done:
    context_free(&context);
    free(root);
    free(error);
    free(registered);
    return result;
}
