/*
 * kt_cache.h - reusable in-memory cache for the read side of the kt toolchain.
 *
 * The same cache object serves two very different callers:
 *
 *   - a single-shot CLI invocation, where a temporary cache removes repeated
 *     stat/read/parse work inside one command; and
 *   - the long-lived kt-mcp process, where the cache persists between tool
 *     calls and is refreshed with Linux inotify events plus per-leaf stat
 *     checks instead of re-walking the tree.
 *
 * Three things are cached:
 *
 *   1. RootAccessView, keyed by the working directory, the access registry's
 *      (device, inode, mtime, size), the session grant database's identity and
 *      the environment variables that influence access decisions.
 *   2. Per-root leaf inventory: every regular, non-symlink .md file below a
 *      root.  Recursive directory watches let an unchanged root answer from
 *      memory with no readdir(3) traversal at all; when inotify is unavailable
 *      a recorded directory mtime vector is checked instead.
 *   3. Per-leaf parsed state: identity/stat fields, raw bytes, SHA-256
 *      revision, front matter, body, word/date counts and lowercase tokens.
 *
 * The cache is not thread-safe.  It is designed for the single-threaded CLI
 * and MCP request loops.
 *
 * Every function that returns an int returns 0 on success and -1 on failure,
 * storing an owned diagnostic in *error when *error is non-NULL.  Pointers
 * returned by the lookup functions are borrowed and remain valid only until
 * the corresponding entry is invalidated or the cache is freed.
 */

#ifndef KT_CACHE_H
#define KT_CACHE_H

#include <stddef.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>

#include "kt_access.h"
#include "kt_leaf.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct kt_cache kt_cache_t;

/* ------------------------------------------------------------------ */
/* Cached leaf                                                         */
/* ------------------------------------------------------------------ */

/*
 * One parsed leaf.  All pointers are owned by the cache.  metadata and body
 * are produced by kt_leaf_parts_parse(), so body excludes any front matter.
 * tokens are the unique lowercase words of the body in first-seen order.
 */
typedef struct {
    char *path;          /* canonical absolute path */
    dev_t device;
    ino_t inode;
    struct timespec modified; /* st_mtim */
    off_t size;               /* st_size */
    char *raw;                /* NUL-terminated raw bytes */
    size_t raw_len;
    char revision[65];        /* lowercase SHA-256 of raw */
    kt_leaf_metadata metadata;
    char *body;
    size_t body_offset;
    size_t word_count;
    size_t date_count;
    char *lower_body;         /* raw body with ASCII lowercasing */
    char **tokens;            /* unique lowercase body tokens */
    size_t token_count;
} kt_cache_leaf_t;

/* ------------------------------------------------------------------ */
/* Inventory                                                           */
/* ------------------------------------------------------------------ */

/*
 * Borrowed inventory of one root.  paths are canonical absolute paths in
 * os.walk() order (files of a directory before its subdirectories, each
 * sorted).  The array stays valid until the root is invalidated.
 */
typedef struct {
    const char *root;
    const char *const *paths;
    size_t count;
} kt_cache_inventory_t;

/* ------------------------------------------------------------------ */
/* Lifecycle                                                           */
/* ------------------------------------------------------------------ */

/* Create a cache.  NULL when memory is exhausted. */
kt_cache_t *kt_cache_create(void);

/* Destroy a cache and release every entry, watch and file descriptor. */
void kt_cache_free(kt_cache_t *cache);

/* ------------------------------------------------------------------ */
/* Access view                                                         */
/* ------------------------------------------------------------------ */

/*
 * Return the invocation's RootAccessView for cwd (NULL means the process
 * working directory).  The view is reloaded automatically when the registry,
 * the session grant database or a relevant environment variable changes.
 */
int kt_cache_access_view(kt_cache_t *cache, const char *cwd,
                         const kt_access_view_t **out, char **error);

/* ------------------------------------------------------------------ */
/* Inventory                                                           */
/* ------------------------------------------------------------------ */

/*
 * Return the cached leaf inventory of root, rebuilding it only when the tree
 * changed.  A missing root yields an empty inventory, matching os.walk().
 */
int kt_cache_inventory(kt_cache_t *cache, const char *root,
                       kt_cache_inventory_t *out, char **error);

/* ------------------------------------------------------------------ */
/* Leaves                                                              */
/* ------------------------------------------------------------------ */

/*
 * Look up one leaf.
 *
 * Returns 0 and stores a borrowed entry in *out on success, 1 when the path is
 * missing, not a regular file or not valid UTF-8 (callers skip it, exactly as
 * the reference catches OSError/UnicodeError), and -1 on allocation failure.
 */
int kt_cache_leaf_get(kt_cache_t *cache, const char *path,
                      const kt_cache_leaf_t **out, char **error);

/* ------------------------------------------------------------------ */
/* Invalidation                                                        */
/* ------------------------------------------------------------------ */

/* Drop the inventory and every parsed leaf at or below root. */
void kt_cache_invalidate_root(kt_cache_t *cache, const char *root);

/* Drop one parsed leaf. */
void kt_cache_invalidate_leaf(kt_cache_t *cache, const char *path);

/* Drop everything, including the cached access view. */
void kt_cache_invalidate_all(kt_cache_t *cache);

#ifdef __cplusplus
}
#endif

#endif /* KT_CACHE_H */
