/* kt_access.h - knowledge-root discovery, registry, and access policy.
 *
 * This module is the C port of the reference implementation's root registry
 * and access layer (tools/kt lines 43-661).  It owns:
 *
 *   - discovery of the local, global, ancestor-orientation, and registered
 *     knowledge roots;
 *   - the ~/.knowledge/.tools/roots.json registry (KT_CONFIG overrides it);
 *   - per-project, per-actor, per-session, and bypass access decisions;
 *   - the access.sqlite3 session-grant store;
 *   - persistence of decisions and revocations.
 *
 * Configuration files are kept as JSON documents so unknown members survive
 * round trips.  The typed views below are snapshots rebuilt after every
 * mutation; they are read-only.  All allocating functions return NULL or -1
 * on allocation failure.  Functions taking `char **error` expect *error to
 * be NULL; on failure they store an owned message the caller must free.
 */
#ifndef KT_ACCESS_H
#define KT_ACCESS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "kt_json.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ */
/* Policies                                                            */
/* ------------------------------------------------------------------ */

typedef enum {
    KT_ACCESS_ALLOW = 0,
    KT_ACCESS_ASK,
    KT_ACCESS_DENY,
    KT_ACCESS_FORCE_PRIVATE
} kt_access_t;

typedef enum {
    KT_SEARCH_DEFAULT = 0,
    KT_SEARCH_ON_DEMAND
} kt_search_mode_t;

/* Canonical policy spelling ("allow", "ask", "deny", "force-private"). */
const char *kt_access_policy_name(kt_access_t policy);

/* Parse a bare policy.  Returns 0 on success, -1 when the value is not one
 * of the four policies. */
int kt_access_policy_parse(const char *value, kt_access_t *out);

/* Parse a grant entry exactly like the reference parse_grant_entry:
 * "allow-on-demand" normalizes to allow + on-demand, plain "allow", "ask",
 * and "deny" use the default search mode.  Object grants are handled by
 * kt_grant_parse_json.  Returns 0 and fills access/search on success. */
int kt_grant_parse_string(const char *value, kt_access_t *access,
                          kt_search_mode_t *search);
int kt_grant_parse_json(const kt_json_t *entry, kt_access_t *access,
                        kt_search_mode_t *search);

/* ------------------------------------------------------------------ */
/* Discovery results                                                   */
/* ------------------------------------------------------------------ */

typedef struct {
    char *label; /* owned; root identity or configured alias */
    char *path;  /* owned; canonical absolute path */
} kt_root_t;

typedef struct {
    kt_root_t *items;
    size_t count;
} kt_roots_t;

void kt_roots_free(kt_roots_t *roots);

/* One root's effective decision. */
typedef struct {
    kt_access_t policy;
    char *source;  /* owned; human-readable reason */
    char *project; /* owned; project grant key that supplied it, or NULL */
    kt_search_mode_t search;
} kt_access_decision_t;

void kt_access_decision_free(kt_access_decision_t *decision);

/* Pre-canonicalized configured root policies.  Passing the same vector to
 * every root in a traversal avoids resolving each configured path again. */
typedef struct {
    char *path; /* owned */
    kt_access_t access;
} kt_configured_policy_t;

typedef struct {
    kt_configured_policy_t *items;
    size_t count;
} kt_configured_policies_t;

void kt_configured_policies_free(kt_configured_policies_t *policies);

/* ------------------------------------------------------------------ */
/* Configuration                                                       */
/* ------------------------------------------------------------------ */

typedef struct {
    char *name; /* owned; registry key */
    char *path; /* owned; NULL when the entry has no explicit path */
    bool has_path;
    kt_access_t access;
} kt_config_root_t;

typedef struct {
    char *root; /* owned; absolute root path key */
    kt_access_t access;
    kt_search_mode_t search;
    bool subdirectories;
} kt_project_grant_t;

typedef struct {
    char *project; /* owned; project directory key */
    kt_project_grant_t *grants;
    size_t count;
} kt_project_t;

typedef struct {
    char *path; /* owned */
    kt_access_t access;
    kt_search_mode_t search;
} kt_actor_root_t;

typedef struct {
    char *name; /* owned */
    bool simple; /* true when the policy is a bare string */
    kt_access_t simple_access;
    kt_search_mode_t simple_search;
    bool has_default;
    kt_access_t default_access;
    kt_search_mode_t default_search;
    kt_actor_root_t *roots;
    size_t root_count;
} kt_actor_t;

typedef struct {
    kt_json_t *json; /* owned; authoritative document */
    kt_config_root_t *roots;
    size_t root_count;
    kt_project_t *projects;
    size_t project_count;
    kt_actor_t *actors;
    size_t actor_count;
    bool has_dangerously_skip_permissions;
    bool dangerously_skip_permissions;
} kt_access_config_t;

/* Initialise an empty in-memory configuration (the same shape returned when
 * no registry file exists).  Does not touch the filesystem. */
void kt_access_config_init_empty(kt_access_config_t *config);

/* Load and validate the registry.  When the file is absent the default empty
 * configuration is returned.  Returns 0 on success, -1 with *error set on a
 * malformed configuration or allocation failure. */
int kt_access_config_load(kt_access_config_t *config, char **error);

/* Rebuild the typed snapshot after callers mutate config->json. */
int kt_access_config_rebuild(kt_access_config_t *config, char **error);

/* Atomically write the document (pretty JSON plus a trailing newline). */
int kt_access_config_save(const kt_access_config_t *config, char **error);

void kt_access_config_free(kt_access_config_t *config);

const kt_config_root_t *kt_access_config_find_root(
    const kt_access_config_t *config, const char *name);
const kt_project_t *kt_access_config_find_project(
    const kt_access_config_t *config, const char *project);
const kt_actor_t *kt_access_config_find_actor(
    const kt_access_config_t *config, const char *name);

/* Set dangerously_skip_permissions and persist the document. */
int kt_access_config_set_bypass(kt_access_config_t *config, bool enabled,
                                char **error);

/* ------------------------------------------------------------------ */
/* Paths and root discovery                                            */
/* ------------------------------------------------------------------ */

/* Scope a zero-initialised root spelling table to one command on this thread.
 * End frees its entries. Outside this scope root resolution is uncached. */
void kt_root_memo_begin(kt_roots_t *memo);
void kt_root_memo_end(void);

/* ~/.knowledge, or KT_GLOBAL_ROOT, resolved like pathlib. */
char *kt_global_knowledge_root(void);

/* $KT_CONFIG, else <global>/.tools/roots.json (tilde expanded, unresolved). */
char *kt_access_config_path(void);

/* The current directory's .knowledge root.  A directory already named
 * .knowledge is used as-is. */
char *kt_local_root(const char *cwd);

/* $HOME (or the passwd entry), resolved. */
char *kt_home_directory(void);

/* pathlib-like expanduser + absolute + resolve; `base` defaults to cwd. */
char *kt_resolve_path(const char *path, const char *base);

/* Component-wise "path is at or below root" (both should be canonical). */
int kt_path_is_relative_to(const char *path, const char *root);

/* True only when stat says the path definitely does not exist; permission
 * and other errors count as present, matching missing_path(). */
int kt_path_definitely_missing(const char *path);

/* Resolve a configured root: explicit path, else local/project or global. */
char *kt_configured_root(const char *name, const kt_config_root_t *spec,
                         const char *cwd);

/* "local", "global", or the canonical path string. */
char *kt_root_identity(const char *root, const char *cwd);

/* Local if present, then global, then configured roots in registry order. */
kt_roots_t kt_discovered_roots(const kt_access_config_t *config,
                               const char *cwd);

/* Discovered aliases plus "local"/"project" (when present), "global", and
 * every registered name.  Insertion order mirrors the reference dict. */
kt_roots_t kt_root_aliases(const kt_access_config_t *config, const char *cwd);

/* Allowed orientation roots from the home directory down to cwd.  The exact
 * local tree remains eligible outside home; other ancestors are not lookup
 * roots merely because they exist. */
kt_roots_t kt_ancestor_orientation_roots(const kt_access_config_t *config,
                                         const char *cwd);

/* ------------------------------------------------------------------ */
/* Decisions                                                           */
/* ------------------------------------------------------------------ */

/* Resolve the effective policy, its source, the project grant key, and the
 * search mode.  `policies` may be NULL to canonicalize on demand.  Returns 0
 * on success, -1 on allocation failure. */
int kt_resolve_root_access_full(
    const char *root, const char *label, const char *cwd,
    const kt_access_config_t *config,
    const kt_configured_policies_t *policies, kt_access_decision_t *out);

/* Convenience wrapper returning only the policy. */
int kt_resolve_root_access(const char *root, const char *label,
                           const char *cwd,
                           const kt_access_config_t *config,
                           const kt_configured_policies_t *policies,
                           kt_access_t *out);

/* Canonicalize the configured root policies once for a traversal. */
int kt_configured_policies_build(const kt_access_config_t *config,
                                 const char *cwd,
                                 kt_configured_policies_t *out,
                                 char **error);

/* Load the registry and resolve one root (root_access()). */
int kt_root_access(const char *root, const char *label, const char *cwd,
                   kt_access_t *out, char **error);

/* ------------------------------------------------------------------ */
/* Invocation-scoped view                                              */
/* ------------------------------------------------------------------ */

typedef struct {
    kt_root_t *roots;
    size_t root_count;
    kt_access_decision_t *decisions;
    size_t decision_count;
} kt_access_view_t;

/* Discover, resolve, and canonicalize every catalog root once. */
int kt_access_view_load(const char *cwd, kt_access_view_t *view, char **error);
void kt_access_view_free(kt_access_view_t *view);

const kt_access_decision_t *kt_access_view_decision(
    const kt_access_view_t *view, const char *root);

/* Deepest-owner policy check for a path (RootAccessView.allows). */
int kt_access_view_allows(const kt_access_view_t *view, const char *path);

/* Roots with allow policy, optionally including on-demand search roots. */
int kt_access_view_allowed_roots(const kt_access_view_t *view,
                                 bool include_on_demand, kt_roots_t *out);

/* ------------------------------------------------------------------ */
/* Leaf ownership and requirements                                     */
/* ------------------------------------------------------------------ */

/* Deepest discovered root owning path.  Returns 1 when found, 0 when the
 * path is outside every root, -1 on allocation failure. */
int kt_owning_root(const kt_access_config_t *config, const char *path,
                   kt_root_t *out);

int kt_leaf_allowed(const kt_access_config_t *config, const char *path);

/* 0 when the root is readable; -1 with an AccessRequired-style message. */
int kt_require_root(const char *root, const char *label, char **error);
int kt_require_leaf_root(const kt_access_config_t *config, const char *path,
                         kt_root_t *out, char **error);

/* ------------------------------------------------------------------ */
/* Session state                                                       */
/* ------------------------------------------------------------------ */

/* Borrowed standalone session ID; station actor policy takes precedence. */
const char *kt_session_identity(void);
bool kt_agent_process(void);
char *kt_access_session(void);

/* $KT_ACCESS_STATE_DIR, else $XDG_STATE_HOME/knowledgetrees, else
 * ~/.local/state/knowledgetrees. */
char *kt_access_state_directory(void);

/* The state directory's access.sqlite3, created 0600 (directory 0700). */
char *kt_access_database(void);

/* ------------------------------------------------------------------ */
/* Registry mutation                                                   */
/* ------------------------------------------------------------------ */

/* Register an existing directory.  Returns the chosen registry name (or the
 * existing name for an already-registered path) and sets *created to 1 when
 * a new registration was written and 0 for an existing registration. */
int kt_register_root(const char *root, const char *name,
                     char **registered_name, int *created, char **error);

/* Include an add target in the caller's ownership checks, saving only on commit. */
int kt_register_add_root(kt_access_config_t *config, const char *root,
                         bool save, char **error);

/* Resolve a registry label or absolute path to root + identity label +
 * available aliases. */
int kt_resolve_access_root(const kt_access_config_t *config, const char *value,
                           char **root, char **label, kt_roots_t *available,
                           char **error);

/* Persist a confirmed decision.  decision is "allow", "ask", "deny", or
 * "reset"; scope is "session", "project"/"directory", or "all". */
int kt_apply_access_decision(kt_access_config_t *config, const char *root,
                             const char *label, const kt_roots_t *available,
                             const char *decision, const char *scope,
                             const char *project, bool subdirectories,
                             const char *session, char **error);

/* Narrow or remove access; returns a human-readable effect.  With save=false
 * it validates and edits only the supplied configuration (a preview). */
int kt_apply_revocation(kt_access_config_t *config, const char *root,
                        const char *label, const kt_roots_t *available,
                        const char *scope, const char *cwd, bool save,
                        char **effect, char **error);

/* Apply actor authority (decision NULL means query only, handled by CLI).
 * When root is non-NULL the decision is scoped to that root. */
int kt_actor_apply(kt_access_config_t *config, const char *name,
                   const char *decision, const char *root, char **error);

typedef struct {
    char *name; /* owned; root registry name or project key */
    char *root; /* owned; grant root, or NULL for a registry removal */
} kt_pruned_grant_t;

typedef struct {
    kt_pruned_grant_t *items;
    size_t count;
} kt_pruned_grants_t;

void kt_pruned_grants_free(kt_pruned_grants_t *pruned);

/* Remove approvals whose tree no longer exists.  Prints the reference's
 * stderr notice when anything was removed.  Save failures silently yield an
 * empty result, matching prune_stale_grants(). */
int kt_prune_stale_grants(kt_pruned_grants_t *out, char **error);

#ifdef __cplusplus
}
#endif

#endif /* KT_ACCESS_H */
