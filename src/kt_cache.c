/* kt_cache.c - in-memory inventories, parsed leaves and access views. */

#include "kt_cache.h"

#include <dirent.h>
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "kt_util.h"

#ifdef __linux__
#include <sys/inotify.h>
#endif

/* ------------------------------------------------------------------ */
/* Diagnostics                                                         */
/* ------------------------------------------------------------------ */

static int cache_error(char **error, const char *format, ...)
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

/* ------------------------------------------------------------------ */
/* Small string-keyed hash map                                         */
/* ------------------------------------------------------------------ */

typedef struct {
    char *key;
    void *value;
} kt_map_slot;

typedef struct {
    kt_map_slot *slots;
    size_t capacity;
    size_t count;
    size_t used; /* live entries plus tombstones */
} kt_map;

static char kt_map_tombstone;
#define KT_MAP_TOMBSTONE (&kt_map_tombstone)

static size_t map_hash(const char *text)
{
    size_t hash = (size_t)1469598103934665603ULL;
    const unsigned char *cursor = (const unsigned char *)text;

    while (*cursor != '\0') {
        hash ^= (size_t)*cursor++;
        hash *= (size_t)1099511628211ULL;
    }
    return hash;
}

static int map_rehash(kt_map *map, size_t capacity)
{
    kt_map_slot *slots;
    size_t index;

    slots = calloc(capacity, sizeof(*slots));
    if (slots == NULL)
        return -1;
    for (index = 0; index < map->capacity; index++) {
        size_t position;
        if (map->slots[index].key == NULL ||
                map->slots[index].key == KT_MAP_TOMBSTONE)
            continue;
        position = map_hash(map->slots[index].key) & (capacity - 1);
        while (slots[position].key != NULL)
            position = (position + 1) & (capacity - 1);
        slots[position] = map->slots[index];
    }
    free(map->slots);
    map->slots = slots;
    map->capacity = capacity;
    map->used = map->count;
    return 0;
}

static void *map_get(const kt_map *map, const char *key)
{
    size_t position;

    if (map->capacity == 0 || key == NULL)
        return NULL;
    position = map_hash(key) & (map->capacity - 1);
    for (;;) {
        const kt_map_slot *slot = &map->slots[position];
        if (slot->key == NULL)
            return NULL;
        if (slot->key != KT_MAP_TOMBSTONE && strcmp(slot->key, key) == 0)
            return slot->value;
        position = (position + 1) & (map->capacity - 1);
    }
}

static int map_put(kt_map *map, const char *key, void *value)
{
    size_t position;
    size_t tombstone = SIZE_MAX;
    char *copy;

    if (map->capacity == 0 && map_rehash(map, 16) != 0)
        return -1;
    if ((map->used + 1) * 4 >= map->capacity * 3) {
        if (map->capacity > SIZE_MAX / 2 ||
                map_rehash(map, map->capacity * 2) != 0)
            return -1;
    }
    position = map_hash(key) & (map->capacity - 1);
    for (;;) {
        kt_map_slot *slot = &map->slots[position];
        if (slot->key == NULL) {
            if (tombstone != SIZE_MAX)
                slot = &map->slots[tombstone];
            copy = kt_strdup(key);
            if (copy == NULL)
                return -1;
            if (slot->key == NULL)
                map->used++;
            slot->key = copy;
            slot->value = value;
            map->count++;
            return 0;
        }
        if (slot->key == KT_MAP_TOMBSTONE) {
            if (tombstone == SIZE_MAX)
                tombstone = position;
        } else if (strcmp(slot->key, key) == 0) {
            slot->value = value;
            return 0;
        }
        position = (position + 1) & (map->capacity - 1);
    }
}

static int map_remove(kt_map *map, const char *key)
{
    size_t position;

    if (map->capacity == 0 || key == NULL)
        return 0;
    position = map_hash(key) & (map->capacity - 1);
    for (;;) {
        kt_map_slot *slot = &map->slots[position];
        if (slot->key == NULL)
            return 0;
        if (slot->key != KT_MAP_TOMBSTONE && strcmp(slot->key, key) == 0) {
            free(slot->key);
            slot->key = KT_MAP_TOMBSTONE;
            slot->value = NULL;
            map->count--;
            return 1;
        }
        position = (position + 1) & (map->capacity - 1);
    }
}

static void map_clear(kt_map *map)
{
    size_t index;

    for (index = 0; index < map->capacity; index++) {
        if (map->slots[index].key != NULL &&
                map->slots[index].key != KT_MAP_TOMBSTONE)
            free(map->slots[index].key);
    }
    free(map->slots);
    map->slots = NULL;
    map->capacity = 0;
    map->count = 0;
    map->used = 0;
}

static void map_reset(kt_map *map)
{
    size_t index;

    for (index = 0; index < map->capacity; index++) {
        if (map->slots[index].key != NULL &&
                map->slots[index].key != KT_MAP_TOMBSTONE)
            free(map->slots[index].key);
    }
    if (map->slots != NULL)
        memset(map->slots, 0, map->capacity * sizeof(*map->slots));
    map->count = 0;
    map->used = 0;
}

/* ------------------------------------------------------------------ */
/* Token set                                                           */
/* ------------------------------------------------------------------ */

typedef struct {
    char **items;
    size_t count;
    size_t capacity;
    size_t *buckets; /* index + 1, zero when empty */
    size_t bucket_count;
} kt_token_set;

static int token_set_rehash(kt_token_set *set, size_t bucket_count)
{
    size_t *buckets;
    size_t index;

    buckets = calloc(bucket_count, sizeof(*buckets));
    if (buckets == NULL)
        return -1;
    for (index = 0; index < set->count; index++) {
        size_t position = map_hash(set->items[index]) & (bucket_count - 1);
        while (buckets[position] != 0)
            position = (position + 1) & (bucket_count - 1);
        buckets[position] = index + 1;
    }
    free(set->buckets);
    set->buckets = buckets;
    set->bucket_count = bucket_count;
    return 0;
}

static int token_set_add(kt_token_set *set, char *owned)
{
    size_t position;

    if (set->bucket_count == 0 ||
            (set->count + 1) * 4 >= set->bucket_count * 3) {
        size_t target = set->bucket_count ? set->bucket_count * 2 : 32;
        if (token_set_rehash(set, target) != 0) {
            free(owned);
            return -1;
        }
    }
    position = map_hash(owned) & (set->bucket_count - 1);
    for (;;) {
        size_t slot = set->buckets[position];
        if (slot == 0)
            break;
        if (strcmp(set->items[slot - 1], owned) == 0) {
            free(owned);
            return 0;
        }
        position = (position + 1) & (set->bucket_count - 1);
    }
    if (set->count == set->capacity) {
        size_t capacity = set->capacity ? set->capacity * 2 : 32;
        char **grown = realloc(set->items, capacity * sizeof(*grown));
        if (grown == NULL) {
            free(owned);
            return -1;
        }
        set->items = grown;
        set->capacity = capacity;
    }
    set->items[set->count] = owned;
    set->buckets[position] = set->count + 1;
    set->count++;
    return 1;
}

static void token_set_free(kt_token_set *set)
{
    size_t index;

    for (index = 0; index < set->count; index++)
        free(set->items[index]);
    free(set->items);
    free(set->buckets);
    memset(set, 0, sizeof(*set));
}

static int token_is_word(unsigned char value)
{
    return (value >= 'a' && value <= 'z') ||
           (value >= 'A' && value <= 'Z') ||
           (value >= '0' && value <= '9') || value >= 0x80;
}

/* ------------------------------------------------------------------ */
/* Cache structures                                                    */
/* ------------------------------------------------------------------ */

typedef struct {
    char *path;
    char **leaves;
    size_t leaf_count;
    size_t leaf_capacity;
    char **dirs;
    struct stat *dir_stats;
    int *dir_watches;
    size_t dir_count;
    size_t dir_capacity;
    int watches_active;
    int valid;
    int root_stat_valid;
    struct stat root_stat;
} kt_cache_root;

typedef struct {
    int watch;
    kt_cache_root *root;
} kt_watch_ref;

struct kt_cache {
    kt_map inventories; /* canonical root -> kt_cache_root* */
    kt_map leaves;      /* canonical path -> kt_cache_leaf_t* */
    kt_watch_ref *watches;
    size_t watch_count;
    size_t watch_capacity;
    int inotify_fd;
    kt_access_view_t view;
    char *view_signature;
    int have_view;
};

/* ------------------------------------------------------------------ */
/* Root inventory                                                      */
/* ------------------------------------------------------------------ */

static int string_array_push(char ***items, size_t *count, size_t *capacity,
                             char *owned)
{
    if (*count == *capacity) {
        size_t next = *capacity ? *capacity * 2 : 8;
        char **grown = realloc(*items, next * sizeof(*grown));
        if (grown == NULL)
            return -1;
        *items = grown;
        *capacity = next;
    }
    (*items)[(*count)++] = owned;
    return 0;
}

static int root_dir_append(kt_cache_root *root, char *directory,
                           const struct stat *information, int watch)
{
    if (root->dir_count == root->dir_capacity) {
        size_t next = root->dir_capacity ? root->dir_capacity * 2 : 8;
        char **dirs = realloc(root->dirs, next * sizeof(*dirs));
        struct stat *stats;
        int *watches;

        if (dirs == NULL)
            return -1;
        root->dirs = dirs;
        stats = realloc(root->dir_stats, next * sizeof(*stats));
        if (stats == NULL)
            return -1;
        root->dir_stats = stats;
        watches = realloc(root->dir_watches, next * sizeof(*watches));
        if (watches == NULL)
            return -1;
        root->dir_watches = watches;
        root->dir_capacity = next;
    }
    root->dirs[root->dir_count] = directory;
    root->dir_stats[root->dir_count] = *information;
    root->dir_watches[root->dir_count] = watch;
    root->dir_count++;
    return 0;
}

static void cache_remove_root_watches(kt_cache_t *cache, kt_cache_root *root)
{
    size_t read_index;
    size_t write_index = 0;

    for (read_index = 0; read_index < cache->watch_count; read_index++) {
        kt_watch_ref reference = cache->watches[read_index];
        if (reference.root == root) {
#ifdef __linux__
            if (cache->inotify_fd >= 0 && reference.watch >= 0)
                (void)inotify_rm_watch(cache->inotify_fd, reference.watch);
#endif
            continue;
        }
        cache->watches[write_index++] = reference;
    }
    cache->watch_count = write_index;
}

static int cache_add_watch(kt_cache_t *cache, kt_cache_root *root,
                           const char *directory, int *out)
{
#ifdef __linux__
    int watch;

    (void)root;
    *out = -1;
    if (cache->inotify_fd < 0)
        return -1;
    watch = inotify_add_watch(cache->inotify_fd, directory,
                              IN_CREATE | IN_DELETE | IN_MOVED_FROM |
                              IN_MOVED_TO | IN_DELETE_SELF | IN_MOVE_SELF |
                              IN_ATTRIB | IN_ONLYDIR);
    if (watch < 0)
        return -1;
    if (cache->watch_count == cache->watch_capacity) {
        size_t next = cache->watch_capacity ? cache->watch_capacity * 2 : 8;
        kt_watch_ref *grown = realloc(cache->watches, next * sizeof(*grown));
        if (grown == NULL) {
            (void)inotify_rm_watch(cache->inotify_fd, watch);
            return -1;
        }
        cache->watches = grown;
        cache->watch_capacity = next;
    }
    cache->watches[cache->watch_count].watch = watch;
    cache->watches[cache->watch_count].root = root;
    cache->watch_count++;
    *out = watch;
    return 0;
#else
    (void)cache;
    (void)root;
    (void)directory;
    *out = -1;
    return -1;
#endif
}

static void root_inventory_clear(kt_cache_t *cache, kt_cache_root *root)
{
    size_t index;

    cache_remove_root_watches(cache, root);
    for (index = 0; index < root->leaf_count; index++)
        free(root->leaves[index]);
    free(root->leaves);
    for (index = 0; index < root->dir_count; index++)
        free(root->dirs[index]);
    free(root->dirs);
    free(root->dir_stats);
    free(root->dir_watches);
    root->leaves = NULL;
    root->leaf_count = 0;
    root->leaf_capacity = 0;
    root->dirs = NULL;
    root->dir_stats = NULL;
    root->dir_watches = NULL;
    root->dir_count = 0;
    root->dir_capacity = 0;
    root->watches_active = 0;
    root->valid = 0;
    root->root_stat_valid = 0;
}

static void root_inventory_free(kt_cache_t *cache, kt_cache_root *root)
{
    if (root == NULL)
        return;
    root_inventory_clear(cache, root);
    free(root->path);
    free(root);
}

static int compare_names(const void *left, const void *right)
{
    const char *const *first = left;
    const char *const *second = right;
    return strcmp(*first, *second);
}

static int inventory_walk(kt_cache_t *cache, kt_cache_root *root,
                          const char *directory, char **error)
{
    struct stat information;
    DIR *stream;
    struct dirent *entry;
    kt_strvec names = { NULL, 0, 0 };
    char *directory_copy;
    size_t index;
    int watch = -1;

    if (stat(directory, &information) != 0)
        return 0;
    if (!S_ISDIR(information.st_mode))
        return 0;

    directory_copy = kt_strdup(directory);
    if (directory_copy == NULL) {
        kt_strvec_free(&names);
        return cache_error(error, "kt: out of memory");
    }
    if (cache_add_watch(cache, root, directory, &watch) != 0) {
        root->watches_active = 0;
    } else if (cache->inotify_fd >= 0) {
        root->watches_active = 1;
    }
    if (root_dir_append(root, directory_copy, &information, watch) != 0) {
        free(directory_copy);
        kt_strvec_free(&names);
        cache_remove_root_watches(cache, root);
        return cache_error(error, "kt: out of memory");
    }

    stream = opendir(directory);
    if (stream == NULL)
        return 0;
    while ((entry = readdir(stream)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 ||
                strcmp(entry->d_name, "..") == 0)
            continue;
        if (kt_strvec_push(&names, entry->d_name) != 0) {
            closedir(stream);
            kt_strvec_free(&names);
            return cache_error(error, "kt: out of memory");
        }
    }
    closedir(stream);
    if (names.len > 1)
        qsort(names.items, names.len, sizeof(*names.items), compare_names);

    for (index = 0; index < names.len; index++) {
        const char *name = names.items[index];
        char *path;
        size_t length = strlen(name);

        if (length <= 3 || strcmp(name + length - 3, ".md") != 0)
            continue;
        path = kt_path_join(directory, name);
        if (path == NULL) {
            kt_strvec_free(&names);
            return cache_error(error, "kt: out of memory");
        }
        if (lstat(path, &information) == 0 && S_ISREG(information.st_mode)) {
            if (string_array_push(&root->leaves, &root->leaf_count,
                                  &root->leaf_capacity, path) != 0) {
                free(path);
                kt_strvec_free(&names);
                return cache_error(error, "kt: out of memory");
            }
        } else {
            free(path);
        }
    }
    for (index = 0; index < names.len; index++) {
        const char *name = names.items[index];
        char *path;
        int status;

        if (name[0] == '.')
            continue;
        path = kt_path_join(directory, name);
        if (path == NULL) {
            kt_strvec_free(&names);
            return cache_error(error, "kt: out of memory");
        }
        if (lstat(path, &information) == 0 && S_ISDIR(information.st_mode)) {
            status = inventory_walk(cache, root, path, error);
            free(path);
            if (status != 0) {
                kt_strvec_free(&names);
                return status;
            }
        } else {
            free(path);
        }
    }
    kt_strvec_free(&names);
    return 0;
}

static void cache_drain_events(kt_cache_t *cache)
{
#ifdef __linux__
    char buffer[16384] __attribute__((aligned(__alignof__(struct inotify_event))));
    ssize_t length;

    if (cache->inotify_fd < 0)
        return;
    for (;;) {
        size_t offset = 0;
        length = read(cache->inotify_fd, buffer, sizeof(buffer));
        if (length < 0) {
            if (errno == EINTR)
                continue;
            return;
        }
        if (length == 0)
            return;
        while (offset + sizeof(struct inotify_event) <= (size_t)length) {
            struct inotify_event *event =
                (struct inotify_event *)(buffer + offset);
            size_t index;
            offset += sizeof(struct inotify_event) + event->len;
            if (event->mask & IN_Q_OVERFLOW) {
                for (index = 0; index < cache->watch_count; index++)
                    cache->watches[index].root->valid = 0;
                continue;
            }
            if (event->mask & IN_IGNORED)
                continue;
            for (index = 0; index < cache->watch_count; index++) {
                if (cache->watches[index].watch == event->wd) {
                    cache->watches[index].root->valid = 0;
                    break;
                }
            }
        }
    }
#else
    (void)cache;
#endif
}

static int stat_identity_same(const struct stat *first,
                              const struct stat *second)
{
    return first->st_dev == second->st_dev &&
           first->st_ino == second->st_ino &&
           first->st_mtim.tv_sec == second->st_mtim.tv_sec &&
           first->st_mtim.tv_nsec == second->st_mtim.tv_nsec &&
           first->st_size == second->st_size;
}

static int root_dirs_unchanged(const kt_cache_root *root)
{
    struct stat information;
    size_t index;
    int exists;

    exists = stat(root->path, &information) == 0;
    if (exists != root->root_stat_valid)
        return 0;
    if (exists && !stat_identity_same(&information, &root->root_stat))
        return 0;
    if (!exists)
        return 1;
    for (index = 0; index < root->dir_count; index++) {
        if (stat(root->dirs[index], &information) != 0)
            return 0;
        if (!stat_identity_same(&information, &root->dir_stats[index]))
            return 0;
    }
    return 1;
}

static int cache_refresh_root(kt_cache_t *cache, kt_cache_root *root,
                              char **error)
{
    int status = 0;

    root_inventory_clear(cache, root);
    root->watches_active = 0;
    root->root_stat_valid = stat(root->path, &root->root_stat) == 0;
    if (root->root_stat_valid && S_ISDIR(root->root_stat.st_mode)) {
        status = inventory_walk(cache, root, root->path, error);
        if (status != 0) {
            root_inventory_clear(cache, root);
            return status;
        }
    }
    root->valid = 1;
    return 0;
}

static kt_cache_root *cache_find_root(kt_cache_t *cache, const char *path,
                                      char **error)
{
    kt_cache_root *root = map_get(&cache->inventories, path);

    if (root != NULL)
        return root;
    root = calloc(1, sizeof(*root));
    if (root == NULL) {
        cache_error(error, "kt: out of memory");
        return NULL;
    }
    root->path = kt_strdup(path);
    if (root->path == NULL || map_put(&cache->inventories, path, root) != 0) {
        free(root->path);
        free(root);
        cache_error(error, "kt: out of memory");
        return NULL;
    }
    return root;
}

/* ------------------------------------------------------------------ */
/* Cached leaves                                                       */
/* ------------------------------------------------------------------ */

static void leaf_free(kt_cache_leaf_t *leaf)
{
    size_t index;

    if (leaf == NULL)
        return;
    free(leaf->path);
    free(leaf->raw);
    kt_leaf_metadata_free(&leaf->metadata);
    free(leaf->body);
    free(leaf->lower_body);
    for (index = 0; index < leaf->token_count; index++)
        free(leaf->tokens[index]);
    free(leaf->tokens);
    free(leaf);
}

static int leaf_tokens_build(const char *body, char ***out, size_t *count)
{
    kt_token_set set;
    const unsigned char *cursor = (const unsigned char *)body;

    memset(&set, 0, sizeof(set));
    while (*cursor != '\0') {
        size_t start;
        char *token;
        size_t index;
        int added;

        if (!token_is_word(*cursor)) {
            cursor++;
            continue;
        }
        start = (size_t)(cursor - (const unsigned char *)body);
        while (token_is_word(*cursor))
            cursor++;
        token = kt_strndup(body + start,
                           (size_t)(cursor - (const unsigned char *)body) -
                           start);
        if (token == NULL) {
            token_set_free(&set);
            return -1;
        }
        for (index = 0; token[index] != '\0'; index++) {
            unsigned char value = (unsigned char)token[index];
            if (value >= 'A' && value <= 'Z')
                token[index] = (char)(value - 'A' + 'a');
        }
        added = token_set_add(&set, token);
        if (added < 0) {
            token_set_free(&set);
            return -1;
        }
    }
    *out = set.items;
    *count = set.count;
    set.items = NULL;
    set.count = 0;
    token_set_free(&set);
    return 0;
}

static int cache_leaf_load(const char *canonical, const struct stat *information,
                           kt_cache_leaf_t **out, char **error)
{
    kt_cache_leaf_t *leaf;
    kt_leaf_parts parts;
    kt_leaf_error leaf_error;
    char *raw;
    size_t length = 0;
    int status;

    raw = kt_read_file(canonical, &length);
    if (raw == NULL)
        return 1;
    if (!kt_leaf_utf8_valid(raw, length)) {
        free(raw);
        return 1;
    }
    kt_leaf_parts_init(&parts);
    kt_leaf_error_clear(&leaf_error);
    status = kt_leaf_parts_parse(raw, &parts, &leaf_error);
    if (status != KT_LEAF_OK) {
        free(raw);
        kt_leaf_parts_free(&parts);
        return 1;
    }
    leaf = calloc(1, sizeof(*leaf));
    if (leaf == NULL) {
        free(raw);
        kt_leaf_parts_free(&parts);
        cache_error(error, "kt: out of memory");
        return -1;
    }
    leaf->raw = raw;
    leaf->raw_len = length;
    leaf->path = kt_strdup(canonical);
    if (leaf->path == NULL)
        goto nomem;
    leaf->device = information->st_dev;
    leaf->inode = information->st_ino;
    leaf->modified = information->st_mtim;
    leaf->size = information->st_size;
    kt_sha256_hex((const uint8_t *)raw, length, leaf->revision);
    leaf->metadata = parts.metadata;
    memset(&parts.metadata, 0, sizeof(parts.metadata));
    leaf->body = parts.body;
    parts.body = NULL;
    leaf->body_offset = parts.body_offset;
    kt_leaf_parts_free(&parts);
    kt_leaf_error_clear(&leaf_error);
    if (kt_leaf_word_count(leaf->body, &leaf->word_count,
                           &leaf_error) != KT_LEAF_OK)
        goto nomem;
    kt_leaf_error_clear(&leaf_error);
    if (kt_leaf_date_count(leaf->body, &leaf->date_count, NULL,
                           &leaf_error) != KT_LEAF_OK)
        goto nomem;
    leaf->lower_body = kt_strdup(leaf->body);
    if (leaf->lower_body == NULL)
        goto nomem;
    kt_str_tolower(leaf->lower_body);
    if (leaf_tokens_build(leaf->body, &leaf->tokens,
                          &leaf->token_count) != 0)
        goto nomem;
    *out = leaf;
    return 0;

nomem:
    kt_leaf_parts_free(&parts);
    leaf_free(leaf);
    cache_error(error, "kt: out of memory");
    return -1;
}

/* ------------------------------------------------------------------ */
/* Access view                                                         */
/* ------------------------------------------------------------------ */

static void cache_clear_view(kt_cache_t *cache)
{
    kt_access_view_free(&cache->view);
    free(cache->view_signature);
    cache->view_signature = NULL;
    cache->have_view = 0;
}

static int load_view_for_cwd(const char *cwd, kt_access_view_t *view,
                             char **error)
{
    kt_access_config_t config;
    kt_roots_t catalog = { NULL, 0 };
    kt_configured_policies_t policies = { NULL, 0 };
    int result = -1;

    memset(view, 0, sizeof(*view));
    if (kt_access_config_load(&config, error) != 0)
        return -1;
    catalog = kt_discovered_roots(&config, cwd);
    if (catalog.count > 0 && catalog.items == NULL) {
        cache_error(error, "kt: out of memory");
        goto done;
    }
    if (kt_configured_policies_build(&config, cwd, &policies, error) != 0)
        goto done;
    view->roots = catalog.items;
    view->root_count = catalog.count;
    catalog.items = NULL;
    catalog.count = 0;
    if (view->root_count > 0) {
        size_t index;
        view->decisions = calloc(view->root_count, sizeof(*view->decisions));
        if (view->decisions == NULL) {
            cache_error(error, "kt: out of memory");
            goto done;
        }
        view->decision_count = view->root_count;
        for (index = 0; index < view->root_count; index++) {
            if (kt_resolve_root_access_full(
                    view->roots[index].path, view->roots[index].label, cwd,
                    &config, &policies, &view->decisions[index]) != 0) {
                cache_error(error, "kt: out of memory");
                goto done;
            }
        }
    }
    result = 0;

done:
    if (result != 0)
        kt_access_view_free(view);
    kt_configured_policies_free(&policies);
    kt_roots_free(&catalog);
    kt_access_config_free(&config);
    return result;
}

static void append_stat_field(kt_strbuf *buffer, const char *path)
{
    struct stat information;

    if (path != NULL && stat(path, &information) == 0) {
        (void)kt_strbuf_appendf(buffer, "%llu:%llu:%lld:%lld:%lld",
                                (unsigned long long)information.st_dev,
                                (unsigned long long)information.st_ino,
                                (long long)information.st_mtim.tv_sec,
                                (long long)information.st_mtim.tv_nsec,
                                (long long)information.st_size);
    } else {
        (void)kt_strbuf_append_char(buffer, '-');
    }
}

static void append_environment(kt_strbuf *buffer, const char *name)
{
    const char *value = getenv(name);

    (void)kt_strbuf_appendf(buffer, "\n%s=%s", name,
                            value != NULL ? value : "");
}

static char *view_signature(const char *cwd)
{
    kt_strbuf buffer = KT_STRBUF_INIT;
    char *config_path;
    char *state_directory;
    char *database = NULL;
    char *resolved_cwd = NULL;

    resolved_cwd = kt_resolve_path(cwd != NULL ? cwd : ".", NULL);
    config_path = kt_access_config_path();
    state_directory = kt_access_state_directory();
    if (state_directory != NULL)
        database = kt_path_join(state_directory, "access.sqlite3");
    if (resolved_cwd == NULL || config_path == NULL || state_directory == NULL ||
            database == NULL ||
            kt_strbuf_appendf(&buffer, "cwd=%s\nconfig=", resolved_cwd) != 0) {
        goto fail;
    }
    append_stat_field(&buffer, config_path);
    if (kt_strbuf_append(&buffer, "\ndatabase=") != 0)
        goto fail;
    append_stat_field(&buffer, database);
    append_environment(&buffer, "KT_ACTOR");
    append_environment(&buffer, "KT_SESSION_ID");
    append_environment(&buffer, "CODEX_THREAD_ID");
    append_environment(&buffer, "OPENCODE_SESSION_ID");
    append_environment(&buffer, "KT_CONFIG");
    append_environment(&buffer, "KT_GLOBAL_ROOT");
    append_environment(&buffer, "KT_ACCESS_STATE_DIR");
    append_environment(&buffer, "XDG_STATE_HOME");
    append_environment(&buffer, "HOME");
    free(resolved_cwd);
    free(config_path);
    free(state_directory);
    free(database);
    return kt_strbuf_detach(&buffer);

fail:
    kt_strbuf_free(&buffer);
    free(resolved_cwd);
    free(config_path);
    free(state_directory);
    free(database);
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

kt_cache_t *kt_cache_create(void)
{
    kt_cache_t *cache = calloc(1, sizeof(*cache));

    if (cache == NULL)
        return NULL;
#ifdef __linux__
    cache->inotify_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
#else
    cache->inotify_fd = -1;
#endif
    return cache;
}

void kt_cache_free(kt_cache_t *cache)
{
    if (cache == NULL)
        return;
    kt_cache_invalidate_all(cache);
    map_clear(&cache->inventories);
    map_clear(&cache->leaves);
    free(cache->watches);
    if (cache->inotify_fd >= 0)
        close(cache->inotify_fd);
    free(cache);
}

int kt_cache_access_view(kt_cache_t *cache, const char *cwd,
                         const kt_access_view_t **out, char **error)
{
    char *signature;

    if (cache == NULL || out == NULL) {
        cache_error(error, "kt: cache and output are required");
        return -1;
    }
    signature = view_signature(cwd);
    if (signature == NULL) {
        cache_error(error, "kt: out of memory");
        return -1;
    }
    if (cache->have_view && cache->view_signature != NULL &&
            strcmp(cache->view_signature, signature) == 0) {
        free(signature);
        *out = &cache->view;
        return 0;
    }
    cache_clear_view(cache);
    if (load_view_for_cwd(cwd, &cache->view, error) != 0) {
        free(signature);
        return -1;
    }
    cache->view_signature = signature;
    cache->have_view = 1;
    *out = &cache->view;
    return 0;
}

int kt_cache_inventory(kt_cache_t *cache, const char *root,
                       kt_cache_inventory_t *out, char **error)
{
    char *canonical;
    kt_cache_root *entry;

    if (cache == NULL || root == NULL || out == NULL) {
        cache_error(error, "kt: cache, root and output are required");
        return -1;
    }
    canonical = kt_resolve_path(root, NULL);
    if (canonical == NULL)
        return cache_error(error, "kt: cannot resolve knowledge root: %s",
                           strerror(errno));
    cache_drain_events(cache);
    entry = cache_find_root(cache, canonical, error);
    if (entry == NULL) {
        free(canonical);
        return -1;
    }
    if (entry->valid) {
        if (entry->watches_active && cache->inotify_fd >= 0) {
            /* Events were drained above; validity survived them. */
        } else if (root_dirs_unchanged(entry)) {
            out->root = entry->path;
            out->paths = (const char *const *)entry->leaves;
            out->count = entry->leaf_count;
            free(canonical);
            return 0;
        }
    }
    if (cache_refresh_root(cache, entry, error) != 0) {
        free(canonical);
        return -1;
    }
    out->root = entry->path;
    out->paths = (const char *const *)entry->leaves;
    out->count = entry->leaf_count;
    free(canonical);
    return 0;
}

int kt_cache_leaf_get(kt_cache_t *cache, const char *path,
                      const kt_cache_leaf_t **out, char **error)
{
    char *canonical;
    struct stat information;
    kt_cache_leaf_t *leaf;
    kt_cache_leaf_t *loaded = NULL;
    int status;

    if (cache == NULL || path == NULL || out == NULL) {
        cache_error(error, "kt: cache, path and output are required");
        return -1;
    }
    canonical = kt_resolve_path(path, NULL);
    if (canonical == NULL)
        return 1;
    if (stat(canonical, &information) != 0 || !S_ISREG(information.st_mode)) {
        free(canonical);
        return 1;
    }
    leaf = map_get(&cache->leaves, canonical);
    if (leaf != NULL &&
            leaf->device == information.st_dev &&
            leaf->inode == information.st_ino &&
            leaf->modified.tv_sec == information.st_mtim.tv_sec &&
            leaf->modified.tv_nsec == information.st_mtim.tv_nsec &&
            leaf->size == information.st_size) {
        *out = leaf;
        free(canonical);
        return 0;
    }
    status = cache_leaf_load(canonical, &information, &loaded, error);
    if (status != 0) {
        free(canonical);
        return status;
    }
    if (leaf != NULL) {
        map_remove(&cache->leaves, canonical);
        leaf_free(leaf);
    }
    if (map_put(&cache->leaves, canonical, loaded) != 0) {
        leaf_free(loaded);
        free(canonical);
        cache_error(error, "kt: out of memory");
        return -1;
    }
    *out = loaded;
    free(canonical);
    return 0;
}

void kt_cache_invalidate_root(kt_cache_t *cache, const char *root)
{
    char *canonical;
    kt_cache_root *entry;
    kt_strvec paths = { NULL, 0, 0 };
    size_t index;

    if (cache == NULL || root == NULL)
        return;
    canonical = kt_resolve_path(root, NULL);
    if (canonical == NULL)
        canonical = kt_strdup(root);
    if (canonical == NULL)
        return;
    entry = map_get(&cache->inventories, canonical);
    if (entry != NULL) {
        map_remove(&cache->inventories, canonical);
        root_inventory_free(cache, entry);
    }
    for (index = 0; index < cache->leaves.capacity; index++) {
        kt_map_slot *slot = &cache->leaves.slots[index];
        if (slot->key == NULL || slot->key == KT_MAP_TOMBSTONE)
            continue;
        if (kt_path_is_relative_to(slot->key, canonical)) {
            if (kt_strvec_push(&paths, slot->key) != 0) {
                kt_strvec_free(&paths);
                free(canonical);
                return;
            }
        }
    }
    for (index = 0; index < paths.len; index++) {
        kt_cache_leaf_t *leaf = map_get(&cache->leaves, paths.items[index]);
        map_remove(&cache->leaves, paths.items[index]);
        leaf_free(leaf);
    }
    kt_strvec_free(&paths);
    free(canonical);
}

void kt_cache_invalidate_leaf(kt_cache_t *cache, const char *path)
{
    char *canonical;
    kt_cache_leaf_t *leaf;

    if (cache == NULL || path == NULL)
        return;
    canonical = kt_resolve_path(path, NULL);
    if (canonical == NULL)
        canonical = kt_strdup(path);
    if (canonical == NULL)
        return;
    leaf = map_get(&cache->leaves, canonical);
    if (leaf != NULL) {
        map_remove(&cache->leaves, canonical);
        leaf_free(leaf);
    }
    free(canonical);
}

void kt_cache_invalidate_all(kt_cache_t *cache)
{
    size_t index;

    if (cache == NULL)
        return;
    for (index = 0; index < cache->inventories.capacity; index++) {
        kt_map_slot *slot = &cache->inventories.slots[index];
        if (slot->key == NULL || slot->key == KT_MAP_TOMBSTONE)
            continue;
        root_inventory_free(cache, slot->value);
    }
    map_reset(&cache->inventories);
    for (index = 0; index < cache->leaves.capacity; index++) {
        kt_map_slot *slot = &cache->leaves.slots[index];
        if (slot->key == NULL || slot->key == KT_MAP_TOMBSTONE)
            continue;
        leaf_free(slot->value);
    }
    map_reset(&cache->leaves);
    cache->watch_count = 0;
    cache_clear_view(cache);
}
