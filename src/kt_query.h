/*
 * kt_query.h - the read side of kt, callable in-process.
 *
 * These functions are a direct port of the reference implementation's read
 * commands: dict, find, grep, question lookup, open, status, audit and info.
 * They are deliberately free of process-global state so that the CLI and the
 * MCP server can share them:
 *
 *   - the CLI creates a temporary cache, calls one command and exits;
 *   - kt-mcp keeps a long-lived cache so unchanged roots and leaves are never
 *     read again.
 *
 * Output is appended to a kt_strbuf rather than printed, and diagnostics that
 * the reference writes to stderr (for example the "Revision: ..." line of
 * `open`) are appended to a separate buffer.  Either buffer may be NULL when
 * the caller does not want that stream.
 *
 * Results use the reference exit-code meanings:
 *
 *   KT_QUERY_OK      command succeeded
 *   KT_QUERY_MISS    a search found nothing (exit 1 in the reference)
 *   KT_QUERY_ERROR   invalid input or an I/O failure (exit 2)
 *   KT_QUERY_ACCESS  access policy refused the request (exit 3)
 *
 * On error the optional `char **error` receives an owned, human-readable
 * message (always safe to pass to free(3)); it is not set on success or on a
 * plain miss.
 */

#ifndef KT_QUERY_H
#define KT_QUERY_H

#include <stddef.h>

#include "kt_cache.h"
#include "kt_util.h"

#ifdef __cplusplus
extern "C" {
#endif

#define KT_QUERY_OK 0
#define KT_QUERY_MISS 1
#define KT_QUERY_ERROR 2
#define KT_QUERY_ACCESS 3

/* ------------------------------------------------------------------ */
/* Options                                                             */
/* ------------------------------------------------------------------ */

typedef struct {
    /*
     * Optional cache.  When NULL each command creates and destroys a
     * temporary cache, which is the right choice for a one-shot CLI call.
     * A long-lived MCP server passes its shared cache instead.
     */
    kt_cache_t *cache;

    /* Working directory for root discovery; NULL uses the process cwd. */
    const char *cwd;

    /* Human-oriented layout (the reference --pretty flag). */
    int pretty;

    /* Lean leaf rendering (the reference --lean flag). */
    int lean;

    /*
     * Optional proof runner used by kt_cmd_info when no_prove is false.
     * scope is "--local" or "--global".  When it is NULL, info renders the
     * startup knowledge and omits the proof summary instead of failing.
     */
    int (*prove)(void *context, const char *scope, kt_strbuf *out,
                 kt_strbuf *err, char **error);
    void *prove_context;
} kt_query_options_t;

/* ------------------------------------------------------------------ */
/* Commands                                                            */
/* ------------------------------------------------------------------ */

/*
 * `kt dict [ROOT...]`: unique useful path segments of accessible roots,
 * sorted case-insensitively.  roots may be NULL or empty for every allowed
 * root.
 */
int kt_cmd_dict(const kt_query_options_t *options, const kt_strvec *roots,
                kt_strbuf *out, char **error);

#define KT_SEARCH_LIMIT 3
#define KT_SEARCH_COVERAGE 0.8

typedef struct {
    int offset;             /* input: ranked rows to skip */
    size_t found, printed, adequate;  /* output: total and page size */
} kt_find_page;

/*
 * `kt find TERM...`: ranked lexical search.  terms is the raw argument list
 * (joined and tokenized exactly like the reference).  branch_label is used
 * only in the summary line by question walking.  browse lists every leaf in
 * the selected branches without requiring a match.  json emits
 * {summary, offset, found, printed, adequate, truncated, results:[{address, coverage, weak, status, excerpt}]}.
 */
int kt_cmd_find(const kt_query_options_t *options, int local, int global,
                const char *root_value, const kt_strvec *terms,
                int limit, kt_find_page *page, double min_coverage,
                const char *branch_label,
                int browse, int json, kt_strbuf *out, char **error);

/*
 * `kt grep PATTERN`: literal (regex == 0) or POSIX extended regular
 * expression search over stored leaf text, front matter included.  json
 * emits {found, printed, files_only, matches:[{address,line,text,hit}]} or
 * {..., files:[address]} with files_only.
 */
int kt_cmd_grep(const kt_query_options_t *options, int local, int global,
                const char *root_value, const char *pattern,
                int regex, int ignore_case, int files_only, int context,
                int limit, int offset, int json, kt_strbuf *out, char **error);

/*
 * `kt how to ...` / `kt where is ...`: walk question words through the tree,
 * try the full-sentence path first, then fall back to find on the nearest
 * relevant branch.  question is the raw argument list.  local, global and
 * root_value select one tree exactly as they do for find and grep; selection
 * happens before walking, so a scoped lookup never reads another root.
 * stderr receives the exact-match notice and revision line, matching the
 * reference.
 */
int kt_cmd_lookup(const kt_query_options_t *options, int local, int global,
                  const char *root_value, const kt_strvec *question,
                  int limit, double min_coverage, kt_find_page *page,
                  kt_strbuf *out,
                  kt_strbuf *err, char **error);

/*
 * `kt open ADDRESS`: resolve a local:/project:/global:/registered label or
 * absolute .md path, then render or return it.  refs > 0 appends referenced
 * leaves to depth refs; budget bounds that appendix.  json emits the
 * reference's object shape.  stderr receives the revision line unless json.
 */
int kt_cmd_open(const kt_query_options_t *options, const char *address,
                int raw, int json, int refs, size_t budget, kt_strbuf *out,
                kt_strbuf *err, char **error);

/*
 * `kt status`: list non-green leaves with live lifecycle reasons, without
 * running proofs.  local/global select one root; root may name one root.
 * json is an additional machine-readable form; the default text form is
 * byte-compatible with the reference.
 */
int kt_cmd_status(const kt_query_options_t *options, int local, int global,
                  const char *root, int json, kt_strbuf *out, char **error);

/*
 * `kt audit`: flag structurally suspect bodies, excluding the canonical
 * operating-instruction leaves.  Same root selection flags as status.
 */
int kt_cmd_audit(const kt_query_options_t *options, int local, int global,
                 const char *root, int json, kt_strbuf *out, char **error);

/*
 * `kt info`: canonical procedure, accessible ancestor orientations from home
 * downward, dictionary, and (when no_prove is false and a prove callback is
 * configured) the proof summary.  Returns the proof runner's result code.
 */
int kt_cmd_info(const kt_query_options_t *options, int no_prove, int tool_args,
                kt_strbuf *out, kt_strbuf *err, char **error);

#ifdef __cplusplus
}
#endif

#endif /* KT_QUERY_H */
