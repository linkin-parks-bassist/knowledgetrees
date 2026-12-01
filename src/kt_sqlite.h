/* kt_sqlite.h - minimal sqlite3 C API loaded at runtime with dlopen(3).
 *
 * The build environment ships libsqlite3.so.0 without the development header,
 * so this wrapper declares just the subset of the sqlite3 API that the kt
 * toolchain needs. Each kt_sqlite connection owns its dlopen handle.
 *
 * Usage: open, exec/prepare, step while it returns KT_SQLITE_ROW, read
 * columns, finalize, close. Statements must be finalised before their
 * connection is closed.
 */
#ifndef KT_SQLITE_H
#define KT_SQLITE_H

#include <stddef.h>
#include <stdint.h>

typedef struct kt_sqlite kt_sqlite;
typedef struct kt_sqlite_stmt kt_sqlite_stmt;

/* Result codes, matching sqlite3's values. */
#define KT_SQLITE_OK 0
#define KT_SQLITE_ERROR 1
#define KT_SQLITE_BUSY 5
#define KT_SQLITE_LOCKED 6
#define KT_SQLITE_ROW 100
#define KT_SQLITE_DONE 101

/* Open (or create) a database. With readonly set, the connection is opened
 * read-only and must already exist; a "file:" URI prefix is honoured so that
 * "file:/path?mode=ro" works too. A 5 second busy timeout (sqlite3's default
 * for Python's sqlite3 module) is installed. Returns 0 on success and stores
 * the connection in *out_db, or -1 on failure (see kt_sqlite_load_error). */
int kt_sqlite_open(const char *path, int readonly, kt_sqlite **out_db);

/* Close a connection and release the shared-library handle. NULL is a no-op. */
void kt_sqlite_close(kt_sqlite *db);

/* Execute one or more statements. Returns KT_SQLITE_OK or an sqlite3 error
 * code; on error, a message is copied into errbuf when both errbuf and
 * errlen are non-zero. */
int kt_sqlite_exec(kt_sqlite *db, const char *sql, char *errbuf, size_t errlen);

/* Compile the first statement in sql. Returns KT_SQLITE_OK or an error code. */
int kt_sqlite_prepare(kt_sqlite *db, const char *sql, kt_sqlite_stmt **out_stmt,
                      char *errbuf, size_t errlen);

/* Bind helpers return KT_SQLITE_OK or an error code. kt_sqlite_bind_text
 * copies text, so the caller's buffer may be released after binding; a NULL
 * text binds SQL NULL. */
int kt_sqlite_bind_text(kt_sqlite_stmt *stmt, int index, const char *text);
int kt_sqlite_bind_int64(kt_sqlite_stmt *stmt, int index, int64_t value);

/* Advance the statement: KT_SQLITE_ROW, KT_SQLITE_DONE or an error code. */
int kt_sqlite_step(kt_sqlite_stmt *stmt);

/* Column readers. kt_sqlite_column_text returns NULL for SQL NULL. */
const char *kt_sqlite_column_text(kt_sqlite_stmt *stmt, int column);
int64_t kt_sqlite_column_int64(kt_sqlite_stmt *stmt, int column);

/* Finalise a statement and free its wrapper. Returns the sqlite3 result. */
int kt_sqlite_finalize(kt_sqlite_stmt *stmt);

/* Set the busy timeout in milliseconds. */
int kt_sqlite_busy_timeout(kt_sqlite *db, int milliseconds);

/* Rows changed by the most recent INSERT/UPDATE/DELETE. */
int kt_sqlite_changes(kt_sqlite *db);

/* NULL when libsqlite3.so.0 loaded successfully, otherwise a descriptive
 * message from the most recent failed load. */
const char *kt_sqlite_load_error(void);

#endif /* KT_SQLITE_H */
