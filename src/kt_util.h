/* kt_util.h - shared utilities for the kt toolchain.
 *
 * Strings, paths, files, SHA-256 and ISO-8601/duration handling. Every helper
 * that allocates returns NULL on failure; callers own the returned memory and
 * release it with free(3).
 */
#ifndef KT_UTIL_H
#define KT_UTIL_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <time.h>

/* ------------------------------------------------------------------ */
/* Dynamic string buffer                                               */
/* ------------------------------------------------------------------ */

typedef struct {
    char *data;  /* always NUL terminated once initialised */
    size_t len;  /* bytes before the NUL */
    size_t cap;  /* allocated capacity */
} kt_strbuf;

#define KT_STRBUF_INIT { NULL, 0, 0 }

/* Initialise a zero-filled buffer (KT_STRBUF_INIT or memset 0) or one that was
 * previously freed. Do not call it on a live buffer holding data. */
int kt_strbuf_init(kt_strbuf *b);
void kt_strbuf_free(kt_strbuf *b);

/* All append helpers auto-initialise a zero-filled buffer and return 0 on
 * success, -1 on allocation failure (leaving the buffer usable). */
int kt_strbuf_append(kt_strbuf *b, const char *s);
int kt_strbuf_append_len(kt_strbuf *b, const char *s, size_t n);
int kt_strbuf_append_char(kt_strbuf *b, char c);
int kt_strbuf_appendf(kt_strbuf *b, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));

/* Reset to the empty string, keeping the allocation. */
void kt_strbuf_clear(kt_strbuf *b);

/* Return the buffer contents as an owned malloc'd string and reset the
 * buffer. Never returns NULL: an empty buffer yields "" (or NULL only when
 * memory is exhausted). */
char *kt_strbuf_detach(kt_strbuf *b);

/* ------------------------------------------------------------------ */
/* Strings                                                             */
/* ------------------------------------------------------------------ */

char *kt_strdup(const char *s);
char *kt_strndup(const char *s, size_t n);

/* Boolean helpers return 1/0. NULL inputs are treated as "". */
int kt_str_starts_with(const char *s, const char *prefix);
int kt_str_ends_with(const char *s, const char *suffix);

/* Trim ASCII whitespace in place (leading and trailing); returns s. */
char *kt_str_trim(char *s);

/* Lowercase ASCII in place; returns s. */
char *kt_str_tolower(char *s);

/* Dynamic array of owned strings. */
typedef struct {
    char **items;
    size_t len;
    size_t cap;
} kt_strvec;

#define KT_STRVEC_INIT { NULL, 0, 0 }

int kt_strvec_init(kt_strvec *v);
void kt_strvec_free(kt_strvec *v);
/* Copy s into the vector. */
int kt_strvec_push(kt_strvec *v, const char *s);
/* Take ownership of a heap string (on failure it is freed). */
int kt_strvec_push_owned(kt_strvec *v, char *s);
/* Free every entry and reset length, keeping the slot array. */
void kt_strvec_clear(kt_strvec *v);

/* ------------------------------------------------------------------ */
/* Paths                                                               */
/* ------------------------------------------------------------------ */

/* Join two path components, ignoring a redundant separator. An absolute b
 * replaces a (mirroring pathlib's `/`). Returns an owned string. */
char *kt_path_join(const char *a, const char *b);

/* Canonicalise an existing path via realpath(3); NULL when it does not
 * exist or cannot be resolved. */
char *kt_path_realpath(const char *path);

/* POSIX dirname/basename semantics on an owned copy. */
char *kt_path_dirname(const char *path);
char *kt_path_basename(const char *path);

int kt_path_exists(const char *path);
int kt_path_is_dir(const char *path);
int kt_path_is_file(const char *path);

/* mkdir -p. Returns 0 on success (including already-existing directories). */
int kt_mkdir_p(const char *path, mode_t mode);

/* Canonical, component-wise "child is at or below parent" test. Both paths
 * are canonicalised with realpath when possible, otherwise lexically. A path
 * is considered to be within itself. Returns 1/0; 0 on unusable input. */
int kt_path_is_within(const char *child, const char *parent);

/* ------------------------------------------------------------------ */
/* Files                                                               */
/* ------------------------------------------------------------------ */

/* Read a whole file. Returns an owned NUL-terminated buffer and stores the
 * byte length (excluding the NUL) in *out_len when non-NULL. NULL on error. */
char *kt_read_file(const char *path, size_t *out_len);

/* Write data to path. When preserve_inode_if_exists is non-zero and the file
 * already exists, it is rewritten in place (fsync'd) so hard links and the
 * inode survive; otherwise a temporary file in the same directory is created,
 * fsync'd and renamed into place. Returns 0 on success, -1 on error. */
int kt_write_file_atomic(const char *path, const char *data, size_t len,
                         int preserve_inode_if_exists);

/* Open path (creating it with mode 0600) and take an advisory flock(2).
 * Returns the file descriptor, or -1 on error. The lock is released by
 * closing the descriptor; kt_flock_release is a convenience wrapper. */
int kt_flock_acquire(const char *path, int exclusive);
int kt_flock_release(int fd);

/* ------------------------------------------------------------------ */
/* SHA-256                                                             */
/* ------------------------------------------------------------------ */

/* Compute the SHA-256 digest of data and render it as 64 lowercase hex
 * characters plus a NUL in out_hex[65]. */
void kt_sha256_hex(const uint8_t *data, size_t len, char out_hex[65]);

/* ------------------------------------------------------------------ */
/* Time                                                                */
/* ------------------------------------------------------------------ */

/* Current UTC time as an ISO-8601 timestamp with an explicit offset, e.g.
 * "2026-12-02T12:03:05+00:00" (25 characters plus NUL). Returns 0. */
int kt_now_utc_iso(char out[32]);

/* Parse an ISO-8601 timestamp that carries a timezone (Z or +HH:MM /
 * +HHMM / +HH). Fractional seconds are accepted. Returns 0 on success and
 * stores the corresponding time_t, -1 when the value is malformed or lacks
 * a timezone. */
int kt_parse_iso_utc(const char *s, time_t *out);

/* Parse an expiry duration such as "14d", "2 weeks", "two weeks", "1.5h".
 * The grammar matches kt's expires_every: an optional amount (decimal or the
 * words one..twelve) followed by s/sec/seconds/m/min/minute/h/hour/day/week
 * units, with surrounding whitespace allowed. Returns 0 and stores whole
 * seconds in *out, -1 when invalid or out of range. */
int kt_parse_duration_seconds(const char *s, int64_t *out);

#endif /* KT_UTIL_H */
