/*
 * kt_mutate.h - leaf mutation and proof commands for the kt toolchain.
 *
 * This module is the C11 counterpart of the mutation portion of tools/kt:
 *
 *   kt add       establish a missing answer (kt_cmd_add)
 *   kt rewrite   revision-checked rewrite with growth friction (kt_cmd_rewrite)
 *   kt renew     record a manual review and re-run the leaf's proofs
 *   kt undo      restore a caller-recorded previous answer body
 *   kt rm        revision-checked removal guarded by incoming inlines
 *   kt mv        revision-checked move with inline address repair
 *   kt combine   coalesce ordered leaves into one destination
 *   kt init      create and register a neutral local tree
 *   kt prove     execute Proof: fences, stamp lifecycle status
 *
 * Every command writes its human output (including diagnostics) to `out` and
 * returns the exact CLI exit code, so kt_cli and kt_mcp can call the same code
 * in-process.  When a command fails, the caller should route `out` to stderr;
 * on success it is stdout.  kt_cmd_prove_streams is the one exception: it
 * accepts a second buffer so the proof summary stays on stdout while brown
 * addresses go to stderr, exactly as the reference does.  Exit codes are the
 * reference implementation's:
 *
 *   0 success
 *   1 proofs failed / renewed leaf remains brown
 *   2 invalid input, I/O error or allocation failure
 *   3 access required (ask/deny/force-private)
 *   4 revision conflict (leaf changed underneath the caller)
 *   5 rewrite growth bounce (the leaf was not changed)
 *
 * These functions never print directly, never call exit(3) and never modify
 * the reference Python tools.  They own every allocation they make and
 * release it on return.
 */
#ifndef KT_MUTATE_H
#define KT_MUTATE_H

#include <stddef.h>

#include "kt_leaf.h"
#include "kt_util.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Command exit codes. */
#define KT_EXIT_OK 0
#define KT_EXIT_FAIL 1
#define KT_EXIT_ERROR 2
#define KT_EXIT_ACCESS 3
#define KT_EXIT_CONFLICT 4
#define KT_EXIT_BOUNCE 5

/* --------------------------------------------------------------- lifecycle */

/* Tri-state for options such as --verifiable / --no-verifiable. */
typedef enum {
    KT_TRI_UNSET = 0,
    KT_TRI_FALSE,
    KT_TRI_TRUE
} kt_tristate;

/*
 * Optional lifecycle changes shared by add and rewrite.  Every pointer is
 * borrowed.  `no_expiry` removes both expiry fields.  At most one of
 * expires_at/expires_every may be supplied (the caller enforces the CLI's
 * mutually-exclusive groups; this module rejects conflicting requests).
 */
typedef struct {
    const char *expires_at;   /* ISO 8601 timestamp with timezone, or NULL */
    const char *expires_every;/* duration such as "14d" or "two weeks" */
    int no_expiry;            /* remove existing expiry metadata */
    kt_tristate verifiable;   /* true sets it, false removes it */
} kt_lifecycle_request;

/* -------------------------------------------------------------------- add */

typedef enum {
    KT_ADD_SCOPE_DEFAULT = 0,
    KT_ADD_SCOPE_LOCAL,
    KT_ADD_SCOPE_GLOBAL,
    KT_ADD_SCOPE_ROOT
} kt_add_scope;

typedef struct {
    const char *question;      /* natural-language question (required) */
    const char *answer;        /* Markdown body, or "-" for stdin (required) */
    kt_add_scope scope;
    const char *root;          /* when scope == KT_ADD_SCOPE_ROOT */
    int unresolved;
    const char *blocker;       /* required with unresolved */
    const char *next_check;    /* required with unresolved */
    kt_lifecycle_request lifecycle;
    int dry_run;
    int json;
} kt_add_request;

/* ---------------------------------------------------------------- rewrite */

typedef struct {
    const char *path;          /* root-qualified address or absolute path */
    const char *hash;          /* required 64-char lowercase SHA-256 revision */
    const char *contents;      /* complete Markdown answer body */
    kt_lifecycle_request lifecycle;
    int dry_run;
    int print_revision;
    int force;                 /* skip growth reconsideration (CLI only) */
    int json;
    /*
     * For combine's in-place replacement: the inherited (worst) source state.
     * NULL means no inherited status.
     */
    const char *inherited_status;
} kt_rewrite_request;

/* ------------------------------------------------------------------ renew */

typedef struct {
    const char *path;
    const char *hash;          /* required 64-char lowercase SHA-256 revision */
    int dry_run;
    int json;
} kt_renew_request;

/* ------------------------------------------------------------------- undo */

/*
 * Undo is deliberately caller-driven: the MCP server records the previous
 * answer body in memory.  `before` is that body (without front matter); it is
 * restored through the same revision-checked, inode-preserving write path as
 * rewrite.  `hash` is optional: when supplied the current leaf must still
 * match it, protecting later work.
 */
typedef struct {
    const char *path;
    const char *hash;
    const char *before;
    int dry_run;
    int json;
} kt_undo_request;

/* --------------------------------------------------------------------- rm */

typedef struct {
    const char *path;
    const char *expect;        /* required SHA-256 revision (either case) */
    int dry_run;
    int json;
} kt_rm_request;

/* --------------------------------------------------------------------- mv */

typedef struct {
    const char *path;
    const char *destination;
    const char *expect;        /* required SHA-256 revision (either case) */
    int dry_run;
    int json;
} kt_mv_request;

/* ---------------------------------------------------------------- combine */

typedef struct {
    const char *const *sources;/* ordered source addresses */
    size_t source_count;
    const char *output;        /* destination address */
    const char *expect;        /* destination revision when it already exists */
    int dry_run;
    int json;
    /*
     * Optional revisions parallel to `sources`, used by the MCP layer.  When
     * non-NULL and an entry is set, the source must still have that revision
     * or the command fails with KT_EXIT_CONFLICT.
     */
    const char *const *source_revisions;
} kt_combine_request;

/* ------------------------------------------------------------------- init */

typedef struct {
    const char *orientation;   /* literal where/am/i.md contents, or NULL */
    int project;               /* also create spec and plan placeholders */
    int json;                  /* emit machine-readable result */
} kt_init_request;

/* ------------------------------------------------------------------ prove */

typedef enum {
    KT_PROVE_ALL = 0,          /* every accessible root */
    KT_PROVE_ROOT,             /* one explicit root */
    KT_PROVE_LOCAL,            /* the current directory's .knowledge */
    KT_PROVE_GLOBAL            /* the global knowledge root */
} kt_prove_scope;

typedef struct {
    kt_prove_scope scope;
    const char *root;          /* when scope == KT_PROVE_ROOT */
    const char *const *tokens; /* exact semantic path components */
    size_t token_count;
    double timeout;            /* seconds per proof; <= 0 means 30 */
    int no_stamp;
    int verbose;
    int json;
} kt_prove_request;

/* --------------------------------------------------------------- commands */

int kt_cmd_add(const kt_add_request *request, kt_strbuf *out);
int kt_cmd_rewrite(const kt_rewrite_request *request, kt_strbuf *out);
int kt_cmd_renew(const kt_renew_request *request, kt_strbuf *out);
int kt_cmd_undo(const kt_undo_request *request, kt_strbuf *out);
int kt_cmd_rm(const kt_rm_request *request, kt_strbuf *out);
int kt_cmd_mv(const kt_mv_request *request, kt_strbuf *out);
int kt_cmd_combine(const kt_combine_request *request, kt_strbuf *out);
int kt_cmd_init(const kt_init_request *request, kt_strbuf *out);
int kt_cmd_prove(const kt_prove_request *request, kt_strbuf *out);

/*
 * Prove with an explicit diagnostic stream.  The proof summary and verbose
 * per-leaf lines go to `out`; brown addresses and access/input errors go to
 * `err` when it is non-NULL (otherwise they are appended to `out`).  This is
 * the variant the CLI should use to reproduce the reference stdout/stderr
 * split exactly.
 */
int kt_cmd_prove_streams(const kt_prove_request *request, kt_strbuf *out,
                         kt_strbuf *err);

/*
 * Bounded reconsideration friction for a growing rewrite.  The caller holds
 * the leaf's existing advisory lock and supplies the pre-rewrite snapshot,
 * the current body and the proposed replacement.
 *
 * Returns 0 when the replacement may proceed, KT_EXIT_BOUNCE (5) when it must
 * be reconsidered (and stores the exact diagnostic in *message), or
 * KT_EXIT_ERROR (2) when the bounce database cannot be used.  *message is
 * always set to NULL on success and is an owned string whenever it is set.
 */
int kt_rewrite_growth_guard(const kt_leaf_snapshot *snapshot,
                            const char *prior_body, const char *replacement,
                            char **message);

#ifdef __cplusplus
}
#endif

#endif /* KT_MUTATE_H */
