/* kt_sqlite.c - runtime binding for the subset of sqlite3 used by kt. */
#include "kt_sqlite.h"

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Opaque sqlite3 types; only pointers to them cross this boundary. */
typedef struct kt_sqlite3 kt_sqlite3;
typedef struct kt_sqlite3_stmt kt_sqlite3_stmt;

/* sqlite3_open_v2 flags. */
#define OPEN_READONLY 0x00000001
#define OPEN_READWRITE 0x00000002
#define OPEN_CREATE 0x00000004
#define OPEN_URI 0x00000040

/* sqlite3 destructor marker meaning "make a private copy". */
#define BIND_TRANSIENT ((void (*)(void *))-1)

typedef int (*fn_open_v2)(const char *, kt_sqlite3 **, int, const char *);
typedef int (*fn_close)(kt_sqlite3 *);
typedef int (*fn_busy_timeout)(kt_sqlite3 *, int);
typedef int (*fn_exec)(kt_sqlite3 *, const char *,
                       int (*)(void *, int, char **, char **), void *, char **);
typedef int (*fn_prepare_v2)(kt_sqlite3 *, const char *, int,
                             kt_sqlite3_stmt **, const char **);
typedef int (*fn_bind_text)(kt_sqlite3_stmt *, int, const char *, int,
                            void (*)(void *));
typedef int (*fn_bind_int64)(kt_sqlite3_stmt *, int, long long);
typedef int (*fn_step)(kt_sqlite3_stmt *);
typedef const unsigned char *(*fn_column_text)(kt_sqlite3_stmt *, int);
typedef long long (*fn_column_int64)(kt_sqlite3_stmt *, int);
typedef int (*fn_finalize)(kt_sqlite3_stmt *);
typedef int (*fn_changes)(kt_sqlite3 *);
typedef const char *(*fn_errmsg)(kt_sqlite3 *);
typedef void (*fn_free)(void *);

struct api {
    void *handle;
    fn_open_v2 open_v2;
    fn_close close;
    fn_busy_timeout busy_timeout;
    fn_exec exec;
    fn_prepare_v2 prepare_v2;
    fn_bind_text bind_text;
    fn_bind_int64 bind_int64;
    fn_step step;
    fn_column_text column_text;
    fn_column_int64 column_int64;
    fn_finalize finalize;
    fn_changes changes;
    fn_errmsg errmsg;
    fn_free free;
};

struct kt_sqlite {
    struct api api;
    kt_sqlite3 *db;
};

struct kt_sqlite_stmt {
    const struct api *api;
    kt_sqlite3_stmt *stmt;
};

static char load_error[256];

const char *kt_sqlite_load_error(void)
{
    return load_error[0] != '\0' ? load_error : NULL;
}

static void set_error(char *errbuf, size_t errlen, const char *message)
{
    if (errbuf == NULL || errlen == 0)
        return;
    snprintf(errbuf, errlen, "%s", message != NULL ? message : "sqlite error");
}

static void unload(struct api *api)
{
    if (api->handle != NULL)
        dlclose(api->handle);
    api->handle = NULL;
}

static int load_api(struct api *api)
{
    memset(api, 0, sizeof(*api));
    load_error[0] = '\0';
    api->handle = dlopen("libsqlite3.so.0", RTLD_LAZY | RTLD_LOCAL);
    if (api->handle == NULL) {
        const char *reason = dlerror();
        snprintf(load_error, sizeof(load_error), "cannot load libsqlite3.so.0: %s",
                 reason != NULL ? reason : "unknown error");
        return -1;
    }
#define LOAD(field, symbol)                                                        \
    do {                                                                           \
        void *entry_ = dlsym(api->handle, symbol);                                 \
        if (entry_ == NULL) {                                                      \
            snprintf(load_error, sizeof(load_error),                               \
                     "libsqlite3.so.0: missing symbol %s", symbol);                \
            unload(api);                                                           \
            return -1;                                                             \
        }                                                                          \
        *(void **)(&api->field) = entry_;                                          \
    } while (0)

    LOAD(open_v2, "sqlite3_open_v2");
    LOAD(close, "sqlite3_close");
    LOAD(busy_timeout, "sqlite3_busy_timeout");
    LOAD(exec, "sqlite3_exec");
    LOAD(prepare_v2, "sqlite3_prepare_v2");
    LOAD(bind_text, "sqlite3_bind_text");
    LOAD(bind_int64, "sqlite3_bind_int64");
    LOAD(step, "sqlite3_step");
    LOAD(column_text, "sqlite3_column_text");
    LOAD(column_int64, "sqlite3_column_int64");
    LOAD(finalize, "sqlite3_finalize");
    LOAD(changes, "sqlite3_changes");
    LOAD(errmsg, "sqlite3_errmsg");
    LOAD(free, "sqlite3_free");
#undef LOAD
    return 0;
}

int kt_sqlite_open(const char *path, int readonly, kt_sqlite **out_db)
{
    struct api api;
    kt_sqlite3 *handle = NULL;
    int flags;
    int rc;

    if (path == NULL || out_db == NULL)
        return -1;
    *out_db = NULL;
    if (load_api(&api) != 0)
        return -1;

    flags = readonly ? OPEN_READONLY : (OPEN_READWRITE | OPEN_CREATE);
    if (strncmp(path, "file:", 5) == 0)
        flags |= OPEN_URI;
    rc = api.open_v2(path, &handle, flags, NULL);
    if (rc != KT_SQLITE_OK) {
        const char *message = handle != NULL ? api.errmsg(handle) : NULL;
        snprintf(load_error, sizeof(load_error), "cannot open %s: %s", path,
                 message != NULL ? message : "sqlite error");
        if (handle != NULL)
            api.close(handle);
        unload(&api);
        return -1;
    }
    api.busy_timeout(handle, 5000);

    kt_sqlite *db = calloc(1, sizeof(*db));
    if (db == NULL) {
        api.close(handle);
        unload(&api);
        snprintf(load_error, sizeof(load_error), "out of memory");
        return -1;
    }
    db->api = api;
    db->db = handle;
    *out_db = db;
    return 0;
}

void kt_sqlite_close(kt_sqlite *db)
{
    if (db == NULL)
        return;
    if (db->db != NULL)
        db->api.close(db->db);
    unload(&db->api);
    free(db);
}

int kt_sqlite_exec(kt_sqlite *db, const char *sql, char *errbuf, size_t errlen)
{
    char *message = NULL;
    int rc;

    if (db == NULL || sql == NULL) {
        set_error(errbuf, errlen, "invalid sqlite handle");
        return KT_SQLITE_ERROR;
    }
    rc = db->api.exec(db->db, sql, NULL, NULL, &message);
    if (rc != KT_SQLITE_OK)
        set_error(errbuf, errlen, message != NULL ? message : db->api.errmsg(db->db));
    if (message != NULL)
        db->api.free(message);
    return rc;
}

int kt_sqlite_prepare(kt_sqlite *db, const char *sql, kt_sqlite_stmt **out_stmt,
                      char *errbuf, size_t errlen)
{
    kt_sqlite3_stmt *raw = NULL;
    int rc;

    if (out_stmt != NULL)
        *out_stmt = NULL;
    if (db == NULL || sql == NULL || out_stmt == NULL) {
        set_error(errbuf, errlen, "invalid sqlite handle");
        return KT_SQLITE_ERROR;
    }
    rc = db->api.prepare_v2(db->db, sql, -1, &raw, NULL);
    if (rc != KT_SQLITE_OK) {
        set_error(errbuf, errlen, db->api.errmsg(db->db));
        return rc;
    }
    kt_sqlite_stmt *stmt = calloc(1, sizeof(*stmt));
    if (stmt == NULL) {
        db->api.finalize(raw);
        set_error(errbuf, errlen, "out of memory");
        return KT_SQLITE_ERROR;
    }
    stmt->api = &db->api;
    stmt->stmt = raw;
    *out_stmt = stmt;
    return KT_SQLITE_OK;
}

int kt_sqlite_bind_text(kt_sqlite_stmt *stmt, int index, const char *text)
{
    if (stmt == NULL)
        return KT_SQLITE_ERROR;
    return stmt->api->bind_text(stmt->stmt, index, text, -1, BIND_TRANSIENT);
}

int kt_sqlite_bind_int64(kt_sqlite_stmt *stmt, int index, int64_t value)
{
    if (stmt == NULL)
        return KT_SQLITE_ERROR;
    return stmt->api->bind_int64(stmt->stmt, index, (long long)value);
}

int kt_sqlite_step(kt_sqlite_stmt *stmt)
{
    if (stmt == NULL)
        return KT_SQLITE_ERROR;
    return stmt->api->step(stmt->stmt);
}

const char *kt_sqlite_column_text(kt_sqlite_stmt *stmt, int column)
{
    const unsigned char *text;

    if (stmt == NULL)
        return NULL;
    text = stmt->api->column_text(stmt->stmt, column);
    return (const char *)text;
}

int64_t kt_sqlite_column_int64(kt_sqlite_stmt *stmt, int column)
{
    if (stmt == NULL)
        return 0;
    return (int64_t)stmt->api->column_int64(stmt->stmt, column);
}

int kt_sqlite_finalize(kt_sqlite_stmt *stmt)
{
    int rc;

    if (stmt == NULL)
        return KT_SQLITE_OK;
    rc = stmt->api->finalize(stmt->stmt);
    free(stmt);
    return rc;
}

int kt_sqlite_busy_timeout(kt_sqlite *db, int milliseconds)
{
    if (db == NULL)
        return KT_SQLITE_ERROR;
    return db->api.busy_timeout(db->db, milliseconds);
}

int kt_sqlite_changes(kt_sqlite *db)
{
    if (db == NULL)
        return 0;
    return db->api.changes(db->db);
}
