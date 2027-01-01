/*
 * kt_leaf.h - leaf parsing, lifecycle, audit, proofs, inlining, references,
 *             and snapshots for knowledgetrees.
 *
 * This module is the C11 counterpart of the leaf-related portions of tools/kt:
 *
 *   - flat Markdown front matter parsing and validation
 *   - green / yellow / brown health evaluation and lean rendering
 *   - lifecycle mutation helpers (status, checked_at, front matter)
 *   - audit signals for log-shaped bodies
 *   - `Proof:` records and complete-proof-coverage checks
 *   - standalone ![[address]] directive discovery and rendered-inline rejection
 *   - recursive inline expansion with provenance, cycle detection and budgets
 *   - reference discovery and bounded breadth-first reference expansion
 *   - (st_dev, st_ino, sha256) leaf snapshots and conflict checks
 *
 * The module never decides access policy on its own.  Address resolution,
 * access checks, canonical addresses and optional reads are supplied through
 * kt_leaf_resolver callbacks by the caller (the root/access layer).  Every
 * allocation made by this module is released by the matching kt_leaf_*_free
 * function.
 *
 * All functions that can fail return an integer kt_leaf_status_code.  On
 * failure, the optional kt_leaf_error receives a human-readable message.
 * Input strings must be NUL-terminated; leaf text may not contain NUL bytes
 * (the reference implementation rejects NUL in new answers).
 */

#ifndef KT_LEAF_H
#define KT_LEAF_H

#include <stddef.h>
#include <stdio.h>
#include <sys/types.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ limits */

#define KT_LEAF_ERROR_MESSAGE 1024

/* Inline expansion limits (tools/kt INLINE_MAX_*). */
#define KT_LEAF_INLINE_MAX_DEPTH 32
#define KT_LEAF_INLINE_MAX_COUNT 128
#define KT_LEAF_INLINE_MAX_BYTES (4u * 1024u * 1024u)

/* Reference expansion limits (tools/kt REFS_*). */
#define KT_LEAF_REFS_MAX_DEPTH 8
#define KT_LEAF_REFS_DEFAULT_BUDGET (200u * 1024u)
#define KT_LEAF_REFS_MAX_BUDGET (1024u * 1024u)

/* Shared write and audit ceiling, plus the advisory date threshold. */
#define KT_LEAF_WORD_LIMIT 500
#define KT_LEAF_AUDIT_DATE_MIN 6

/* Generated marker strings. */
#define KT_LEAF_INLINE_START "<!-- kt:inline begin "
#define KT_LEAF_INLINE_END "<!-- kt:inline end -->"
#define KT_LEAF_REFS_START "<!-- kt:refs begin -->"
#define KT_LEAF_REFS_END "<!-- kt:refs end -->"

/* ------------------------------------------------------------ error codes */

typedef enum {
    KT_LEAF_OK = 0,
    KT_LEAF_ERR_INVALID = 1,   /* malformed address, metadata or argument */
    KT_LEAF_ERR_ACCESS = 2,    /* access policy refused the operation */
    KT_LEAF_ERR_IO = 3,        /* missing / unreadable file */
    KT_LEAF_ERR_LIMIT = 4,     /* inline expansion limit exceeded */
    KT_LEAF_ERR_CONFLICT = 5,  /* leaf changed under a snapshot */
    KT_LEAF_ERR_NOMEM = 6,     /* allocation failure */
    KT_LEAF_ERR_UNSUPPORTED = 7
} kt_leaf_status_code;

typedef struct {
    int code; /* KT_LEAF_OK or a kt_leaf_status_code */
    char message[KT_LEAF_ERROR_MESSAGE];
} kt_leaf_error;

void kt_leaf_error_clear(kt_leaf_error *error);

/* Set an error (variadic printf-style) and return its status code. */
int kt_leaf_error_set(kt_leaf_error *error, int code, const char *format, ...)
    __attribute__((format(printf, 3, 4)));

/* --------------------------------------------------------------- metadata */

typedef struct {
    char *key;
    char *value;
} kt_meta_field;

/*
 * Ordered key/value front matter.  Parsing preserves first-seen values for
 * the known leaf fields.  Keys and values are owned copies.
 */
typedef struct {
    kt_meta_field *fields;
    size_t count;
    size_t capacity;
} kt_leaf_metadata;

void kt_leaf_metadata_init(kt_leaf_metadata *metadata);
void kt_leaf_metadata_free(kt_leaf_metadata *metadata);

/* Return the value for key, or NULL. */
const char *kt_leaf_metadata_get(const kt_leaf_metadata *metadata,
                                 const char *key);

/* Insert or replace a key.  A NULL value removes the key. */
int kt_leaf_metadata_set(kt_leaf_metadata *metadata, const char *key,
                         const char *value, kt_leaf_error *error);

/* Remove key if present; returns 1 when removed, 0 when absent. */
int kt_leaf_metadata_remove(kt_leaf_metadata *metadata, const char *key);

/* Format only the known front matter fields; used by callers that build a leaf. */
int kt_leaf_front_matter(const kt_leaf_metadata *metadata, char **out,
                         kt_leaf_error *error);

/* ------------------------------------------------------------------ parts */

/*
 * Parsed leaf text.  metadata owns its strings.  body is a newly allocated
 * copy of the body, while body_offset is the byte offset of the body in the
 * source text (useful for preserving an exact metadata prefix).
 */
typedef struct {
    kt_leaf_metadata metadata;
    char *body;
    size_t body_offset;
} kt_leaf_parts;

void kt_leaf_parts_init(kt_leaf_parts *parts);
void kt_leaf_parts_free(kt_leaf_parts *parts);

/*
 * Parse optional `--- ... ---` front matter exactly as leaf_parts() does:
 * leading "---", whitespace, a newline; the first later "\n---"; trailing
 * whitespace then a newline or end of text.  Without front matter the whole
 * text is the body.
 */
int kt_leaf_parts_parse(const char *text, kt_leaf_parts *parts,
                        kt_leaf_error *error);

/* ------------------------------------------------------- metadata errors */

typedef struct {
    int line;
    char *message;
} kt_leaf_metadata_error;

typedef struct {
    kt_leaf_metadata_error *items;
    size_t count;
    size_t capacity;
} kt_leaf_metadata_errors;

void kt_leaf_metadata_errors_init(kt_leaf_metadata_errors *errors);
void kt_leaf_metadata_errors_free(kt_leaf_metadata_errors *errors);

/*
 * Validate metadata when the text begins with exactly "---\n".  Returns an
 * empty list when there is no front matter, a single "unclosed metadata front
 * matter" entry for an unclosed block, and otherwise one entry per invalid or
 * duplicate field.
 */
int kt_leaf_metadata_errors_parse(const char *text,
                                  kt_leaf_metadata_errors *errors,
                                  kt_leaf_error *error);

/* -------------------------------------------------------------- lifecycle */

typedef enum {
    KT_LEAF_GREEN = 0,
    KT_LEAF_YELLOW = 1,
    KT_LEAF_BROWN = 2
} kt_leaf_state;

const char *kt_leaf_state_name(kt_leaf_state state);
int kt_leaf_state_from_name(const char *name, kt_leaf_state *state);
int kt_leaf_state_rank(kt_leaf_state state);

/* The more severe of two states (brown > yellow > green). */
kt_leaf_state kt_leaf_worse(kt_leaf_state first, kt_leaf_state second);

typedef enum {
    KT_LEAF_HEALTH_GREEN = 0,
    KT_LEAF_HEALTH_MALFORMED = 1, /* brown: metadata errors */
    KT_LEAF_HEALTH_FALSIFIED = 2, /* brown: status brown or failed proof */
    KT_LEAF_HEALTH_DUE = 3,       /* yellow: expired / periodic expiry */
    KT_LEAF_HEALTH_MARKED = 4     /* yellow: explicit status */
} kt_leaf_health_kind;

typedef struct {
    kt_leaf_state state;
    kt_leaf_health_kind kind;
    char *detail; /* owned; empty string when no detail */
} kt_leaf_health;

void kt_leaf_health_init(kt_leaf_health *health);
void kt_leaf_health_free(kt_leaf_health *health);

/*
 * Compute the live health of a leaf.  now is an absolute time; callers pass
 * time(NULL) for the reference implementation's datetime.now(timezone.utc).
 */
int kt_leaf_health_get(const char *text, time_t now, kt_leaf_health *health,
                       kt_leaf_error *error);

/*
 * Lifecycle state before metadata-error escalation.  Invalid timestamps and
 * durations yield yellow, matching lifecycle_state().  Returns the state in
 * *state and always KT_LEAF_OK unless allocation fails.
 */
int kt_leaf_lifecycle_state(const char *text, time_t now,
                            kt_leaf_state *state, kt_leaf_error *error);

/*
 * Parse an ISO 8601 timestamp into seconds since the Unix epoch.  *has_timezone
 * reports whether an explicit UTC offset was present.  Naive timestamps are
 * parsed successfully with has_timezone == 0; metadata validation turns that
 * into an error.
 */
int kt_leaf_parse_iso8601(const char *value, double *epoch_seconds,
                          int *has_timezone, kt_leaf_error *error);

/*
 * Metadata timestamp helper: require a timezone.  field names the metadata
 * key for the error message ("expires_at must include a timezone").
 */
int kt_leaf_metadata_datetime(const char *value, const char *field,
                              double *epoch_seconds, kt_leaf_error *error);

/*
 * Parse expires_every durations such as "14d", "2 weeks" or "two weeks" into
 * seconds.  Returns KT_LEAF_ERR_INVALID for anything else.
 */
int kt_leaf_parse_duration(const char *value, double *seconds,
                           kt_leaf_error *error);

/*
 * Lean rendering: the body without bookkeeping metadata, preceded by a
 * one-line yellow/brown notice only when the leaf is not green.
 */
int kt_leaf_lean(const char *text, const char *address, char **out,
                 kt_leaf_error *error);

/*
 * Rebuild front matter for a rewrite.  revised_at advances, status and
 * checked_at carry over, existing optional lifecycle fields are preserved,
 * and lifecycle_fields overrides them.  clear_mask removes carried fields
 * before the overrides are applied (use KT_LEAF_CLEAR_*; set
 * KT_LEAF_CLEAR_EXPIRY when replacing expires_at with expires_every or vice
 * versa).  set_checked_now implements the --expires-every behavior.
 */
enum {
    KT_LEAF_CLEAR_EXPIRY = 1u << 0,
    KT_LEAF_CLEAR_VERIFIABLE = 1u << 1,
    KT_LEAF_CLEAR_NAME = 1u << 2,
    KT_LEAF_CLEAR_DESCRIPTION = 1u << 3
};

int kt_leaf_revised(const char *body, const char *original,
                    const char *revised_at,
                    const kt_leaf_metadata *lifecycle_fields,
                    unsigned clear_mask, int set_checked_now, char **out,
                    kt_leaf_error *error);

/* Status / checked_at mutation helpers. */
int kt_leaf_set_status(const char *text, kt_leaf_state state, char **out,
                       kt_leaf_error *error);
int kt_leaf_stamp_checked_at(const char *text, const char *timestamp,
                             char **out, kt_leaf_error *error);

/* --------------------------------------------------------------- audit */

typedef enum {
    KT_LEAF_AUDIT_CLEAN = 0,
    KT_LEAF_AUDIT_SUSPECT = 1,
    KT_LEAF_AUDIT_QUITE_SUSPECT = 2
} kt_leaf_audit_severity;

typedef struct {
    int exempt; /* canonical operating-instruction leaf */
    size_t word_count;
    size_t date_count;
    kt_leaf_audit_severity severity;
    char *examples[3]; /* owned, first three distinct matches */
    size_t example_count;
} kt_leaf_audit_result;

void kt_leaf_audit_result_init(kt_leaf_audit_result *result);
void kt_leaf_audit_result_free(kt_leaf_audit_result *result);

const char *kt_leaf_audit_severity_name(kt_leaf_audit_severity severity);

/* A relative .md path (as posix) that is intentionally exempt from audit. */
int kt_leaf_audit_is_canonical(const char *relative_path);

/*
 * Cheap structural audit of a leaf body.  Canonical paths are immediately
 * exempt.  Bodies with at most 500 words and fewer than 6 dates are clean;
 * >= 6 dates is quite-suspect, otherwise > 500 words is suspect.
 */
int kt_leaf_audit(const char *relative_path, const char *body,
                  kt_leaf_audit_result *result, kt_leaf_error *error);

/* Count whitespace-separated tokens of stored Markdown, before rendering. */
int kt_leaf_word_count(const char *body, size_t *count, kt_leaf_error *error);

/* DATE_SHAPES.findall(body) count and (optional) distinct examples. */
int kt_leaf_date_count(const char *body, size_t *count,
                       kt_leaf_audit_result *examples, kt_leaf_error *error);

/* --------------------------------------------------------------- proofs */

typedef struct {
    size_t marker_index; /* zero-based line index of "Proof:" */
    int eligible;        /* assertion paragraph + supported fence found */
    char *marker;        /* owned: "Proof:" */
    char *assertion;     /* owned when eligible: assertion paragraph */
    char *fence;         /* owned when eligible: complete fenced block */
} kt_leaf_proof;

typedef struct {
    kt_leaf_proof *items;
    size_t count;
    size_t capacity;
} kt_leaf_proofs;

void kt_leaf_proofs_init(kt_leaf_proofs *proofs);
void kt_leaf_proofs_free(kt_leaf_proofs *proofs);

/*
 * Identify assertion-paragraph + fenced predicate records outside other
 * fences.  Ineligible `Proof:` markers are retained with eligible == 0.
 */
int kt_leaf_proof_records(const char *text, kt_leaf_proofs *proofs,
                          kt_leaf_error *error);

/* 1 when any record has a complete assertion and supported fence. */
int kt_leaf_has_eligible_proof(const char *body, int *result,
                               kt_leaf_error *error);

/* Reject --verifiable answers without an eligible proof. */
int kt_leaf_require_verifiable_proof(const char *body,
                                     const kt_leaf_metadata *fields,
                                     kt_leaf_error *error);

/* -------------------------------------------------------------- inlining */

/*
 * Address resolution supplied by the root/access layer.
 *
 * resolve(context, owner_path, value, &path, &address, error):
 *   Resolve `value` using the same rules as kt's inline_target(): local:/
 *   project: bind to the containing root, qualified labels select their root,
 *   and an unqualified value is root-relative to owner_path.  owner_path may
 *   be NULL for an already-qualified address (used for reference records).
 *   Return KT_LEAF_ERR_ACCESS when a root is restricted and
 *   KT_LEAF_ERR_INVALID for a malformed or escaping address.  On success both
 *   output strings are newly allocated by the callback.
 *
 * address_for(context, path, &address, error):
 *   Return the canonical "label:relative" address for an accessible leaf.
 *
 * allowed(context, path):
 *   Optional.  Return nonzero when the leaf is readable under current access
 *   policy; zero produces an "unavailable" inline.
 *
 * read(context, path, &data, &length, error):
 *   Optional.  Read raw bytes.  data must be NUL-terminated.  When NULL the
 *   module reads the file directly.
 */
typedef struct {
    void *context;
    int (*resolve)(void *context, const char *owner_path, const char *value,
                   char **path, char **address, kt_leaf_error *error);
    int (*address_for)(void *context, const char *path, char **address,
                       kt_leaf_error *error);
    int (*allowed)(void *context, const char *path);
    int (*read)(void *context, const char *path, char **data, size_t *length,
                kt_leaf_error *error);
} kt_leaf_resolver;

typedef struct {
    size_t line_index;
    char *target; /* owned, stripped address */
} kt_inline_directive;

typedef struct {
    kt_inline_directive *items;
    size_t count;
    size_t capacity;
} kt_inline_directives;

void kt_leaf_inline_directives_init(kt_inline_directives *directives);
void kt_leaf_inline_directives_free(kt_inline_directives *directives);

/*
 * Standalone ![[address]] directives outside fenced/indented code and HTML
 * comments.  body must be the leaf body (front matter already removed).
 */
int kt_leaf_inline_directives_parse(const char *body,
                                    kt_inline_directives *directives,
                                    kt_leaf_error *error);

/* 1 when at least one directive is present. */
int kt_leaf_has_inline_directives(const char *body, int *result,
                                  kt_leaf_error *error);

/*
 * Refuse text containing generated inline/reference markers.  Returns
 * KT_LEAF_ERR_INVALID with the reference implementation's message.
 */
int kt_leaf_reject_rendered_inlines(const char *body, kt_leaf_error *error);

typedef struct {
    char *address;  /* owned */
    char *revision; /* owned 64-char sha256 */
} kt_inline_record;

typedef struct kt_render_state kt_render_state;

kt_render_state *kt_leaf_render_state_new(kt_leaf_error *error);
void kt_leaf_render_state_free(kt_render_state *state);

size_t kt_leaf_render_state_count(const kt_render_state *state);
size_t kt_leaf_render_state_bytes(const kt_render_state *state);

/* Borrowed array valid until the state is freed or rendered again. */
const kt_inline_record *
kt_leaf_render_state_inlines(const kt_render_state *state, size_t *count);

/*
 * Expand standalone inline directives in `text` (a whole leaf including front
 * matter) and return the rendered leaf.  state accumulates counts, bytes and
 * inline provenance across the recursion; pass one state per read.  lean
 * selects lean_leaf-style output (metadata omitted, notice retained).
 */
int kt_leaf_render(const kt_leaf_resolver *resolver, const char *path,
                   const char *text, int lean, kt_render_state *state,
                   char **out, kt_leaf_error *error);

/*
 * show_leaf() convenience: text unchanged when lean == 0 and there are no
 * directives; kt_leaf_lean otherwise; full render when directives exist.
 */
int kt_leaf_show(const kt_leaf_resolver *resolver, const char *path,
                 const char *text, int lean, char **out,
                 kt_leaf_error *error);

/* ------------------------------------------------------------- references */

typedef struct {
    char *path;    /* owned canonical path */
    char *address; /* owned canonical address */
} kt_leaf_reference;

typedef struct {
    kt_leaf_reference *items;
    size_t count;
    size_t capacity;
} kt_leaf_reference_list;

void kt_leaf_reference_list_init(kt_leaf_reference_list *references);
void kt_leaf_reference_list_free(kt_leaf_reference_list *references);

/*
 * Accessible leaves named in prose (outside code, comments and inline
 * directives), deduplicated in first-seen order.
 */
int kt_leaf_references(const kt_leaf_resolver *resolver,
                       const char *owner_path, const char *body,
                       kt_leaf_reference_list *references,
                       kt_leaf_error *error);

typedef struct {
    char *address;  /* owned */
    char *revision; /* owned */
    int depth;
} kt_reference_include;

typedef struct {
    char *appendix; /* owned; empty string when nothing was included */
    kt_reference_include *included;
    size_t included_count;
    char **omitted; /* owned addresses omitted by the byte budget */
    size_t omitted_count;
} kt_leaf_expansion;

void kt_leaf_expansion_init(kt_leaf_expansion *expansion);
void kt_leaf_expansion_free(kt_leaf_expansion *expansion);

/*
 * Breadth-first reference expansion.  `inlines` is the provenance returned by
 * kt_leaf_render for the owner (they count at depth 1 and are never repeated).
 * depth must be 1..KT_LEAF_REFS_MAX_DEPTH and budget 1..KT_LEAF_REFS_MAX_BUDGET.
 */
int kt_leaf_expand_references(const kt_leaf_resolver *resolver,
                              const char *path, const char *text,
                              const kt_inline_record *inlines,
                              size_t inline_count, int depth, size_t budget,
                              kt_leaf_expansion *expansion,
                              kt_leaf_error *error);

/* -------------------------------------------------------------- snapshots */

typedef struct {
    unsigned char *data; /* owned raw bytes, NUL-terminated for convenience */
    size_t length;
    char digest[65]; /* lowercase sha256 hex */
    dev_t device;
    ino_t inode;
} kt_leaf_snapshot;

void kt_leaf_snapshot_init(kt_leaf_snapshot *snapshot);
void kt_leaf_snapshot_free(kt_leaf_snapshot *snapshot);

/* Snapshot a readable stream (seeks to offset 0 first). */
int kt_leaf_snapshot_from_file(FILE *stream, kt_leaf_snapshot *snapshot,
                               kt_leaf_error *error);

/* Read and snapshot an accessible path. */
int kt_leaf_snapshot_read(const char *path, kt_leaf_snapshot *snapshot,
                          kt_leaf_error *error);

/*
 * Verify that the path/stream still has the snapshot's content and inode.
 * expected_revision, when nonempty, replaces snapshot->digest.  stream may be
 * NULL to reread the path.  A mismatch returns KT_LEAF_ERR_CONFLICT with the
 * supplied message (or "kt: leaf changed; source retained").
 */
int kt_leaf_snapshot_check(const char *path, const kt_leaf_snapshot *snapshot,
                           FILE *stream, const char *expected_revision,
                           const char *message, kt_leaf_error *error);

/* ---------------------------------------------------------------- hashing */

/* Lowercase SHA-256 hex digest, out must have room for 65 bytes. */
void kt_leaf_sha256_hex(const void *data, size_t length, char out[65]);

/* Strict UTF-8 validation (no overlongs, surrogates or values > U+10FFFF). */
int kt_leaf_utf8_valid(const char *data, size_t length);

#ifdef __cplusplus
}
#endif

#endif /* KT_LEAF_H */
