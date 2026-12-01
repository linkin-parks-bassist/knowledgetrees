/* kt_util.c - shared utilities for the kt toolchain. */
#include "kt_util.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

/* ------------------------------------------------------------------ */
/* Dynamic string buffer                                               */
/* ------------------------------------------------------------------ */

int kt_strbuf_init(kt_strbuf *b)
{
    if (b == NULL)
        return -1;
    if (b->data != NULL)
        return 0;
    b->data = malloc(32);
    if (b->data == NULL) {
        b->cap = 0;
        b->len = 0;
        return -1;
    }
    b->data[0] = '\0';
    b->cap = 32;
    b->len = 0;
    return 0;
}

void kt_strbuf_free(kt_strbuf *b)
{
    if (b == NULL)
        return;
    free(b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

/* Ensure room for len + extra + 1 bytes. */
static int strbuf_reserve(kt_strbuf *b, size_t extra)
{
    if (kt_strbuf_init(b) != 0)
        return -1;
    if (extra > SIZE_MAX - b->len - 1)
        return -1;
    size_t need = b->len + extra + 1;
    if (need <= b->cap)
        return 0;
    size_t cap = b->cap;
    while (cap < need) {
        if (cap > SIZE_MAX / 2) {
            cap = need;
            break;
        }
        cap *= 2;
    }
    char *grown = realloc(b->data, cap);
    if (grown == NULL)
        return -1;
    b->data = grown;
    b->cap = cap;
    return 0;
}

int kt_strbuf_append_len(kt_strbuf *b, const char *s, size_t n)
{
    if (b == NULL)
        return -1;
    if (s == NULL)
        n = 0;
    if (strbuf_reserve(b, n) != 0)
        return -1;
    if (n > 0)
        memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
    return 0;
}

int kt_strbuf_append(kt_strbuf *b, const char *s)
{
    return kt_strbuf_append_len(b, s, s ? strlen(s) : 0);
}

int kt_strbuf_append_char(kt_strbuf *b, char c)
{
    return kt_strbuf_append_len(b, &c, 1);
}

int kt_strbuf_appendf(kt_strbuf *b, const char *fmt, ...)
{
    va_list ap;
    va_list copy;
    int needed;

    if (b == NULL || fmt == NULL)
        return -1;
    va_start(ap, fmt);
    va_copy(copy, ap);
    needed = vsnprintf(NULL, 0, fmt, copy);
    va_end(copy);
    if (needed < 0) {
        va_end(ap);
        return -1;
    }
    if (strbuf_reserve(b, (size_t)needed) != 0) {
        va_end(ap);
        return -1;
    }
    vsnprintf(b->data + b->len, (size_t)needed + 1, fmt, ap);
    va_end(ap);
    b->len += (size_t)needed;
    return 0;
}

void kt_strbuf_clear(kt_strbuf *b)
{
    if (b == NULL)
        return;
    b->len = 0;
    if (b->data != NULL)
        b->data[0] = '\0';
}

char *kt_strbuf_detach(kt_strbuf *b)
{
    char *out;

    if (b == NULL)
        return kt_strdup("");
    if (b->data == NULL) {
        b->len = 0;
        b->cap = 0;
        return kt_strdup("");
    }
    out = b->data;
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
    return out;
}

/* ------------------------------------------------------------------ */
/* Strings                                                             */
/* ------------------------------------------------------------------ */

char *kt_strdup(const char *s)
{
    if (s == NULL)
        s = "";
    size_t n = strlen(s);
    char *out = malloc(n + 1);
    if (out == NULL)
        return NULL;
    memcpy(out, s, n + 1);
    return out;
}

char *kt_strndup(const char *s, size_t n)
{
    if (s == NULL)
        s = "";
    size_t len = 0;
    while (len < n && s[len] != '\0')
        len++;
    char *out = malloc(len + 1);
    if (out == NULL)
        return NULL;
    memcpy(out, s, len);
    out[len] = '\0';
    return out;
}

int kt_str_starts_with(const char *s, const char *prefix)
{
    if (s == NULL)
        s = "";
    if (prefix == NULL || *prefix == '\0')
        return 1;
    size_t n = strlen(prefix);
    return strncmp(s, prefix, n) == 0;
}

int kt_str_ends_with(const char *s, const char *suffix)
{
    if (s == NULL)
        s = "";
    if (suffix == NULL || *suffix == '\0')
        return 1;
    size_t slen = strlen(s);
    size_t n = strlen(suffix);
    if (n > slen)
        return 0;
    return memcmp(s + slen - n, suffix, n) == 0;
}

char *kt_str_trim(char *s)
{
    char *start;

    if (s == NULL)
        return NULL;
    start = s;
    while (*start != '\0' && isspace((unsigned char)*start))
        start++;
    if (start != s)
        memmove(s, start, strlen(start) + 1);
    size_t len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1]))
        s[--len] = '\0';
    return s;
}

char *kt_str_tolower(char *s)
{
    if (s == NULL)
        return NULL;
    for (char *p = s; *p != '\0'; p++)
        *p = (char)tolower((unsigned char)*p);
    return s;
}

int kt_strvec_init(kt_strvec *v)
{
    if (v == NULL)
        return -1;
    v->items = NULL;
    v->len = 0;
    v->cap = 0;
    return 0;
}

void kt_strvec_free(kt_strvec *v)
{
    if (v == NULL)
        return;
    for (size_t i = 0; i < v->len; i++)
        free(v->items[i]);
    free(v->items);
    v->items = NULL;
    v->len = 0;
    v->cap = 0;
}

void kt_strvec_clear(kt_strvec *v)
{
    if (v == NULL)
        return;
    for (size_t i = 0; i < v->len; i++)
        free(v->items[i]);
    v->len = 0;
}

static int strvec_reserve(kt_strvec *v, size_t extra)
{
    if (v == NULL)
        return -1;
    if (extra > SIZE_MAX - v->len)
        return -1;
    size_t need = v->len + extra;
    if (need <= v->cap)
        return 0;
    size_t cap = v->cap ? v->cap : 8;
    while (cap < need) {
        if (cap > SIZE_MAX / 2) {
            cap = need;
            break;
        }
        cap *= 2;
    }
    char **grown = realloc(v->items, cap * sizeof(*grown));
    if (grown == NULL)
        return -1;
    v->items = grown;
    v->cap = cap;
    return 0;
}

int kt_strvec_push_owned(kt_strvec *v, char *s)
{
    if (s == NULL)
        return -1;
    if (strvec_reserve(v, 1) != 0) {
        free(s);
        return -1;
    }
    v->items[v->len++] = s;
    return 0;
}

int kt_strvec_push(kt_strvec *v, const char *s)
{
    char *copy = kt_strdup(s);
    if (copy == NULL)
        return -1;
    return kt_strvec_push_owned(v, copy);
}

/* ------------------------------------------------------------------ */
/* Paths                                                               */
/* ------------------------------------------------------------------ */

char *kt_path_join(const char *a, const char *b)
{
    kt_strbuf out;

    if (b == NULL)
        b = "";
    if (b[0] == '/')
        return kt_strdup(b);
    if (a == NULL || a[0] == '\0')
        return kt_strdup(b[0] ? b : ".");

    memset(&out, 0, sizeof(out));
    size_t alen = strlen(a);
    while (alen > 1 && a[alen - 1] == '/')
        alen--;
    if (kt_strbuf_append_len(&out, a, alen) != 0) {
        kt_strbuf_free(&out);
        return NULL;
    }
    if (b[0] != '\0') {
        if (a[alen - 1] != '/' && kt_strbuf_append_char(&out, '/') != 0) {
            kt_strbuf_free(&out);
            return NULL;
        }
        if (kt_strbuf_append(&out, b) != 0) {
            kt_strbuf_free(&out);
            return NULL;
        }
    }
    return kt_strbuf_detach(&out);
}

char *kt_path_realpath(const char *path)
{
    if (path == NULL)
        return NULL;
    return realpath(path, NULL);
}

char *kt_path_dirname(const char *path)
{
    char *copy;
    char *out;

    if (path == NULL || path[0] == '\0')
        return kt_strdup(".");
    copy = kt_strdup(path);
    if (copy == NULL)
        return NULL;
    out = kt_strdup(dirname(copy));
    free(copy);
    return out;
}

char *kt_path_basename(const char *path)
{
    char *copy;
    char *out;

    if (path == NULL || path[0] == '\0')
        return kt_strdup(".");
    copy = kt_strdup(path);
    if (copy == NULL)
        return NULL;
    out = kt_strdup(basename(copy));
    free(copy);
    return out;
}

int kt_path_exists(const char *path)
{
    struct stat st;

    if (path == NULL)
        return 0;
    return stat(path, &st) == 0;
}

int kt_path_is_dir(const char *path)
{
    struct stat st;

    if (path == NULL)
        return 0;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

int kt_path_is_file(const char *path)
{
    struct stat st;

    if (path == NULL)
        return 0;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

int kt_mkdir_p(const char *path, mode_t mode)
{
    if (path == NULL || path[0] == '\0')
        return -1;
    char *copy = kt_strdup(path);
    if (copy == NULL)
        return -1;
    size_t n = strlen(copy);
    while (n > 1 && copy[n - 1] == '/')
        copy[--n] = '\0';
    for (char *p = copy + 1; *p != '\0'; p++) {
        if (*p != '/')
            continue;
        *p = '\0';
        if (mkdir(copy, mode) != 0 && errno != EEXIST) {
            free(copy);
            return -1;
        }
        *p = '/';
    }
    if (mkdir(copy, mode) != 0 && errno != EEXIST) {
        free(copy);
        return -1;
    }
    free(copy);
    return kt_path_is_dir(path) ? 0 : -1;
}

/* Lexical normalisation used when realpath(3) cannot resolve a path. */
static char *path_canon_lexical(const char *path)
{
    int absolute = path[0] == '/';
    char *copy = kt_strdup(path);
    kt_strvec parts;
    kt_strbuf out;
    char *out_str = NULL;

    if (copy == NULL)
        return NULL;
    kt_strvec_init(&parts);
    memset(&out, 0, sizeof(out));

    char *save = NULL;
    for (char *tok = strtok_r(copy, "/", &save); tok != NULL;
         tok = strtok_r(NULL, "/", &save)) {
        if (strcmp(tok, ".") == 0 || tok[0] == '\0')
            continue;
        if (strcmp(tok, "..") == 0) {
            if (parts.len > 0 && strcmp(parts.items[parts.len - 1], "..") != 0) {
                free(parts.items[--parts.len]);
            } else if (!absolute) {
                if (kt_strvec_push(&parts, "..") != 0)
                    goto done;
            }
            continue;
        }
        if (kt_strvec_push(&parts, tok) != 0)
            goto done;
    }

    if (absolute && kt_strbuf_append_char(&out, '/') != 0)
        goto done;
    for (size_t i = 0; i < parts.len; i++) {
        if (i > 0 && kt_strbuf_append_char(&out, '/') != 0)
            goto done;
        if (kt_strbuf_append(&out, parts.items[i]) != 0)
            goto done;
    }
    if (out.len == 0 && kt_strbuf_append(&out, ".") != 0)
        goto done;
    out_str = kt_strbuf_detach(&out);

done:
    kt_strbuf_free(&out);
    kt_strvec_free(&parts);
    free(copy);
    return out_str;
}

static char *path_canonical(const char *path)
{
    char *resolved = kt_path_realpath(path);
    if (resolved != NULL)
        return resolved;
    return path_canon_lexical(path);
}

int kt_path_is_within(const char *child, const char *parent)
{
    char *cc;
    char *pc;
    int inside = 0;

    if (child == NULL || parent == NULL)
        return 0;
    cc = path_canonical(child);
    if (cc == NULL)
        return 0;
    pc = path_canonical(parent);
    if (pc == NULL) {
        free(cc);
        return 0;
    }
    if (strcmp(cc, pc) == 0) {
        inside = 1;
    } else {
        size_t plen = strlen(pc);
        if (plen == 1 && pc[0] == '/') {
            inside = cc[0] == '/';
        } else if (strncmp(cc, pc, plen) == 0 && cc[plen] == '/') {
            inside = 1;
        }
    }
    free(cc);
    free(pc);
    return inside;
}

/* ------------------------------------------------------------------ */
/* Files                                                               */
/* ------------------------------------------------------------------ */

char *kt_read_file(const char *path, size_t *out_len)
{
    FILE *stream;
    size_t cap = 8192;
    size_t len = 0;
    char *buf;

    if (path == NULL)
        return NULL;
    stream = fopen(path, "rb");
    if (stream == NULL)
        return NULL;
    buf = malloc(cap);
    if (buf == NULL) {
        fclose(stream);
        return NULL;
    }
    for (;;) {
        if (len + 1 >= cap) {
            if (cap > SIZE_MAX / 2) {
                free(buf);
                fclose(stream);
                return NULL;
            }
            cap *= 2;
            char *grown = realloc(buf, cap);
            if (grown == NULL) {
                free(buf);
                fclose(stream);
                return NULL;
            }
            buf = grown;
        }
        size_t got = fread(buf + len, 1, cap - len - 1, stream);
        len += got;
        if (got == 0) {
            if (ferror(stream)) {
                free(buf);
                fclose(stream);
                return NULL;
            }
            break;
        }
    }
    fclose(stream);
    buf[len] = '\0';
    if (out_len != NULL)
        *out_len = len;
    return buf;
}

static int write_all(int fd, const char *data, size_t len)
{
    size_t written = 0;

    while (written < len) {
        ssize_t n = write(fd, data + written, len - written);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        written += (size_t)n;
    }
    return 0;
}

static int fsync_directory(const char *dir)
{
    int fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    int rc = fsync(fd);
    close(fd);
    return rc;
}

int kt_write_file_atomic(const char *path, const char *data, size_t len,
                         int preserve_inode_if_exists)
{
    if (path == NULL || (data == NULL && len > 0))
        return -1;

    if (preserve_inode_if_exists) {
        int fd = open(path, O_WRONLY | O_TRUNC | O_CLOEXEC);
        if (fd >= 0) {
            int rc = write_all(fd, data, len);
            if (rc == 0)
                rc = fsync(fd);
            close(fd);
            if (rc == 0)
                return 0;
            return -1;
        }
        if (errno != ENOENT)
            return -1;
    }

    char *dir = kt_path_dirname(path);
    if (dir == NULL)
        return -1;
    char *name = kt_path_join(dir, ".kt-tmp-XXXXXX");
    if (name == NULL) {
        free(dir);
        return -1;
    }
    int fd = mkstemp(name);
    if (fd < 0) {
        free(name);
        free(dir);
        return -1;
    }

    struct stat st;
    mode_t mode = 0644;
    if (stat(path, &st) == 0)
        mode = st.st_mode & 07777;
    if (fchmod(fd, mode) != 0)
        goto fail;

    if (write_all(fd, data, len) != 0)
        goto fail;
    if (fsync(fd) != 0)
        goto fail;
    if (close(fd) != 0) {
        fd = -1;
        goto fail;
    }
    fd = -1;
    if (rename(name, path) != 0)
        goto fail;
    fsync_directory(dir);
    free(name);
    free(dir);
    return 0;

fail:
    if (fd >= 0)
        close(fd);
    unlink(name);
    free(name);
    free(dir);
    return -1;
}

int kt_flock_acquire(const char *path, int exclusive)
{
    int fd;

    if (path == NULL)
        return -1;
    fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0)
        return -1;
    if (flock(fd, exclusive ? LOCK_EX : LOCK_SH) != 0) {
        int saved = errno;
        close(fd);
        errno = saved;
        return -1;
    }
    return fd;
}

int kt_flock_release(int fd)
{
    if (fd < 0)
        return -1;
    (void)flock(fd, LOCK_UN);
    return close(fd);
}

/* ------------------------------------------------------------------ */
/* SHA-256                                                             */
/* ------------------------------------------------------------------ */

typedef struct {
    uint32_t state[8];
    uint64_t total;
    uint8_t block[64];
    size_t used;
} sha256_ctx;

static const uint32_t SHA256_K[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
    0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
    0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
    0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

static uint32_t rotr32(uint32_t x, unsigned n)
{
    return (x >> n) | (x << (32 - n));
}

static void sha256_compress(sha256_ctx *ctx, const uint8_t block[64])
{
    uint32_t w[64];

    for (int i = 0; i < 16; i++) {
        w[i] = ((uint32_t)block[i * 4] << 24) |
               ((uint32_t)block[i * 4 + 1] << 16) |
               ((uint32_t)block[i * 4 + 2] << 8) |
               (uint32_t)block[i * 4 + 3];
    }
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    uint32_t a = ctx->state[0], b = ctx->state[1];
    uint32_t c = ctx->state[2], d = ctx->state[3];
    uint32_t e = ctx->state[4], f = ctx->state[5];
    uint32_t g = ctx->state[6], h = ctx->state[7];

    for (int i = 0; i < 64; i++) {
        uint32_t s1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t temp1 = h + s1 + ch + SHA256_K[i] + w[i];
        uint32_t s0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t temp2 = s0 + maj;

        h = g;
        g = f;
        f = e;
        e = d + temp1;
        d = c;
        c = b;
        b = a;
        a = temp1 + temp2;
    }

    ctx->state[0] += a;
    ctx->state[1] += b;
    ctx->state[2] += c;
    ctx->state[3] += d;
    ctx->state[4] += e;
    ctx->state[5] += f;
    ctx->state[6] += g;
    ctx->state[7] += h;
}

static void sha256_init(sha256_ctx *ctx)
{
    ctx->state[0] = 0x6a09e667u;
    ctx->state[1] = 0xbb67ae85u;
    ctx->state[2] = 0x3c6ef372u;
    ctx->state[3] = 0xa54ff53au;
    ctx->state[4] = 0x510e527fu;
    ctx->state[5] = 0x9b05688cu;
    ctx->state[6] = 0x1f83d9abu;
    ctx->state[7] = 0x5be0cd19u;
    ctx->total = 0;
    ctx->used = 0;
}

static void sha256_update(sha256_ctx *ctx, const uint8_t *data, size_t len)
{
    ctx->total += (uint64_t)len;
    while (len > 0) {
        size_t room = 64 - ctx->used;
        size_t take = len < room ? len : room;
        memcpy(ctx->block + ctx->used, data, take);
        ctx->used += take;
        data += take;
        len -= take;
        if (ctx->used == 64) {
            sha256_compress(ctx, ctx->block);
            ctx->used = 0;
        }
    }
}

static void sha256_final(sha256_ctx *ctx, uint8_t out[32])
{
    uint64_t bits = ctx->total * 8;
    uint8_t pad[72];
    size_t padlen;

    pad[0] = 0x80;
    padlen = (ctx->used < 56) ? (56 - ctx->used) : (120 - ctx->used);
    memset(pad + 1, 0, padlen - 1);
    for (int i = 0; i < 8; i++)
        pad[padlen + (size_t)i] = (uint8_t)(bits >> (56 - 8 * i));
    sha256_update(ctx, pad, padlen + 8);

    for (int i = 0; i < 8; i++) {
        out[i * 4] = (uint8_t)(ctx->state[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(ctx->state[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(ctx->state[i] >> 8);
        out[i * 4 + 3] = (uint8_t)ctx->state[i];
    }
}

void kt_sha256_hex(const uint8_t *data, size_t len, char out_hex[65])
{
    static const char HEX[] = "0123456789abcdef";
    sha256_ctx ctx;
    uint8_t digest[32];

    if (data == NULL)
        len = 0;
    sha256_init(&ctx);
    sha256_update(&ctx, data, len);
    sha256_final(&ctx, digest);
    for (int i = 0; i < 32; i++) {
        out_hex[i * 2] = HEX[digest[i] >> 4];
        out_hex[i * 2 + 1] = HEX[digest[i] & 0x0f];
    }
    out_hex[64] = '\0';
}

/* ------------------------------------------------------------------ */
/* Time                                                                */
/* ------------------------------------------------------------------ */

int kt_now_utc_iso(char out[32])
{
    time_t now = time(NULL);
    struct tm tm;

    if (out == NULL || now == (time_t)-1)
        return -1;
    if (gmtime_r(&now, &tm) == NULL)
        return -1;
    int n = snprintf(out, 32, "%04d-%02d-%02dT%02d:%02d:%02d+00:00",
                     tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                     tm.tm_hour, tm.tm_min, tm.tm_sec);
    return n > 0 && n < 32 ? 0 : -1;
}

static int parse_fixed_digits(const char **pp, int count, int *out)
{
    const char *p = *pp;
    int value = 0;

    for (int i = 0; i < count; i++) {
        if (!isdigit((unsigned char)p[i]))
            return -1;
        value = value * 10 + (p[i] - '0');
    }
    *pp = p + count;
    *out = value;
    return 0;
}

int kt_parse_iso_utc(const char *s, time_t *out)
{
    const char *p;
    int year, mon, day, hour, min, sec = 0;
    long offset = 0;
    struct tm tm;

    if (s == NULL || out == NULL)
        return -1;
    p = s;
    if (parse_fixed_digits(&p, 4, &year) != 0 || *p != '-')
        return -1;
    p++;
    if (parse_fixed_digits(&p, 2, &mon) != 0 || *p != '-')
        return -1;
    p++;
    if (parse_fixed_digits(&p, 2, &day) != 0)
        return -1;
    if (*p != 'T' && *p != 't' && *p != ' ')
        return -1;
    p++;
    if (parse_fixed_digits(&p, 2, &hour) != 0 || *p != ':')
        return -1;
    p++;
    if (parse_fixed_digits(&p, 2, &min) != 0)
        return -1;
    if (*p == ':') {
        p++;
        if (parse_fixed_digits(&p, 2, &sec) != 0)
            return -1;
        if (*p == '.' || *p == ',') {
            p++;
            if (!isdigit((unsigned char)*p))
                return -1;
            while (isdigit((unsigned char)*p))
                p++;
        }
    }

    if (*p == 'Z' || *p == 'z') {
        p++;
    } else if (*p == '+' || *p == '-') {
        int sign = *p == '-' ? -1 : 1;
        int oh, om = 0;
        p++;
        if (parse_fixed_digits(&p, 2, &oh) != 0)
            return -1;
        if (*p == ':') {
            p++;
            if (parse_fixed_digits(&p, 2, &om) != 0)
                return -1;
        } else if (isdigit((unsigned char)*p)) {
            if (parse_fixed_digits(&p, 2, &om) != 0)
                return -1;
        }
        if (oh > 23 || om > 59)
            return -1;
        offset = sign * (oh * 3600L + om * 60L);
    } else {
        return -1; /* timezone is mandatory, as in kt's metadata */
    }
    if (*p != '\0')
        return -1;
    if (year < 1 || mon < 1 || mon > 12 || day < 1 || day > 31 ||
        hour > 23 || min > 59 || sec > 59)
        return -1;

    memset(&tm, 0, sizeof(tm));
    tm.tm_year = year - 1900;
    tm.tm_mon = mon - 1;
    tm.tm_mday = day;
    tm.tm_hour = hour;
    tm.tm_min = min;
    tm.tm_sec = sec;
    errno = 0;
    time_t t = timegm(&tm);
    if (t == (time_t)-1 && errno != 0)
        return -1;

    /* Reject calendar-invalid dates that timegm silently normalises. */
    struct tm check;
    if (gmtime_r(&t, &check) == NULL)
        return -1;
    if (check.tm_year != year - 1900 || check.tm_mon != mon - 1 ||
        check.tm_mday != day || check.tm_hour != hour ||
        check.tm_min != min || check.tm_sec != sec)
        return -1;

    *out = t - (time_t)offset;
    return 0;
}

static int duration_word_value(const char *tok, size_t len, double *out)
{
    static const struct {
        const char *name;
        int value;
    } WORDS[] = {
        { "one", 1 }, { "two", 2 }, { "three", 3 }, { "four", 4 },
        { "five", 5 }, { "six", 6 }, { "seven", 7 }, { "eight", 8 },
        { "nine", 9 }, { "ten", 10 }, { "eleven", 11 }, { "twelve", 12 }
    };

    for (size_t i = 0; i < sizeof(WORDS) / sizeof(WORDS[0]); i++) {
        if (strlen(WORDS[i].name) == len &&
            strncasecmp(tok, WORDS[i].name, len) == 0) {
            *out = (double)WORDS[i].value;
            return 0;
        }
    }
    return -1;
}

static int duration_unit_scale(const char *tok, size_t len, double *out)
{
    static const struct {
        const char *name;
        double scale;
    } UNITS[] = {
        { "s", 1 }, { "sec", 1 }, { "secs", 1 }, { "second", 1 }, { "seconds", 1 },
        { "m", 60 }, { "min", 60 }, { "mins", 60 }, { "minute", 60 }, { "minutes", 60 },
        { "h", 3600 }, { "hour", 3600 }, { "hours", 3600 },
        { "d", 86400 }, { "day", 86400 }, { "days", 86400 },
        { "w", 604800 }, { "week", 604800 }, { "weeks", 604800 }
    };

    for (size_t i = 0; i < sizeof(UNITS) / sizeof(UNITS[0]); i++) {
        if (strlen(UNITS[i].name) == len &&
            strncasecmp(tok, UNITS[i].name, len) == 0) {
            *out = UNITS[i].scale;
            return 0;
        }
    }
    return -1;
}

int kt_parse_duration_seconds(const char *s, int64_t *out)
{
    const char *p;
    double amount;
    double scale;

    if (s == NULL || out == NULL)
        return -1;
    p = s;
    while (isspace((unsigned char)*p))
        p++;

    if (isdigit((unsigned char)*p)) {
        double value = 0.0;
        while (isdigit((unsigned char)*p)) {
            value = value * 10.0 + (double)(*p - '0');
            p++;
        }
        if (*p == '.') {
            p++;
            if (!isdigit((unsigned char)*p))
                return -1;
            double fraction = 0.1;
            while (isdigit((unsigned char)*p)) {
                value += (double)(*p - '0') * fraction;
                fraction /= 10.0;
                p++;
            }
        }
        amount = value;
    } else {
        const char *start = p;
        while (isalpha((unsigned char)*p))
            p++;
        if (duration_word_value(start, (size_t)(p - start), &amount) != 0)
            return -1;
    }

    while (isspace((unsigned char)*p))
        p++;
    const char *unit = p;
    while (isalpha((unsigned char)*p))
        p++;
    if (duration_unit_scale(unit, (size_t)(p - unit), &scale) != 0)
        return -1;
    while (isspace((unsigned char)*p))
        p++;
    if (*p != '\0')
        return -1;

    double total = amount * scale;
    if (!(total >= 0.0) || total > 9.2e18)
        return -1;
    *out = (int64_t)(total + 0.5);
    return 0;
}
