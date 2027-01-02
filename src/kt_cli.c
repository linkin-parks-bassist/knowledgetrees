/* kt_cli.c - command-line front end for the C11 kt toolchain.
 *
 * The heavy lifting lives in kt_query.c and kt_mutate.c; this file only parses
 * arguments, selects defaults, wires the stdout/stderr split, and implements
 * the access-administration commands that are built directly on the kt_access
 * primitives.
 *
 * kt_cli_main() returns the process exit status.  It never calls exit(3).
 */

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include "kt_access.h"
#include "kt_json.h"
#include "kt_leaf.h"
#include "kt_mutate.h"
#include "kt_query.h"
#include "kt_sqlite.h"
#include "kt_util.h"

/* ------------------------------------------------------------------ */
/* Globals and identifiers                                             */
/* ------------------------------------------------------------------ */

static int g_pretty;
static int g_lean;

#define KT_MAIN_PROG "kt"

#define KT_ACTOR_NAME_MAX 64

/* ------------------------------------------------------------------ */
/* Small output helpers                                                */
/* ------------------------------------------------------------------ */

/* Write a buffer to a stream with the reference's terminal-friendly trailing
 * newline, then release it.  Empty/NULL buffers are ignored. */
static void flush_buffer(FILE *stream, kt_strbuf *buffer)
{
    if (buffer->data != NULL && buffer->len > 0) {
        fputs(buffer->data, stream);
        if (buffer->data[buffer->len - 1] != '\n')
            fputc('\n', stream);
    }
    kt_strbuf_free(buffer);
}

static void print_text(const char *text)
{
    if (text == NULL || text[0] == '\0')
        return;
    fputs(text, stdout);
    if (text[strlen(text) - 1] != '\n')
        fputc('\n', stdout);
}

/* "kt: <message>" for ValueError-shaped failures (exit 2). */
static int fail_message(const char *format, ...)
{
    va_list arguments;

    fputs("kt: ", stderr);
    va_start(arguments, format);
    vfprintf(stderr, format, arguments);
    va_end(arguments);
    fputc('\n', stderr);
    return 2;
}

/* An AccessRequired message is printed verbatim (exit 3). */
static int fail_access_text(const char *message)
{
    fputs(message != NULL ? message : "kt: access required", stderr);
    fputc('\n', stderr);
    return 3;
}

static int fail_error_owned(char *error, int status)
{
    if (error != NULL && error[0] != '\0') {
        if (strncmp(error, "kt:", 3) == 0)
            fprintf(stderr, "%s\n", error);
        else
            fprintf(stderr, "kt: %s\n", error);
    }
    free(error);
    return status;
}

/* ------------------------------------------------------------------ */
/* Option helpers                                                      */
/* ------------------------------------------------------------------ */

/* Match `name` exactly, `name=value`, or `name value`.  Returns 1 when the
 * option matched and a value is available, 0 when it did not match, and -1
 * when the option matched but its value was missing. */
static int take_value(const char *argument, const char *name, int argc,
                      char **argv, int *index, const char **value)
{
    size_t length = strlen(name);

    if (strncmp(argument, name, length) != 0)
        return 0;
    if (argument[length] == '\0') {
        if (*index + 1 >= argc)
            return -1;
        *index += 1;
        *value = argv[*index];
        return 1;
    }
    if (argument[length] == '=') {
        *value = argument + length + 1;
        return 1;
    }
    return 0;
}

static int parse_int_value(const char *value, int *out)
{
    char *end = NULL;
    long parsed;

    if (value == NULL || value[0] == '\0')
        return -1;
    errno = 0;
    parsed = strtol(value, &end, 10);
    if (errno != 0 || end == value || *end != '\0' || parsed < -2147483647L ||
        parsed > 2147483647L)
        return -1;
    *out = (int)parsed;
    return 0;
}

static int parse_double_value(const char *value, double *out)
{
    char *end = NULL;
    double parsed;

    if (value == NULL || value[0] == '\0')
        return -1;
    errno = 0;
    parsed = strtod(value, &end);
    if (errno != 0 || end == value || *end != '\0')
        return -1;
    *out = parsed;
    return 0;
}

static int parse_size_value(const char *value, size_t *out)
{
    char *end = NULL;
    unsigned long parsed;

    if (value == NULL || value[0] == '\0')
        return -1;
    errno = 0;
    parsed = strtoul(value, &end, 10);
    if (errno != 0 || end == value || *end != '\0')
        return -1;
    *out = (size_t)parsed;
    return 0;
}

/* Collect a value that may be missing: prints the standard error and returns
 * -1 so the caller can return 2. */
static int need_value(const char *argument, const char *name, int argc,
                      char **argv, int *index, const char **value)
{
    int matched = take_value(argument, name, argc, argv, index, value);
    if (matched == -1)
        fail_message("argument %s: expected one argument", name);
    return matched;
}

static int is_help(const char *argument)
{
    return strcmp(argument, "-h") == 0 || strcmp(argument, "--help") == 0;
}

static int contains_help(int argc, char **argv, int start)
{
    int index;
    for (index = start; index < argc; index++) {
        if (strcmp(argv[index], "--") == 0)
            return 0;
        if (is_help(argv[index]))
            return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Lifecycle option parsing (add / rewrite)                            */
/* ------------------------------------------------------------------ */

typedef struct {
    const char *expires_at;
    const char *expires_every;
    int no_expiry;
    kt_tristate verifiable;
    int saw_verifiable;
    int saw_no_verifiable;
} lifecycle_options;

static void lifecycle_init(lifecycle_options *options)
{
    memset(options, 0, sizeof(*options));
    options->verifiable = KT_TRI_UNSET;
}

/* Returns 1 when the argument was a lifecycle option, 0 when it was not, and
 * -1 on a malformed option value (after printing the diagnostic). */
static int lifecycle_consume(const char *argument, int argc, char **argv,
                             int *index, lifecycle_options *options)
{
    const char *value = NULL;
    int matched;

    matched = need_value(argument, "--expires-at", argc, argv, index, &value);
    if (matched != 0)
        return matched == 1 ? (options->expires_at = value, 1) : -1;
    matched = need_value(argument, "--expires-every", argc, argv, index,
                         &value);
    if (matched != 0)
        return matched == 1 ? (options->expires_every = value, 1) : -1;
    if (strcmp(argument, "--no-expiry") == 0) {
        options->no_expiry = 1;
        return 1;
    }
    if (strcmp(argument, "--verifiable") == 0) {
        options->verifiable = KT_TRI_TRUE;
        options->saw_verifiable = 1;
        return 1;
    }
    if (strcmp(argument, "--no-verifiable") == 0) {
        options->verifiable = KT_TRI_FALSE;
        options->saw_no_verifiable = 1;
        return 1;
    }
    return 0;
}

static int lifecycle_validate(const lifecycle_options *options)
{
    if (options->expires_at != NULL && options->expires_every != NULL)
        return fail_message(
            "argument --expires-every: not allowed with argument "
            "--expires-at");
    if (options->expires_at != NULL && options->no_expiry)
        return fail_message(
            "argument --no-expiry: not allowed with argument --expires-at");
    if (options->expires_every != NULL && options->no_expiry)
        return fail_message(
            "argument --no-expiry: not allowed with argument "
            "--expires-every");
    if (options->saw_verifiable && options->saw_no_verifiable)
        return fail_message("argument --no-verifiable: not allowed with "
                            "argument --verifiable");
    return 0;
}

static void lifecycle_fill(const lifecycle_options *options,
                           kt_lifecycle_request *request)
{
    request->expires_at = options->expires_at;
    request->expires_every = options->expires_every;
    request->no_expiry = options->no_expiry;
    request->verifiable = options->verifiable;
}

/* ------------------------------------------------------------------ */
/* Query command wrappers                                              */
/* ------------------------------------------------------------------ */

static void query_options_init(kt_query_options_t *options)
{
    memset(options, 0, sizeof(*options));
    options->pretty = g_pretty;
    options->lean = g_lean;
}

static void report_query_error(int status, char *error)
{
    if (error != NULL && status != KT_QUERY_MISS) {
        if (strncmp(error, "kt:", 3) == 0)
            fprintf(stderr, "%s\n", error);
        else
            fprintf(stderr, "kt: %s\n", error);
    }
    free(error);
}

/* ------------------------------------------------------------------ */
/* Proof callback used by kt_cmd_info                                  */
/* ------------------------------------------------------------------ */

static int info_prove_callback(void *context, const char *scope,
                               kt_strbuf *out, kt_strbuf *err, char **error)
{
    kt_prove_request request;

    (void)context;
    if (error != NULL)
        *error = NULL;
    memset(&request, 0, sizeof(request));
    request.scope = scope != NULL && strcmp(scope, "--local") == 0
                        ? KT_PROVE_LOCAL
                        : KT_PROVE_GLOBAL;
    request.timeout = 30.0;
    return kt_cmd_prove_streams(&request, out, err);
}

/* ------------------------------------------------------------------ */
/* Shortening helper for the bare orientation summary                  */
/* ------------------------------------------------------------------ */

static char *shorten_body(const char *text, size_t width)
{
    kt_strbuf buffer = KT_STRBUF_INIT;
    const char *cursor = text != NULL ? text : "";

    while (*cursor != '\0') {
        if (isspace((unsigned char)*cursor)) {
            int pending = 0;
            while (isspace((unsigned char)*cursor)) {
                pending = 1;
                cursor++;
            }
            if (pending && buffer.len > 0 && *cursor != '\0')
                (void)kt_strbuf_append_char(&buffer, ' ');
            continue;
        }
        if (kt_strbuf_append_char(&buffer, *cursor) != 0) {
            kt_strbuf_free(&buffer);
            return NULL;
        }
        cursor++;
    }
    if (buffer.len > width) {
        size_t cut = width;
        while (cut > 0 && buffer.data[cut] != ' ')
            cut--;
        if (cut == 0) {
            cut = width;
            while (cut && ((unsigned char)buffer.data[cut] & 0xc0) == 0x80)
                cut--;
        }
        buffer.data[cut] = '\0';
        buffer.len = cut;
        while (buffer.len > 0 &&
               buffer.data[buffer.len - 1] == ' ')
            buffer.data[--buffer.len] = '\0';
        if (kt_strbuf_append(&buffer, " \xE2\x80\xA6") != 0) {
            kt_strbuf_free(&buffer);
            return NULL;
        }
    }
    return kt_strbuf_detach(&buffer);
}

/* ------------------------------------------------------------------ */
/* Help text                                                           */
/* ------------------------------------------------------------------ */

static void print_main_help(void)
{
    fputs(
        "usage: kt [-h] [--pretty] [--lean] [--dangerously-skip-permissions --confirm]\n"
        "          {info,init,find,open,dict,rewrite,renew,rm,mv,combine,add,grep,status,audit,roots,register,access,grants,actor,permissions,prove,undo,help}\n"
        "          ...\n"
        "\n"
        "Dependency-free knowledge-tree lookup, frontier maintenance, and proof\n"
        "verification.\n"
        "\n"
        "positional arguments:\n"
        "  {info,init,find,open,dict,rewrite,renew,rm,mv,combine,add,grep,status,audit,roots,register,access,grants,actor,permissions,prove,undo,help}\n"
        "    info               load startup knowledge and normally prove its local scope\n"
        "    init               create and register a neutral local knowledge tree (ask policy)\n"
        "    find               rank keyword matches across project and global roots\n"
        "    open               read a leaf with marked inline expansions; --raw preserves source\n"
        "    dict               print useful final-two leaf-path segments from accessible roots\n"
        "    rewrite            rewrite a leaf body using its read revision\n"
        "    renew              confirm the complete leaf is accurate: records checked_at and re-evaluates its status\n"
        "    rm                 remove a leaf\n"
        "    mv                 move a leaf without overwriting\n"
        "    combine            combine ordered Markdown bodies into one leaf\n"
        "    add                establish a missing current answer in one call\n"
        "    grep               literal or regex text search across permitted roots (not semantic)\n"
        "    status             list non-green leaves with reasons, without running proofs\n"
        "    audit              flag structurally suspect bodies, excluding core kt operating instructions\n"
        "    roots              show root policies without reading their contents\n"
        "    register           register an existing root as private (ask)\n"
        "    access             inspect, approve, deny, or revoke root access\n"
        "    grants             list each root's effective access and why, including roots whose tree is gone\n"
        "    actor              inspect or authorize a named actor across working directories or specific roots\n"
        "    permissions        inspect or persist user permission bypass\n"
        "    prove              check marked proofs: [directory] [tokens] [options]\n"
        "    undo               restore a caller-recorded previous answer body\n"
        "    help               show general or command-specific help\n"
        "\n"
        "options:\n"
        "  -h, --help            show this help message and exit\n"
        "  --pretty              expanded plain-text layout (default: compact plain text)\n"
        "  --lean                show leaf bodies without metadata; a notice leads only non-green leaves\n"
        "  --dangerously-skip-permissions\n"
        "                        persistently bypass ask/deny with explicit --confirm; force-private remains enforced\n"
        "\n"
        "Questions: kt where is vivado; kt how to _ (list a branch). Interface guide:\n"
        "kt open global:how/to/use/kt.md. --root is command-specific, not a global option.\n",
        stdout);
}

typedef struct {
    const char *name;
    const char *usage;
    const char *description;
    const char *options;
} command_help;

static const command_help COMMAND_HELP[] = {
    { "info",
      "usage: kt info [-h] [--no-prove] [--tool-args] [--json]",
      "load startup knowledge and normally prove its local scope",
      "  --no-prove            load startup knowledge without executing leaf proof commands\n"
      "  --tool-args           include compact MCP tool signatures and required keys\n"
      "  --json                wrap the startup text in a JSON object\n" },
    { "init",
      "usage: kt init [-h] [--project] [--json] [orientation]",
      "create and register a neutral local knowledge tree (ask policy)",
      "  orientation           optional literal contents of where/am/i.md (500 words maximum)\n"
      "  --project             also create empty spec and plan leaves\n"
      "  --json                emit machine-readable result\n" },
    { "find",
      "usage: kt find [-h] [--offset N] [--limit LIMIT] [--min-coverage COVERAGE]\n"
      "               [--local | --global | --root ROOT]\n"
      "               [--json] [--browse] [--branch LABEL] terms [terms ...]",
      "rank keyword matches and show context around matching terms",
      "  terms                 words or a quoted question\n"
      "  --local, --global     rank only the local or global tree\n"
      "  --root ROOT           rank one accessible tree by label or absolute path\n"
      "  --offset N            skip N ranked results before limiting (default 0)\n"
      "  --limit LIMIT         maximum results to print (default 3)\n"
      "  --min-coverage N      minimum keyword coverage (default 0.8)\n"
      "  --json                emit summary, offset, found, printed and results\n"
      "  --browse              list every leaf in the selected branches\n"
      "  --branch LABEL        label used in the summary line\n" },
    { "lookup",
      "usage: kt QUESTION [-h] [--limit LIMIT] [--min-coverage COVERAGE]\n"
      "               [--local | --global | --root ROOT]",
      "walk a natural question to its answer (kt how to ..., kt where is ...)",
      "  QUESTION              words after a question word; end with _ to list a branch\n"
      "  --limit LIMIT         maximum ranked results (default 3)\n"
      "  --min-coverage N      minimum keyword coverage (default 0.8)\n"
      "  --local, --global     search only the local or global tree\n"
      "  --root ROOT           search one accessible tree by label or absolute path\n" },
    { "open",
      "usage: kt open [-h] [--raw] [--json] [--refs DEPTH]\n"
      "               [--refs-budget BYTES] path",
      "read a leaf with marked inline expansions; --raw preserves source\n"
      "Use /absolute/root:relative/path.md for an authorized tree outside discovery.\n"
      "A mistyped address may suggest nearby leaves. Retry with the intended address.",
      "  --raw                 read stored source without expanding inline references\n"
      "  --json                return source, rendered answer, revision and inline dependencies\n"
      "  --refs DEPTH          also append whole referenced leaves to DEPTH hops (1-8)\n"
      "  --refs-budget BYTES   stop adding referenced leaves past this many bytes\n" },
    { "dict",
      "usage: kt dict [-h] [--json] [roots ...]",
      "print useful final-two leaf-path segments from accessible roots",
      "  roots                 optional root labels or configured root paths\n"
      "  --roots ROOT          add a root label or path (repeatable)\n"
      "  --json                emit a JSON array of segments\n" },
    { "rewrite",
      "usage: kt rewrite [-h] [--dry-run] [--print-revision] [--json]\n"
      "                  [--expires-at TIME | --expires-every DURATION | --no-expiry]\n"
      "                  [--verifiable | --no-verifiable]\n"
      "                  path hash contents",
      "rewrite a leaf body using its read revision",
      "  path                  existing leaf address, including /absolute/root:relative/path.md\n"
      "  hash                  required SHA-256 revision supplied by the leaf read\n"
      "  contents              complete answer body (500 words maximum); use -- before positional arguments beginning with -\n"
      "  --dry-run             show the resulting diff without writing\n"
      "  --print-revision      return the committed Revision hash, including no-ops\n"
      "  --json                emit machine-readable output\n"
      "  --expires-at TIME     set a review deadline (clears recurring expiry)\n"
      "  --expires-every DURATION\n"
      "                        require review on a recurring schedule (e.g. 14d)\n"
      "  --no-expiry           clear expiry metadata\n"
      "  --verifiable          assert complete proof coverage for concrete facts\n"
      "  --no-verifiable       clear verifiable metadata\n" },
    { "renew",
      "usage: kt renew [-h] [--dry-run] [--json] path hash",
      "confirm the complete leaf is accurate: records checked_at and re-evaluates its status",
      "  path                  existing leaf address\n"
      "  hash                  required SHA-256 revision supplied by the full read\n"
      "  --dry-run             show the resulting diff without writing\n"
      "  --json                emit machine-readable output\n" },
    { "rm",
      "usage: kt rm [-h] --expect EXPECT [--dry-run] [--json] path",
      "remove a leaf",
      "  path                  source leaf address\n"
      "  --expect EXPECT       source SHA-256 from a full leaf read (alias: --revision)\n"
      "  --dry-run             preview the removal\n"
      "  --json                emit machine-readable output\n" },
    { "mv",
      "usage: kt mv [-h] --expect EXPECT [--dry-run] [--json] path destination",
      "move a leaf without overwriting",
      "  path                  source leaf address\n"
      "  destination           destination Markdown leaf address\n"
      "  --expect EXPECT       source SHA-256 from a full leaf read (alias: --revision)\n"
      "  --dry-run             preview the move and inline repairs\n"
      "  --json                emit machine-readable output\n" },
    { "combine",
      "usage: kt combine [-h] -o OUTPUT [--expect EXPECT] [--dry-run] [--json]\n"
      "                  paths [paths ...]",
      "combine ordered Markdown bodies into one leaf",
      "  paths                 source leaf addresses in order\n"
      "  -o, --output OUTPUT   destination Markdown leaf address\n"
      "  --expect EXPECT       destination SHA-256 required when replacing an existing leaf\n"
      "  --dry-run             preview the combined leaf\n"
      "  --json                emit machine-readable output\n" },
    { "add",
      "usage: kt add [-h] [--global | --local | --project | --root ROOT]\n"
      "              [--dry-run] [--unresolved] [--blocker BLOCKER]\n"
      "              [--next-check NEXT_CHECK] [--json]\n"
      "              [--expires-at TIME | --expires-every DURATION | --no-expiry]\n"
      "              [--verifiable | --no-verifiable]\n"
      "              question answer",
      "establish a missing current answer in one call",
      "  question              quoted full question; preserve multi-word components with hyphens\n"
      "  answer                Markdown answer (500 words maximum), or - to read stdin\n"
      "  --global              write under the global root\n"
      "  --local, --project    write under the current directory's .knowledge\n"
      "  --root ROOT           existing knowledge root\n"
      "  --dry-run             preview path and complete leaf without writing\n"
      "  --unresolved          mark the answer unresolved (requires --blocker and --next-check)\n"
      "  --blocker BLOCKER     what prevents the answer (for --unresolved)\n"
      "  --next-check NEXT_CHECK\n"
      "                        next evidence or action to check (for --unresolved)\n"
      "  --expires-at TIME     set a review deadline (clears recurring expiry)\n"
      "  --expires-every DURATION\n"
      "                        require review on a recurring schedule (e.g. 14d)\n"
      "  --no-expiry           clear expiry metadata\n"
      "  --verifiable          assert complete proof coverage for concrete facts\n"
      "  --no-verifiable       clear verifiable metadata\n"
      "  --json                emit machine-readable output\n" },
    { "grep",
      "usage: kt grep [-h] [-E] [-i] [-l] [-C CONTEXT] [--offset N] [--limit LIMIT] [--json]\n"
      "               [--local | --global | --root ROOT] pattern",
      "literal or regex search across permitted roots; matches full lines and displays excerpts",
      "  pattern               text to find; use -- before a pattern beginning with -\n"
      "  --local               search only the current directory's .knowledge\n"
      "  --global              search only the global knowledge root\n"
      "  --root ROOT           search one accessible root label or absolute path\n"
      "  -E, --regex           treat the pattern as a regular expression\n"
      "  -i, --ignore-case     case-insensitive match\n"
      "  -l, --files-with-matches, --files-only\n"
      "                        print only leaf addresses\n"
      "  -C, --context N       lines of context around each match\n"
      "  --limit LIMIT         maximum matches (default 50)\n"
      "  --offset N            skip N matching lines or files before limiting (default 0)\n"
      "  --json                emit found, printed, offset, files_only and matches or files\n" },
    { "status",
      "usage: kt status [-h] [--local | --global | --root ROOT] [--json]",
      "list non-green leaves with reasons, without running proofs",
      "  --local               scan only the current directory's .knowledge\n"
      "  --global              scan only the global knowledge root\n"
      "  --root ROOT           scan one accessible knowledge-root label or directory\n"
      "  --json                emit machine-readable output\n" },
    { "audit",
      "usage: kt audit [-h] [--local | --global | --root ROOT] [--json]",
      "flag stored bodies over 500 whitespace-separated words or with six or more dates, excluding core kt operating instructions",
      "  --local               scan only the current directory's .knowledge\n"
      "  --global              scan only the global knowledge root\n"
      "  --root ROOT           scan one accessible knowledge-root label or directory\n"
      "  --json                emit machine-readable output\n" },
    { "roots",
      "usage: kt roots [-h] [--json]",
      "show root policies without reading their contents",
      "  --json                emit a JSON array of root records\n" },
    { "register",
      "usage: kt register [-h] [--json] name path",
      "register an existing root as private (ask)",
      "  name                  registry name\n"
      "  path                  existing knowledge-root directory\n"
      "  --json                emit name, path, policy and created status\n" },
    { "access",
      "usage: kt access [-h] [--confirm] [--scope {session,project,all}] [--subdirectories]\n"
      "                 root [{allow,deny,ask,force-private,reset,revoke}]",
      "inspect, approve, deny, or revoke root access",
      "  --confirm             required for a user-authorized policy change\n"
      "  root                  root label or absolute root path\n"
      "  decision              revoke narrows access already granted\n"
      "  --scope SCOPE         session or all; project is for unbound human CLI use only\n"
      "  --subdirectories      extend a human CLI approval to descendants\n"
      "  For station identities use kt actor NAME DECISION --root ROOT --confirm\n" },
    { "grants",
      "usage: kt grants [-h] [--json] [root]",
      "list each root's effective access and why, including roots whose tree is gone",
      "  root                  optional root label or absolute path\n"
      "  --json                emit machine-readable output\n" },
    { "actor",
      "usage: kt actor [-h] [--confirm] [--root ROOT]\n"
      "                name [{allow,allow-on-demand,ask,deny,reset}]",
      "inspect or authorize a named actor across working directories or specific roots",
      "  --confirm             required for a user-authorized policy change\n"
      "  name                  trusted launcher identity supplied through KT_ACTOR\n"
      "  decision              authorize, deny, or reset the identity\n"
      "  --root ROOT           scope this identity grant to a specific registered root\n" },
    { "permissions",
      "usage: kt permissions [-h] [--confirm] [--dangerously-skip-permissions | --reset]",
      "inspect or persist user permission bypass",
      "  --confirm             required for a user-authorized policy change\n"
      "  --dangerously-skip-permissions\n"
      "                        persistently bypass ask/deny (force-private remains enforced)\n"
      "  --reset               restore normal kt access policy checks\n" },
    { "prove",
      "usage: kt prove [-h] [-r ROOT | --local | --global] [--timeout SECONDS]\n"
      "                [--no-stamp] [-v] [--json] [directory] [tokens ...]",
      "check marked proofs: [directory] [tokens] [options]",
      "  directory             optional knowledge root to check\n"
      "  tokens                select leaves matching any exact semantic path component\n"
      "  -r, --root ROOT       check an accessible root by label or directory (./NAME for a path)\n"
      "  --local               check only the current-directory .knowledge root\n"
      "  --global              check only the global knowledge root\n"
      "  --timeout SECONDS     maximum seconds for each individual proof (default 30)\n"
      "  --no-stamp            check without writing leaf lifecycle status\n"
      "  -v, --verbose         print selected leaves, proof results, errors, and summary\n"
      "  --json                emit machine-readable output\n" },
    { "undo",
      "usage: kt undo [-h] [--revision HASH] --before FILE [--dry-run] [--json]\n"
      "               address",
      "restore a caller-recorded previous answer body",
      "  address               existing leaf address\n"
      "  --before FILE         previous answer body (use - for stdin); required\n"
      "  --revision HASH       current revision must still match when supplied\n"
      "  --dry-run             show the resulting diff without writing\n"
      "  --json                emit machine-readable output\n" }
};

static const command_help *find_command_help(const char *name)
{
    size_t index;
    for (index = 0; index < sizeof(COMMAND_HELP) / sizeof(COMMAND_HELP[0]);
         index++) {
        if (strcmp(COMMAND_HELP[index].name, name) == 0)
            return &COMMAND_HELP[index];
    }
    return NULL;
}

static int print_command_help(const char *name)
{
    const command_help *help = find_command_help(name);
    if (help == NULL)
        return 0;
    printf("%s\n\n%s\n\noptions:\n%s  -h, --help            show this help message and exit\n",
           help->usage, help->description, help->options);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Query command implementations                                       */
/* ------------------------------------------------------------------ */

static int cmd_find(int argc, char **argv, int start)
{
    kt_query_options_t options;
    kt_strvec terms = KT_STRVEC_INIT;
    kt_strbuf out = KT_STRBUF_INIT;
    char *error = NULL;
    const char *branch = NULL;
    const char *root = NULL;
    int local = 0, global = 0;
    int limit = KT_SEARCH_LIMIT;
    kt_find_page page = {0};
    int json = 0;
    int browse = 0;
    double minimum = KT_SEARCH_COVERAGE;
    int status;
    int index;

    if (contains_help(argc, argv, start))
        return print_command_help("find");
    for (index = start; index < argc; index++) {
        const char *value = NULL;
        int matched;
        const char *argument = argv[index];

        if (strcmp(argument, "--") == 0) {
            for (index++; index < argc; index++)
                if (kt_strvec_push(&terms, argv[index]) != 0)
                    goto out_of_memory;
            break;
        }
        matched = need_value(argument, "--limit", argc, argv, &index, &value);
        if (matched == -1)
            goto fail;
        if (matched == 1) {
            if (parse_int_value(value, &limit) != 0) {
                fail_message("argument --limit: invalid int value: '%s'", value);
                goto fail;
            }
            continue;
        }
        matched = need_value(argument, "--offset", argc, argv, &index, &value);
        if (matched == -1)
            goto fail;
        if (matched == 1) {
            if (parse_int_value(value, &page.offset) != 0) {
                fail_message("argument --offset: invalid int value: '%s'", value);
                goto fail;
            }
            continue;
        }
        matched = need_value(argument, "--min-coverage", argc, argv, &index,
                             &value);
        if (matched == -1)
            goto fail;
        if (matched == 1) {
            if (parse_double_value(value, &minimum) != 0) {
                fail_message("argument --min-coverage: invalid float value: '%s'",
                             value);
                goto fail;
            }
            continue;
        }
        matched = need_value(argument, "--root", argc, argv, &index, &value);
        if (matched == -1)
            goto fail;
        if (matched == 1) {
            root = value;
            continue;
        }
        if (strcmp(argument, "--local") == 0) {
            local = 1;
            continue;
        }
        if (strcmp(argument, "--global") == 0) {
            global = 1;
            continue;
        }
        matched = need_value(argument, "--branch", argc, argv, &index, &value);
        if (matched == -1)
            goto fail;
        if (matched == 1) {
            branch = value;
            continue;
        }
        if (strcmp(argument, "--json") == 0) {
            json = 1;
            continue;
        }
        if (strcmp(argument, "--browse") == 0) {
            browse = 1;
            continue;
        }
        if (argument[0] == '-' && argument[1] != '\0') {
            fail_message("unrecognized arguments: %s", argument);
            goto fail;
        }
        if (kt_strvec_push(&terms, argument) != 0)
            goto out_of_memory;
    }
    query_options_init(&options);
    status = kt_cmd_find(&options, local, global, root, &terms, limit, &page, minimum,
                         branch, browse, json, &out, &error);
    flush_buffer(stdout, &out);
    report_query_error(status, error);
    kt_strvec_free(&terms);
    return status;

out_of_memory:
    fail_message("out of memory");
fail:
    kt_strvec_free(&terms);
    return 2;
}

static int cmd_grep(int argc, char **argv, int start)
{
    kt_query_options_t options;
    kt_strbuf out = KT_STRBUF_INIT;
    char *error = NULL;
    const char *pattern = NULL;
    const char *root = NULL;
    int local = 0, global = 0;
    int regex_mode = 0;
    int ignore_case = 0;
    int files_only = 0;
    int context = 0;
    int limit = 50;
    int offset = 0;
    int json = 0;
    int status;
    int index;

    if (contains_help(argc, argv, start))
        return print_command_help("grep");
    for (index = start; index < argc; index++) {
        const char *value = NULL;
        int matched;
        const char *argument = argv[index];

        if (strcmp(argument, "--") == 0) {
            for (index++; index < argc; index++) {
                if (pattern == NULL)
                    pattern = argv[index];
                else {
                    fail_message("unrecognized arguments: %s", argv[index]);
                    return 2;
                }
            }
            break;
        }
        matched = need_value(argument, "--root", argc, argv, &index, &value);
        if (matched == -1)
            return 2;
        if (matched == 1) {
            root = value;
            continue;
        }
        if (strcmp(argument, "--local") == 0) {
            local = 1;
            continue;
        }
        if (strcmp(argument, "--global") == 0) {
            global = 1;
            continue;
        }
        matched = need_value(argument, "--limit", argc, argv, &index, &value);
        if (matched == -1)
            return 2;
        if (matched == 1) {
            if (parse_int_value(value, &limit) != 0) {
                fail_message("argument --limit: invalid int value: '%s'", value);
                return 2;
            }
            continue;
        }
        matched = need_value(argument, "--offset", argc, argv, &index, &value);
        if (matched == -1)
            return 2;
        if (matched == 1) {
            if (parse_int_value(value, &offset) != 0) {
                fail_message("argument --offset: invalid int value: '%s'", value);
                return 2;
            }
            continue;
        }
        matched = need_value(argument, "--context", argc, argv, &index, &value);
        if (matched == -1)
            return 2;
        if (matched == 0)
            matched = need_value(argument, "-C", argc, argv, &index, &value);
        if (matched == -1)
            return 2;
        if (matched == 1) {
            if (parse_int_value(value, &context) != 0) {
                fail_message("argument --context: invalid int value: '%s'",
                             value);
                return 2;
            }
            continue;
        }
        if (strcmp(argument, "--regex") == 0 ||
            strcmp(argument, "-E") == 0) {
            regex_mode = 1;
            continue;
        }
        if (strcmp(argument, "--ignore-case") == 0 ||
            strcmp(argument, "-i") == 0) {
            ignore_case = 1;
            continue;
        }
        if (strcmp(argument, "--files-with-matches") == 0 ||
            strcmp(argument, "--files-only") == 0 ||
            strcmp(argument, "-l") == 0) {
            files_only = 1;
            continue;
        }
        if (strcmp(argument, "--json") == 0) {
            json = 1;
            continue;
        }
        if (argument[0] == '-' && argument[1] != '\0') {
            fail_message("unrecognized arguments: %s", argument);
            return 2;
        }
        if (pattern == NULL)
            pattern = argument;
        else {
            fail_message("unrecognized arguments: %s", argument);
            return 2;
        }
    }
    if (pattern == NULL) {
        fail_message("the following arguments are required: pattern");
        return 2;
    }
    query_options_init(&options);
    status = kt_cmd_grep(&options, local, global, root, pattern,
                         regex_mode, ignore_case,
                         files_only, context, limit, offset, json, &out, &error);
    flush_buffer(stdout, &out);
    report_query_error(status, error);
    return status;
}

static int cmd_open(int argc, char **argv, int start)
{
    kt_query_options_t options;
    kt_strbuf out = KT_STRBUF_INIT;
    kt_strbuf err = KT_STRBUF_INIT;
    char *error = NULL;
    const char *path = NULL;
    const char *value = NULL;
    int raw = 0;
    int json = 0;
    int refs = 0;
    size_t budget = KT_LEAF_REFS_DEFAULT_BUDGET;
    int status;
    int index;

    if (contains_help(argc, argv, start))
        return print_command_help("open");
    for (index = start; index < argc; index++) {
        const char *argument = argv[index];
        int matched;

        if (strcmp(argument, "--") == 0) {
            for (index++; index < argc; index++) {
                if (path == NULL)
                    path = argv[index];
                else {
                    fail_message("unrecognized arguments: %s", argv[index]);
                    return 2;
                }
            }
            break;
        }
        matched = need_value(argument, "--refs", argc, argv, &index, &value);
        if (matched == -1)
            return 2;
        if (matched == 1) {
            if (parse_int_value(value, &refs) != 0) {
                fail_message("argument --refs: invalid int value: '%s'", value);
                return 2;
            }
            continue;
        }
        matched = need_value(argument, "--refs-budget", argc, argv, &index,
                             &value);
        if (matched == -1)
            return 2;
        if (matched == 1) {
            if (parse_size_value(value, &budget) != 0) {
                fail_message("argument --refs-budget: invalid int value: '%s'",
                             value);
                return 2;
            }
            continue;
        }
        if (strcmp(argument, "--raw") == 0) {
            raw = 1;
            continue;
        }
        if (strcmp(argument, "--json") == 0) {
            json = 1;
            continue;
        }
        if (argument[0] == '-' && argument[1] != '\0') {
            fail_message("unrecognized arguments: %s", argument);
            return 2;
        }
        if (path == NULL)
            path = argument;
        else {
            fail_message("unrecognized arguments: %s", argument);
            return 2;
        }
    }
    if (path == NULL) {
        fail_message("the following arguments are required: path");
        return 2;
    }
    query_options_init(&options);
    status = kt_cmd_open(&options, path, raw, json, refs, budget, &out, &err,
                         &error);
    flush_buffer(stdout, &out);
    flush_buffer(stderr, &err);
    report_query_error(status, error);
    return status;
}

static int cmd_status(int argc, char **argv, int start, int audit)
{
    kt_query_options_t options;
    kt_strbuf out = KT_STRBUF_INIT;
    char *error = NULL;
    const char *root = NULL;
    int local = 0;
    int global = 0;
    int json = 0;
    int status;
    int index;

    if (contains_help(argc, argv, start))
        return print_command_help(audit ? "audit" : "status");
    for (index = start; index < argc; index++) {
        const char *argument = argv[index];
        const char *value = NULL;
        int matched;

        matched = need_value(argument, "--root", argc, argv, &index, &value);
        if (matched == -1)
            return 2;
        if (matched == 1) {
            root = value;
            continue;
        }
        if (strcmp(argument, "--local") == 0) {
            local = 1;
            continue;
        }
        if (strcmp(argument, "--global") == 0) {
            global = 1;
            continue;
        }
        if (strcmp(argument, "--json") == 0) {
            json = 1;
            continue;
        }
        if (argument[0] == '-' && argument[1] != '\0') {
            fail_message("unrecognized arguments: %s", argument);
            return 2;
        }
        fail_message("unrecognized arguments: %s", argument);
        return 2;
    }
    if ((local ? 1 : 0) + (global ? 1 : 0) + (root != NULL ? 1 : 0) > 1) {
        fail_message("select only one of --local, --global, or --root");
        return 2;
    }
    query_options_init(&options);
    status = audit
                 ? kt_cmd_audit(&options, local, global, root, json, &out,
                                &error)
                 : kt_cmd_status(&options, local, global, root, json, &out,
                                 &error);
    flush_buffer(stdout, &out);
    report_query_error(status, error);
    return status;
}

static int cmd_dict(int argc, char **argv, int start)
{
    kt_query_options_t options;
    kt_strvec roots = KT_STRVEC_INIT;
    kt_strbuf out = KT_STRBUF_INIT;
    char *error = NULL;
    int json = 0;
    int status;
    int index;

    if (contains_help(argc, argv, start))
        return print_command_help("dict");
    for (index = start; index < argc; index++) {
        const char *argument = argv[index];
        const char *value = NULL;
        int matched;

        if (strcmp(argument, "--") == 0) {
            for (index++; index < argc; index++)
                if (kt_strvec_push(&roots, argv[index]) != 0)
                    goto out_of_memory;
            break;
        }
        matched = need_value(argument, "--roots", argc, argv, &index, &value);
        if (matched == -1)
            goto fail;
        if (matched == 1) {
            if (kt_strvec_push(&roots, value) != 0)
                goto out_of_memory;
            continue;
        }
        if (strcmp(argument, "--json") == 0) {
            json = 1;
            continue;
        }
        if (argument[0] == '-' && argument[1] != '\0') {
            fail_message("unrecognized arguments: %s", argument);
            goto fail;
        }
        if (kt_strvec_push(&roots, argument) != 0)
            goto out_of_memory;
    }
    query_options_init(&options);
    status = kt_cmd_dict(&options, &roots, &out, &error);
    if (status == KT_QUERY_OK && json) {
        kt_json_t *array = kt_json_array();
        char *text = out.data != NULL ? kt_strdup(out.data) : kt_strdup("");
        char *save = NULL;
        char *token;
        if (array == NULL || text == NULL) {
            kt_json_free(array);
            free(text);
            kt_strbuf_free(&out);
            report_query_error(status, error);
            fail_message("out of memory");
            kt_strvec_free(&roots);
            return 2;
        }
        for (token = strtok_r(text, ",", &save); token != NULL;
             token = strtok_r(NULL, ",", &save)) {
            char *trimmed = kt_str_trim(token);
            if (trimmed != NULL && *trimmed != '\0') {
                kt_json_t *item = kt_json_string(trimmed);
                if (item == NULL || !kt_json_array_push(array, item)) {
                    kt_json_free(item);
                    kt_json_free(array);
                    free(text);
                    kt_strbuf_free(&out);
                    kt_strvec_free(&roots);
                    report_query_error(status, error);
                    fail_message("out of memory");
                    return 2;
                }
            }
        }
        free(text);
        {
            char *rendered = kt_json_stringify(array, false);
            if (rendered != NULL) {
                printf("%s\n", rendered);
                free(rendered);
            }
        }
        kt_json_free(array);
        kt_strbuf_free(&out);
    } else {
        flush_buffer(stdout, &out);
    }
    report_query_error(status, error);
    kt_strvec_free(&roots);
    return status;

out_of_memory:
    fail_message("out of memory");
fail:
    kt_strvec_free(&roots);
    return 2;
}

static int cmd_info(int argc, char **argv, int start)
{
    kt_query_options_t options;
    kt_strbuf out = KT_STRBUF_INIT;
    kt_strbuf err = KT_STRBUF_INIT;
    char *error = NULL;
    int no_prove = 0;
    int tool_args = 0;
    int json = 0;
    int status;
    int index;

    if (contains_help(argc, argv, start))
        return print_command_help("info");
    for (index = start; index < argc; index++) {
        if (strcmp(argv[index], "--no-prove") == 0) {
            no_prove = 1;
            continue;
        }
        if (strcmp(argv[index], "--tool-args") == 0) {
            tool_args = 1;
            continue;
        }
        if (strcmp(argv[index], "--json") == 0) {
            json = 1;
            continue;
        }
        fail_message("unrecognized arguments: %s", argv[index]);
        return 2;
    }
    query_options_init(&options);
    options.prove = info_prove_callback;
    status = kt_cmd_info(&options, no_prove, tool_args, &out, &err, &error);
    if (json && status <= KT_QUERY_MISS) {
        kt_json_t *object = kt_json_object();
        if (object != NULL) {
            kt_json_t *text = kt_json_string_n(
                out.data != NULL ? out.data : "", out.len);
            if (text != NULL && kt_json_object_set(object, "text", text)) {
                char *rendered = kt_json_stringify(object, false);
                if (rendered != NULL) {
                    printf("%s\n", rendered);
                    free(rendered);
                }
            } else {
                kt_json_free(text);
            }
            kt_json_free(object);
        }
        kt_strbuf_free(&out);
    } else {
        flush_buffer(stdout, &out);
    }
    flush_buffer(stderr, &err);
    report_query_error(status, error);
    return status;
}

static int cmd_lookup(int argc, char **argv, int start)
{
    kt_query_options_t options;
    kt_strvec question = KT_STRVEC_INIT;
    kt_strbuf out = KT_STRBUF_INIT;
    kt_strbuf err = KT_STRBUF_INIT;
    char *error = NULL;
    const char *root = NULL;
    int local = 0, global = 0;
    int limit = KT_SEARCH_LIMIT;
    double minimum = KT_SEARCH_COVERAGE;
    int status;
    int index;

    if (contains_help(argc, argv, start))
        return print_command_help("lookup");
    for (index = start; index < argc; index++) {
        const char *argument = argv[index];
        const char *value = NULL;
        int matched;

        if (strcmp(argument, "--") == 0) {
            for (index++; index < argc; index++)
                if (kt_strvec_push(&question, argv[index]) != 0)
                    goto out_of_memory;
            break;
        }
        matched = need_value(argument, "--limit", argc, argv, &index, &value);
        if (matched == -1)
            goto fail;
        if (matched == 1) {
            if (parse_int_value(value, &limit) != 0) {
                fail_message("argument --limit: invalid int value: '%s'", value);
                goto fail;
            }
            continue;
        }
        matched = need_value(argument, "--min-coverage", argc, argv, &index,
                             &value);
        if (matched == -1)
            goto fail;
        if (matched == 1) {
            if (parse_double_value(value, &minimum) != 0) {
                fail_message(
                    "argument --min-coverage: invalid float value: '%s'",
                    value);
                goto fail;
            }
            continue;
        }
        matched = need_value(argument, "--root", argc, argv, &index, &value);
        if (matched == -1)
            goto fail;
        if (matched == 1) {
            root = value;
            continue;
        }
        if (strcmp(argument, "--local") == 0) {
            local = 1;
            continue;
        }
        if (strcmp(argument, "--global") == 0) {
            global = 1;
            continue;
        }
        if (argument[0] == '-' && argument[1] != '\0') {
            fail_message("unrecognized arguments: %s", argument);
            goto fail;
        }
        if (kt_strvec_push(&question, argument) != 0)
            goto out_of_memory;
    }
    query_options_init(&options);
    status = kt_cmd_lookup(&options, local, global, root, &question, limit,
                           minimum, NULL, &out, &err, &error);
    flush_buffer(stdout, &out);
    flush_buffer(stderr, &err);
    report_query_error(status, error);
    kt_strvec_free(&question);
    return status;

out_of_memory:
    fail_message("out of memory");
fail:
    kt_strvec_free(&question);
    return 2;
}

/* ------------------------------------------------------------------ */
/* Mutation command implementations                                    */
/* ------------------------------------------------------------------ */

static int emit_mutation(int result, kt_strbuf *out)
{
    if (result == KT_EXIT_OK)
        flush_buffer(stdout, out);
    else
        flush_buffer(stderr, out);
    return result;
}

static int cmd_add(int argc, char **argv, int start)
{
    kt_add_request request;
    lifecycle_options lifecycle;
    kt_strvec positional = KT_STRVEC_INIT;
    kt_strbuf out = KT_STRBUF_INIT;
    int scope_local = 0;
    int scope_global = 0;
    int scope_root = 0;
    const char *root = NULL;
    int index;
    int result;
    int scope_count;

    if (contains_help(argc, argv, start))
        return print_command_help("add");
    memset(&request, 0, sizeof(request));
    lifecycle_init(&lifecycle);
    for (index = start; index < argc; index++) {
        const char *argument = argv[index];
        const char *value = NULL;
        int matched;

        if (strcmp(argument, "--") == 0) {
            for (index++; index < argc; index++)
                if (kt_strvec_push(&positional, argv[index]) != 0)
                    goto out_of_memory;
            break;
        }
        matched = need_value(argument, "--root", argc, argv, &index, &value);
        if (matched == -1)
            goto fail;
        if (matched == 1) {
            root = value;
            continue;
        }
        matched = need_value(argument, "--blocker", argc, argv, &index, &value);
        if (matched == -1)
            goto fail;
        if (matched == 1) {
            request.blocker = value;
            continue;
        }
        matched = need_value(argument, "--next-check", argc, argv, &index,
                             &value);
        if (matched == -1)
            goto fail;
        if (matched == 1) {
            request.next_check = value;
            continue;
        }
        matched = need_value(argument, "--scope", argc, argv, &index, &value);
        if (matched == -1)
            goto fail;
        if (matched == 1) {
            if (strcmp(value, "local") == 0 ||
                strcmp(value, "project") == 0) {
                scope_local = 1;
            } else if (strcmp(value, "global") == 0) {
                scope_global = 1;
            } else if (strcmp(value, "root") == 0) {
                scope_root = 1;
            } else {
                fail_message("argument --scope: invalid choice: '%s'", value);
                goto fail;
            }
            continue;
        }
        matched = lifecycle_consume(argument, argc, argv, &index, &lifecycle);
        if (matched == -1)
            goto fail;
        if (matched == 1)
            continue;
        if (strcmp(argument, "--global") == 0) {
            scope_global = 1;
            continue;
        }
        if (strcmp(argument, "--local") == 0 ||
            strcmp(argument, "--project") == 0) {
            scope_local = 1;
            continue;
        }
        if (strcmp(argument, "--unresolved") == 0) {
            request.unresolved = 1;
            continue;
        }
        if (strcmp(argument, "--dry-run") == 0) {
            request.dry_run = 1;
            continue;
        }
        if (strcmp(argument, "--json") == 0) {
            request.json = 1;
            continue;
        }
        if (argument[0] == '-' && argument[1] != '\0') {
            fail_message("unrecognized arguments: %s", argument);
            goto fail;
        }
        if (kt_strvec_push(&positional, argument) != 0)
            goto out_of_memory;
    }
    if (positional.len < 2) {
        fail_message("the following arguments are required: question, answer");
        goto fail;
    }
    if (positional.len > 2) {
        fail_message("unrecognized arguments: %s", positional.items[2]);
        goto fail;
    }
    scope_count = (scope_local ? 1 : 0) + (scope_global ? 1 : 0) +
                  (root != NULL ? 1 : 0);
    if (scope_count > 1) {
        fail_message("argument --root: not allowed with --local/--global");
        goto fail;
    }
    if (scope_root && root == NULL) {
        fail_message("argument --scope root: --root is required");
        goto fail;
    }
    result = lifecycle_validate(&lifecycle);
    if (result != 0)
        goto fail;
    request.question = positional.items[0];
    request.answer = positional.items[1];
    if (root != NULL) {
        request.scope = KT_ADD_SCOPE_ROOT;
        request.root = root;
    } else if (scope_global) {
        request.scope = KT_ADD_SCOPE_GLOBAL;
    } else if (scope_local) {
        request.scope = KT_ADD_SCOPE_LOCAL;
    } else {
        request.scope = KT_ADD_SCOPE_DEFAULT;
    }
    lifecycle_fill(&lifecycle, &request.lifecycle);
    result = kt_cmd_add(&request, &out);
    kt_strvec_free(&positional);
    return emit_mutation(result, &out);

out_of_memory:
    fail_message("out of memory");
fail:
    kt_strvec_free(&positional);
    return 2;
}

static int cmd_rewrite(int argc, char **argv, int start)
{
    kt_rewrite_request request;
    lifecycle_options lifecycle;
    kt_strvec positional = KT_STRVEC_INIT;
    kt_strbuf out = KT_STRBUF_INIT;
    const char *revision = NULL;
    int index;
    int result;

    if (contains_help(argc, argv, start))
        return print_command_help("rewrite");
    memset(&request, 0, sizeof(request));
    lifecycle_init(&lifecycle);
    for (index = start; index < argc; index++) {
        const char *argument = argv[index];
        const char *value = NULL;
        int matched;

        if (strcmp(argument, "--") == 0) {
            for (index++; index < argc; index++)
                if (kt_strvec_push(&positional, argv[index]) != 0)
                    goto out_of_memory;
            break;
        }
        matched = need_value(argument, "--revision", argc, argv, &index,
                             &value);
        if (matched == -1)
            goto fail;
        if (matched == 1) {
            revision = value;
            continue;
        }
        matched = lifecycle_consume(argument, argc, argv, &index, &lifecycle);
        if (matched == -1)
            goto fail;
        if (matched == 1)
            continue;
        if (strcmp(argument, "--dry-run") == 0) {
            request.dry_run = 1;
            continue;
        }
        if (strcmp(argument, "--print-revision") == 0) {
            request.print_revision = 1;
            continue;
        }
        if (strcmp(argument, "--json") == 0) {
            request.json = 1;
            continue;
        }
        if (argument[0] == '-' && argument[1] != '\0') {
            fail_message("unrecognized arguments: %s", argument);
            goto fail;
        }
        if (kt_strvec_push(&positional, argument) != 0)
            goto out_of_memory;
    }
    if (revision != NULL) {
        if (positional.len < 2) {
            fail_message(
                "the following arguments are required: path, contents");
            goto fail;
        }
        if (positional.len > 2) {
            fail_message("unrecognized arguments: %s", positional.items[2]);
            goto fail;
        }
        request.path = positional.items[0];
        request.hash = revision;
        request.contents = positional.items[1];
    } else {
        if (positional.len < 3) {
            fail_message(
                "the following arguments are required: path, hash, contents");
            goto fail;
        }
        if (positional.len > 3) {
            fail_message("unrecognized arguments: %s", positional.items[3]);
            goto fail;
        }
        request.path = positional.items[0];
        request.hash = positional.items[1];
        request.contents = positional.items[2];
    }
    result = lifecycle_validate(&lifecycle);
    if (result != 0)
        goto fail;
    lifecycle_fill(&lifecycle, &request.lifecycle);
    result = kt_cmd_rewrite(&request, &out);
    kt_strvec_free(&positional);
    return emit_mutation(result, &out);

out_of_memory:
    fail_message("out of memory");
fail:
    kt_strvec_free(&positional);
    return 2;
}

static int cmd_renew(int argc, char **argv, int start)
{
    kt_renew_request request;
    kt_strvec positional = KT_STRVEC_INIT;
    kt_strbuf out = KT_STRBUF_INIT;
    const char *revision = NULL;
    int index;
    int result;

    if (contains_help(argc, argv, start))
        return print_command_help("renew");
    memset(&request, 0, sizeof(request));
    for (index = start; index < argc; index++) {
        const char *argument = argv[index];
        const char *value = NULL;
        int matched;

        if (strcmp(argument, "--") == 0) {
            for (index++; index < argc; index++)
                if (kt_strvec_push(&positional, argv[index]) != 0)
                    goto out_of_memory;
            break;
        }
        matched = need_value(argument, "--revision", argc, argv, &index,
                             &value);
        if (matched == -1)
            goto fail;
        if (matched == 1) {
            revision = value;
            continue;
        }
        if (strcmp(argument, "--dry-run") == 0) {
            request.dry_run = 1;
            continue;
        }
        if (strcmp(argument, "--json") == 0) {
            request.json = 1;
            continue;
        }
        if (argument[0] == '-' && argument[1] != '\0') {
            fail_message("unrecognized arguments: %s", argument);
            goto fail;
        }
        if (kt_strvec_push(&positional, argument) != 0)
            goto out_of_memory;
    }
    if (revision != NULL) {
        if (positional.len != 1) {
            fail_message("the following arguments are required: path");
            goto fail;
        }
        request.path = positional.items[0];
        request.hash = revision;
    } else {
        if (positional.len != 2) {
            fail_message("the following arguments are required: path, hash");
            goto fail;
        }
        request.path = positional.items[0];
        request.hash = positional.items[1];
    }
    result = kt_cmd_renew(&request, &out);
    kt_strvec_free(&positional);
    return emit_mutation(result, &out);

out_of_memory:
    fail_message("out of memory");
fail:
    kt_strvec_free(&positional);
    return 2;
}

static int cmd_rm(int argc, char **argv, int start)
{
    kt_rm_request request;
    kt_strvec positional = KT_STRVEC_INIT;
    kt_strbuf out = KT_STRBUF_INIT;
    const char *expect = NULL;
    int index;
    int result;

    if (contains_help(argc, argv, start))
        return print_command_help("rm");
    memset(&request, 0, sizeof(request));
    for (index = start; index < argc; index++) {
        const char *argument = argv[index];
        const char *value = NULL;
        int matched;

        if (strcmp(argument, "--") == 0) {
            for (index++; index < argc; index++)
                if (kt_strvec_push(&positional, argv[index]) != 0)
                    goto out_of_memory;
            break;
        }
        matched = need_value(argument, "--expect", argc, argv, &index, &value);
        if (matched == -1)
            goto fail;
        if (matched == 0)
            matched = need_value(argument, "--revision", argc, argv, &index,
                                 &value);
        if (matched == -1)
            goto fail;
        if (matched == 1) {
            expect = value;
            continue;
        }
        if (strcmp(argument, "--dry-run") == 0) {
            request.dry_run = 1;
            continue;
        }
        if (strcmp(argument, "--json") == 0) {
            request.json = 1;
            continue;
        }
        if (argument[0] == '-' && argument[1] != '\0') {
            fail_message("unrecognized arguments: %s", argument);
            goto fail;
        }
        if (kt_strvec_push(&positional, argument) != 0)
            goto out_of_memory;
    }
    if (positional.len != 1) {
        fail_message("the following arguments are required: path");
        goto fail;
    }
    if (expect == NULL) {
        fail_message("the following arguments are required: --expect");
        goto fail;
    }
    request.path = positional.items[0];
    request.expect = expect;
    result = kt_cmd_rm(&request, &out);
    kt_strvec_free(&positional);
    return emit_mutation(result, &out);

out_of_memory:
    fail_message("out of memory");
fail:
    kt_strvec_free(&positional);
    return 2;
}

static int cmd_mv(int argc, char **argv, int start)
{
    kt_mv_request request;
    kt_strvec positional = KT_STRVEC_INIT;
    kt_strbuf out = KT_STRBUF_INIT;
    const char *expect = NULL;
    int index;
    int result;

    if (contains_help(argc, argv, start))
        return print_command_help("mv");
    memset(&request, 0, sizeof(request));
    for (index = start; index < argc; index++) {
        const char *argument = argv[index];
        const char *value = NULL;
        int matched;

        if (strcmp(argument, "--") == 0) {
            for (index++; index < argc; index++)
                if (kt_strvec_push(&positional, argv[index]) != 0)
                    goto out_of_memory;
            break;
        }
        matched = need_value(argument, "--expect", argc, argv, &index, &value);
        if (matched == -1)
            goto fail;
        if (matched == 0)
            matched = need_value(argument, "--revision", argc, argv, &index,
                                 &value);
        if (matched == -1)
            goto fail;
        if (matched == 1) {
            expect = value;
            continue;
        }
        if (strcmp(argument, "--dry-run") == 0) {
            request.dry_run = 1;
            continue;
        }
        if (strcmp(argument, "--json") == 0) {
            request.json = 1;
            continue;
        }
        if (argument[0] == '-' && argument[1] != '\0') {
            fail_message("unrecognized arguments: %s", argument);
            goto fail;
        }
        if (kt_strvec_push(&positional, argument) != 0)
            goto out_of_memory;
    }
    if (positional.len != 2) {
        fail_message(
            "the following arguments are required: path, destination");
        goto fail;
    }
    if (expect == NULL) {
        fail_message("the following arguments are required: --expect");
        goto fail;
    }
    request.path = positional.items[0];
    request.destination = positional.items[1];
    request.expect = expect;
    result = kt_cmd_mv(&request, &out);
    kt_strvec_free(&positional);
    return emit_mutation(result, &out);

out_of_memory:
    fail_message("out of memory");
fail:
    kt_strvec_free(&positional);
    return 2;
}

static int cmd_combine(int argc, char **argv, int start)
{
    kt_combine_request request;
    kt_strvec sources = KT_STRVEC_INIT;
    kt_strbuf out = KT_STRBUF_INIT;
    const char *output = NULL;
    const char *expect = NULL;
    char *owned_output = NULL;
    int index;
    int result;

    if (contains_help(argc, argv, start))
        return print_command_help("combine");
    memset(&request, 0, sizeof(request));
    for (index = start; index < argc; index++) {
        const char *argument = argv[index];
        const char *value = NULL;
        int matched;

        if (strcmp(argument, "--") == 0) {
            for (index++; index < argc; index++)
                if (kt_strvec_push(&sources, argv[index]) != 0)
                    goto out_of_memory;
            break;
        }
        matched = need_value(argument, "--output", argc, argv, &index, &value);
        if (matched == -1)
            goto fail;
        if (matched == 0)
            matched = need_value(argument, "-o", argc, argv, &index, &value);
        if (matched == -1)
            goto fail;
        if (matched == 1) {
            output = value;
            continue;
        }
        matched = need_value(argument, "--expect", argc, argv, &index, &value);
        if (matched == -1)
            goto fail;
        if (matched == 1) {
            expect = value;
            continue;
        }
        if (strcmp(argument, "--dry-run") == 0) {
            request.dry_run = 1;
            continue;
        }
        if (strcmp(argument, "--json") == 0) {
            request.json = 1;
            continue;
        }
        if (argument[0] == '-' && argument[1] != '\0') {
            fail_message("unrecognized arguments: %s", argument);
            goto fail;
        }
        if (kt_strvec_push(&sources, argument) != 0)
            goto out_of_memory;
    }
    if (output == NULL && sources.len >= 2) {
        /* Also accept the destination as the final positional argument. */
        owned_output = kt_strdup(sources.items[sources.len - 1]);
        if (owned_output == NULL) {
            fail_message("out of memory");
            goto fail;
        }
        free(sources.items[sources.len - 1]);
        sources.items[sources.len - 1] = NULL;
        sources.len -= 1;
        output = owned_output;
    }
    if (output == NULL) {
        fail_message("the following arguments are required: -o/--output");
        goto fail;
    }
    if (sources.len == 0) {
        fail_message("the following arguments are required: paths");
        goto fail;
    }
    request.sources = (const char *const *)sources.items;
    request.source_count = sources.len;
    request.output = output;
    request.expect = expect;
    result = kt_cmd_combine(&request, &out);
    kt_strvec_free(&sources);
    free(owned_output);
    return emit_mutation(result, &out);

out_of_memory:
    fail_message("out of memory");
fail:
    kt_strvec_free(&sources);
    free(owned_output);
    return 2;
}

static int read_stdin_all(kt_strbuf *buffer)
{
    char chunk[4096];

    for (;;) {
        size_t n = fread(chunk, 1, sizeof(chunk), stdin);
        if (n > 0) {
            if (kt_strbuf_append_len(buffer, chunk, n) != 0)
                return -1;
        }
        if (n < sizeof(chunk)) {
            if (ferror(stdin))
                return -1;
            if (feof(stdin))
                return 0;
        }
    }
}

static int cmd_undo(int argc, char **argv, int start)
{
    kt_undo_request request;
    kt_strvec positional = KT_STRVEC_INIT;
    kt_strbuf out = KT_STRBUF_INIT;
    kt_strbuf before = KT_STRBUF_INIT;
    const char *revision = NULL;
    const char *before_path = NULL;
    int have_before = 0;
    int index;
    int result;

    if (contains_help(argc, argv, start))
        return print_command_help("undo");
    memset(&request, 0, sizeof(request));
    for (index = start; index < argc; index++) {
        const char *argument = argv[index];
        const char *value = NULL;
        int matched;

        if (strcmp(argument, "--") == 0) {
            for (index++; index < argc; index++)
                if (kt_strvec_push(&positional, argv[index]) != 0)
                    goto out_of_memory;
            break;
        }
        matched = need_value(argument, "--revision", argc, argv, &index,
                             &value);
        if (matched == -1)
            goto fail;
        if (matched == 1) {
            revision = value;
            continue;
        }
        matched = need_value(argument, "--before", argc, argv, &index, &value);
        if (matched == -1)
            goto fail;
        if (matched == 1) {
            before_path = value;
            continue;
        }
        if (strcmp(argument, "--dry-run") == 0) {
            request.dry_run = 1;
            continue;
        }
        if (strcmp(argument, "--json") == 0) {
            request.json = 1;
            continue;
        }
        if (argument[0] == '-' && argument[1] != '\0') {
            fail_message("unrecognized arguments: %s", argument);
            goto fail;
        }
        if (kt_strvec_push(&positional, argument) != 0)
            goto out_of_memory;
    }
    if (positional.len != 1) {
        fail_message("the following arguments are required: address");
        goto fail;
    }
    if (before_path != NULL) {
        if (strcmp(before_path, "-") == 0) {
            if (read_stdin_all(&before) != 0) {
                fail_message("cannot read stdin");
                goto fail;
            }
        } else {
            size_t length = 0;
            char *data = kt_read_file(before_path, &length);
            if (data == NULL) {
                fail_message("cannot read %s", before_path);
                goto fail;
            }
            if (kt_strbuf_append_len(&before, data, length) != 0) {
                free(data);
                fail_message("out of memory");
                goto fail;
            }
            free(data);
        }
        have_before = 1;
    }
    request.path = positional.items[0];
    request.hash = revision;
    request.before = have_before ? (before.data ? before.data : "") : NULL;
    result = kt_cmd_undo(&request, &out);
    kt_strvec_free(&positional);
    kt_strbuf_free(&before);
    return emit_mutation(result, &out);

out_of_memory:
    fail_message("out of memory");
fail:
    kt_strvec_free(&positional);
    kt_strbuf_free(&before);
    return 2;
}

static int cmd_init(int argc, char **argv, int start)
{
    kt_init_request request;
    kt_strbuf out = KT_STRBUF_INIT;
    const char *orientation = NULL;
    int index;
    int result;

    if (contains_help(argc, argv, start))
        return print_command_help("init");
    memset(&request, 0, sizeof(request));
    for (index = start; index < argc; index++) {
        const char *argument = argv[index];

        if (strcmp(argument, "--") == 0) {
            for (index++; index < argc; index++) {
                if (orientation == NULL)
                    orientation = argv[index];
                else {
                    fail_message("unrecognized arguments: %s", argv[index]);
                    return 2;
                }
            }
            break;
        }
        if (strcmp(argument, "--project") == 0) {
            request.project = 1;
            continue;
        }
        if (strcmp(argument, "--json") == 0) {
            request.json = 1;
            continue;
        }
        if (argument[0] == '-' && argument[1] != '\0') {
            fail_message("unrecognized arguments: %s", argument);
            return 2;
        }
        if (orientation == NULL)
            orientation = argument;
        else {
            fail_message("unrecognized arguments: %s", argument);
            return 2;
        }
    }
    request.orientation = orientation;
    result = kt_cmd_init(&request, &out);
    return emit_mutation(result, &out);
}

/* ------------------------------------------------------------------ */
/* Prove                                                               */
/* ------------------------------------------------------------------ */

static int cmd_prove(int argc, char **argv, int start)
{
    kt_prove_request request;
    kt_strvec tokens = KT_STRVEC_INIT;
    kt_strbuf out = KT_STRBUF_INIT;
    kt_strbuf err = KT_STRBUF_INIT;
    kt_strvec positionals = KT_STRVEC_INIT;
    const char *explicit_root = NULL;
    int local = 0;
    int global = 0;
    int verbose = 0;
    int json = 0;
    int no_stamp = 0;
    double timeout = 30.0;
    int index;
    int result;

    if (contains_help(argc, argv, start))
        return print_command_help("prove");
    memset(&request, 0, sizeof(request));
    for (index = start; index < argc; index++) {
        const char *argument = argv[index];
        const char *value = NULL;
        int matched;

        if (strcmp(argument, "--") == 0) {
            for (index++; index < argc; index++)
                if (kt_strvec_push(&positionals, argv[index]) != 0)
                    goto out_of_memory;
            break;
        }
        matched = need_value(argument, "-r", argc, argv, &index, &value);
        if (matched == -1)
            goto fail;
        if (matched == 0)
            matched = need_value(argument, "--root", argc, argv, &index,
                                 &value);
        if (matched == -1)
            goto fail;
        if (matched == 1) {
            explicit_root = value;
            continue;
        }
        matched = need_value(argument, "--timeout", argc, argv, &index,
                             &value);
        if (matched == -1)
            goto fail;
        if (matched == 1) {
            if (parse_double_value(value, &timeout) != 0 || !isfinite(timeout) || timeout <= 0.0) {
                fail_message("argument --timeout: timeout must be positive and finite");
                goto fail;
            }
            continue;
        }
        if (strcmp(argument, "--local") == 0) {
            local = 1;
            continue;
        }
        if (strcmp(argument, "--global") == 0) {
            global = 1;
            continue;
        }
        if (strcmp(argument, "--no-stamp") == 0) {
            no_stamp = 1;
            continue;
        }
        if (strcmp(argument, "--verbose") == 0 ||
            strcmp(argument, "-v") == 0) {
            verbose = 1;
            continue;
        }
        if (strcmp(argument, "--json") == 0) {
            json = 1;
            continue;
        }
        if (argument[0] == '-' && argument[1] != '\0') {
            fail_message("unrecognized arguments: %s", argument);
            goto fail;
        }
        if (kt_strvec_push(&positionals, argument) != 0)
            goto out_of_memory;
    }
    if ((local ? 1 : 0) + (global ? 1 : 0) +
            (explicit_root != NULL ? 1 : 0) > 1) {
        fail_message("select only one of --local, --global, or --root");
        goto fail;
    }
    /* A positional proof directory selects a root unless another selector was
     * given.  This mirrors prove()'s pre-argparse handling. */
    if (positionals.len > 0 && positionals.items[0][0] != '-' &&
        kt_path_is_dir(positionals.items[0])) {
        char *selected;
        if (local || global || explicit_root != NULL) {
            fail_message("a positional proof directory cannot be combined "
                         "with a root selector");
            goto fail;
        }
        selected = kt_resolve_path(positionals.items[0], NULL);
        if (selected == NULL) {
            fail_message("out of memory");
            goto fail;
        }
        {
            char *name = kt_path_basename(selected);
            char *child = kt_path_join(selected, ".knowledge");
            if (name != NULL && strcmp(name, ".knowledge") != 0 &&
                child != NULL && kt_path_is_dir(child)) {
                free(selected);
                selected = kt_resolve_path(child, NULL);
            }
            free(name);
            free(child);
        }
        if (selected == NULL) {
            fail_message("out of memory");
            goto fail;
        }
        request.scope = KT_PROVE_ROOT;
        request.root = selected;
        /* request.root owns the string until we are done; keep it in a slot
         * we can free explicitly. */
        {
            size_t skip;
            for (skip = 1; skip < positionals.len; skip++) {
                if (kt_strvec_push(&tokens, positionals.items[skip]) != 0) {
                    free(selected);
                    goto out_of_memory;
                }
            }
        }
        request.tokens = (const char *const *)tokens.items;
        request.token_count = tokens.len;
        request.timeout = timeout;
        request.no_stamp = no_stamp;
        request.verbose = verbose;
        request.json = json;
        result = kt_cmd_prove_streams(&request, &out, &err);
        free(selected);
        flush_buffer(stdout, &out);
        flush_buffer(stderr, &err);
        kt_strvec_free(&tokens);
        kt_strvec_free(&positionals);
        return result;
    }
    if (local) {
        request.scope = KT_PROVE_LOCAL;
    } else if (global) {
        request.scope = KT_PROVE_GLOBAL;
    } else if (explicit_root != NULL) {
        request.scope = KT_PROVE_ROOT;
        request.root = explicit_root;
    } else {
        request.scope = KT_PROVE_ALL;
    }
    {
        size_t token_index;
        for (token_index = 0; token_index < positionals.len; token_index++) {
            if (kt_strvec_push(&tokens, positionals.items[token_index]) != 0)
                goto out_of_memory;
        }
    }
    request.tokens = (const char *const *)tokens.items;
    request.token_count = tokens.len;
    request.timeout = timeout;
    request.no_stamp = no_stamp;
    request.verbose = verbose;
    request.json = json;
    result = kt_cmd_prove_streams(&request, &out, &err);
    flush_buffer(stdout, &out);
    flush_buffer(stderr, &err);
    kt_strvec_free(&tokens);
    kt_strvec_free(&positionals);
    return result;

out_of_memory:
    fail_message("out of memory");
fail:
    kt_strvec_free(&tokens);
    kt_strvec_free(&positionals);
    return 2;
}

/* ------------------------------------------------------------------ */
/* Roots, dict, grants and access administration                       */
/* ------------------------------------------------------------------ */

static const char *root_policy_text(kt_access_t policy)
{
    return kt_access_policy_name(policy);
}

static int load_config(kt_access_config_t *config, char **error)
{
    return kt_access_config_load(config, error);
}

static int orientation_summary(const kt_access_view_t *view, int pretty)
{
    size_t index;
    char *entry = NULL;
    char *text = NULL;
    char *body = NULL;
    kt_leaf_parts parts;
    int printed = 0;

    for (index = 0; index < view->root_count; index++) {
        if (view->decisions[index].policy != KT_ACCESS_ALLOW)
            continue;
        entry = kt_path_join(view->roots[index].path, "where/am/i.md");
        if (entry != NULL && kt_path_is_file(entry))
            break;
        free(entry);
        entry = NULL;
    }
    if (entry == NULL)
        return 0;
    text = kt_read_file(entry, NULL);
    free(entry);
    if (text == NULL)
        return 0;
    kt_leaf_parts_init(&parts);
    if (kt_leaf_parts_parse(text, &parts, NULL) == KT_LEAF_OK) {
        body = shorten_body(parts.body, pretty ? 600u : 240u);
        if (body != NULL && body[0] != '\0') {
            if (pretty) {
                fputs("\nOrientation\n", stdout);
                print_text(body);
            } else {
                printf("orientation=%s\n", body);
            }
            printed = 1;
        }
        free(body);
    }
    kt_leaf_parts_free(&parts);
    free(text);
    return printed;
}

static int cmd_roots(int argc, char **argv, int start, int no_command)
{
    kt_access_view_t view;
    kt_json_t *array = NULL;
    char *error = NULL;
    int json = 0;
    int index;

    if (contains_help(argc, argv, start))
        return print_command_help("roots");
    for (index = start; index < argc; index++) {
        if (strcmp(argv[index], "--json") == 0) {
            json = 1;
            continue;
        }
        fail_message("unrecognized arguments: %s", argv[index]);
        return 2;
    }
    if (kt_access_view_load(NULL, &view, &error) != 0)
        return fail_error_owned(error, 2);
    if (json)
        array = kt_json_array();
    {
        size_t root_index;
        for (root_index = 0; root_index < view.root_count; root_index++) {
            kt_access_t policy = view.decisions[root_index].policy;
            const char *label = view.roots[root_index].label;
            const char *root = view.roots[root_index].path;

            if (policy == KT_ACCESS_FORCE_PRIVATE)
                continue;
            if (json) {
                kt_json_t *item = kt_json_object();
                if (item != NULL &&
                    kt_json_object_set(item, "label", kt_json_string(label)) &&
                    kt_json_object_set(
                        item, "policy",
                        kt_json_string(root_policy_text(policy))) &&
                    kt_json_object_set(item, "path",
                                       policy == KT_ACCESS_ALLOW
                                           ? kt_json_string(root)
                                           : kt_json_null())) {
                    if (!kt_json_array_push(array, item))
                        kt_json_free(item);
                } else {
                    kt_json_free(item);
                }
                continue;
            }
            if (g_pretty) {
                printf("[%s] %-7s  %s\n", root_policy_text(policy), label,
                       policy == KT_ACCESS_ALLOW ? root : "(restricted)");
            } else {
                printf("%s\t%s\t%s\n", label, root_policy_text(policy),
                       policy == KT_ACCESS_ALLOW ? root : "(restricted)");
            }
        }
    }
    if (json) {
        if (array != NULL) {
            char *rendered = kt_json_stringify(array, false);
            if (rendered != NULL) {
                printf("%s\n", rendered);
                free(rendered);
            }
            kt_json_free(array);
        }
    } else if (no_command) {
        (void)orientation_summary(&view, g_pretty);
        if (g_pretty) {
            fputs("\nkt find leaves                     ranked keyword lookup\n"
                  "kt where is vivado                 exact answer or nearby matches\n"
                  "kt how to _                        list a question branch\n"
                  "kt find \"how to add knowledge leaves\"\n"
                  "kt open global:how/to/add/knowledge/leaves.md\n"
                  "kt prove [directory] [tokens] [--no-stamp]\n"
                  "kt add \"how to do the thing\" \"The answer.\"\n",
                  stdout);
        } else {
            fputs("commands: info | init | find | grep | QUESTION | open | dict "
                  "| add | rewrite | renew | status | audit | rm | mv | "
                  "combine | prove | roots | grants | register | access | "
                  "actor | permissions; --help; --pretty\n",
                  stdout);
        }
    }
    kt_access_view_free(&view);
    return 0;
}

static int cmd_grants(int argc, char **argv, int start)
{
    kt_access_config_t config;
    kt_roots_t targets = { NULL, 0 };
    char *error = NULL;
    char *cwd = getcwd(NULL, 0);
    const char *root_arg = NULL;
    int json = 0;
    int index;

    if (contains_help(argc, argv, start))
        return print_command_help("grants");
    for (index = start; index < argc; index++) {
        if (strcmp(argv[index], "--json") == 0) {
            json = 1;
            continue;
        }
        if (root_arg != NULL) {
            fail_message("unrecognized arguments: %s", argv[index]);
            free(cwd);
            return 2;
        }
        root_arg = argv[index];
    }
    if (load_config(&config, &error) != 0) {
        free(cwd);
        return fail_error_owned(error, 2);
    }
    if (cwd == NULL)
        cwd = kt_resolve_path(".", NULL);
    if (root_arg != NULL) {
        char *root = NULL;
        char *label = NULL;
        kt_roots_t available = { NULL, 0 };
        if (kt_resolve_access_root(&config, root_arg, &root, &label,
                                   &available, &error) != 0) {
            kt_access_config_free(&config);
            free(cwd);
            return fail_error_owned(error, 2);
        }
        kt_roots_free(&available);
        {
            char *identity = kt_root_identity(root, cwd);
            free(label);
            label = identity;
        }
        if (root != NULL) {
            targets.items = calloc(1, sizeof(*targets.items));
            if (targets.items == NULL) {
                free(root);
                free(label);
                kt_access_config_free(&config);
                free(cwd);
                fail_message("out of memory");
                return 2;
            }
            targets.items[0].label = label;
            targets.items[0].path = root;
            targets.count = 1;
        } else {
            free(label);
        }
    } else {
        targets = kt_discovered_roots(&config, cwd);
    }
    {
        kt_json_t *array = json ? kt_json_array() : NULL;
        for (index = 0; index < (int)targets.count; index++) {
            const char *label = targets.items[index].label;
            const char *root = targets.items[index].path;
            kt_access_decision_t decision;
            kt_strbuf detail = KT_STRBUF_INIT;
            const char *policy;

            memset(&decision, 0, sizeof(decision));
            if (kt_resolve_root_access_full(root, label, cwd, &config, NULL,
                                            &decision) != 0)
                continue;
            if (decision.policy == KT_ACCESS_FORCE_PRIVATE) {
                if (root_arg != NULL && !json)
                    fputs("force-private\n", stdout);
                kt_access_decision_free(&decision);
                continue;
            }
            policy = root_policy_text(decision.policy);
            if (decision.source != NULL)
                (void)kt_strbuf_append(&detail, decision.source);
            if (decision.project != NULL &&
                strcmp(decision.project, cwd) != 0)
                (void)kt_strbuf_appendf(&detail, " (granted for %s)",
                                        decision.project);
            if (kt_path_definitely_missing(root))
                (void)kt_strbuf_append(
                    &detail,
                    "; TREE MISSING (kt access ROOT revoke --scope all --confirm "
                    "removes its registration)");
            if (json && array != NULL) {
                kt_json_t *item = kt_json_object();
                if (item != NULL &&
                    kt_json_object_set(item, "label",
                                       kt_json_string(label)) &&
                    kt_json_object_set(item, "policy",
                                       kt_json_string(policy)) &&
                    kt_json_object_set(item, "detail",
                                       kt_json_string(detail.data != NULL
                                                          ? detail.data
                                                          : "")) &&
                    kt_json_object_set(
                        item, "path",
                        decision.policy == KT_ACCESS_ALLOW
                            ? kt_json_string(root)
                            : kt_json_null())) {
                    if (!kt_json_array_push(array, item))
                        kt_json_free(item);
                } else {
                    kt_json_free(item);
                }
            } else if (!json) {
                printf("%s\t%s\t%s\t%s\n", label, policy,
                       detail.data != NULL ? detail.data : "",
                       decision.policy == KT_ACCESS_ALLOW ? root
                                                          : "(restricted)");
            }
            kt_strbuf_free(&detail);
            kt_access_decision_free(&decision);
        }
        if (json && array != NULL) {
            char *rendered = kt_json_stringify(array, false);
            if (rendered != NULL) {
                printf("%s\n", rendered);
                free(rendered);
            }
            kt_json_free(array);
        }
    }
    kt_roots_free(&targets);
    kt_access_config_free(&config);
    free(cwd);
    return 0;
}

static int valid_decision_name(const char *decision)
{
    static const char *const values[] = {
        "allow", "deny", "ask", "force-private", "reset", "revoke"
    };
    size_t index;
    for (index = 0; index < sizeof(values) / sizeof(values[0]); index++) {
        if (strcmp(decision, values[index]) == 0)
            return 1;
    }
    return 0;
}

static int cmd_access(int argc, char **argv, int start)
{
    kt_access_config_t config;
    kt_roots_t available = { NULL, 0 };
    char *error = NULL;
    char *root = NULL;
    char *label_value = NULL;
    char *cwd = getcwd(NULL, 0);
    const char *root_arg = NULL;
    const char *decision_arg = NULL;
    const char *scope = kt_session_identity() && !getenv("KT_ACTOR") ? "session" : "project";
    char *session = NULL;
    int subdirectories = 0;
    int confirmed = 0;
    int index;
    kt_access_t current = KT_ACCESS_ASK;

    if (contains_help(argc, argv, start))
        return print_command_help("access");
    for (index = start; index < argc; index++) {
        if (strcmp(argv[index], "--confirm") == 0) {
            confirmed = 1;
            continue;
        }
        const char *argument = argv[index];
        const char *value = NULL;
        int matched;

        matched = need_value(argument, "--scope", argc, argv, &index, &value);
        if (matched == -1) {
            free(cwd);
            return 2;
        }
        if (matched == 1) {
            if (strcmp(value, "session") != 0 &&
                strcmp(value, "project") != 0 &&
                strcmp(value, "all") != 0) {
                fail_message("argument --scope: invalid choice: '%s'", value);
                free(cwd);
                return 2;
            }
            scope = value;
            continue;
        }
        if (strcmp(argument, "--subdirectories") == 0) {
            subdirectories = 1;
            continue;
        }
        if (argument[0] == '-' && argument[1] != '\0') {
            fail_message("unrecognized arguments: %s", argument);
            free(cwd);
            return 2;
        }
        if (root_arg == NULL)
            root_arg = argument;
        else if (decision_arg == NULL)
            decision_arg = argument;
        else {
            fail_message("unrecognized arguments: %s", argument);
            free(cwd);
            return 2;
        }
    }
    if (root_arg == NULL) {
        fail_message("the following arguments are required: root");
        free(cwd);
        return 2;
    }
    if (decision_arg != NULL && !valid_decision_name(decision_arg)) {
        fail_message("argument decision: invalid choice: '%s'", decision_arg);
        free(cwd);
        return 2;
    }
    if (load_config(&config, &error) != 0) {
        free(cwd);
        return fail_error_owned(error, 2);
    }
    if (cwd == NULL)
        cwd = kt_resolve_path(".", NULL);
    if (kt_resolve_access_root(&config, root_arg, &root, &label_value,
                               &available, &error) != 0) {
        kt_access_config_free(&config);
        free(cwd);
        return fail_error_owned(error, 2);
    }
    if (kt_resolve_root_access(root, label_value, cwd, &config, NULL,
                               &current) != 0) {
        kt_roots_free(&available);
        kt_access_config_free(&config);
        free(root);
        free(label_value);
        free(cwd);
        fail_message("out of memory");
        return 2;
    }
    free(label_value);
    label_value = kt_root_identity(root, cwd);
    if (decision_arg == NULL) {
        if (current == KT_ACCESS_FORCE_PRIVATE) {
            fputs("force-private\n", stdout);
        } else {
            char *configuration = kt_access_config_path();
            printf("%s: %s\nConfiguration: %s\n",
                   label_value != NULL ? label_value : root,
                   root_policy_text(current),
                   configuration != NULL ? configuration : "");
            free(configuration);
        }
        kt_roots_free(&available);
        kt_access_config_free(&config);
        free(root);
        free(label_value);
        free(cwd);
        return 0;
    }
    if (strcmp(decision_arg, "force-private") == 0)
        scope = "all";
    if (kt_agent_process() && strcmp(scope, "all") != 0 &&
        (getenv("KT_ACTOR") || strcmp(scope, "project") == 0)) {
        kt_roots_free(&available);
        kt_access_config_free(&config);
        free(root);
        free(label_value);
        free(cwd);
        return fail_access_text("kt: use the launcher identity with knowledgetrees.access_request or kt actor NAME DECISION --root ROOT --confirm");
    }
    session = kt_access_session();
    if (strcmp(decision_arg, "revoke") == 0 &&
        strcmp(scope, "session") == 0) {
        free(session);
        kt_roots_free(&available);
        kt_access_config_free(&config);
        free(root);
        free(label_value);
        free(cwd);
        return fail_message(
            "revoke applies to --scope project (this directory) or all");
    }
    if (strcmp(scope, "session") == 0 &&
        (session == NULL || session[0] == '\0')) {
        free(session);
        kt_roots_free(&available);
        kt_access_config_free(&config);
        free(root);
        free(label_value);
        free(cwd);
        return fail_message(
            "session scope requires KT_SESSION_ID (or "
            "CODEX_THREAD_ID/OPENCODE_SESSION_ID); use the same identifier "
            "in the agent environment");
    }
    if (!confirmed) {
        free(session);
        kt_roots_free(&available);
        kt_access_config_free(&config);
        free(root);
        free(label_value);
        free(cwd);
        return fail_access_text(
            "kt: access changes require --confirm; no grant was saved");
    }
    if (subdirectories && strcmp(scope, "project") != 0) {
        free(session);
        kt_roots_free(&available);
        kt_access_config_free(&config);
        free(root);
        free(label_value);
        free(cwd);
        return fail_message(
            "--subdirectories applies only to persistent project approvals");
    }
    if (strcmp(scope, "session") == 0) {
        printf("Root: %s\nSession: %s\n",
               current == KT_ACCESS_FORCE_PRIVATE ? "(force-private)" : root, session);
    } else if (strcmp(scope, "all") == 0) {
        printf("Root: %s\nScope: %s (root-wide)\n",
               current == KT_ACCESS_FORCE_PRIVATE ? "(force-private)" : root,
               scope);
    } else {
        printf("Root: %s\nScope: %s (%s%s)\n",
               current == KT_ACCESS_FORCE_PRIVATE ? "(force-private)" : root,
               scope, cwd, subdirectories ? " and descendants)" : ")");
    }
    fputs("Retrieved knowledge may be sent to the agent's configured model "
          "provider. This policy controls kt, not direct filesystem reads.\n",
          stdout);
    if (strcmp(decision_arg, "revoke") == 0) {
        char *effect = NULL;
        int result = kt_apply_revocation(&config, root, label_value, &available,
                                         scope, cwd, 1, &effect, &error);
        if (result != 0) {
            free(effect);
            free(session);
            kt_roots_free(&available);
            kt_access_config_free(&config);
            free(root);
            free(label_value);
            free(cwd);
            return fail_error_owned(error, 2);
        }
        if (effect != NULL) {
            print_text(effect);
            free(effect);
        }
    } else {
        if (kt_apply_access_decision(&config, root, label_value, &available,
                                     decision_arg, scope, cwd, subdirectories,
                                     session, &error) != 0) {
            free(session);
            kt_roots_free(&available);
            kt_access_config_free(&config);
            free(root);
            free(label_value);
            free(cwd);
            return fail_error_owned(error, 2);
        }
    }
    free(session);
    kt_roots_free(&available);
    kt_access_config_free(&config);
    free(root);
    free(label_value);
    free(cwd);
    return 0;
}

static int actor_name_valid(const char *name)
{
    size_t length;
    size_t index;

    if (name == NULL)
        return 0;
    length = strlen(name);
    if (length == 0 || length > KT_ACTOR_NAME_MAX)
        return 0;
    if (!(name[0] >= 'a' && name[0] <= 'z'))
        return 0;
    for (index = 1; index < length; index++) {
        char character = name[index];
        if (!((character >= 'a' && character <= 'z') ||
              (character >= '0' && character <= '9') || character == '.' ||
              character == '_' || character == '-'))
            return 0;
    }
    return 1;
}

static const char *actor_policy_name(kt_access_t access,
                                     kt_search_mode_t search)
{
    if (access == KT_ACCESS_ALLOW && search == KT_SEARCH_ON_DEMAND)
        return "allow-on-demand";
    return kt_access_policy_name(access);
}

static int compare_actor_roots(const void *left, const void *right)
{
    const kt_actor_root_t *const *a = left;
    const kt_actor_root_t *const *b = right;
    return strcmp((*a)->path, (*b)->path);
}

static int cmd_actor(int argc, char **argv, int start)
{
    kt_access_config_t config;
    char *error = NULL;
    const char *name = NULL;
    const char *decision = NULL;
    const char *root_arg = NULL;
    int confirmed = 0;
    int index;

    if (contains_help(argc, argv, start))
        return print_command_help("actor");
    for (index = start; index < argc; index++) {
        if (strcmp(argv[index], "--confirm") == 0) {
            confirmed = 1;
            continue;
        }
        const char *argument = argv[index];
        const char *value = NULL;
        int matched;

        matched = need_value(argument, "--root", argc, argv, &index, &value);
        if (matched == -1)
            return 2;
        if (matched == 1) {
            root_arg = value;
            continue;
        }
        if (argument[0] == '-' && argument[1] != '\0') {
            fail_message("unrecognized arguments: %s", argument);
            return 2;
        }
        if (name == NULL)
            name = argument;
        else if (decision == NULL)
            decision = argument;
        else {
            fail_message("unrecognized arguments: %s", argument);
            return 2;
        }
    }
    if (name == NULL) {
        fail_message("the following arguments are required: name");
        return 2;
    }
    if (!actor_name_valid(name))
        return fail_message("invalid knowledge actor identity");
    if (decision != NULL && strcmp(decision, "allow") != 0 &&
        strcmp(decision, "allow-on-demand") != 0 &&
        strcmp(decision, "ask") != 0 && strcmp(decision, "deny") != 0 &&
        strcmp(decision, "reset") != 0) {
        fail_message("argument decision: invalid choice: '%s'", decision);
        return 2;
    }
    if (load_config(&config, &error) != 0)
        return fail_error_owned(error, 2);
    if (decision == NULL) {
        const kt_actor_t *actor =
            kt_access_config_find_actor(&config, name);
        if (actor == NULL) {
            printf("%s\tno grant\n", name);
        } else if (actor->simple) {
            printf("%s\t%s\n", name,
                   actor_policy_name(actor->simple_access,
                                     actor->simple_search));
        } else {
            const kt_actor_root_t **sorted = NULL;
            printf("%s\tdefault=%s\n", name,
                   actor->has_default
                       ? actor_policy_name(actor->default_access,
                                           actor->default_search)
                       : "none");
            if (actor->root_count > 0) {
                size_t root_index;
                sorted = calloc(actor->root_count, sizeof(*sorted));
                if (sorted == NULL) {
                    kt_access_config_free(&config);
                    return fail_message("out of memory");
                }
                for (root_index = 0; root_index < actor->root_count;
                     root_index++)
                    sorted[root_index] = &actor->roots[root_index];
                qsort(sorted, actor->root_count, sizeof(*sorted),
                      compare_actor_roots);
                for (root_index = 0; root_index < actor->root_count;
                     root_index++) {
                    printf("  %s\t%s\n", sorted[root_index]->path,
                           actor_policy_name(sorted[root_index]->access,
                                             sorted[root_index]->search));
                }
                free(sorted);
            }
        }
        kt_access_config_free(&config);
        return 0;
    }
    if (!confirmed) {
        kt_access_config_free(&config);
        return fail_access_text(
            "actor access changes require --confirm");
    }
    if (root_arg != NULL) {
        char *resolved = NULL;
        char *label = NULL;
        kt_roots_t available = { NULL, 0 };
        if (kt_resolve_access_root(&config, root_arg, &resolved, &label,
                                   &available, &error) != 0) {
            kt_access_config_free(&config);
            return fail_error_owned(error, 2);
        }
        printf("Actor '%s' on root %s (%s): %s. Root deny and force-private "
               "remain enforced.\n",
               name, label != NULL ? label : resolved, resolved, decision);
        kt_roots_free(&available);
        free(resolved);
        free(label);
    } else {
        printf("Actor '%s': %s for every knowledge root, independent of "
               "working directory. Root deny and force-private remain "
               "enforced.\n",
               name, decision);
    }
    if (kt_actor_apply(&config, name, decision, root_arg, &error) != 0) {
        kt_access_config_free(&config);
        return fail_error_owned(error, 2);
    }
    kt_access_config_free(&config);
    return 0;
}

static int cmd_permissions(int argc, char **argv, int start)
{
    kt_access_config_t config;
    char *error = NULL;
    int skip = 0;
    int reset = 0;
    int confirmed = 0;
    int index;

    if (contains_help(argc, argv, start))
        return print_command_help("permissions");
    for (index = start; index < argc; index++) {
        if (strcmp(argv[index], "--confirm") == 0) {
            confirmed = 1;
            continue;
        }
        if (strcmp(argv[index], "--dangerously-skip-permissions") == 0) {
            skip = 1;
            continue;
        }
        if (strcmp(argv[index], "--reset") == 0) {
            reset = 1;
            continue;
        }
        fail_message("unrecognized arguments: %s", argv[index]);
        return 2;
    }
    if (skip && reset)
        return fail_message("argument --reset: not allowed with argument "
                            "--dangerously-skip-permissions");
    if (load_config(&config, &error) != 0)
        return fail_error_owned(error, 2);
    if (!skip && !reset) {
        printf("dangerously_skip_permissions=%s\n",
               config.dangerously_skip_permissions ? "true" : "false");
        kt_access_config_free(&config);
        return 0;
    }
    if (!confirmed) {
        kt_access_config_free(&config);
        return fail_access_text(
            "kt: permission changes require --confirm; no setting was saved");
    }
    /* The global form may precede a command emitting JSON on stdout. */
    if (skip) {
        fputs("Permanently bypass kt ask/deny policies; force-private "
              "remains enforced.\n",
              stderr);
    } else {
        fputs("Restore normal kt access policy checks.\n", stderr);
    }
    if (kt_access_config_set_bypass(&config, skip ? true : false, &error) !=
        0) {
        kt_access_config_free(&config);
        return fail_error_owned(error, 2);
    }
    kt_access_config_free(&config);
    return 0;
}

static int cmd_register(int argc, char **argv, int start)
{
    kt_strvec positional = KT_STRVEC_INIT;
    char *error = NULL;
    char *registered = NULL;
    int json = 0;
    int created = 0;
    int index;
    int result = 0;

    if (contains_help(argc, argv, start))
        return print_command_help("register");
    for (index = start; index < argc; index++) {
        if (strcmp(argv[index], "--") == 0) {
            for (index++; index < argc; index++)
                if (kt_strvec_push(&positional, argv[index]) != 0)
                    goto out_of_memory;
            break;
        }
        if (strcmp(argv[index], "--json") == 0) {
            json = 1;
            continue;
        }
        if (argv[index][0] == '-' && argv[index][1] != '\0') {
            fail_message("unrecognized arguments: %s", argv[index]);
            kt_strvec_free(&positional);
            return 2;
        }
        if (kt_strvec_push(&positional, argv[index]) != 0)
            goto out_of_memory;
    }
    if (positional.len != 2) {
        fail_message("the following arguments are required: name, path");
        kt_strvec_free(&positional);
        return 2;
    }
    if (kt_register_root(positional.items[1], positional.items[0], &registered,
                         &created, &error) != 0) {
        kt_strvec_free(&positional);
        return fail_error_owned(error, 2);
    }
    /* `created` is reported only by --json; silent success remains unchanged. */
    if (json) {
        char *resolved = kt_resolve_path(positional.items[1], NULL);
        kt_json_t *object = kt_json_object();
        int ok = object != NULL && resolved != NULL;
        kt_json_t *node = NULL;

        if (ok) {
            node = kt_json_string(registered != NULL ? registered
                                                     : positional.items[0]);
            if (node == NULL || !kt_json_object_set(object, "name", node)) {
                kt_json_free(node);
                ok = 0;
            }
        }
        if (ok) {
            node = kt_json_string(resolved);
            if (node == NULL || !kt_json_object_set(object, "path", node)) {
                kt_json_free(node);
                ok = 0;
            }
        }
        if (ok) {
            node = kt_json_string("ask");
            if (node == NULL || !kt_json_object_set(object, "policy", node)) {
                kt_json_free(node);
                ok = 0;
            }
        }
        if (ok) {
            node = kt_json_bool(created != 0);
            if (node == NULL || !kt_json_object_set(object, "created", node)) {
                kt_json_free(node);
                ok = 0;
            }
        }
        if (!ok) {
            kt_json_free(object);
            free(resolved);
            free(registered);
            kt_strvec_free(&positional);
            return fail_message("out of memory");
        }
        {
            char *rendered = kt_json_stringify(object, false);
            if (rendered != NULL) {
                printf("%s\n", rendered);
                free(rendered);
            } else {
                result = fail_message("out of memory");
            }
        }
        kt_json_free(object);
        free(resolved);
    }
    free(registered);
    kt_strvec_free(&positional);
    return result;

out_of_memory:
    kt_strvec_free(&positional);
    return fail_message("out of memory");
}

/* ------------------------------------------------------------------ */
/* Bare-topic fallback and dispatch                                    */
/* ------------------------------------------------------------------ */

/* difflib.SequenceMatcher-style similarity (2 * matches / total length),
 * approximated with a longest-common-subsequence ratio. Used to suggest a
 * command for a single mistyped word, matching the Python reference. */
static double word_similarity(const char *left, const char *right)
{
    size_t left_length = strlen(left);
    size_t right_length = strlen(right);
    size_t width = right_length + 1;
    size_t *previous;
    size_t *current;
    size_t row;
    size_t column;
    size_t longest;

    if (left_length == 0 && right_length == 0)
        return 1.0;
    if (left_length == 0 || right_length == 0)
        return 0.0;
    previous = calloc(width, sizeof(*previous));
    current = calloc(width, sizeof(*current));
    if (previous == NULL || current == NULL) {
        free(previous);
        free(current);
        return 0.0;
    }
    for (row = 1; row <= left_length; row++) {
        for (column = 1; column <= right_length; column++) {
            if (tolower((unsigned char)left[row - 1]) ==
                tolower((unsigned char)right[column - 1]))
                current[column] = previous[column - 1] + 1;
            else
                current[column] = previous[column] > current[column - 1]
                                      ? previous[column]
                                      : current[column - 1];
        }
        {
            size_t *swap = previous;
            previous = current;
            current = swap;
            memset(current, 0, width * sizeof(*current));
        }
    }
    longest = previous[right_length];
    free(previous);
    free(current);
    return (2.0 * (double)longest) / (double)(left_length + right_length);
}

/* Print a "Did you mean ..." hint for a single unknown word, mirroring
 * difflib.get_close_matches(word, sorted(COMMAND_NAMES), n=2) at the default
 * 0.6 cutoff. */
static void print_command_suggestion(const char *word)
{
    static const char *const names[] = {
        "access", "actor", "add", "audit", "combine", "dict", "find",
        "grants", "grep", "help", "info", "init", "mv", "open", "permissions",
        "prove", "register", "renew", "rewrite", "rm", "roots", "status",
        "undo"
    };
    const size_t name_count = sizeof(names) / sizeof(names[0]);
    struct { const char *name; double score; } matches[2];
    size_t match_count = 0;
    size_t index;

    for (index = 0; index < name_count; index++) {
        double score = word_similarity(word, names[index]);
        size_t position;
        if (score < 0.6)
            continue;
        if (match_count == 2 && score <= matches[1].score)
            continue;
        if (match_count < 2)
            match_count++;
        position = match_count - 1;
        while (position > 0 && matches[position - 1].score < score) {
            matches[position] = matches[position - 1];
            position--;
        }
        matches[position].name = names[index];
        matches[position].score = score;
    }
    if (match_count == 0)
        return;
    fputs(" Did you mean ", stderr);
    for (index = 0; index < match_count; index++) {
        fprintf(stderr, "%s'%s'", index == 0 ? "" : " or ", matches[index].name);
    }
    fputs("?", stderr);
}

static int cmd_help(int argc, char **argv, int start)
{
    const char *target;
    const command_help *help;

    if (start >= argc || is_help(argv[start])) {
        print_main_help();
        return 0;
    }
    target = argv[start];
    if (argc > start + 1) {
        return fail_message("unrecognized arguments: %s", argv[start + 1]);
    }
    if (strcmp(target, "help") == 0) {
        print_main_help();
        return 0;
    }
    if (strcmp(target, "read") == 0)
        target = "open";
    else if (strcmp(target, "question") == 0 || strcmp(target, "ask") == 0)
        target = "lookup";
    help = find_command_help(target);
    if (help != NULL)
        return print_command_help(help->name);
    fputs("kt: unknown command: ", stderr);
    fputs(target, stderr);
    print_command_suggestion(target);
    fputc('\n', stderr);
    return 2;
}

static int is_question_start(const char *word)
{
    static const char *const starts[] = {
        "how", "where", "when", "what", "why", "who", "which", "does", "is"
    };
    size_t index;
    for (index = 0; index < sizeof(starts) / sizeof(starts[0]); index++) {
        if (strcasecmp(word, starts[index]) == 0)
            return 1;
    }
    return 0;
}

/* Lowercase copy of the first whitespace-delimited word in `argument`. */
static char *first_word(const char *argument)
{
    size_t length = 0;
    char *word;

    while (argument[length] != '\0' &&
           !isspace((unsigned char)argument[length]))
        length++;
    word = kt_strndup(argument, length);
    if (word != NULL)
        kt_str_tolower(word);
    return word;
}

static int dispatch(int argc, char **argv)
{
    const char *command;
    char *word;
    int first_fallback;

    if (argc <= 1)
        return cmd_roots(argc, argv, 1, 1);
    command = argv[1];
    if (is_help(command)) {
        print_main_help();
        return 0;
    }
    if (strcmp(command, "help") == 0)
        return cmd_help(argc, argv, 2);
    word = first_word(command);
    if (word == NULL)
        return fail_message("out of memory");
    first_fallback = is_question_start(word);
    free(word);
    if (first_fallback)
        return cmd_lookup(argc, argv, 1);
    if (strcmp(command, "prove") == 0)
        return cmd_prove(argc, argv, 2);
    if (strcmp(command, "info") == 0)
        return cmd_info(argc, argv, 2);
    if (strcmp(command, "init") == 0)
        return cmd_init(argc, argv, 2);
    if (strcmp(command, "find") == 0)
        return cmd_find(argc, argv, 2);
    if (strcmp(command, "open") == 0 || strcmp(command, "read") == 0)
        return cmd_open(argc, argv, 2);
    if (strcmp(command, "dict") == 0)
        return cmd_dict(argc, argv, 2);
    if (strcmp(command, "rewrite") == 0)
        return cmd_rewrite(argc, argv, 2);
    if (strcmp(command, "renew") == 0)
        return cmd_renew(argc, argv, 2);
    if (strcmp(command, "rm") == 0)
        return cmd_rm(argc, argv, 2);
    if (strcmp(command, "mv") == 0)
        return cmd_mv(argc, argv, 2);
    if (strcmp(command, "combine") == 0)
        return cmd_combine(argc, argv, 2);
    if (strcmp(command, "add") == 0)
        return cmd_add(argc, argv, 2);
    if (strcmp(command, "grep") == 0)
        return cmd_grep(argc, argv, 2);
    if (strcmp(command, "status") == 0)
        return cmd_status(argc, argv, 2, 0);
    if (strcmp(command, "audit") == 0)
        return cmd_status(argc, argv, 2, 1);
    if (strcmp(command, "roots") == 0)
        return cmd_roots(argc, argv, 2, 0);
    if (strcmp(command, "register") == 0)
        return cmd_register(argc, argv, 2);
    if (strcmp(command, "access") == 0)
        return cmd_access(argc, argv, 2);
    if (strcmp(command, "grants") == 0)
        return cmd_grants(argc, argv, 2);
    if (strcmp(command, "actor") == 0)
        return cmd_actor(argc, argv, 2);
    if (strcmp(command, "permissions") == 0)
        return cmd_permissions(argc, argv, 2);
    if (strcmp(command, "undo") == 0)
        return cmd_undo(argc, argv, 2);
    if (strcmp(command, "lookup") == 0 || strcmp(command, "question") == 0 ||
        strcmp(command, "ask") == 0)
        return cmd_lookup(argc, argv, 2);
    /* Not a command: a bare multi-word topic becomes a keyword search. */
    if (command[0] != '-' && !is_question_start(command)) {
        int has_option = 0;
        int index;
        for (index = 1; index < argc; index++) {
            if (argv[index][0] == '-' && argv[index][1] != '\0') {
                has_option = 1;
                break;
            }
        }
        if (argc > 2 && !has_option) {
            fprintf(stderr,
                    "kt: '%s' is not a command or question; searching it as "
                    "words (kt find)\n",
                    command);
            {
                kt_strvec terms = KT_STRVEC_INIT;
                kt_query_options_t options;
                kt_strbuf out = KT_STRBUF_INIT;
                char *error = NULL;
                int status;
                for (index = 1; index < argc; index++)
                    if (kt_strvec_push(&terms, argv[index]) != 0)
                        break;
                query_options_init(&options);
                status = kt_cmd_find(&options, 0, 0, NULL, &terms, KT_SEARCH_LIMIT,
                                     NULL, KT_SEARCH_COVERAGE,
                                     NULL, 0, 0, &out, &error);
                flush_buffer(stdout, &out);
                report_query_error(status, error);
                kt_strvec_free(&terms);
                return status;
            }
        }
        fprintf(stderr,
                "kt: '%s' is not a command or question word.", command);
        print_command_suggestion(command);
        fprintf(stderr,
                " Search words with `kt find %s`, or ask `kt how to ...`.\n",
                command);
        return 2;
    }
    return fail_message("the following arguments are required: command");
}

/* ------------------------------------------------------------------ */
/* Entry point                                                         */
/* ------------------------------------------------------------------ */

int kt_cli_main(int argc, char **argv);

static int run_command(int argc, char **argv)
{
    char **arguments = NULL;
    char **grown;
    int count = 0;
    int boundary;
    int index;
    int skip_permissions = 0;
    int confirm_bypass = 0;
    char *command = NULL;
    int result;

    g_pretty = 0;
    g_lean = 0;
    if (argc <= 0)
        return 0;
    arguments = calloc((size_t)(argc > 1 ? argc - 1 : 1), sizeof(*arguments));
    if (arguments == NULL)
        return fail_message("out of memory");
    for (index = 1; index < argc; index++)
        arguments[count++] = argv[index];
    boundary = count;
    for (index = 0; index < count; index++) {
        if (strcmp(arguments[index], "--") == 0) {
            boundary = index;
            break;
        }
    }
    {
        int write = 0;
        const char *positional = NULL;
        for (index = 0; index < count; index++) {
            const char *argument = arguments[index];
            if (index < boundary) {
                if (strcmp(argument, "--pretty") == 0) {
                    g_pretty = 1;
                    continue;
                }
                if (strcmp(argument, "--lean") == 0) {
                    g_lean = 1;
                    continue;
                }
                if (strcmp(argument, "--dangerously-skip-permissions") == 0) {
                    /* `kt permissions --dangerously-skip-permissions` is the
                     * subcommand's own flag; only the global form (before the
                     * command) is consumed here. */
                    if (positional != NULL) {
                        arguments[write++] = arguments[index];
                        continue;
                    }
                    skip_permissions = 1;
                    /* Do not consume another command's policy confirmation. */
                    if (index + 1 < boundary &&
                        strcmp(arguments[index + 1], "--confirm") == 0) {
                        confirm_bypass = 1;
                        index++;
                    }
                    continue;
                }
                if (argument[0] != '-' && positional == NULL)
                    positional = argument;
            }
            arguments[write++] = arguments[index];
        }
        count = write;
    }
    /* Stale approval pruning runs for every invocation except help. */
    if (!(count > 0 && is_help(arguments[0]))) {
        kt_pruned_grants_t pruned;
        char *error = NULL;
        memset(&pruned, 0, sizeof(pruned));
        if (kt_prune_stale_grants(&pruned, &error) != 0) {
            /* A broken access file is reported by the command that needs it. */
            free(error);
        }
        kt_pruned_grants_free(&pruned);
    }
    if (count > 0)
        command = arguments[0];
    if (skip_permissions && (command == NULL ||
                             strcmp(command, "permissions") != 0)) {
        char *permission_args[3];
        permission_args[0] = (char *)KT_MAIN_PROG;
        permission_args[1] = (char *)"--dangerously-skip-permissions";
        permission_args[2] = (char *)"--confirm";
        result = cmd_permissions(2 + confirm_bypass, permission_args, 1);
        if (result != 0) {
            free(arguments);
            return result;
        }
        if (command == NULL) {
            free(arguments);
            return 0;
        }
    }
    /* argv[0] is restored so the per-command loops can start at index 1. */
    grown = realloc(arguments, ((size_t)count + 1) * sizeof(*arguments));
    if (grown == NULL) {
        free(arguments);
        return fail_message("out of memory");
    }
    arguments = grown;
    memmove(arguments + 1, arguments, (size_t)count * sizeof(*arguments));
    arguments[0] = (char *)KT_MAIN_PROG;
    count += 1;
    result = dispatch(count, arguments);
    free(arguments);
    return result;
}

int kt_cli_main(int argc, char **argv)
{
    kt_roots_t memo = { NULL, 0 };
    kt_root_memo_begin(&memo);
    int result = run_command(argc, argv);
    kt_root_memo_end();
    return result;
}
