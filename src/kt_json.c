/*
 * kt_json.c - self-contained RFC 8259 JSON implementation in C11.
 */

#include "kt_json.h"

#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define KT_JSON_MAX_DEPTH 512
#define KT_JSON_INITIAL_CAPACITY 8
#define KT_JSON_INITIAL_BUFFER 32

/* ------------------------------------------------------------------------- */
/* Value representation                                                      */
/* ------------------------------------------------------------------------- */

typedef struct {
    char *key;
    size_t key_len;
    kt_json_t *value;
} kt_json_entry_t;

struct kt_json {
    kt_json_type_t type;
    union {
        bool boolean;
        struct {
            bool is_int;
            union {
                int64_t integer;
                double real;
            } value;
        } number;
        struct {
            char *data;
            size_t len;
        } string;
        struct {
            kt_json_t **items;
            size_t len;
            size_t cap;
        } array;
        struct {
            kt_json_entry_t *entries;
            size_t len;
            size_t cap;
        } object;
    } as;
};

static kt_json_t *json_alloc(kt_json_type_t type)
{
    kt_json_t *value = calloc(1, sizeof(*value));

    if (value != NULL) {
        value->type = type;
    }
    return value;
}

static bool is_digit(unsigned char c)
{
    return c >= '0' && c <= '9';
}

/* ------------------------------------------------------------------------- */
/* Constructors                                                              */
/* ------------------------------------------------------------------------- */

kt_json_t *kt_json_null(void)
{
    return json_alloc(KT_JSON_NULL);
}

kt_json_t *kt_json_bool(bool value)
{
    kt_json_t *node = json_alloc(KT_JSON_BOOL);

    if (node != NULL) {
        node->as.boolean = value;
    }
    return node;
}

kt_json_t *kt_json_int(int64_t value)
{
    kt_json_t *node = json_alloc(KT_JSON_NUMBER);

    if (node != NULL) {
        node->as.number.is_int = true;
        node->as.number.value.integer = value;
    }
    return node;
}

kt_json_t *kt_json_double(double value)
{
    kt_json_t *node = json_alloc(KT_JSON_NUMBER);

    if (node != NULL) {
        node->as.number.is_int = false;
        node->as.number.value.real = value;
    }
    return node;
}

kt_json_t *kt_json_string_n(const char *value, size_t length)
{
    kt_json_t *node;
    char *copy;

    if (value == NULL || length == SIZE_MAX) {
        return NULL;
    }

    node = json_alloc(KT_JSON_STRING);
    if (node == NULL) {
        return NULL;
    }

    copy = malloc(length + 1);
    if (copy == NULL) {
        free(node);
        return NULL;
    }

    if (length > 0) {
        memcpy(copy, value, length);
    }
    copy[length] = '\0';

    node->as.string.data = copy;
    node->as.string.len = length;
    return node;
}

kt_json_t *kt_json_string(const char *value)
{
    if (value == NULL) {
        return NULL;
    }
    return kt_json_string_n(value, strlen(value));
}

kt_json_t *kt_json_array(void)
{
    return json_alloc(KT_JSON_ARRAY);
}

kt_json_t *kt_json_object(void)
{
    return json_alloc(KT_JSON_OBJECT);
}

/* ------------------------------------------------------------------------- */
/* Introspection and accessors                                               */
/* ------------------------------------------------------------------------- */

kt_json_type_t kt_json_type(const kt_json_t *value)
{
    return value != NULL ? value->type : KT_JSON_NULL;
}

bool kt_json_is_null(const kt_json_t *value)
{
    return value == NULL || value->type == KT_JSON_NULL;
}

bool kt_json_as_bool(const kt_json_t *value, bool default_value)
{
    if (value == NULL || value->type != KT_JSON_BOOL) {
        return default_value;
    }
    return value->as.boolean;
}

int64_t kt_json_as_int(const kt_json_t *value, int64_t default_value)
{
    double real;

    if (value == NULL || value->type != KT_JSON_NUMBER) {
        return default_value;
    }
    if (value->as.number.is_int) {
        return value->as.number.value.integer;
    }

    real = value->as.number.value.real;
    /* [-2^63, 2^63) is the exact range of values that converts to int64_t. */
    if (!isfinite(real) || real < -9223372036854775808.0 ||
        real >= 9223372036854775808.0) {
        return default_value;
    }
    return (int64_t)real;
}

double kt_json_as_double(const kt_json_t *value, double default_value)
{
    if (value == NULL || value->type != KT_JSON_NUMBER) {
        return default_value;
    }
    if (value->as.number.is_int) {
        return (double)value->as.number.value.integer;
    }
    return value->as.number.value.real;
}

const char *kt_json_as_string(const kt_json_t *value)
{
    if (value == NULL || value->type != KT_JSON_STRING) {
        return NULL;
    }
    return value->as.string.data;
}

size_t kt_json_string_len(const kt_json_t *value)
{
    if (value == NULL || value->type != KT_JSON_STRING) {
        return 0;
    }
    return value->as.string.len;
}

static kt_json_entry_t *object_find(const kt_json_t *object, const char *key,
                                    size_t key_len)
{
    size_t i;

    if (object == NULL || object->type != KT_JSON_OBJECT || key == NULL) {
        return NULL;
    }

    for (i = 0; i < object->as.object.len; i++) {
        kt_json_entry_t *entry = &object->as.object.entries[i];

        if (entry->key_len == key_len &&
            (key_len == 0 || memcmp(entry->key, key, key_len) == 0)) {
            return entry;
        }
    }
    return NULL;
}

kt_json_t *kt_json_object_get(const kt_json_t *object, const char *key)
{
    kt_json_entry_t *entry;

    if (key == NULL) {
        return NULL;
    }
    entry = object_find(object, key, strlen(key));
    return entry != NULL ? entry->value : NULL;
}

const char *kt_json_get_string(const kt_json_t *object, const char *key)
{
    return kt_json_as_string(kt_json_object_get(object, key));
}

bool kt_json_get_bool(const kt_json_t *object, const char *key,
                      bool default_value)
{
    return kt_json_as_bool(kt_json_object_get(object, key), default_value);
}

int64_t kt_json_get_int(const kt_json_t *object, const char *key,
                        int64_t default_value)
{
    return kt_json_as_int(kt_json_object_get(object, key), default_value);
}

size_t kt_json_array_len(const kt_json_t *array)
{
    if (array == NULL || array->type != KT_JSON_ARRAY) {
        return 0;
    }
    return array->as.array.len;
}

kt_json_t *kt_json_array_get(const kt_json_t *array, size_t index)
{
    if (array == NULL || array->type != KT_JSON_ARRAY ||
        index >= array->as.array.len) {
        return NULL;
    }
    return array->as.array.items[index];
}

/* ------------------------------------------------------------------------- */
/* Mutators                                                                  */
/* ------------------------------------------------------------------------- */

static bool ensure_array_capacity(kt_json_t *array, size_t needed)
{
    size_t cap;
    kt_json_t **items;

    if (needed <= array->as.array.cap) {
        return true;
    }

    cap = array->as.array.cap != 0 ? array->as.array.cap
                                   : KT_JSON_INITIAL_CAPACITY;
    while (cap < needed) {
        if (cap > SIZE_MAX / 2) {
            cap = needed;
            break;
        }
        cap *= 2;
    }

    if (cap > SIZE_MAX / sizeof(*items)) {
        return false;
    }

    items = realloc(array->as.array.items, cap * sizeof(*items));
    if (items == NULL) {
        return false;
    }

    array->as.array.items = items;
    array->as.array.cap = cap;
    return true;
}

bool kt_json_array_push(kt_json_t *array, kt_json_t *value)
{
    if (array == NULL || array->type != KT_JSON_ARRAY || value == NULL) {
        return false;
    }
    if (array->as.array.len == SIZE_MAX ||
        !ensure_array_capacity(array, array->as.array.len + 1)) {
        return false;
    }

    array->as.array.items[array->as.array.len++] = value;
    return true;
}

static bool ensure_object_capacity(kt_json_t *object, size_t needed)
{
    size_t cap;
    kt_json_entry_t *entries;

    if (needed <= object->as.object.cap) {
        return true;
    }

    cap = object->as.object.cap != 0 ? object->as.object.cap
                                     : KT_JSON_INITIAL_CAPACITY;
    while (cap < needed) {
        if (cap > SIZE_MAX / 2) {
            cap = needed;
            break;
        }
        cap *= 2;
    }

    if (cap > SIZE_MAX / sizeof(*entries)) {
        return false;
    }

    entries = realloc(object->as.object.entries, cap * sizeof(*entries));
    if (entries == NULL) {
        return false;
    }

    object->as.object.entries = entries;
    object->as.object.cap = cap;
    return true;
}

/* Length-aware internal variant used by the parser, which may see keys that
 * contain embedded NUL bytes.  The key is copied. */
static bool object_set_n(kt_json_t *object, const char *key, size_t key_len,
                         kt_json_t *value)
{
    kt_json_entry_t *entry;
    char *copy;

    if (object == NULL || object->type != KT_JSON_OBJECT || key == NULL ||
        value == NULL || key_len == SIZE_MAX) {
        return false;
    }

    entry = object_find(object, key, key_len);
    if (entry != NULL) {
        if (entry->value == value) {
            return true;
        }
        kt_json_free(entry->value);
        entry->value = value;
        return true;
    }

    if (object->as.object.len == SIZE_MAX ||
        !ensure_object_capacity(object, object->as.object.len + 1)) {
        return false;
    }

    copy = malloc(key_len + 1);
    if (copy == NULL) {
        return false;
    }
    if (key_len > 0) {
        memcpy(copy, key, key_len);
    }
    copy[key_len] = '\0';

    entry = &object->as.object.entries[object->as.object.len++];
    entry->key = copy;
    entry->key_len = key_len;
    entry->value = value;
    return true;
}

bool kt_json_object_set(kt_json_t *object, const char *key, kt_json_t *value)
{
    if (key == NULL) {
        return false;
    }
    return object_set_n(object, key, strlen(key), value);
}

bool kt_json_object_del(kt_json_t *object, const char *key)
{
    kt_json_entry_t *entry;
    size_t index;
    size_t remaining;

    if (key == NULL) {
        return false;
    }
    entry = object_find(object, key, strlen(key));
    if (entry == NULL) {
        return false;
    }

    index = (size_t)(entry - object->as.object.entries);
    free(entry->key);
    kt_json_free(entry->value);

    remaining = object->as.object.len - index - 1;
    if (remaining > 0) {
        memmove(entry, entry + 1, remaining * sizeof(*entry));
    }
    object->as.object.len--;
    return true;
}

/* ------------------------------------------------------------------------- */
/* Growable byte buffer                                                      */
/* ------------------------------------------------------------------------- */

typedef struct {
    char *data;
    size_t len;
    size_t cap;
} kt_buf;

static bool buf_reserve(kt_buf *buf, size_t extra)
{
    size_t need;
    size_t cap;
    char *data;

    if (extra >= SIZE_MAX - buf->len) {
        return false;
    }
    need = buf->len + extra + 1; /* always leave room for the trailing NUL */

    if (need <= buf->cap) {
        return true;
    }

    cap = buf->cap != 0 ? buf->cap : KT_JSON_INITIAL_BUFFER;
    while (cap < need) {
        if (cap > SIZE_MAX / 2) {
            cap = need;
            break;
        }
        cap *= 2;
    }

    data = realloc(buf->data, cap);
    if (data == NULL) {
        return false;
    }

    buf->data = data;
    buf->cap = cap;
    return true;
}

static bool buf_putc(kt_buf *buf, char c)
{
    if (!buf_reserve(buf, 1)) {
        return false;
    }
    buf->data[buf->len++] = c;
    buf->data[buf->len] = '\0';
    return true;
}

static bool buf_append(kt_buf *buf, const void *data, size_t len)
{
    if (len == 0) {
        return true;
    }
    if (data == NULL || !buf_reserve(buf, len)) {
        return false;
    }
    memcpy(buf->data + buf->len, data, len);
    buf->len += len;
    buf->data[buf->len] = '\0';
    return true;
}

/* ------------------------------------------------------------------------- */
/* Parser                                                                    */
/* ------------------------------------------------------------------------- */

typedef struct {
    const char *text;
    size_t len;
    size_t pos;
    char *errbuf;
    size_t errlen;
} kt_parser;

static bool parser_error(kt_parser *parser, const char *message)
{
    if (parser->errbuf != NULL && parser->errlen > 0) {
        size_t line = 1;
        size_t column = 1;
        size_t i;

        for (i = 0; i < parser->pos && i < parser->len; i++) {
            if (parser->text[i] == '\n') {
                line++;
                column = 1;
            } else {
                column++;
            }
        }
        snprintf(parser->errbuf, parser->errlen, "line %zu, column %zu: %s",
                 line, column, message);
    }
    return false;
}

static void parser_skip_ws(kt_parser *parser)
{
    while (parser->pos < parser->len) {
        char c = parser->text[parser->pos];

        if (c != ' ' && c != '\t' && c != '\n' && c != '\r') {
            break;
        }
        parser->pos++;
    }
}

static bool utf8_validate(const unsigned char *text, size_t len, size_t *used,
                          uint32_t *codepoint)
{
    unsigned char first;
    size_t need;
    size_t i;
    uint32_t value;

    if (len == 0) {
        return false;
    }

    first = text[0];
    if (first < 0x80) {
        *used = 1;
        *codepoint = first;
        return true;
    }

    if ((first & 0xE0) == 0xC0) {
        need = 1;
        value = first & 0x1F;
    } else if ((first & 0xF0) == 0xE0) {
        need = 2;
        value = first & 0x0F;
    } else if ((first & 0xF8) == 0xF0) {
        need = 3;
        value = first & 0x07;
    } else {
        return false;
    }

    if (len < need + 1) {
        return false;
    }
    for (i = 1; i <= need; i++) {
        if ((text[i] & 0xC0) != 0x80) {
            return false;
        }
        value = (value << 6) | (uint32_t)(text[i] & 0x3F);
    }

    if ((need == 1 && value < 0x80) || (need == 2 && value < 0x800) ||
        (need == 3 && value < 0x10000)) {
        return false;
    }
    if (value > 0x10FFFF || (value >= 0xD800 && value <= 0xDFFF)) {
        return false;
    }

    *used = need + 1;
    *codepoint = value;
    return true;
}

static bool append_codepoint(kt_buf *buf, uint32_t codepoint)
{
    char encoded[4];
    size_t len;

    if (codepoint <= 0x7F) {
        encoded[0] = (char)codepoint;
        len = 1;
    } else if (codepoint <= 0x7FF) {
        encoded[0] = (char)(0xC0 | (codepoint >> 6));
        encoded[1] = (char)(0x80 | (codepoint & 0x3F));
        len = 2;
    } else if (codepoint <= 0xFFFF) {
        encoded[0] = (char)(0xE0 | (codepoint >> 12));
        encoded[1] = (char)(0x80 | ((codepoint >> 6) & 0x3F));
        encoded[2] = (char)(0x80 | (codepoint & 0x3F));
        len = 3;
    } else {
        encoded[0] = (char)(0xF0 | (codepoint >> 18));
        encoded[1] = (char)(0x80 | ((codepoint >> 12) & 0x3F));
        encoded[2] = (char)(0x80 | ((codepoint >> 6) & 0x3F));
        encoded[3] = (char)(0x80 | (codepoint & 0x3F));
        len = 4;
    }
    return buf_append(buf, encoded, len);
}

static int hex_value(unsigned char c)
{
    if (c >= '0' && c <= '9') {
        return (int)(c - '0');
    }
    if (c >= 'a' && c <= 'f') {
        return (int)(c - 'a') + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return (int)(c - 'A') + 10;
    }
    return -1;
}

static bool parse_hex4(kt_parser *parser, uint32_t *out)
{
    uint32_t value = 0;
    size_t i;

    if (parser->len - parser->pos < 4) {
        return parser_error(parser, "truncated \\u escape");
    }

    for (i = 0; i < 4; i++) {
        int digit = hex_value((unsigned char)parser->text[parser->pos + i]);

        if (digit < 0) {
            return parser_error(parser, "invalid \\u escape");
        }
        value = (value << 4) | (uint32_t)digit;
    }

    parser->pos += 4;
    *out = value;
    return true;
}

static bool parse_string_raw(kt_parser *parser, char **out, size_t *out_len)
{
    kt_buf buf = {0};

    if (parser->pos >= parser->len || parser->text[parser->pos] != '"') {
        return parser_error(parser, "expected string");
    }
    parser->pos++;

    for (;;) {
        unsigned char c;

        if (parser->pos >= parser->len) {
            free(buf.data);
            return parser_error(parser, "unterminated string");
        }

        c = (unsigned char)parser->text[parser->pos++];
        if (c == '"') {
            break;
        }

        if (c == '\\') {
            unsigned char escape;

            if (parser->pos >= parser->len) {
                free(buf.data);
                return parser_error(parser, "unterminated escape sequence");
            }
            escape = (unsigned char)parser->text[parser->pos++];

            switch (escape) {
            case '"':
            case '\\':
            case '/':
                if (!buf_putc(&buf, (char)escape)) {
                    goto out_of_memory;
                }
                break;
            case 'b':
                if (!buf_putc(&buf, '\b')) {
                    goto out_of_memory;
                }
                break;
            case 'f':
                if (!buf_putc(&buf, '\f')) {
                    goto out_of_memory;
                }
                break;
            case 'n':
                if (!buf_putc(&buf, '\n')) {
                    goto out_of_memory;
                }
                break;
            case 'r':
                if (!buf_putc(&buf, '\r')) {
                    goto out_of_memory;
                }
                break;
            case 't':
                if (!buf_putc(&buf, '\t')) {
                    goto out_of_memory;
                }
                break;
            case 'u': {
                uint32_t codepoint;

                if (!parse_hex4(parser, &codepoint)) {
                    free(buf.data);
                    return false;
                }

                if (codepoint >= 0xD800 && codepoint <= 0xDBFF) {
                    uint32_t low;

                    if (parser->len - parser->pos < 2 ||
                        parser->text[parser->pos] != '\\' ||
                        parser->text[parser->pos + 1] != 'u') {
                        free(buf.data);
                        return parser_error(parser,
                                            "unpaired high surrogate");
                    }
                    parser->pos += 2;
                    if (!parse_hex4(parser, &low)) {
                        free(buf.data);
                        return false;
                    }
                    if (low < 0xDC00 || low > 0xDFFF) {
                        free(buf.data);
                        return parser_error(parser, "invalid low surrogate");
                    }
                    codepoint = 0x10000 +
                                ((codepoint - 0xD800) << 10) +
                                (low - 0xDC00);
                } else if (codepoint >= 0xDC00 && codepoint <= 0xDFFF) {
                    free(buf.data);
                    return parser_error(parser, "unpaired low surrogate");
                }

                if (!append_codepoint(&buf, codepoint)) {
                    goto out_of_memory;
                }
                break;
            }
            default:
                free(buf.data);
                return parser_error(parser, "invalid escape sequence");
            }
            continue;
        }

        if (c < 0x20) {
            free(buf.data);
            return parser_error(parser, "unescaped control character");
        }

        if (c < 0x80) {
            if (!buf_putc(&buf, (char)c)) {
                goto out_of_memory;
            }
            continue;
        }

        /* The byte was consumed optimistically; rewind and validate the whole
         * UTF-8 sequence so invalid input never reaches the tree. */
        parser->pos--;
        {
            size_t used;
            uint32_t codepoint;

            if (!utf8_validate(
                    (const unsigned char *)parser->text + parser->pos,
                    parser->len - parser->pos, &used, &codepoint)) {
                free(buf.data);
                return parser_error(parser, "invalid UTF-8 sequence");
            }
            if (!buf_append(&buf, parser->text + parser->pos, used)) {
                goto out_of_memory;
            }
            parser->pos += used;
        }
    }

    if (!buf_reserve(&buf, 0)) {
        goto out_of_memory;
    }
    buf.data[buf.len] = '\0';
    *out = buf.data;
    *out_len = buf.len;
    return true;

out_of_memory:
    free(buf.data);
    return parser_error(parser, "out of memory");
}

static bool parse_int_token(const char *text, size_t len, int64_t *out)
{
    size_t i;
    bool negative;
    uint64_t acc = 0;
    uint64_t limit;

    negative = len > 0 && text[0] == '-';
    i = negative ? 1 : 0;
    limit = negative ? (uint64_t)INT64_MAX + UINT64_C(1)
                     : (uint64_t)INT64_MAX;

    for (; i < len; i++) {
        unsigned digit = (unsigned)(text[i] - '0');

        if (acc > (limit - digit) / 10) {
            return false;
        }
        acc = acc * 10 + digit;
    }

    if (negative) {
        if (acc == (uint64_t)INT64_MAX + UINT64_C(1)) {
            *out = INT64_MIN;
        } else {
            *out = -(int64_t)acc;
        }
    } else {
        *out = (int64_t)acc;
    }
    return true;
}

static kt_json_t *parse_number(kt_parser *parser)
{
    size_t start = parser->pos;
    size_t token_len;
    bool is_integer = true;
    kt_json_t *node;
    int64_t integer;

    if (parser->text[parser->pos] == '-') {
        parser->pos++;
        if (parser->pos >= parser->len) {
            parser_error(parser, "invalid number");
            return NULL;
        }
    }

    if (parser->text[parser->pos] == '0') {
        parser->pos++;
        if (parser->pos < parser->len &&
            is_digit((unsigned char)parser->text[parser->pos])) {
            parser_error(parser, "leading zero in number");
            return NULL;
        }
    } else if (is_digit((unsigned char)parser->text[parser->pos])) {
        while (parser->pos < parser->len &&
               is_digit((unsigned char)parser->text[parser->pos])) {
            parser->pos++;
        }
    } else {
        parser_error(parser, "invalid number");
        return NULL;
    }

    if (parser->pos < parser->len && parser->text[parser->pos] == '.') {
        is_integer = false;
        parser->pos++;
        if (parser->pos >= parser->len ||
            !is_digit((unsigned char)parser->text[parser->pos])) {
            parser_error(parser, "missing digits after decimal point");
            return NULL;
        }
        while (parser->pos < parser->len &&
               is_digit((unsigned char)parser->text[parser->pos])) {
            parser->pos++;
        }
    }

    if (parser->pos < parser->len &&
        (parser->text[parser->pos] == 'e' ||
         parser->text[parser->pos] == 'E')) {
        is_integer = false;
        parser->pos++;
        if (parser->pos < parser->len &&
            (parser->text[parser->pos] == '+' ||
             parser->text[parser->pos] == '-')) {
            parser->pos++;
        }
        if (parser->pos >= parser->len ||
            !is_digit((unsigned char)parser->text[parser->pos])) {
            parser_error(parser, "missing digits in exponent");
            return NULL;
        }
        while (parser->pos < parser->len &&
               is_digit((unsigned char)parser->text[parser->pos])) {
            parser->pos++;
        }
    }

    token_len = parser->pos - start;

    if (is_integer &&
        parse_int_token(parser->text + start, token_len, &integer)) {
        node = kt_json_int(integer);
        if (node == NULL) {
            parser_error(parser, "out of memory");
        }
        return node;
    }

    {
        char *token = malloc(token_len + 1);
        char *end = NULL;
        double real;
        bool ok;

        if (token == NULL) {
            parser_error(parser, "out of memory");
            return NULL;
        }
        memcpy(token, parser->text + start, token_len);
        token[token_len] = '\0';

        errno = 0;
        real = strtod(token, &end);
        /* Underflow is acceptable (it rounds to zero); overflow is not,
         * because we cannot serialize a non-finite value as JSON. */
        ok = end == token + token_len && isfinite(real);
        free(token);

        if (!ok) {
            parser_error(parser, "number out of range");
            return NULL;
        }

        node = kt_json_double(real);
        if (node == NULL) {
            parser_error(parser, "out of memory");
        }
        return node;
    }
}

static kt_json_t *parse_value(kt_parser *parser, size_t depth);

static kt_json_t *parse_array(kt_parser *parser, size_t depth)
{
    kt_json_t *array;

    if (depth >= KT_JSON_MAX_DEPTH) {
        parser_error(parser, "maximum nesting depth exceeded");
        return NULL;
    }

    parser->pos++; /* '[' */
    array = kt_json_array();
    if (array == NULL) {
        parser_error(parser, "out of memory");
        return NULL;
    }

    parser_skip_ws(parser);
    if (parser->pos < parser->len && parser->text[parser->pos] == ']') {
        parser->pos++;
        return array;
    }

    for (;;) {
        kt_json_t *item = parse_value(parser, depth + 1);

        if (item == NULL) {
            kt_json_free(array);
            return NULL;
        }
        if (!kt_json_array_push(array, item)) {
            kt_json_free(item);
            kt_json_free(array);
            parser_error(parser, "out of memory");
            return NULL;
        }

        parser_skip_ws(parser);
        if (parser->pos >= parser->len) {
            kt_json_free(array);
            parser_error(parser, "unterminated array");
            return NULL;
        }
        if (parser->text[parser->pos] == ',') {
            parser->pos++;
            parser_skip_ws(parser);
            continue;
        }
        if (parser->text[parser->pos] == ']') {
            parser->pos++;
            return array;
        }

        kt_json_free(array);
        parser_error(parser, "expected ',' or ']' in array");
        return NULL;
    }
}

static kt_json_t *parse_object(kt_parser *parser, size_t depth)
{
    kt_json_t *object;

    if (depth >= KT_JSON_MAX_DEPTH) {
        parser_error(parser, "maximum nesting depth exceeded");
        return NULL;
    }

    parser->pos++; /* '{' */
    object = kt_json_object();
    if (object == NULL) {
        parser_error(parser, "out of memory");
        return NULL;
    }

    parser_skip_ws(parser);
    if (parser->pos < parser->len && parser->text[parser->pos] == '}') {
        parser->pos++;
        return object;
    }

    for (;;) {
        char *key = NULL;
        size_t key_len = 0;
        kt_json_t *value;

        if (!parse_string_raw(parser, &key, &key_len)) {
            kt_json_free(object);
            return NULL;
        }

        parser_skip_ws(parser);
        if (parser->pos >= parser->len || parser->text[parser->pos] != ':') {
            free(key);
            kt_json_free(object);
            parser_error(parser, "expected ':' after object key");
            return NULL;
        }
        parser->pos++;
        parser_skip_ws(parser);

        value = parse_value(parser, depth + 1);
        if (value == NULL) {
            free(key);
            kt_json_free(object);
            return NULL;
        }

        if (!object_set_n(object, key, key_len, value)) {
            free(key);
            kt_json_free(value);
            kt_json_free(object);
            parser_error(parser, "out of memory");
            return NULL;
        }
        free(key);

        parser_skip_ws(parser);
        if (parser->pos >= parser->len) {
            kt_json_free(object);
            parser_error(parser, "unterminated object");
            return NULL;
        }
        if (parser->text[parser->pos] == ',') {
            parser->pos++;
            parser_skip_ws(parser);
            continue;
        }
        if (parser->text[parser->pos] == '}') {
            parser->pos++;
            return object;
        }

        kt_json_free(object);
        parser_error(parser, "expected ',' or '}' in object");
        return NULL;
    }
}

static kt_json_t *parse_value(kt_parser *parser, size_t depth)
{
    char c;

    parser_skip_ws(parser);
    if (parser->pos >= parser->len) {
        parser_error(parser, "unexpected end of input");
        return NULL;
    }

    c = parser->text[parser->pos];
    switch (c) {
    case '"': {
        char *string = NULL;
        size_t len = 0;
        kt_json_t *node;

        if (!parse_string_raw(parser, &string, &len)) {
            return NULL;
        }
        node = kt_json_string_n(string, len);
        free(string);
        if (node == NULL) {
            parser_error(parser, "out of memory");
        }
        return node;
    }
    case '{':
        return parse_object(parser, depth);
    case '[':
        return parse_array(parser, depth);
    case 't':
        if (parser->len - parser->pos >= 4 &&
            memcmp(parser->text + parser->pos, "true", 4) == 0) {
            parser->pos += 4;
            return kt_json_bool(true);
        }
        parser_error(parser, "invalid literal");
        return NULL;
    case 'f':
        if (parser->len - parser->pos >= 5 &&
            memcmp(parser->text + parser->pos, "false", 5) == 0) {
            parser->pos += 5;
            return kt_json_bool(false);
        }
        parser_error(parser, "invalid literal");
        return NULL;
    case 'n':
        if (parser->len - parser->pos >= 4 &&
            memcmp(parser->text + parser->pos, "null", 4) == 0) {
            parser->pos += 4;
            return kt_json_null();
        }
        parser_error(parser, "invalid literal");
        return NULL;
    default:
        if (c == '-' || is_digit((unsigned char)c)) {
            return parse_number(parser);
        }
        parser_error(parser, "unexpected character");
        return NULL;
    }
}

kt_json_t *kt_json_parse(const char *text, size_t len, char *errbuf,
                         size_t errlen)
{
    kt_parser parser;
    kt_json_t *root;

    if (errbuf != NULL && errlen > 0) {
        errbuf[0] = '\0';
    }
    if (text == NULL) {
        parser.text = "";
        parser.len = 0;
    } else {
        parser.text = text;
        parser.len = len;
    }
    parser.pos = 0;
    parser.errbuf = errbuf;
    parser.errlen = errlen;

    parser_skip_ws(&parser);
    if (parser.pos >= parser.len) {
        parser_error(&parser, "empty input");
        return NULL;
    }

    root = parse_value(&parser, 0);
    if (root == NULL) {
        return NULL;
    }

    parser_skip_ws(&parser);
    if (parser.pos != parser.len) {
        parser_error(&parser, "trailing characters after JSON value");
        kt_json_free(root);
        return NULL;
    }
    return root;
}

/* ------------------------------------------------------------------------- */
/* Serializer                                                                */
/* ------------------------------------------------------------------------- */

static bool write_string(kt_buf *buf, const char *text, size_t len)
{
    static const char hex[] = "0123456789abcdef";
    size_t i;

    if (!buf_putc(buf, '"')) {
        return false;
    }

    for (i = 0; i < len; i++) {
        unsigned char c = (unsigned char)text[i];

        switch (c) {
        case '"':
            if (!buf_append(buf, "\\\"", 2)) {
                return false;
            }
            break;
        case '\\':
            if (!buf_append(buf, "\\\\", 2)) {
                return false;
            }
            break;
        case '\b':
            if (!buf_append(buf, "\\b", 2)) {
                return false;
            }
            break;
        case '\f':
            if (!buf_append(buf, "\\f", 2)) {
                return false;
            }
            break;
        case '\n':
            if (!buf_append(buf, "\\n", 2)) {
                return false;
            }
            break;
        case '\r':
            if (!buf_append(buf, "\\r", 2)) {
                return false;
            }
            break;
        case '\t':
            if (!buf_append(buf, "\\t", 2)) {
                return false;
            }
            break;
        default:
            if (c < 0x20) {
                char escape[6];

                escape[0] = '\\';
                escape[1] = 'u';
                escape[2] = '0';
                escape[3] = '0';
                escape[4] = hex[(c >> 4) & 0x0F];
                escape[5] = hex[c & 0x0F];
                if (!buf_append(buf, escape, sizeof(escape))) {
                    return false;
                }
            } else {
                if (!buf_putc(buf, (char)c)) {
                    return false;
                }
            }
            break;
        }
    }

    return buf_putc(buf, '"');
}

static bool write_indent(kt_buf *buf, size_t depth)
{
    size_t i;

    for (i = 0; i < depth; i++) {
        if (!buf_append(buf, "  ", 2)) {
            return false;
        }
    }
    return true;
}

static bool write_number(kt_buf *buf, const kt_json_t *value)
{
    char tmp[64];
    int written;

    if (value->as.number.is_int) {
        written = snprintf(tmp, sizeof(tmp), "%" PRId64,
                           value->as.number.value.integer);
    } else {
        double real = value->as.number.value.real;
        int precision;

        if (!isfinite(real)) {
            return buf_append(buf, "null", 4);
        }

        /* Prefer the shortest representation that still round-trips exactly
         * through strtod(), rather than always emitting 17 noisy digits. */
        for (precision = 15; precision <= 17; precision++) {
            char *end = NULL;

            written = snprintf(tmp, sizeof(tmp), "%.*g", precision, real);
            if (written < 0 || (size_t)written >= sizeof(tmp)) {
                return false;
            }
            if (strtod(tmp, &end) == real && end != NULL && *end == '\0') {
                break;
            }
        }

        if (strpbrk(tmp, ".eE") == NULL) {
            if ((size_t)written + 2 >= sizeof(tmp)) {
                return false;
            }
            tmp[written++] = '.';
            tmp[written++] = '0';
            tmp[written] = '\0';
        }
    }

    if (written < 0 || (size_t)written >= sizeof(tmp)) {
        return false;
    }
    return buf_append(buf, tmp, (size_t)written);
}

static bool write_value(kt_buf *buf, const kt_json_t *value, bool pretty,
                        size_t depth)
{
    size_t i;

    if (value == NULL || depth > KT_JSON_MAX_DEPTH) {
        return false;
    }

    switch (value->type) {
    case KT_JSON_NULL:
        return buf_append(buf, "null", 4);
    case KT_JSON_BOOL:
        return buf_append(buf, value->as.boolean ? "true" : "false",
                          value->as.boolean ? 4 : 5);
    case KT_JSON_NUMBER:
        return write_number(buf, value);
    case KT_JSON_STRING:
        return write_string(buf, value->as.string.data, value->as.string.len);
    case KT_JSON_ARRAY:
        if (!buf_putc(buf, '[')) {
            return false;
        }
        if (value->as.array.len == 0) {
            return buf_putc(buf, ']');
        }
        if (pretty && !buf_putc(buf, '\n')) {
            return false;
        }
        for (i = 0; i < value->as.array.len; i++) {
            if (pretty && !write_indent(buf, depth + 1)) {
                return false;
            }
            if (!write_value(buf, value->as.array.items[i], pretty,
                             depth + 1)) {
                return false;
            }
            if (i + 1 < value->as.array.len) {
                if (!buf_putc(buf, ',')) {
                    return false;
                }
            }
            if (pretty && !buf_putc(buf, '\n')) {
                return false;
            }
        }
        if (pretty && !write_indent(buf, depth)) {
            return false;
        }
        return buf_putc(buf, ']');
    case KT_JSON_OBJECT:
        if (!buf_putc(buf, '{')) {
            return false;
        }
        if (value->as.object.len == 0) {
            return buf_putc(buf, '}');
        }
        if (pretty && !buf_putc(buf, '\n')) {
            return false;
        }
        for (i = 0; i < value->as.object.len; i++) {
            const kt_json_entry_t *entry = &value->as.object.entries[i];

            if (pretty && !write_indent(buf, depth + 1)) {
                return false;
            }
            if (!write_string(buf, entry->key, entry->key_len)) {
                return false;
            }
            if (!buf_append(buf, pretty ? ": " : ":", pretty ? 2 : 1)) {
                return false;
            }
            if (!write_value(buf, entry->value, pretty, depth + 1)) {
                return false;
            }
            if (i + 1 < value->as.object.len) {
                if (!buf_putc(buf, ',')) {
                    return false;
                }
            }
            if (pretty && !buf_putc(buf, '\n')) {
                return false;
            }
        }
        if (pretty && !write_indent(buf, depth)) {
            return false;
        }
        return buf_putc(buf, '}');
    default:
        return false;
    }
}

char *kt_json_stringify(const kt_json_t *value, bool pretty)
{
    kt_buf buf = {0};

    if (!write_value(&buf, value, pretty, 0)) {
        free(buf.data);
        return NULL;
    }
    return buf.data;
}

/* ------------------------------------------------------------------------- */
/* Cleanup                                                                   */
/* ------------------------------------------------------------------------- */

void kt_json_free(kt_json_t *value)
{
    size_t i;

    if (value == NULL) {
        return;
    }

    switch (value->type) {
    case KT_JSON_STRING:
        free(value->as.string.data);
        break;
    case KT_JSON_ARRAY:
        for (i = 0; i < value->as.array.len; i++) {
            kt_json_free(value->as.array.items[i]);
        }
        free(value->as.array.items);
        break;
    case KT_JSON_OBJECT:
        for (i = 0; i < value->as.object.len; i++) {
            free(value->as.object.entries[i].key);
            kt_json_free(value->as.object.entries[i].value);
        }
        free(value->as.object.entries);
        break;
    default:
        break;
    }
    free(value);
}
