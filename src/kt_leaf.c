/*
 * kt_leaf.c - C11 implementation of knowledgetrees leaf semantics.
 *
 * See kt_leaf.h for the public contract.  The implementation mirrors
 * tools/kt (leaf_parts, metadata_errors, lifecycle_state, leaf_health,
 * lean_leaf, audit, proof_records, inline expansion and snapshots) while
 * keeping access policy behind kt_leaf_resolver callbacks.
 */

#include "kt_leaf.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

/* --------------------------------------------------------------- helpers */

static void *kt_alloc(size_t size, kt_leaf_error *error)
{
    void *memory = malloc(size ? size : 1);
    if (memory == NULL) {
        kt_leaf_error_set(error, KT_LEAF_ERR_NOMEM, "kt: out of memory");
    }
    return memory;
}

static void *kt_realloc(void *pointer, size_t size, kt_leaf_error *error)
{
    void *memory = realloc(pointer, size ? size : 1);
    if (memory == NULL) {
        kt_leaf_error_set(error, KT_LEAF_ERR_NOMEM, "kt: out of memory");
    }
    return memory;
}

static char *kt_strdup(const char *value, kt_leaf_error *error)
{
    size_t length;
    char *copy;

    if (value == NULL) {
        value = "";
    }
    length = strlen(value);
    copy = kt_alloc(length + 1, error);
    if (copy == NULL) {
        return NULL;
    }
    memcpy(copy, value, length + 1);
    return copy;
}

static char *kt_strndup(const char *value, size_t length, kt_leaf_error *error)
{
    char *copy = kt_alloc(length + 1, error);
    if (copy == NULL) {
        return NULL;
    }
    memcpy(copy, value, length);
    copy[length] = '\0';
    return copy;
}

static int kt_all_whitespace(const char *value)
{
    while (*value != '\0') {
        if (!isspace((unsigned char)*value)) {
            return 0;
        }
        value++;
    }
    return 1;
}

/* A small NUL-terminated dynamic byte buffer. */
typedef struct {
    char *data;
    size_t length;
    size_t capacity;
} kt_buffer;

static void kt_buffer_init(kt_buffer *buffer)
{
    buffer->data = NULL;
    buffer->length = 0;
    buffer->capacity = 0;
}

static void kt_buffer_free(kt_buffer *buffer)
{
    free(buffer->data);
    buffer->data = NULL;
    buffer->length = 0;
    buffer->capacity = 0;
}

static int kt_buffer_reserve(kt_buffer *buffer, size_t extra,
                             kt_leaf_error *error)
{
    size_t needed;
    size_t capacity;
    char *grown;

    if (extra > SIZE_MAX - buffer->length - 1) {
        return kt_leaf_error_set(error, KT_LEAF_ERR_NOMEM,
                                 "kt: out of memory");
    }
    needed = buffer->length + extra + 1;
    if (needed <= buffer->capacity) {
        return KT_LEAF_OK;
    }
    capacity = buffer->capacity ? buffer->capacity : 64;
    while (capacity < needed) {
        if (capacity > SIZE_MAX / 2) {
            capacity = needed;
            break;
        }
        capacity *= 2;
    }
    grown = kt_realloc(buffer->data, capacity, error);
    if (grown == NULL) {
        return KT_LEAF_ERR_NOMEM;
    }
    buffer->data = grown;
    buffer->capacity = capacity;
    return KT_LEAF_OK;
}

static int kt_buffer_append(kt_buffer *buffer, const char *value,
                            size_t length, kt_leaf_error *error)
{
    int status = kt_buffer_reserve(buffer, length, error);
    if (status != KT_LEAF_OK) {
        return status;
    }
    if (length != 0) {
        memcpy(buffer->data + buffer->length, value, length);
    }
    buffer->length += length;
    buffer->data[buffer->length] = '\0';
    return KT_LEAF_OK;
}

static int kt_buffer_append_cstr(kt_buffer *buffer, const char *value,
                                 kt_leaf_error *error)
{
    return kt_buffer_append(buffer, value, strlen(value), error);
}

static int kt_buffer_append_char(kt_buffer *buffer, char value,
                                 kt_leaf_error *error)
{
    return kt_buffer_append(buffer, &value, 1, error);
}

static int kt_buffer_append_format(kt_buffer *buffer, kt_leaf_error *error,
                                   const char *format, ...)
{
    va_list arguments;
    va_list copy;
    int needed;
    int status;

    va_start(arguments, format);
    va_copy(copy, arguments);
    needed = vsnprintf(NULL, 0, format, copy);
    va_end(copy);
    if (needed < 0) {
        va_end(arguments);
        return kt_leaf_error_set(error, KT_LEAF_ERR_INVALID,
                                 "kt: could not format text");
    }
    status = kt_buffer_reserve(buffer, (size_t)needed, error);
    if (status != KT_LEAF_OK) {
        va_end(arguments);
        return status;
    }
    vsnprintf(buffer->data + buffer->length,
              buffer->capacity - buffer->length, format, arguments);
    va_end(arguments);
    buffer->length += (size_t)needed;
    return KT_LEAF_OK;
}

static char *kt_buffer_steal(kt_buffer *buffer)
{
    char *data = buffer->data;
    buffer->data = NULL;
    buffer->length = 0;
    buffer->capacity = 0;
    return data ? data : kt_strdup("", NULL);
}

/* -------------------------------------------------------------- errors */

void kt_leaf_error_clear(kt_leaf_error *error)
{
    if (error != NULL) {
        error->code = KT_LEAF_OK;
        error->message[0] = '\0';
    }
}

int kt_leaf_error_set(kt_leaf_error *error, int code, const char *format, ...)
{
    if (error != NULL) {
        va_list arguments;
        error->code = code;
        va_start(arguments, format);
        vsnprintf(error->message, sizeof(error->message), format, arguments);
        va_end(arguments);
    }
    return code;
}

/* -------------------------------------------------------------- sha256 */

static const uint32_t kt_sha256_constants[64] = {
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

static uint32_t kt_rotr(uint32_t value, unsigned shift)
{
    return (value >> shift) | (value << (32u - shift));
}

static void kt_sha256_transform(uint32_t state[8], const unsigned char block[64])
{
    uint32_t words[64];
    uint32_t a, b, c, d, e, f, g, h;
    unsigned index;

    for (index = 0; index < 16; index++) {
        words[index] = ((uint32_t)block[index * 4] << 24)
                     | ((uint32_t)block[index * 4 + 1] << 16)
                     | ((uint32_t)block[index * 4 + 2] << 8)
                     | (uint32_t)block[index * 4 + 3];
    }
    for (index = 16; index < 64; index++) {
        uint32_t s0 = kt_rotr(words[index - 15], 7)
                    ^ kt_rotr(words[index - 15], 18)
                    ^ (words[index - 15] >> 3);
        uint32_t s1 = kt_rotr(words[index - 2], 17)
                    ^ kt_rotr(words[index - 2], 19)
                    ^ (words[index - 2] >> 10);
        words[index] = words[index - 16] + s0 + words[index - 7] + s1;
    }

    a = state[0];
    b = state[1];
    c = state[2];
    d = state[3];
    e = state[4];
    f = state[5];
    g = state[6];
    h = state[7];

    for (index = 0; index < 64; index++) {
        uint32_t s1 = kt_rotr(e, 6) ^ kt_rotr(e, 11) ^ kt_rotr(e, 25);
        uint32_t choice = (e & f) ^ (~e & g);
        uint32_t temp1 = h + s1 + choice + kt_sha256_constants[index] + words[index];
        uint32_t s0 = kt_rotr(a, 2) ^ kt_rotr(a, 13) ^ kt_rotr(a, 22);
        uint32_t majority = (a & b) ^ (a & c) ^ (b & c);
        uint32_t temp2 = s0 + majority;

        h = g;
        g = f;
        f = e;
        e = d + temp1;
        d = c;
        c = b;
        b = a;
        a = temp1 + temp2;
    }

    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
    state[5] += f;
    state[6] += g;
    state[7] += h;
}

void kt_leaf_sha256_hex(const void *data, size_t length, char out[65])
{
    static const char hex[] = "0123456789abcdef";
    const unsigned char *bytes = data;
    uint32_t state[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u
    };
    unsigned char block[64];
    uint64_t bits = (uint64_t)length * 8u;
    size_t offset = 0;
    size_t remaining;
    unsigned index;

    while (length - offset >= 64) {
        kt_sha256_transform(state, bytes + offset);
        offset += 64;
    }
    remaining = length - offset;
    memset(block, 0, sizeof(block));
    if (remaining != 0) {
        memcpy(block, bytes + offset, remaining);
    }
    block[remaining] = 0x80;
    if (remaining >= 56) {
        kt_sha256_transform(state, block);
        memset(block, 0, sizeof(block));
    }
    for (index = 0; index < 8; index++) {
        block[63 - index] = (unsigned char)(bits & 0xffu);
        bits >>= 8;
    }
    kt_sha256_transform(state, block);

    for (index = 0; index < 8; index++) {
        out[index * 8]     = hex[(state[index] >> 28) & 0xfu];
        out[index * 8 + 1] = hex[(state[index] >> 24) & 0xfu];
        out[index * 8 + 2] = hex[(state[index] >> 20) & 0xfu];
        out[index * 8 + 3] = hex[(state[index] >> 16) & 0xfu];
        out[index * 8 + 4] = hex[(state[index] >> 12) & 0xfu];
        out[index * 8 + 5] = hex[(state[index] >> 8) & 0xfu];
        out[index * 8 + 6] = hex[(state[index] >> 4) & 0xfu];
        out[index * 8 + 7] = hex[state[index] & 0xfu];
    }
    out[64] = '\0';
}

/* ---------------------------------------------------------------- utf8 */

static int kt_utf8_continuation(unsigned char value)
{
    return (value & 0xc0u) == 0x80u;
}

int kt_leaf_utf8_valid(const char *data, size_t length)
{
    const unsigned char *bytes = (const unsigned char *)data;
    size_t index = 0;

    if (data == NULL) {
        return length == 0;
    }
    while (index < length) {
        unsigned char first = bytes[index];
        if (first < 0x80u) {
            index++;
            continue;
        }
        if (first >= 0xc2u && first <= 0xdfu) {
            if (index + 1 >= length || !kt_utf8_continuation(bytes[index + 1])) {
                return 0;
            }
            index += 2;
            continue;
        }
        if (first >= 0xe0u && first <= 0xefu) {
            unsigned char second;
            if (index + 2 >= length) {
                return 0;
            }
            second = bytes[index + 1];
            if (!kt_utf8_continuation(second) ||
                    (first == 0xe0u && second < 0xa0u) ||
                    (first == 0xedu && second > 0x9fu)) {
                return 0;
            }
            if (!kt_utf8_continuation(bytes[index + 2])) {
                return 0;
            }
            index += 3;
            continue;
        }
        if (first >= 0xf0u && first <= 0xf4u) {
            unsigned char second;
            if (index + 3 >= length) {
                return 0;
            }
            second = bytes[index + 1];
            if (!kt_utf8_continuation(second) ||
                    (first == 0xf0u && second < 0x90u) ||
                    (first == 0xf4u && second > 0x8fu)) {
                return 0;
            }
            if (!kt_utf8_continuation(bytes[index + 2]) ||
                    !kt_utf8_continuation(bytes[index + 3])) {
                return 0;
            }
            index += 4;
            continue;
        }
        return 0;
    }
    return 1;
}

/* --------------------------------------------------------- line iterator */

/*
 * Python splitlines(keepends=True) boundaries that matter for Markdown:
 * \n, \r\n, \r, \v, \f, \x1c-\x1e, U+0085, U+2028, U+2029.
 */
typedef struct {
    const char *text;
    size_t length;
    size_t position;
} kt_line_iterator;

static size_t kt_line_ending_length(const unsigned char *bytes, size_t length,
                                    size_t position)
{
    unsigned char value = bytes[position];
    if (value == '\r') {
        return (position + 1 < length && bytes[position + 1] == '\n') ? 2 : 1;
    }
    if (value == '\n' || value == '\v' || value == '\f' ||
            (value >= 0x1c && value <= 0x1e)) {
        return 1;
    }
    if (value == 0xc2u && position + 1 < length && bytes[position + 1] == 0x85u) {
        return 2;
    }
    if (value == 0xe2u && position + 2 < length &&
            bytes[position + 1] == 0x80u &&
            (bytes[position + 2] == 0xa8u || bytes[position + 2] == 0xa9u)) {
        return 3;
    }
    return 0;
}

static int kt_line_next(kt_line_iterator *iterator, const char **line,
                        size_t *line_length, size_t *content_length)
{
    const unsigned char *bytes = (const unsigned char *)iterator->text;
    size_t start = iterator->position;
    size_t position;
    size_t ending;

    if (start >= iterator->length) {
        return 0;
    }
    position = start;
    while (position < iterator->length) {
        ending = kt_line_ending_length(bytes, iterator->length, position);
        if (ending != 0) {
            *line = iterator->text + start;
            *line_length = position + ending - start;
            *content_length = position - start;
            iterator->position = position + ending;
            return 1;
        }
        position++;
    }
    *line = iterator->text + start;
    *line_length = iterator->length - start;
    *content_length = *line_length;
    iterator->position = iterator->length;
    return 1;
}

static int kt_line_is_blank(const char *line, size_t content_length)
{
    size_t index;
    for (index = 0; index < content_length; index++) {
        if (!isspace((unsigned char)line[index])) {
            return 0;
        }
    }
    return 1;
}

/* Leading spaces only, exactly as line.lstrip(" "). */
static size_t kt_indent(const char *line, size_t content_length)
{
    size_t index = 0;
    while (index < content_length && line[index] == ' ') {
        index++;
    }
    return index;
}

/*
 * Match (`{3,}|~{3,})(.*)$ against a content line already stripped of its
 * ending.  Returns 0 when the line does not start a fence marker.
 */
static int kt_fence_marker(const char *line, size_t length, char *character,
                           size_t *run, size_t *rest_offset)
{
    char marker;
    size_t index = 0;

    if (length == 0 || (line[0] != '`' && line[0] != '~')) {
        return 0;
    }
    marker = line[0];
    while (index < length && line[index] == marker) {
        index++;
    }
    if (index < 3) {
        return 0;
    }
    *character = marker;
    *run = index;
    *rest_offset = index;
    return 1;
}

static int kt_range_equals(const char *value, size_t length, const char *other)
{
    size_t other_length = strlen(other);
    return length == other_length && memcmp(value, other, length) == 0;
}

static int kt_range_case_equals(const char *value, size_t length,
                                const char *other)
{
    size_t other_length = strlen(other);
    return length == other_length &&
           strncasecmp(value, other, length) == 0;
}

/* Bounded substring search; the source lines are slices, not C strings. */
static const char *kt_find_bytes(const char *value, size_t length,
                                 const char *needle)
{
    size_t needle_length = strlen(needle);
    size_t position;

    if (needle_length == 0) {
        return value;
    }
    if (length < needle_length) {
        return NULL;
    }
    for (position = 0; position + needle_length <= length; position++) {
        if (memcmp(value + position, needle, needle_length) == 0) {
            return value + position;
        }
    }
    return NULL;
}

static int kt_range_strip_equals(const char *value, size_t length,
                                 const char *other)
{
    size_t begin = 0;
    size_t end = length;
    while (begin < end && isspace((unsigned char)value[begin])) {
        begin++;
    }
    while (end > begin && isspace((unsigned char)value[end - 1])) {
        end--;
    }
    return kt_range_equals(value + begin, end - begin, other);
}

/* ------------------------------------------------------- ISO 8601 parse */

static int kt_is_digit(char value)
{
    return value >= '0' && value <= '9';
}

static int kt_parse_digits(const char *value, size_t length, size_t *position,
                           int count, int *result)
{
    int number = 0;
    int index;
    if (*position + (size_t)count > length) {
        return 0;
    }
    for (index = 0; index < count; index++) {
        char digit = value[*position + (size_t)index];
        if (!kt_is_digit(digit)) {
            return 0;
        }
        number = number * 10 + (digit - '0');
    }
    *position += (size_t)count;
    *result = number;
    return 1;
}

static int kt_leap_year(int year)
{
    return (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
}

static int kt_days_in_month(int year, int month)
{
    static const int days[] = {
        31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31
    };
    if (month == 2 && kt_leap_year(year)) {
        return 29;
    }
    return days[month - 1];
}

static int64_t kt_days_from_civil(int year, int month, int day)
{
    int adjusted = year - (month <= 2 ? 1 : 0);
    int era = (adjusted >= 0 ? adjusted : adjusted - 399) / 400;
    unsigned year_of_era = (unsigned)(adjusted - era * 400);
    unsigned day_of_year = (unsigned)((153 * (month + (month > 2 ? -3 : 9)) + 2) / 5
                                      + day - 1);
    unsigned day_of_era = year_of_era * 365u + year_of_era / 4u
                        - year_of_era / 100u + day_of_year;
    return (int64_t)era * 146097 + (int64_t)day_of_era - 719468;
}

static int kt_parse_fraction(const char *value, size_t length, size_t *position,
                             double *fraction)
{
    double divisor = 1.0;
    double result = 0.0;
    size_t begin;

    if (*position >= length ||
            (value[*position] != '.' && value[*position] != ',')) {
        *fraction = 0.0;
        return 1;
    }
    (*position)++;
    begin = *position;
    while (*position < length && kt_is_digit(value[*position])) {
        divisor *= 10.0;
        result += (double)(value[*position] - '0') / divisor;
        (*position)++;
    }
    if (*position == begin) {
        return 0;
    }
    *fraction = result;
    return 1;
}

static int kt_parse_iso8601_internal(const char *value, double *epoch_seconds,
                                     int *has_timezone)
{
    size_t length;
    size_t position = 0;
    int year, month = 1, day = 1;
    int hour = 0, minute = 0, second = 0;
    int offset_seconds = 0;
    double fraction = 0.0;
    double offset_fraction = 0.0;
    int timezone = 0;

    if (value == NULL) {
        return 0;
    }
    length = strlen(value);
    if (length < 4 || !kt_is_digit(value[0])) {
        return 0;
    }
    if (!kt_parse_digits(value, length, &position, 4, &year)) {
        return 0;
    }
    if (position < length && value[position] == '-') {
        position++;
        if (!kt_parse_digits(value, length, &position, 2, &month)) {
            return 0;
        }
        if (position >= length || value[position] != '-') {
            return 0;
        }
        position++;
        if (!kt_parse_digits(value, length, &position, 2, &day)) {
            return 0;
        }
    } else {
        if (!kt_parse_digits(value, length, &position, 2, &month) ||
                !kt_parse_digits(value, length, &position, 2, &day)) {
            return 0;
        }
    }
    if (year < 1 || year > 9999 || month < 1 || month > 12 ||
            day < 1 || day > kt_days_in_month(year, month)) {
        return 0;
    }

    if (position < length) {
        /* fromisoformat accepts any single separator between date and time. */
        position++;
        if (!kt_parse_digits(value, length, &position, 2, &hour)) {
            return 0;
        }
        if (position < length && value[position] == ':') {
            position++;
            if (!kt_parse_digits(value, length, &position, 2, &minute)) {
                return 0;
            }
            if (position < length && value[position] == ':') {
                position++;
                if (!kt_parse_digits(value, length, &position, 2, &second)) {
                    return 0;
                }
                if (!kt_parse_fraction(value, length, &position, &fraction)) {
                    return 0;
                }
            } else if (position < length && kt_is_digit(value[position])) {
                if (!kt_parse_digits(value, length, &position, 2, &second)) {
                    return 0;
                }
                if (!kt_parse_fraction(value, length, &position, &fraction)) {
                    return 0;
                }
            } else {
                if (!kt_parse_fraction(value, length, &position, &fraction)) {
                    return 0;
                }
            }
        } else if (position < length && kt_is_digit(value[position])) {
            if (!kt_parse_digits(value, length, &position, 2, &minute)) {
                return 0;
            }
            if (position < length && kt_is_digit(value[position])) {
                if (!kt_parse_digits(value, length, &position, 2, &second)) {
                    return 0;
                }
            }
            if (!kt_parse_fraction(value, length, &position, &fraction)) {
                return 0;
            }
        } else {
            if (!kt_parse_fraction(value, length, &position, &fraction)) {
                return 0;
            }
        }
        if (hour > 23 || minute > 59 || second > 59) {
            return 0;
        }

        if (position < length && value[position] == 'Z') {
            position++;
            timezone = 1;
        } else if (position < length &&
                   (value[position] == '+' || value[position] == '-')) {
            int sign = value[position] == '-' ? -1 : 1;
            int offset_hour = 0, offset_minute = 0, offset_second = 0;
            position++;
            if (!kt_parse_digits(value, length, &position, 2, &offset_hour)) {
                return 0;
            }
            if (position < length && value[position] == ':') {
                position++;
                if (!kt_parse_digits(value, length, &position, 2,
                                     &offset_minute)) {
                    return 0;
                }
                if (position < length && value[position] == ':') {
                    position++;
                    if (!kt_parse_digits(value, length, &position, 2,
                                         &offset_second)) {
                        return 0;
                    }
                    if (!kt_parse_fraction(value, length, &position,
                                           &offset_fraction)) {
                        return 0;
                    }
                }
            } else if (position < length && kt_is_digit(value[position])) {
                if (!kt_parse_digits(value, length, &position, 2,
                                     &offset_minute)) {
                    return 0;
                }
                if (position < length && kt_is_digit(value[position])) {
                    if (!kt_parse_digits(value, length, &position, 2,
                                         &offset_second)) {
                        return 0;
                    }
                }
                if (!kt_parse_fraction(value, length, &position,
                                       &offset_fraction)) {
                    return 0;
                }
            }
            if (offset_hour >= 24 || offset_minute > 59 ||
                    offset_second > 59) {
                return 0;
            }
            offset_seconds = sign * (offset_hour * 3600 + offset_minute * 60
                                     + offset_second);
            offset_fraction *= (double)sign;
            timezone = 1;
        }
    }
    if (position != length) {
        return 0;
    }

    *epoch_seconds = (double)kt_days_from_civil(year, month, day) * 86400.0
                   + (double)hour * 3600.0 + (double)minute * 60.0
                   + (double)second + fraction
                   - (double)offset_seconds - offset_fraction;
    if (has_timezone != NULL) {
        *has_timezone = timezone;
    }
    return 1;
}

int kt_leaf_parse_iso8601(const char *value, double *epoch_seconds,
                          int *has_timezone, kt_leaf_error *error)
{
    int timezone = 0;
    if (value == NULL || epoch_seconds == NULL) {
        return kt_leaf_error_set(error, KT_LEAF_ERR_INVALID,
                                 "timestamp is required");
    }
    if (!kt_parse_iso8601_internal(value, epoch_seconds, &timezone)) {
        return kt_leaf_error_set(error, KT_LEAF_ERR_INVALID,
                                 "invalid ISO 8601 timestamp");
    }
    if (has_timezone != NULL) {
        *has_timezone = timezone;
    }
    return KT_LEAF_OK;
}

int kt_leaf_metadata_datetime(const char *value, const char *field,
                              double *epoch_seconds, kt_leaf_error *error)
{
    int timezone = 0;
    if (value == NULL || field == NULL || epoch_seconds == NULL) {
        return kt_leaf_error_set(error, KT_LEAF_ERR_INVALID,
                                 "timestamp and field are required");
    }
    if (!kt_parse_iso8601_internal(value, epoch_seconds, &timezone)) {
        return kt_leaf_error_set(error, KT_LEAF_ERR_INVALID,
                                 "%s must be ISO 8601", field);
    }
    if (!timezone) {
        return kt_leaf_error_set(error, KT_LEAF_ERR_INVALID,
                                 "%s must include a timezone", field);
    }
    return KT_LEAF_OK;
}

int kt_leaf_parse_duration(const char *value, double *seconds,
                           kt_leaf_error *error)
{
    static const struct {
        const char *word;
        double amount;
    } words[] = {
        {"one", 1.0}, {"two", 2.0}, {"three", 3.0}, {"four", 4.0},
        {"five", 5.0}, {"six", 6.0}, {"seven", 7.0}, {"eight", 8.0},
        {"nine", 9.0}, {"ten", 10.0}, {"eleven", 11.0}, {"twelve", 12.0}
    };
    size_t length;
    size_t position = 0;
    size_t start;
    double amount = 0.0;
    double multiplier;
    char unit;

    if (value == NULL) {
        return kt_leaf_error_set(error, KT_LEAF_ERR_INVALID,
                                 "expires_every must be a duration such as 14d, 2 weeks, or two weeks");
    }
    if (seconds == NULL) {
        return kt_leaf_error_set(error, KT_LEAF_ERR_INVALID,
                                 "duration output is required");
    }
    length = strlen(value);
    while (position < length && isspace((unsigned char)value[position])) {
        position++;
    }
    start = position;
    if (position < length && kt_is_digit(value[position])) {
        double integer = 0.0;
        while (position < length && kt_is_digit(value[position])) {
            integer = integer * 10.0 + (double)(value[position] - '0');
            position++;
        }
        amount = integer;
        if (position < length && value[position] == '.') {
            double fraction = 0.0;
            if (!kt_parse_fraction(value, length, &position, &fraction)) {
                return kt_leaf_error_set(error, KT_LEAF_ERR_INVALID,
                                         "expires_every must be a duration such as 14d, 2 weeks, or two weeks");
            }
            amount += fraction;
        }
    } else {
        size_t index;
        size_t word_length;
        int found = 0;
        for (index = 0; index < sizeof(words) / sizeof(words[0]); index++) {
            word_length = strlen(words[index].word);
            if (position + word_length <= length &&
                    strncasecmp(value + position, words[index].word,
                                word_length) == 0) {
                amount = words[index].amount;
                position += word_length;
                found = 1;
                break;
            }
        }
        if (!found) {
            return kt_leaf_error_set(error, KT_LEAF_ERR_INVALID,
                                     "expires_every must be a duration such as 14d, 2 weeks, or two weeks");
        }
    }
    if (position == start) {
        return kt_leaf_error_set(error, KT_LEAF_ERR_INVALID,
                                 "expires_every must be a duration such as 14d, 2 weeks, or two weeks");
    }
    while (position < length && isspace((unsigned char)value[position])) {
        position++;
    }
    start = position;
    while (position < length && isalpha((unsigned char)value[position])) {
        position++;
    }
    if (position == start) {
        return kt_leaf_error_set(error, KT_LEAF_ERR_INVALID,
                                 "expires_every must be a duration such as 14d, 2 weeks, or two weeks");
    }
    unit = (char)tolower((unsigned char)value[start]);
    if (!((position - start == 1 && (unit == 's' || unit == 'm' ||
                                     unit == 'h' || unit == 'd' ||
                                     unit == 'w')) ||
          kt_range_case_equals(value + start, position - start, "sec") ||
          kt_range_case_equals(value + start, position - start, "secs") ||
          kt_range_case_equals(value + start, position - start, "second") ||
          kt_range_case_equals(value + start, position - start, "seconds") ||
          kt_range_case_equals(value + start, position - start, "min") ||
          kt_range_case_equals(value + start, position - start, "mins") ||
          kt_range_case_equals(value + start, position - start, "minute") ||
          kt_range_case_equals(value + start, position - start, "minutes") ||
          kt_range_case_equals(value + start, position - start, "hour") ||
          kt_range_case_equals(value + start, position - start, "hours") ||
          kt_range_case_equals(value + start, position - start, "day") ||
          kt_range_case_equals(value + start, position - start, "days") ||
          kt_range_case_equals(value + start, position - start, "week") ||
          kt_range_case_equals(value + start, position - start, "weeks"))) {
        return kt_leaf_error_set(error, KT_LEAF_ERR_INVALID,
                                 "expires_every must be a duration such as 14d, 2 weeks, or two weeks");
    }
    while (position < length && isspace((unsigned char)value[position])) {
        position++;
    }
    if (position != length) {
        return kt_leaf_error_set(error, KT_LEAF_ERR_INVALID,
                                 "expires_every must be a duration such as 14d, 2 weeks, or two weeks");
    }
    switch (unit) {
    case 's': multiplier = 1.0; break;
    case 'm': multiplier = 60.0; break;
    case 'h': multiplier = 3600.0; break;
    case 'd': multiplier = 86400.0; break;
    default: multiplier = 604800.0; break;
    }
    *seconds = amount * multiplier;
    return KT_LEAF_OK;
}

/* ------------------------------------------------------------ metadata */

void kt_leaf_metadata_init(kt_leaf_metadata *metadata)
{
    metadata->fields = NULL;
    metadata->count = 0;
    metadata->capacity = 0;
}

void kt_leaf_metadata_free(kt_leaf_metadata *metadata)
{
    size_t index;
    if (metadata == NULL) {
        return;
    }
    for (index = 0; index < metadata->count; index++) {
        free(metadata->fields[index].key);
        free(metadata->fields[index].value);
    }
    free(metadata->fields);
    metadata->fields = NULL;
    metadata->count = 0;
    metadata->capacity = 0;
}

const char *kt_leaf_metadata_get(const kt_leaf_metadata *metadata,
                                 const char *key)
{
    size_t index;
    if (metadata == NULL || key == NULL) {
        return NULL;
    }
    for (index = 0; index < metadata->count; index++) {
        if (strcmp(metadata->fields[index].key, key) == 0) {
            return metadata->fields[index].value;
        }
    }
    return NULL;
}

int kt_leaf_metadata_remove(kt_leaf_metadata *metadata, const char *key)
{
    size_t index;
    if (metadata == NULL || key == NULL) {
        return 0;
    }
    for (index = 0; index < metadata->count; index++) {
        if (strcmp(metadata->fields[index].key, key) == 0) {
            free(metadata->fields[index].key);
            free(metadata->fields[index].value);
            memmove(&metadata->fields[index], &metadata->fields[index + 1],
                    (metadata->count - index - 1) * sizeof(kt_meta_field));
            metadata->count--;
            return 1;
        }
    }
    return 0;
}

int kt_leaf_metadata_set(kt_leaf_metadata *metadata, const char *key,
                         const char *value, kt_leaf_error *error)
{
    size_t index;
    char *key_copy;
    char *value_copy;

    if (key == NULL) {
        return kt_leaf_error_set(error, KT_LEAF_ERR_INVALID,
                                 "metadata key is required");
    }
    if (metadata == NULL) {
        return kt_leaf_error_set(error, KT_LEAF_ERR_INVALID,
                                 "metadata output is required");
    }
    if (value == NULL) {
        kt_leaf_metadata_remove(metadata, key);
        return KT_LEAF_OK;
    }
    for (index = 0; index < metadata->count; index++) {
        if (strcmp(metadata->fields[index].key, key) == 0) {
            value_copy = kt_strdup(value, error);
            if (value_copy == NULL) {
                return KT_LEAF_ERR_NOMEM;
            }
            free(metadata->fields[index].value);
            metadata->fields[index].value = value_copy;
            return KT_LEAF_OK;
        }
    }
    key_copy = kt_strdup(key, error);
    if (key_copy == NULL) {
        return KT_LEAF_ERR_NOMEM;
    }
    value_copy = kt_strdup(value, error);
    if (value_copy == NULL) {
        free(key_copy);
        return KT_LEAF_ERR_NOMEM;
    }
    if (metadata->count == metadata->capacity) {
        size_t capacity = metadata->capacity ? metadata->capacity * 2 : 8;
        kt_meta_field *grown = kt_realloc(metadata->fields,
                                          capacity * sizeof(kt_meta_field),
                                          error);
        if (grown == NULL) {
            free(key_copy);
            free(value_copy);
            return KT_LEAF_ERR_NOMEM;
        }
        metadata->fields = grown;
        metadata->capacity = capacity;
    }
    metadata->fields[metadata->count].key = key_copy;
    metadata->fields[metadata->count].value = value_copy;
    metadata->count++;
    return KT_LEAF_OK;
}

/* ------------------------------------------------------------- front matter */

static const char *const kt_leaf_fields[] = {
    "status", "revised_at", "checked_at", "expires_at",
    "expires_every", "verifiable", "name", "description"
};

/*
 * Locate front matter using \A---\s*\n(.*?)\n---\s*(?:\n|$).
 * Returns 0 without a complete block; otherwise content_start .. content_end
 * is the metadata group and *body_start follows the consumed trailing
 * whitespace (including the final newline).
 */
static int kt_find_front_matter(const char *text, size_t *content_start,
                                size_t *content_end, size_t *body_start)
{
    size_t length = strlen(text);
    size_t whitespace;
    size_t candidate;
    int failed = 1;

    if (length < 3 || memcmp(text, "---", 3) != 0) {
        return 0;
    }
    whitespace = 3;
    while (whitespace < length &&
            isspace((unsigned char)text[whitespace])) {
        whitespace++;
    }
    if (whitespace == 3) {
        return 0;
    }

    /*
     * \s* is greedy but backtracks until the rest of the pattern matches.  Try
     * the latest newline in the leading whitespace first, then earlier ones;
     * this reproduces the empty-metadata case "---\n\n---" without admitting
     * the unparseable "---\n---" form.
     */
    candidate = whitespace;
    while (candidate > 3) {
        size_t opening_newline = 0;
        size_t close = 0;
        size_t search;
        int matched = 0;

        candidate--;
        if (text[candidate] != '\n') {
            continue;
        }
        opening_newline = candidate;
        search = opening_newline + 1;
        while (search + 3 < length) {
            size_t after;
            size_t body;
            size_t scan;
            size_t position;
            int found_close = 0;

            for (position = search; position + 3 < length; position++) {
                if (text[position] == '\n' && text[position + 1] == '-' &&
                        text[position + 2] == '-' &&
                        text[position + 3] == '-') {
                    close = position;
                    found_close = 1;
                    break;
                }
            }
            if (!found_close) {
                break;
            }
            after = close + 4;
            scan = after;
            while (scan < length && isspace((unsigned char)text[scan])) {
                scan++;
            }
            if (scan == length) {
                body = scan;
                matched = 1;
            } else {
                size_t last = 0;
                int has_newline = 0;
                size_t inner;
                for (inner = after; inner < scan; inner++) {
                    if (text[inner] == '\n') {
                        last = inner;
                        has_newline = 1;
                    }
                }
                if (has_newline) {
                    body = last + 1;
                    matched = 1;
                }
            }
            if (matched) {
                *content_start = opening_newline + 1;
                *content_end = close;
                *body_start = body;
                break;
            }
            search = close + 1;
        }
        if (matched) {
            failed = 0;
            break;
        }
    }
    return failed ? 0 : 1;
}

/*
 * Find the first `^key:\s*([^\n]+)` in the metadata group.  \s* in the
 * reference implementation may cross newlines; preserving that detail costs
 * little and keeps malformed leaves behaving identically.
 */
static int kt_find_field_value(const char *header, size_t length,
                               const char *key, size_t *value_start,
                               size_t *value_length)
{
    size_t key_length = strlen(key);
    size_t position = 0;

    while (position <= length) {
        if ((position == 0 || header[position - 1] == '\n') &&
                position + key_length < length &&
                memcmp(header + position, key, key_length) == 0 &&
                header[position + key_length] == ':') {
            size_t scan = position + key_length + 1;
            while (scan < length && isspace((unsigned char)header[scan])) {
                scan++;
            }
            if (scan == length) {
                /*
                 * [^\n]+ backtracks \s* to the latest non-newline
                 * whitespace character; a run of only newlines cannot
                 * supply a value.
                 */
                size_t candidate = length;
                while (candidate > position + key_length + 1) {
                    candidate--;
                    if (header[candidate] != '\n') {
                        size_t end = candidate;
                        while (end < length && header[end] != '\n') {
                            end++;
                        }
                        *value_start = candidate;
                        *value_length = end - candidate;
                        return 1;
                    }
                }
            }
            if (scan < length) {
                size_t end = scan;
                while (end < length && header[end] != '\n') {
                    end++;
                }
                *value_start = scan;
                *value_length = end - scan;
                return 1;
            }
        }
        {
            const char *newline = memchr(header + position, '\n',
                                         length - position);
            if (newline == NULL) {
                break;
            }
            position = (size_t)(newline - header) + 1;
        }
    }
    return 0;
}

static char *kt_strip_value(const char *value, size_t length,
                            kt_leaf_error *error)
{
    size_t begin = 0;
    size_t end = length;

    while (begin < end && isspace((unsigned char)value[begin])) {
        begin++;
    }
    while (end > begin && isspace((unsigned char)value[end - 1])) {
        end--;
    }
    while (begin < end && (value[begin] == '"' || value[begin] == '\'')) {
        begin++;
    }
    while (end > begin && (value[end - 1] == '"' || value[end - 1] == '\'')) {
        end--;
    }
    return kt_strndup(value + begin, end - begin, error);
}

void kt_leaf_parts_init(kt_leaf_parts *parts)
{
    if (parts == NULL) {
        return;
    }
    kt_leaf_metadata_init(&parts->metadata);
    parts->body = NULL;
    parts->body_offset = 0;
}

void kt_leaf_parts_free(kt_leaf_parts *parts)
{
    if (parts == NULL) {
        return;
    }
    kt_leaf_metadata_free(&parts->metadata);
    free(parts->body);
    parts->body = NULL;
    parts->body_offset = 0;
}

int kt_leaf_parts_parse(const char *text, kt_leaf_parts *parts,
                        kt_leaf_error *error)
{
    size_t content_start = 0;
    size_t content_end = 0;
    size_t body_start = 0;
    size_t index;
    int status;

    if (text == NULL || parts == NULL) {
        if (parts != NULL) {
            kt_leaf_parts_init(parts);
        }
        return kt_leaf_error_set(error, KT_LEAF_ERR_INVALID,
                                 "leaf text is required");
    }
    kt_leaf_parts_init(parts);
    if (!kt_find_front_matter(text, &content_start, &content_end,
                              &body_start)) {
        parts->body = kt_strdup(text, error);
        parts->body_offset = 0;
        return parts->body == NULL ? KT_LEAF_ERR_NOMEM : KT_LEAF_OK;
    }
    for (index = 0; index < sizeof(kt_leaf_fields) / sizeof(kt_leaf_fields[0]);
            index++) {
        size_t value_start;
        size_t value_length;
        if (kt_find_field_value(text + content_start,
                                content_end - content_start,
                                kt_leaf_fields[index], &value_start,
                                &value_length)) {
            char *value = kt_strip_value(text + content_start + value_start,
                                         value_length, error);
            if (value == NULL) {
                kt_leaf_parts_free(parts);
                return KT_LEAF_ERR_NOMEM;
            }
            status = kt_leaf_metadata_set(&parts->metadata, kt_leaf_fields[index],
                                          value, error);
            free(value);
            if (status != KT_LEAF_OK) {
                kt_leaf_parts_free(parts);
                return status;
            }
        }
    }
    parts->body_offset = body_start;
    parts->body = kt_strdup(text + body_start, error);
    if (parts->body == NULL) {
        kt_leaf_parts_free(parts);
        return KT_LEAF_ERR_NOMEM;
    }
    return KT_LEAF_OK;
}

/* ------------------------------------------------------ metadata validation */

void kt_leaf_metadata_errors_init(kt_leaf_metadata_errors *errors)
{
    if (errors != NULL) {
        errors->items = NULL;
        errors->count = 0;
        errors->capacity = 0;
    }
}

void kt_leaf_metadata_errors_free(kt_leaf_metadata_errors *errors)
{
    size_t index;
    if (errors == NULL) {
        return;
    }
    for (index = 0; index < errors->count; index++) {
        free(errors->items[index].message);
    }
    free(errors->items);
    errors->items = NULL;
    errors->count = 0;
    errors->capacity = 0;
}

static int kt_metadata_errors_add(kt_leaf_metadata_errors *errors, int line,
                                  const char *message, kt_leaf_error *error)
{
    kt_leaf_metadata_error *grown;
    char *copy;

    if (errors->count == errors->capacity) {
        size_t capacity = errors->capacity ? errors->capacity * 2 : 8;
        grown = kt_realloc(errors->items, capacity * sizeof(*errors->items),
                           error);
        if (grown == NULL) {
            return KT_LEAF_ERR_NOMEM;
        }
        errors->items = grown;
        errors->capacity = capacity;
    }
    copy = kt_strdup(message, error);
    if (copy == NULL) {
        return KT_LEAF_ERR_NOMEM;
    }
    errors->items[errors->count].line = line;
    errors->items[errors->count].message = copy;
    errors->count++;
    return KT_LEAF_OK;
}

int kt_leaf_metadata_errors_parse(const char *text,
                                  kt_leaf_metadata_errors *errors,
                                  kt_leaf_error *error)
{
    size_t length;
    size_t close;
    size_t after;
    kt_line_iterator iterator;
    const char *line;
    size_t line_length;
    size_t content_length;
    int line_number = 2;
    int seen[sizeof(kt_leaf_fields) / sizeof(kt_leaf_fields[0])] = {0};
    int status;

    if (text == NULL || errors == NULL) {
        if (errors != NULL) {
            kt_leaf_metadata_errors_init(errors);
        }
        return kt_leaf_error_set(error, KT_LEAF_ERR_INVALID,
                                 "leaf text is required");
    }
    kt_leaf_metadata_errors_init(errors);
    if (strncmp(text, "---\n", 4) != 0) {
        return KT_LEAF_OK;
    }
    length = strlen(text);
    close = 0;
    after = 4;
    while (after + 3 < length) {
        size_t position;
        int found = 0;
        for (position = after; position + 3 < length; position++) {
            if (text[position] == '\n' && text[position + 1] == '-' &&
                    text[position + 2] == '-' && text[position + 3] == '-') {
                close = position;
                found = 1;
                break;
            }
        }
        if (!found) {
            close = 0;
            break;
        }
        if (close + 4 == length || text[close + 4] == '\n') {
            break;
        }
        after = close + 1;
        close = 0;
    }
    if (close == 0) {
        return kt_metadata_errors_add(errors, 1,
                                      "unclosed metadata front matter", error);
    }
    after = close + 4;
    if (after < length && text[after] != '\n') {
        return kt_metadata_errors_add(errors, 1,
                                      "unclosed metadata front matter", error);
    }

    iterator.text = text + 4;
    iterator.length = close - 4;
    iterator.position = 0;
    while (kt_line_next(&iterator, &line, &line_length, &content_length)) {
        size_t key_length = 0;
        size_t scan = 0;
        int field_index = -1;
        size_t index;
        char *value;

        (void)line_length;
        while (scan < content_length &&
                ((line[scan] >= 'a' && line[scan] <= 'z') ||
                 line[scan] == '_')) {
            scan++;
        }
        key_length = scan;
        if (key_length == 0 || scan >= content_length || line[scan] != ':') {
            status = kt_metadata_errors_add(errors, line_number,
                                            "unsupported metadata field or syntax",
                                            error);
            if (status != KT_LEAF_OK) {
                return status;
            }
            line_number++;
            continue;
        }
        for (index = 0; index < sizeof(kt_leaf_fields) /
                sizeof(kt_leaf_fields[0]); index++) {
            if (strlen(kt_leaf_fields[index]) == key_length &&
                    memcmp(kt_leaf_fields[index], line, key_length) == 0) {
                field_index = (int)index;
                break;
            }
        }
        if (field_index < 0) {
            status = kt_metadata_errors_add(errors, line_number,
                                            "unsupported metadata field or syntax",
                                            error);
            if (status != KT_LEAF_OK) {
                return status;
            }
            line_number++;
            continue;
        }
        scan++; /* ':' */
        while (scan < content_length &&
                (line[scan] == ' ' || line[scan] == '\t')) {
            scan++;
        }
        if (scan >= content_length) {
            if (scan > key_length + 1) {
                scan = content_length - 1;
            } else {
                status = kt_metadata_errors_add(errors, line_number,
                                                "unsupported metadata field or syntax",
                                                error);
                if (status != KT_LEAF_OK) {
                    return status;
                }
                line_number++;
                continue;
            }
        }
        if (seen[field_index]) {
            kt_buffer message;
            kt_buffer_init(&message);
            status = kt_buffer_append_format(&message, error,
                                             "duplicate metadata field: %s",
                                             kt_leaf_fields[field_index]);
            if (status == KT_LEAF_OK) {
                status = kt_metadata_errors_add(errors, line_number,
                                                message.data, error);
            }
            kt_buffer_free(&message);
            if (status != KT_LEAF_OK) {
                return status;
            }
        }
        seen[field_index] = 1;
        value = kt_strip_value(line + scan, content_length - scan, error);
        if (value == NULL) {
            return KT_LEAF_ERR_NOMEM;
        }
        if (field_index == 0 && strcmp(value, "green") != 0 &&
                strcmp(value, "yellow") != 0 &&
                strcmp(value, "brown") != 0) {
            status = kt_metadata_errors_add(errors, line_number,
                                            "status must be green, yellow, or brown",
                                            error);
            if (status != KT_LEAF_OK) {
                free(value);
                return status;
            }
        }
        if (field_index >= 1 && field_index <= 3) {
            double epoch;
            int timezone = 0;
            if (!kt_parse_iso8601_internal(value, &epoch, &timezone) ||
                    !timezone) {
                kt_buffer message;
                kt_buffer_init(&message);
                status = kt_buffer_append_format(
                    &message, error,
                    "%s must be an ISO 8601 timestamp with timezone",
                    kt_leaf_fields[field_index]);
                if (status == KT_LEAF_OK) {
                    status = kt_metadata_errors_add(errors, line_number,
                                                    message.data, error);
                }
                kt_buffer_free(&message);
                if (status != KT_LEAF_OK) {
                    free(value);
                    return status;
                }
            }
        }
        free(value);
        line_number++;
    }
    return KT_LEAF_OK;
}

/* ----------------------------------------------------- states and health */

const char *kt_leaf_state_name(kt_leaf_state state)
{
    switch (state) {
    case KT_LEAF_GREEN: return "green";
    case KT_LEAF_YELLOW: return "yellow";
    case KT_LEAF_BROWN: return "brown";
    }
    return "brown";
}

int kt_leaf_state_from_name(const char *name, kt_leaf_state *state)
{
    if (name == NULL || state == NULL) {
        return 0;
    }
    if (strcmp(name, "green") == 0) {
        *state = KT_LEAF_GREEN;
        return 1;
    }
    if (strcmp(name, "yellow") == 0) {
        *state = KT_LEAF_YELLOW;
        return 1;
    }
    if (strcmp(name, "brown") == 0) {
        *state = KT_LEAF_BROWN;
        return 1;
    }
    return 0;
}

int kt_leaf_state_rank(kt_leaf_state state)
{
    return (int)state;
}

kt_leaf_state kt_leaf_worse(kt_leaf_state first, kt_leaf_state second)
{
    return (int)first >= (int)second ? first : second;
}

void kt_leaf_health_init(kt_leaf_health *health)
{
    if (health != NULL) {
        health->state = KT_LEAF_GREEN;
        health->kind = KT_LEAF_HEALTH_GREEN;
        health->detail = NULL;
    }
}

void kt_leaf_health_free(kt_leaf_health *health)
{
    if (health != NULL) {
        free(health->detail);
        health->detail = NULL;
    }
}

int kt_leaf_lifecycle_state(const char *text, time_t now,
                            kt_leaf_state *state, kt_leaf_error *error)
{
    kt_leaf_parts parts;
    const char *expires_at;
    const char *expires_every;
    const char *checked_at;
    double expires = 0.0;
    int has_expires = 0;
    int status;

    if (text == NULL || state == NULL) {
        return kt_leaf_error_set(error, KT_LEAF_ERR_INVALID,
                                 "leaf text is required");
    }
    status = kt_leaf_parts_parse(text, &parts, error);
    if (status != KT_LEAF_OK) {
        return status;
    }
    if (kt_leaf_metadata_get(&parts.metadata, "status") != NULL &&
            strcmp(kt_leaf_metadata_get(&parts.metadata, "status"), "brown") == 0) {
        *state = KT_LEAF_BROWN;
        kt_leaf_parts_free(&parts);
        return KT_LEAF_OK;
    }

    expires_at = kt_leaf_metadata_get(&parts.metadata, "expires_at");
    expires_every = kt_leaf_metadata_get(&parts.metadata, "expires_every");
    checked_at = kt_leaf_metadata_get(&parts.metadata, "checked_at");

    if (expires_at != NULL && *expires_at != '\0') {
        double parsed;
        int timezone = 0;
        if (!kt_parse_iso8601_internal(expires_at, &parsed, &timezone) ||
                !timezone) {
            *state = KT_LEAF_YELLOW;
            kt_leaf_parts_free(&parts);
            return KT_LEAF_OK;
        }
        expires = parsed;
        has_expires = 1;
        if ((double)now >= expires && checked_at != NULL && *checked_at != '\0') {
            double checked;
            timezone = 0;
            if (!kt_parse_iso8601_internal(checked_at, &checked, &timezone) ||
                    !timezone) {
                *state = KT_LEAF_YELLOW;
                kt_leaf_parts_free(&parts);
                return KT_LEAF_OK;
            }
            if (checked >= expires) {
                has_expires = 0;
            }
        }
    }
    if (expires_every != NULL && *expires_every != '\0') {
        double checked;
        double duration;
        double periodic;
        int timezone = 0;
        if (checked_at == NULL || *checked_at == '\0') {
            *state = KT_LEAF_YELLOW;
            kt_leaf_parts_free(&parts);
            return KT_LEAF_OK;
        }
        if (!kt_parse_iso8601_internal(checked_at, &checked, &timezone) ||
                !timezone) {
            *state = KT_LEAF_YELLOW;
            kt_leaf_parts_free(&parts);
            return KT_LEAF_OK;
        }
        if (kt_leaf_parse_duration(expires_every, &duration, NULL) !=
                KT_LEAF_OK) {
            *state = KT_LEAF_YELLOW;
            kt_leaf_parts_free(&parts);
            return KT_LEAF_OK;
        }
        periodic = checked + duration;
        if (!has_expires || expires == 0.0 || periodic < expires) {
            expires = periodic;
        }
        has_expires = 1;
    }
    *state = (has_expires && (double)now >= expires)
           ? KT_LEAF_YELLOW : KT_LEAF_GREEN;
    kt_leaf_parts_free(&parts);
    return KT_LEAF_OK;
}

int kt_leaf_health_get(const char *text, time_t now, kt_leaf_health *health,
                       kt_leaf_error *error)
{
    kt_leaf_parts parts;
    kt_leaf_metadata_errors problems;
    kt_leaf_state state;
    const char *status;
    const char *expires_at;
    const char *expires_every;
    const char *checked_at;
    kt_buffer detail;
    int status_code;

    if (text == NULL || health == NULL) {
        if (health != NULL) {
            kt_leaf_health_init(health);
        }
        return kt_leaf_error_set(error, KT_LEAF_ERR_INVALID,
                                 "leaf text is required");
    }
    kt_leaf_health_init(health);
    kt_buffer_init(&detail);
    status_code = kt_leaf_parts_parse(text, &parts, error);
    if (status_code != KT_LEAF_OK) {
        return status_code;
    }
    status_code = kt_leaf_metadata_errors_parse(text, &problems, error);
    if (status_code != KT_LEAF_OK) {
        kt_leaf_parts_free(&parts);
        return status_code;
    }
    status = kt_leaf_metadata_get(&parts.metadata, "status");
    if (problems.count != 0 || (status != NULL && strcmp(status, "brown") == 0)) {
        state = KT_LEAF_BROWN;
    } else {
        status_code = kt_leaf_lifecycle_state(text, now, &state, error);
        if (status_code != KT_LEAF_OK) {
            kt_leaf_metadata_errors_free(&problems);
            kt_leaf_parts_free(&parts);
            return status_code;
        }
    }
    if (state == KT_LEAF_GREEN && status != NULL &&
            strcmp(status, "yellow") == 0) {
        state = KT_LEAF_YELLOW;
    }
    health->state = state;
    if (state == KT_LEAF_GREEN) {
        health->kind = KT_LEAF_HEALTH_GREEN;
        health->detail = kt_strdup("", error);
        status_code = health->detail == NULL ? KT_LEAF_ERR_NOMEM : KT_LEAF_OK;
    } else if (problems.count != 0) {
        size_t index;
        health->kind = KT_LEAF_HEALTH_MALFORMED;
        for (index = 0; index < problems.count; index++) {
            if (index != 0) {
                status_code = kt_buffer_append_cstr(&detail, "; ", error);
                if (status_code != KT_LEAF_OK) {
                    break;
                }
            }
            status_code = kt_buffer_append_format(
                &detail, error, "line %d: %s", problems.items[index].line,
                problems.items[index].message);
            if (status_code != KT_LEAF_OK) {
                break;
            }
        }
        if (status_code == KT_LEAF_OK) {
            health->detail = kt_buffer_steal(&detail);
        }
    } else if (state == KT_LEAF_BROWN) {
        health->kind = KT_LEAF_HEALTH_FALSIFIED;
        health->detail = kt_strdup("", error);
        status_code = health->detail == NULL ? KT_LEAF_ERR_NOMEM : KT_LEAF_OK;
    } else {
        expires_at = kt_leaf_metadata_get(&parts.metadata, "expires_at");
        expires_every = kt_leaf_metadata_get(&parts.metadata, "expires_every");
        checked_at = kt_leaf_metadata_get(&parts.metadata, "checked_at");
        if ((expires_at != NULL && *expires_at != '\0') ||
                (expires_every != NULL && *expires_every != '\0')) {
            const char *keys[3];
            const char *values[3];
            size_t index;
            size_t written = 0;
            keys[0] = "expires_at";
            values[0] = expires_at;
            keys[1] = "expires_every";
            values[1] = expires_every;
            keys[2] = "checked_at";
            values[2] = checked_at;
            health->kind = KT_LEAF_HEALTH_DUE;
            for (index = 0; index < 3; index++) {
                if (values[index] != NULL && *values[index] != '\0') {
                    if (written != 0) {
                        status_code = kt_buffer_append_cstr(&detail, ", ", error);
                        if (status_code != KT_LEAF_OK) {
                            break;
                        }
                    }
                    status_code = kt_buffer_append_format(
                        &detail, error, "%s=%s", keys[index], values[index]);
                    if (status_code != KT_LEAF_OK) {
                        break;
                    }
                    written++;
                }
            }
            if (status_code == KT_LEAF_OK) {
                health->detail = kt_buffer_steal(&detail);
            }
        } else {
            health->kind = KT_LEAF_HEALTH_MARKED;
            health->detail = kt_strdup("", error);
            status_code = health->detail == NULL ? KT_LEAF_ERR_NOMEM : KT_LEAF_OK;
        }
    }
    kt_buffer_free(&detail);
    kt_leaf_metadata_errors_free(&problems);
    kt_leaf_parts_free(&parts);
    return status_code;
}

int kt_leaf_lean(const char *text, const char *address, char **out,
                 kt_leaf_error *error)
{
    kt_leaf_health health;
    kt_leaf_parts parts;
    kt_buffer result;
    const char *body;
    int status;

    if (text == NULL || address == NULL || out == NULL) {
        return kt_leaf_error_set(error, KT_LEAF_ERR_INVALID,
                                 "leaf text and address are required");
    }
    if (kt_all_whitespace(text)) {
        *out = kt_strdup(text, error);
        return *out == NULL ? KT_LEAF_ERR_NOMEM : KT_LEAF_OK;
    }
    status = kt_leaf_health_get(text, time(NULL), &health, error);
    if (status != KT_LEAF_OK) {
        return status;
    }
    status = kt_leaf_parts_parse(text, &parts, error);
    if (status != KT_LEAF_OK) {
        kt_leaf_health_free(&health);
        return status;
    }
    body = parts.body;
    while (*body == '\n') {
        body++;
    }
    kt_buffer_init(&result);
    if (health.kind == KT_LEAF_HEALTH_MALFORMED) {
        status = kt_buffer_append_format(
            &result, error,
            "kt: BROWN leaf %s has malformed metadata (%s). STOP: report it to the user, diagnose and repair it (knowledgetrees.rewrite), then knowledgetrees.prove before other work.",
            address, health.detail);
    } else if (health.kind == KT_LEAF_HEALTH_FALSIFIED) {
        status = kt_buffer_append_format(
            &result, error,
            "kt: BROWN leaf %s: a proof failed or it was falsified. STOP: report it to the user, diagnose and repair it (knowledgetrees.rewrite), then knowledgetrees.prove before other work.",
            address);
    } else if (health.kind == KT_LEAF_HEALTH_DUE) {
        status = kt_buffer_append_format(
            &result, error,
            "kt: yellow leaf %s is due for re-verification (%s). Verify every claim against current evidence before relying on it, then confirm with knowledgetrees.renew (kt renew ADDRESS HASH) or repair it with knowledgetrees.rewrite.",
            address, health.detail);
    } else if (health.kind == KT_LEAF_HEALTH_MARKED) {
        status = kt_buffer_append_format(
            &result, error,
            "kt: yellow leaf %s is marked for re-verification. Verify every claim against current evidence before relying on it, then confirm with knowledgetrees.renew (kt renew ADDRESS HASH) or repair it with knowledgetrees.rewrite.",
            address);
    } else {
        status = KT_LEAF_OK;
    }
    if (status == KT_LEAF_OK) {
        if (health.kind != KT_LEAF_HEALTH_GREEN) {
            status = kt_buffer_append_cstr(&result, "\n\n", error);
        }
        if (status == KT_LEAF_OK) {
            status = kt_buffer_append_cstr(&result, body, error);
        }
    }
    kt_leaf_parts_free(&parts);
    kt_leaf_health_free(&health);
    if (status != KT_LEAF_OK) {
        kt_buffer_free(&result);
        return status;
    }
    *out = kt_buffer_steal(&result);
    return *out == NULL ? KT_LEAF_ERR_NOMEM : KT_LEAF_OK;
}

/* ------------------------------------------------------ front matter write */

static int kt_json_string(kt_buffer *buffer, const char *value,
                          kt_leaf_error *error)
{
    static const char hex[] = "0123456789abcdef";
    const unsigned char *bytes = (const unsigned char *)value;
    int status = kt_buffer_append_char(buffer, '"', error);
    if (status != KT_LEAF_OK) {
        return status;
    }
    while (*bytes != '\0') {
        unsigned char byte = *bytes++;
        if (byte == '"' || byte == '\\') {
            status = kt_buffer_append_char(buffer, '\\', error);
            if (status == KT_LEAF_OK) {
                status = kt_buffer_append_char(buffer, (char)byte, error);
            }
        } else if (byte == '\b' || byte == '\f' || byte == '\n' ||
                   byte == '\r' || byte == '\t') {
            char escape = byte == '\b' ? 'b'
                        : byte == '\f' ? 'f'
                        : byte == '\n' ? 'n'
                        : byte == '\r' ? 'r' : 't';
            status = kt_buffer_append_char(buffer, '\\', error);
            if (status == KT_LEAF_OK) {
                status = kt_buffer_append_char(buffer, escape, error);
            }
        } else if (byte < 0x20) {
            char encoded[7];
            encoded[0] = '\\';
            encoded[1] = 'u';
            encoded[2] = '0';
            encoded[3] = '0';
            encoded[4] = hex[(byte >> 4) & 0xfu];
            encoded[5] = hex[byte & 0xfu];
            encoded[6] = '\0';
            status = kt_buffer_append(buffer, encoded, 6, error);
        } else {
            status = kt_buffer_append_char(buffer, (char)byte, error);
        }
        if (status != KT_LEAF_OK) {
            return status;
        }
    }
    return kt_buffer_append_char(buffer, '"', error);
}

int kt_leaf_front_matter(const kt_leaf_metadata *metadata, char **out,
                         kt_leaf_error *error)
{
    kt_buffer buffer;
    size_t index;
    int status;

    if (metadata == NULL || out == NULL) {
        return kt_leaf_error_set(error, KT_LEAF_ERR_INVALID,
                                 "metadata is required");
    }
    kt_buffer_init(&buffer);
    for (index = 0; index < metadata->count; index++) {
        const char *key = metadata->fields[index].key;
        const char *value = metadata->fields[index].value;
        status = kt_buffer_append_format(&buffer, error, "%s: ", key);
        if (status != KT_LEAF_OK) {
            kt_buffer_free(&buffer);
            return status;
        }
        if (strcmp(key, "status") == 0) {
            status = kt_buffer_append_cstr(&buffer, value, error);
        } else {
            status = kt_json_string(&buffer, value, error);
        }
        if (status == KT_LEAF_OK) {
            status = kt_buffer_append_char(&buffer, '\n', error);
        }
        if (status != KT_LEAF_OK) {
            kt_buffer_free(&buffer);
            return status;
        }
    }
    *out = kt_buffer_steal(&buffer);
    return *out == NULL ? KT_LEAF_ERR_NOMEM : KT_LEAF_OK;
}

/* Replace the first ^key:.*$ line in header (without its newline). */
static char *kt_replace_header_line(const char *header, const char *prefix,
                                    const char *replacement,
                                    int *replaced, kt_leaf_error *error)
{
    size_t length = strlen(header);
    size_t prefix_length = strlen(prefix);
    size_t position = 0;

    *replaced = 0;
    while (position <= length) {
        if ((position == 0 || header[position - 1] == '\n') &&
                position + prefix_length <= length &&
                memcmp(header + position, prefix, prefix_length) == 0) {
            size_t end = position;
            kt_buffer buffer;
            int status;
            while (end < length && header[end] != '\n') {
                end++;
            }
            kt_buffer_init(&buffer);
            status = kt_buffer_append(&buffer, header, position, error);
            if (status == KT_LEAF_OK) {
                status = kt_buffer_append_cstr(&buffer, replacement, error);
            }
            if (status == KT_LEAF_OK) {
                status = kt_buffer_append(&buffer, header + end,
                                          length - end, error);
            }
            if (status != KT_LEAF_OK) {
                kt_buffer_free(&buffer);
                return NULL;
            }
            *replaced = 1;
            return kt_buffer_steal(&buffer);
        }
        {
            const char *newline = memchr(header + position, '\n',
                                         length - position);
            if (newline == NULL) {
                break;
            }
            position = (size_t)(newline - header) + 1;
        }
    }
    return kt_strdup(header, error);
}

int kt_leaf_set_status(const char *text, kt_leaf_state state, char **out,
                       kt_leaf_error *error)
{
    const char *source = text;
    char *prefixed = NULL;
    size_t length;
    size_t close = 0;
    size_t scan;
    char *header;
    char *replacement;
    char *new_header;
    const char *tail;
    int replaced = 0;
    int status;

    if (text == NULL || out == NULL) {
        return kt_leaf_error_set(error, KT_LEAF_ERR_INVALID,
                                 "leaf text is required");
    }
    if (strncmp(text, "---\n", 4) != 0) {
        kt_buffer initial;
        kt_buffer_init(&initial);
        status = kt_buffer_append_cstr(&initial, "---\n---\n\n", error);
        if (status == KT_LEAF_OK) {
            status = kt_buffer_append_cstr(&initial, text, error);
        }
        if (status != KT_LEAF_OK) {
            kt_buffer_free(&initial);
            return status;
        }
        prefixed = kt_buffer_steal(&initial);
        source = prefixed;
    }
    length = strlen(source);
    for (scan = 3; scan + 3 < length; scan++) {
        if (source[scan] == '\n' && source[scan + 1] == '-' &&
                source[scan + 2] == '-' && source[scan + 3] == '-') {
            close = scan;
            break;
        }
    }
    if (close == 0) {
        free(prefixed);
        return kt_leaf_error_set(error, KT_LEAF_ERR_IO,
                                 "cannot stamp status: unclosed metadata front matter");
    }
    header = kt_strndup(source + 4, close > 4 ? close - 4 : 0, error);
    if (header == NULL) {
        free(prefixed);
        return KT_LEAF_ERR_NOMEM;
    }
    replacement = NULL;
    {
        kt_buffer formatted;
        kt_buffer_init(&formatted);
        status = kt_buffer_append_format(&formatted, error, "status: %s",
                                        kt_leaf_state_name(state));
        if (status == KT_LEAF_OK) {
            replacement = kt_buffer_steal(&formatted);
        } else {
            kt_buffer_free(&formatted);
        }
    }
    if (status != KT_LEAF_OK) {
        free(header);
        free(prefixed);
        return status;
    }
    new_header = kt_replace_header_line(header, "status:", replacement,
                                        &replaced, error);
    free(replacement);
    if (new_header == NULL) {
        free(header);
        free(prefixed);
        return KT_LEAF_ERR_NOMEM;
    }
    if (!replaced) {
        kt_buffer built;
        kt_buffer_init(&built);
        status = kt_buffer_append_format(
            &built, error, "status: %s", kt_leaf_state_name(state));
        if (status == KT_LEAF_OK && header[0] != '\0') {
            status = kt_buffer_append_char(&built, '\n', error);
        }
        if (status == KT_LEAF_OK && header[0] != '\0') {
            status = kt_buffer_append_cstr(&built, header, error);
        }
        if (status != KT_LEAF_OK) {
            kt_buffer_free(&built);
            free(new_header);
            free(header);
            free(prefixed);
            return status;
        }
        free(new_header);
        new_header = kt_buffer_steal(&built);
    }
    free(header);
    tail = source + close + 4;
    while (*tail == '\r' || *tail == '\n') {
        tail++;
    }
    {
        kt_buffer result;
        kt_buffer_init(&result);
        status = kt_buffer_append_cstr(&result, "---\n", error);
        if (status == KT_LEAF_OK) {
            status = kt_buffer_append_cstr(&result, new_header, error);
        }
        if (status == KT_LEAF_OK) {
            status = kt_buffer_append_cstr(&result, "\n---\n\n", error);
        }
        if (status == KT_LEAF_OK) {
            status = kt_buffer_append_cstr(&result, tail, error);
        }
        free(new_header);
        free(prefixed);
        if (status != KT_LEAF_OK) {
            kt_buffer_free(&result);
            return status;
        }
        *out = kt_buffer_steal(&result);
    }
    return *out == NULL ? KT_LEAF_ERR_NOMEM : KT_LEAF_OK;
}

int kt_leaf_stamp_checked_at(const char *text, const char *timestamp,
                             char **out, kt_leaf_error *error)
{
    size_t length;
    size_t close = 0;
    size_t scan;
    char *header;
    char *replacement;
    char *new_header;
    kt_buffer formatted;
    int replaced = 0;
    int status;

    if (text == NULL || timestamp == NULL || out == NULL) {
        return kt_leaf_error_set(error, KT_LEAF_ERR_INVALID,
                                 "leaf text and timestamp are required");
    }
    length = strlen(text);
    for (scan = 3; scan + 3 < length; scan++) {
        if (text[scan] == '\n' && text[scan + 1] == '-' &&
                text[scan + 2] == '-' && text[scan + 3] == '-') {
            close = scan;
            break;
        }
    }
    if (close == 0) {
        return kt_leaf_error_set(error, KT_LEAF_ERR_IO,
                                 "cannot stamp check time: unclosed metadata front matter");
    }
    header = kt_strndup(text + 4, close > 4 ? close - 4 : 0, error);
    if (header == NULL) {
        return KT_LEAF_ERR_NOMEM;
    }
    kt_buffer_init(&formatted);
    status = kt_buffer_append_format(&formatted, error, "checked_at: '%s'",
                                    timestamp);
    replacement = status == KT_LEAF_OK ? kt_buffer_steal(&formatted) : NULL;
    if (status != KT_LEAF_OK) {
        kt_buffer_free(&formatted);
        free(header);
        return status;
    }
    new_header = kt_replace_header_line(header, "checked_at:", replacement,
                                        &replaced, error);
    free(replacement);
    if (new_header == NULL) {
        free(header);
        return KT_LEAF_ERR_NOMEM;
    }
    if (!replaced) {
        kt_buffer built;
        size_t header_length = strlen(header);
        while (header_length > 0 &&
                isspace((unsigned char)header[header_length - 1])) {
            header_length--;
        }
        kt_buffer_init(&built);
        status = kt_buffer_append(&built, header, header_length, error);
        if (status == KT_LEAF_OK && !kt_all_whitespace(header)) {
            status = kt_buffer_append_char(&built, '\n', error);
        }
        if (status == KT_LEAF_OK) {
            status = kt_buffer_append_format(&built, error,
                                             "checked_at: '%s'", timestamp);
        }
        free(new_header);
        if (status != KT_LEAF_OK) {
            kt_buffer_free(&built);
            free(header);
            return status;
        }
        new_header = kt_buffer_steal(&built);
    }
    free(header);
    {
        kt_buffer result;
        kt_buffer_init(&result);
        status = kt_buffer_append_cstr(&result, "---\n", error);
        if (status == KT_LEAF_OK) {
            status = kt_buffer_append_cstr(&result, new_header, error);
        }
        if (status == KT_LEAF_OK) {
            status = kt_buffer_append(&result, text + close,
                                      length - close, error);
        }
        free(new_header);
        if (status != KT_LEAF_OK) {
            kt_buffer_free(&result);
            return status;
        }
        *out = kt_buffer_steal(&result);
    }
    return *out == NULL ? KT_LEAF_ERR_NOMEM : KT_LEAF_OK;
}

/* Strip all leading and trailing CR/LF bytes only. */
static char *kt_strip_crlf_copy(const char *value, kt_leaf_error *error)
{
    size_t begin = 0;
    size_t end = strlen(value);
    while (value[begin] == '\r' || value[begin] == '\n') {
        begin++;
    }
    while (end > begin && (value[end - 1] == '\r' || value[end - 1] == '\n')) {
        end--;
    }
    return kt_strndup(value + begin, end - begin, error);
}

int kt_leaf_revised(const char *body, const char *original,
                    const char *revised_at,
                    const kt_leaf_metadata *lifecycle_fields,
                    unsigned clear_mask, int set_checked_now, char **out,
                    kt_leaf_error *error)
{
    static const char *const optional_keys[] = {
        "expires_at", "expires_every", "verifiable", "name", "description"
    };
    static const unsigned optional_masks[] = {
        KT_LEAF_CLEAR_EXPIRY, KT_LEAF_CLEAR_EXPIRY,
        KT_LEAF_CLEAR_VERIFIABLE, KT_LEAF_CLEAR_NAME,
        KT_LEAF_CLEAR_DESCRIPTION
    };
    kt_leaf_parts previous;
    kt_leaf_metadata fields;
    const char *status;
    const char *checked;
    char *stripped;
    char *front;
    kt_buffer result;
    size_t index;
    int status_code;

    if (body == NULL || original == NULL || revised_at == NULL || out == NULL) {
        return kt_leaf_error_set(error, KT_LEAF_ERR_INVALID,
                                 "body, original and revised_at are required");
    }
    status_code = kt_leaf_parts_parse(original, &previous, error);
    if (status_code != KT_LEAF_OK) {
        return status_code;
    }
    kt_leaf_metadata_init(&fields);
    status = kt_leaf_metadata_get(&previous.metadata, "status");
    status_code = kt_leaf_metadata_set(&fields, "status",
                                       status != NULL ? status : "green",
                                       error);
    if (status_code == KT_LEAF_OK) {
        status_code = kt_leaf_metadata_set(&fields, "revised_at", revised_at,
                                           error);
    }
    checked = kt_leaf_metadata_get(&previous.metadata, "checked_at");
    if (status_code == KT_LEAF_OK && checked != NULL) {
        status_code = kt_leaf_metadata_set(&fields, "checked_at", checked,
                                           error);
    }
    for (index = 0; status_code == KT_LEAF_OK &&
            index < sizeof(optional_keys) / sizeof(optional_keys[0]); index++) {
        const char *value;
        if ((clear_mask & optional_masks[index]) != 0) {
            continue;
        }
        value = kt_leaf_metadata_get(&previous.metadata, optional_keys[index]);
        if (value != NULL) {
            status_code = kt_leaf_metadata_set(&fields, optional_keys[index],
                                               value, error);
        }
    }
    if (status_code == KT_LEAF_OK && set_checked_now) {
        status_code = kt_leaf_metadata_set(&fields, "checked_at", revised_at,
                                           error);
    }
    if (status_code == KT_LEAF_OK && lifecycle_fields != NULL) {
        for (index = 0; index < lifecycle_fields->count; index++) {
            status_code = kt_leaf_metadata_set(
                &fields, lifecycle_fields->fields[index].key,
                lifecycle_fields->fields[index].value, error);
            if (status_code != KT_LEAF_OK) {
                break;
            }
        }
    }
    if (status_code == KT_LEAF_OK) {
        status_code = kt_leaf_front_matter(&fields, &front, error);
    } else {
        front = NULL;
    }
    kt_leaf_metadata_free(&fields);
    kt_leaf_parts_free(&previous);
    if (status_code != KT_LEAF_OK) {
        return status_code;
    }
    stripped = kt_strip_crlf_copy(body, error);
    if (stripped == NULL) {
        free(front);
        return KT_LEAF_ERR_NOMEM;
    }
    kt_buffer_init(&result);
    status_code = kt_buffer_append_cstr(&result, "---\n", error);
    if (status_code == KT_LEAF_OK) {
        status_code = kt_buffer_append_cstr(&result, front, error);
    }
    if (status_code == KT_LEAF_OK) {
        status_code = kt_buffer_append_cstr(&result, "---\n\n", error);
    }
    if (status_code == KT_LEAF_OK) {
        status_code = kt_buffer_append_cstr(&result, stripped, error);
    }
    if (status_code == KT_LEAF_OK) {
        status_code = kt_buffer_append_char(&result, '\n', error);
    }
    free(front);
    free(stripped);
    if (status_code != KT_LEAF_OK) {
        kt_buffer_free(&result);
        return status_code;
    }
    *out = kt_buffer_steal(&result);
    return *out == NULL ? KT_LEAF_ERR_NOMEM : KT_LEAF_OK;
}

/* --------------------------------------------------------------- audit */

static const char *const kt_audit_canonical[] = {
    "how/to/use/knowledgetrees.md",
    "how/should/an/agent/traverse/a/knowledge/tree.md",
    "how/to/add/knowledge/leaves.md",
    "how/to/maintain/a/knowledge/tree.md",
    "how/should/legacy/documents/be/ingested/into/a/knowledge/tree.md",
    "how/to/use/kt.md",
    "how/to/check/knowledgetree/proofs.md",
    "how/to/use/knowledgetree/hooks.md",
    "how/to/expose/structured/knowledge-tree/edits/across/local/agent/harnesses.md"
};

void kt_leaf_audit_result_init(kt_leaf_audit_result *result)
{
    size_t index;
    if (result == NULL) {
        return;
    }
    result->exempt = 0;
    result->word_count = 0;
    result->date_count = 0;
    result->severity = KT_LEAF_AUDIT_CLEAN;
    result->example_count = 0;
    for (index = 0; index < 3; index++) {
        result->examples[index] = NULL;
    }
}

void kt_leaf_audit_result_free(kt_leaf_audit_result *result)
{
    size_t index;
    if (result == NULL) {
        return;
    }
    for (index = 0; index < 3; index++) {
        free(result->examples[index]);
        result->examples[index] = NULL;
    }
    result->example_count = 0;
}

const char *kt_leaf_audit_severity_name(kt_leaf_audit_severity severity)
{
    switch (severity) {
    case KT_LEAF_AUDIT_CLEAN: return "clean";
    case KT_LEAF_AUDIT_SUSPECT: return "suspect";
    case KT_LEAF_AUDIT_QUITE_SUSPECT: return "quite-suspect";
    }
    return "suspect";
}

int kt_leaf_audit_is_canonical(const char *relative_path)
{
    size_t index;
    if (relative_path == NULL) {
        return 0;
    }
    for (index = 0; index < sizeof(kt_audit_canonical) /
            sizeof(kt_audit_canonical[0]); index++) {
        if (strcmp(relative_path, kt_audit_canonical[index]) == 0) {
            return 1;
        }
    }
    return 0;
}

/* Decode one UTF-8 code point; invalid bytes are returned as themselves. */
static size_t kt_utf8_codepoint(const char *text, uint32_t *codepoint)
{
    const unsigned char *bytes = (const unsigned char *)text;
    unsigned char first = bytes[0];
    if (first < 0x80u) {
        *codepoint = first;
        return 1;
    }
    if (first >= 0xc2u && first <= 0xdfu && bytes[1] != '\0' &&
            kt_utf8_continuation(bytes[1])) {
        *codepoint = ((uint32_t)(first & 0x1fu) << 6)
                   | (uint32_t)(bytes[1] & 0x3fu);
        return 2;
    }
    if (first >= 0xe0u && first <= 0xefu && bytes[1] != '\0' &&
            bytes[2] != '\0' &&
            kt_utf8_continuation(bytes[1]) &&
            kt_utf8_continuation(bytes[2])) {
        *codepoint = ((uint32_t)(first & 0x0fu) << 12)
                   | ((uint32_t)(bytes[1] & 0x3fu) << 6)
                   | (uint32_t)(bytes[2] & 0x3fu);
        return 3;
    }
    if (first >= 0xf0u && first <= 0xf4u && bytes[1] != '\0' &&
            bytes[2] != '\0' && bytes[3] != '\0' &&
            kt_utf8_continuation(bytes[1]) &&
            kt_utf8_continuation(bytes[2]) &&
            kt_utf8_continuation(bytes[3])) {
        *codepoint = ((uint32_t)(first & 0x07u) << 18)
                   | ((uint32_t)(bytes[1] & 0x3fu) << 12)
                   | ((uint32_t)(bytes[2] & 0x3fu) << 6)
                   | (uint32_t)(bytes[3] & 0x3fu);
        return 4;
    }
    *codepoint = first;
    return 1;
}

/*
 * Approximation of Python's Unicode [^\W_] (word characters except
 * underscore).  It covers Latin, Greek, Cyrillic, Hebrew, Arabic, Indic,
 * South-East Asian, kana, CJK and Hangul letters/digits, while excluding
 * general/aesthetic punctuation such as the right single quote that
 * BODY_WORDS treats as a word separator.
 */
static int kt_unicode_word(uint32_t codepoint)
{
    if (codepoint < 0x80u) {
        return isalnum((int)codepoint) != 0;
    }
    if (codepoint == 0x00aau || codepoint == 0x00b5u ||
            codepoint == 0x00bau ||
            (codepoint >= 0x00c0u && codepoint <= 0x00d6u) ||
            (codepoint >= 0x00d8u && codepoint <= 0x00f6u) ||
            (codepoint >= 0x00f8u && codepoint <= 0x00ffu) ||
            (codepoint >= 0x0100u && codepoint <= 0x024fu) ||
            (codepoint >= 0x0370u && codepoint <= 0x03ffu) ||
            (codepoint >= 0x0400u && codepoint <= 0x052fu) ||
            (codepoint >= 0x0590u && codepoint <= 0x05ffu) ||
            (codepoint >= 0x0600u && codepoint <= 0x06ffu) ||
            (codepoint >= 0x0900u && codepoint <= 0x0dffu) ||
            (codepoint >= 0x0e00u && codepoint <= 0x0effu) ||
            (codepoint >= 0x1e00u && codepoint <= 0x1effu) ||
            (codepoint >= 0x1f00u && codepoint <= 0x1fffu) ||
            (codepoint >= 0x3040u && codepoint <= 0x30ffu) ||
            (codepoint >= 0x3400u && codepoint <= 0x4dbfu) ||
            (codepoint >= 0x4e00u && codepoint <= 0x9fffu) ||
            (codepoint >= 0xac00u && codepoint <= 0xd7afu) ||
            (codepoint >= 0xf900u && codepoint <= 0xfaffu) ||
            (codepoint >= 0xff21u && codepoint <= 0xff3au) ||
            (codepoint >= 0xff41u && codepoint <= 0xff5au) ||
            (codepoint >= 0xff66u && codepoint <= 0xffdcu)) {
        return 1;
    }
    return 0;
}

/* Return 1 for a \w character (letters, digits, underscore) and its width. */
static int kt_word_at(const char *text, size_t position, size_t *width)
{
    uint32_t codepoint;
    unsigned char first = (unsigned char)text[position];
    size_t length;
    if (first >= 0x80u && first < 0xc0u) {
        *width = 1;
        return 0;
    }
    length = kt_utf8_codepoint(text + position, &codepoint);
    *width = length;
    if (length == 1 && first >= 0x80u) {
        return 1;
    }
    return codepoint == '_' || kt_unicode_word(codepoint);
}

/* Advance one complete UTF-8 character, never past the slice length. */
static size_t kt_next_character(const char *text, size_t length, size_t position)
{
    uint32_t codepoint;
    size_t step;
    if (position >= length) {
        return length;
    }
    step = kt_utf8_codepoint(text + position, &codepoint);
    if (position + step > length) {
        step = 1;
    }
    return position + step;
}

static int kt_word_before(const char *text, size_t position)
{
    size_t start;
    size_t width;
    if (position == 0) {
        return 1;
    }
    start = position - 1;
    while (start > 0 &&
            kt_utf8_continuation((unsigned char)text[start])) {
        start--;
    }
    return kt_word_at(text, start, &width);
}

/* Return 1 for a body word character and its UTF-8 width. */
static int kt_body_word_at(const char *body, size_t position, size_t *width)
{
    uint32_t codepoint;
    unsigned char first = (unsigned char)body[position];
    size_t length;
    if (first >= 0x80u && first < 0xc0u) {
        *width = 1;
        return 0;
    }
    length = kt_utf8_codepoint(body + position, &codepoint);
    *width = length;
    if (length == 1 && first >= 0x80u) {
        /* Invalid UTF-8: treat the byte as a word rather than stalling. */
        return 1;
    }
    return kt_unicode_word(codepoint);
}

static int kt_apostrophe_at(const char *body, size_t position)
{
    return (unsigned char)body[position] == 0xe2u &&
           body[position + 1] != '\0' &&
           (unsigned char)body[position + 1] == 0x80u &&
           body[position + 2] != '\0' &&
           (unsigned char)body[position + 2] == 0x99u;
}

int kt_leaf_word_count(const char *body, size_t *count, kt_leaf_error *error)
{
    size_t position = 0;
    size_t total = 0;

    if (body == NULL || count == NULL) {
        return kt_leaf_error_set(error, KT_LEAF_ERR_INVALID,
                                 "body is required");
    }
    while (body[position] != '\0') {
        size_t width = 0;
        if (kt_body_word_at(body, position, &width)) {
            total++;
            while (kt_body_word_at(body, position, &width)) {
                position += width;
            }
            for (;;) {
                int separator = body[position] == '\'' || body[position] == '-';
                size_t advance = separator ? 1 : 0;
                if (!separator && kt_apostrophe_at(body, position)) {
                    separator = 1;
                    advance = 3;
                }
                if (!separator ||
                        !kt_body_word_at(body, position + advance, &width)) {
                    break;
                }
                position += advance;
                while (kt_body_word_at(body, position, &width)) {
                    position += width;
                }
            }
        } else {
            position += width;
        }
    }
    *count = total;
    return KT_LEAF_OK;
}

/* Month names in the same alternation order as DATE_SHAPES. */
static const char *const kt_months[] = {
    "January", "February", "March", "April", "May", "June", "July",
    "August", "September", "October", "November", "December",
    "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep",
    "Sept", "Oct", "Nov", "Dec"
};

static int kt_ascii_case_equal(const char *value, const char *other,
                               size_t length)
{
    size_t index;
    for (index = 0; index < length; index++) {
        if (tolower((unsigned char)value[index]) !=
                tolower((unsigned char)other[index])) {
            return 0;
        }
    }
    return 1;
}

static int kt_match_month(const char *text, size_t length, size_t position,
                          size_t *month_length)
{
    size_t index;
    for (index = 0; index < sizeof(kt_months) / sizeof(kt_months[0]); index++) {
        size_t candidate = strlen(kt_months[index]);
        if (position + candidate <= length &&
                kt_ascii_case_equal(text + position, kt_months[index],
                                    candidate)) {
            *month_length = candidate;
            return 1;
        }
    }
    return 0;
}

static int kt_word_boundary_before(const char *text, size_t position)
{
    if (position == 0) {
        return 1;
    }
    return !kt_word_before(text, position);
}

static int kt_word_boundary_after(const char *text, size_t length,
                                  size_t position)
{
    size_t width;
    if (position >= length) {
        return 1;
    }
    return !kt_word_at(text, position, &width);
}

static int kt_match_date1(const char *text, size_t length, size_t position,
                          size_t *end)
{
    size_t scan = position;
    int digits;
    if (position > 0 && kt_is_digit(text[position - 1])) {
        return 0;
    }
    for (digits = 0; digits < 4; digits++) {
        if (scan >= length || !kt_is_digit(text[scan])) {
            return 0;
        }
        scan++;
    }
    if (scan >= length || (text[scan] != '-' && text[scan] != '/')) {
        return 0;
    }
    scan++;
    for (digits = 0; digits < 2; digits++) {
        if (scan >= length || !kt_is_digit(text[scan])) {
            if (digits == 0) {
                return 0;
            }
            break;
        }
        scan++;
    }
    if (scan < length && kt_is_digit(text[scan])) {
        return 0;
    }
    if (scan >= length || (text[scan] != '-' && text[scan] != '/')) {
        return 0;
    }
    scan++;
    for (digits = 0; digits < 2; digits++) {
        if (scan >= length || !kt_is_digit(text[scan])) {
            if (digits == 0) {
                return 0;
            }
            break;
        }
        scan++;
    }
    if (scan < length && kt_is_digit(text[scan])) {
        return 0;
    }
    *end = scan;
    return 1;
}

static int kt_match_ordinal(const char *text, size_t length, size_t position,
                            size_t *end)
{
    static const char *const suffixes[] = {"st", "nd", "rd", "th"};
    size_t index;
    for (index = 0; index < 4; index++) {
        size_t suffix = strlen(suffixes[index]);
        if (position + suffix <= length &&
                kt_ascii_case_equal(text + position, suffixes[index],
                                    suffix)) {
            *end = position + suffix;
            return 1;
        }
    }
    *end = position;
    return 0;
}

static int kt_match_date2(const char *text, size_t length, size_t position,
                          size_t *end)
{
    size_t scan = position;
    size_t month_length = 0;
    size_t day_start;
    size_t optional;

    if (!kt_word_boundary_before(text, position)) {
        return 0;
    }
    while (month_length == 0) {
        size_t candidate;
        if (!kt_match_month(text, length, scan, &candidate)) {
            return 0;
        }
        if (scan + candidate < length &&
                isspace((unsigned char)text[scan + candidate])) {
            month_length = candidate;
        } else {
            /* Try the next (possibly longer) month alternative. */
            size_t index;
            int advanced = 0;
            for (index = 0; index < sizeof(kt_months) / sizeof(kt_months[0]);
                    index++) {
                size_t length_candidate = strlen(kt_months[index]);
                if (length_candidate > candidate &&
                        scan + length_candidate <= length &&
                        kt_ascii_case_equal(text + scan, kt_months[index],
                                            length_candidate) &&
                        scan + length_candidate < length &&
                        isspace((unsigned char)text[scan + length_candidate])) {
                    month_length = length_candidate;
                    advanced = 1;
                    break;
                }
            }
            if (!advanced) {
                return 0;
            }
        }
    }
    scan += month_length;
    while (scan < length && isspace((unsigned char)text[scan])) {
        scan++;
    }
    day_start = scan;
    if (scan >= length || !kt_is_digit(text[scan])) {
        return 0;
    }
    scan++;
    if (scan < length && kt_is_digit(text[scan])) {
        scan++;
    }
    (void)day_start;
    if (!kt_match_ordinal(text, length, scan, &optional)) {
        optional = scan;
    }
    scan = optional;
    if (scan < length && text[scan] == ',') {
        scan++;
    }
    if (scan >= length || !isspace((unsigned char)text[scan])) {
        return 0;
    }
    while (scan < length && isspace((unsigned char)text[scan])) {
        scan++;
    }
    for (optional = 0; optional < 4; optional++) {
        if (scan >= length || !kt_is_digit(text[scan])) {
            return 0;
        }
        scan++;
    }
    if (!kt_word_boundary_after(text, length, scan)) {
        return 0;
    }
    *end = scan;
    return 1;
}

static int kt_match_date3(const char *text, size_t length, size_t position,
                          size_t *end)
{
    size_t scan = position;
    size_t optional;
    size_t month_length = 0;

    if (!kt_word_boundary_before(text, position)) {
        return 0;
    }
    if (scan >= length || !kt_is_digit(text[scan])) {
        return 0;
    }
    scan++;
    if (scan < length && kt_is_digit(text[scan])) {
        scan++;
    }
    if (!kt_match_ordinal(text, length, scan, &optional)) {
        optional = scan;
    }
    scan = optional;
    if (scan >= length || !isspace((unsigned char)text[scan])) {
        return 0;
    }
    while (scan < length && isspace((unsigned char)text[scan])) {
        scan++;
    }
    {
        int found = 0;
        size_t index;
        for (index = 0; index < sizeof(kt_months) / sizeof(kt_months[0]);
                index++) {
            size_t candidate = strlen(kt_months[index]);
            if (scan + candidate <= length &&
                    kt_ascii_case_equal(text + scan, kt_months[index],
                                        candidate) &&
                    scan + candidate < length &&
                    isspace((unsigned char)text[scan + candidate])) {
                month_length = candidate;
                found = 1;
                break;
            }
        }
        if (!found) {
            return 0;
        }
    }
    scan += month_length;
    while (scan < length && isspace((unsigned char)text[scan])) {
        scan++;
    }
    for (optional = 0; optional < 4; optional++) {
        if (scan >= length || !kt_is_digit(text[scan])) {
            return 0;
        }
        scan++;
    }
    if (!kt_word_boundary_after(text, length, scan)) {
        return 0;
    }
    *end = scan;
    return 1;
}

static int kt_scan_dates(const char *body, size_t *count,
                         kt_leaf_audit_result *examples,
                         kt_leaf_error *error)
{
    size_t length = strlen(body);
    size_t position = 0;
    size_t total = 0;

    while (position < length) {
        size_t end = 0;
        if (!kt_match_date1(body, length, position, &end) &&
                !kt_match_date2(body, length, position, &end) &&
                !kt_match_date3(body, length, position, &end)) {
            position = kt_next_character(body, length, position);
            continue;
        }
        total++;
        if (examples != NULL && examples->example_count < 3) {
            size_t index;
            int duplicate = 0;
            char *example = kt_strndup(body + position, end - position, error);
            if (example == NULL) {
                return KT_LEAF_ERR_NOMEM;
            }
            for (index = 0; index < examples->example_count; index++) {
                if (strcmp(examples->examples[index], example) == 0) {
                    duplicate = 1;
                    break;
                }
            }
            if (duplicate) {
                free(example);
            } else {
                examples->examples[examples->example_count++] = example;
            }
        }
        position = end;
    }
    *count = total;
    return KT_LEAF_OK;
}

int kt_leaf_date_count(const char *body, size_t *count,
                       kt_leaf_audit_result *examples, kt_leaf_error *error)
{
    if (body == NULL || count == NULL) {
        return kt_leaf_error_set(error, KT_LEAF_ERR_INVALID,
                                 "body is required");
    }
    return kt_scan_dates(body, count, examples, error);
}

int kt_leaf_audit(const char *relative_path, const char *body,
                  kt_leaf_audit_result *result, kt_leaf_error *error)
{
    size_t count;
    int status;

    if (body == NULL || result == NULL) {
        if (result != NULL) {
            kt_leaf_audit_result_init(result);
        }
        return kt_leaf_error_set(error, KT_LEAF_ERR_INVALID,
                                 "body is required");
    }
    kt_leaf_audit_result_init(result);
    if (kt_leaf_audit_is_canonical(relative_path)) {
        result->exempt = 1;
        return KT_LEAF_OK;
    }
    status = kt_leaf_word_count(body, &result->word_count, error);
    if (status != KT_LEAF_OK) {
        return status;
    }
    status = kt_scan_dates(body, &count, result, error);
    if (status != KT_LEAF_OK) {
        kt_leaf_audit_result_free(result);
        return status;
    }
    result->date_count = count;
    if (count < KT_LEAF_AUDIT_DATE_MIN &&
            result->word_count <= KT_LEAF_AUDIT_WORD_LIMIT) {
        result->severity = KT_LEAF_AUDIT_CLEAN;
    } else if (count >= KT_LEAF_AUDIT_DATE_MIN) {
        result->severity = KT_LEAF_AUDIT_QUITE_SUSPECT;
    } else {
        result->severity = KT_LEAF_AUDIT_SUSPECT;
    }
    return KT_LEAF_OK;
}

/* --------------------------------------------------------------- proofs */

void kt_leaf_proofs_init(kt_leaf_proofs *proofs)
{
    if (proofs != NULL) {
        proofs->items = NULL;
        proofs->count = 0;
        proofs->capacity = 0;
    }
}

void kt_leaf_proofs_free(kt_leaf_proofs *proofs)
{
    size_t index;
    if (proofs == NULL) {
        return;
    }
    for (index = 0; index < proofs->count; index++) {
        free(proofs->items[index].marker);
        free(proofs->items[index].assertion);
        free(proofs->items[index].fence);
    }
    free(proofs->items);
    proofs->items = NULL;
    proofs->count = 0;
    proofs->capacity = 0;
}

static int kt_proofs_add(kt_leaf_proofs *proofs, size_t marker_index,
                         const char *marker, const char *assertion,
                         size_t assertion_length, const char *fence,
                         size_t fence_length, kt_leaf_error *error)
{
    kt_leaf_proof *grown;
    kt_leaf_proof *record;

    if (proofs->count == proofs->capacity) {
        size_t capacity = proofs->capacity ? proofs->capacity * 2 : 8;
        grown = kt_realloc(proofs->items, capacity * sizeof(*proofs->items),
                           error);
        if (grown == NULL) {
            return KT_LEAF_ERR_NOMEM;
        }
        proofs->items = grown;
        proofs->capacity = capacity;
    }
    record = &proofs->items[proofs->count];
    memset(record, 0, sizeof(*record));
    record->marker_index = marker_index;
    record->marker = kt_strdup(marker, error);
    record->eligible = assertion != NULL && fence != NULL;
    if (record->marker == NULL) {
        return KT_LEAF_ERR_NOMEM;
    }
    if (assertion != NULL) {
        record->assertion = kt_strndup(assertion, assertion_length, error);
        if (record->assertion == NULL) {
            free(record->marker);
            record->marker = NULL;
            return KT_LEAF_ERR_NOMEM;
        }
    }
    if (fence != NULL) {
        record->fence = kt_strndup(fence, fence_length, error);
        if (record->fence == NULL) {
            free(record->marker);
            free(record->assertion);
            record->marker = NULL;
            record->assertion = NULL;
            return KT_LEAF_ERR_NOMEM;
        }
    }
    proofs->count++;
    return KT_LEAF_OK;
}

typedef struct {
    const char *start;
    size_t length;
    size_t content_length;
} kt_line_slice;

int kt_leaf_proof_records(const char *text, kt_leaf_proofs *proofs,
                          kt_leaf_error *error)
{
    kt_line_iterator iterator;
    kt_line_slice *lines = NULL;
    size_t line_count = 0;
    size_t line_capacity = 0;
    size_t index = 0;
    int status = KT_LEAF_OK;

    if (text == NULL || proofs == NULL) {
        if (proofs != NULL) {
            kt_leaf_proofs_init(proofs);
        }
        return kt_leaf_error_set(error, KT_LEAF_ERR_INVALID,
                                 "leaf text is required");
    }
    kt_leaf_proofs_init(proofs);
    iterator.text = text;
    iterator.length = strlen(text);
    iterator.position = 0;
    for (;;) {
        const char *line;
        size_t line_length;
        size_t content_length;
        if (!kt_line_next(&iterator, &line, &line_length, &content_length)) {
            break;
        }
        if (line_count == line_capacity) {
            size_t capacity = line_capacity ? line_capacity * 2 : 32;
            kt_line_slice *grown = kt_realloc(lines,
                                              capacity * sizeof(*lines),
                                              error);
            if (grown == NULL) {
                free(lines);
                return KT_LEAF_ERR_NOMEM;
            }
            lines = grown;
            line_capacity = capacity;
        }
        lines[line_count].start = line;
        lines[line_count].length = line_length;
        lines[line_count].content_length = content_length;
        line_count++;
    }

    while (index < line_count) {
        const char *content = lines[index].start;
        size_t content_length = lines[index].content_length;
        if (content_length >= 3 && memcmp(content, "```", 3) == 0) {
            index++;
            while (index < line_count &&
                    !kt_range_strip_equals(lines[index].start,
                                           lines[index].content_length,
                                           "```")) {
                index++;
            }
        } else if (kt_range_equals(content, content_length, "Proof:")) {
            size_t marker_index = index;
            size_t previous = index;
            size_t start;
            size_t opening;
            int added = 0;

            while (previous > 0 &&
                    kt_line_is_blank(lines[previous - 1].start,
                                     lines[previous - 1].content_length)) {
                previous--;
            }
            if (previous == 0) {
                previous = (size_t)-1;
            } else {
                previous--;
            }
            start = previous == (size_t)-1 ? 0 : previous;
            if (previous != (size_t)-1) {
                while (start > 0 &&
                        !kt_line_is_blank(lines[start - 1].start,
                                          lines[start - 1].content_length)) {
                    start--;
                }
            }
            opening = marker_index + 1;
            while (opening < line_count &&
                    kt_line_is_blank(lines[opening].start,
                                     lines[opening].content_length)) {
                opening++;
            }
            if (previous != (size_t)-1 && opening < line_count) {
                int supported = kt_range_strip_equals(
                                    lines[opening].start,
                                    lines[opening].content_length, "```bash") ||
                                kt_range_strip_equals(
                                    lines[opening].start,
                                    lines[opening].content_length, "```sh") ||
                                kt_range_strip_equals(
                                    lines[opening].start,
                                    lines[opening].content_length, "```python") ||
                                kt_range_strip_equals(
                                    lines[opening].start,
                                    lines[opening].content_length, "```python3");
                if (supported) {
                    size_t closing = opening + 1;
                    while (closing < line_count &&
                            !kt_range_strip_equals(
                                lines[closing].start,
                                lines[closing].content_length, "```")) {
                        closing++;
                    }
                    if (closing < line_count) {
                        size_t assertion_length = 0;
                        size_t fence_length = 0;
                        size_t scan;
                        const char *assertion = lines[start].start;
                        const char *fence = lines[opening].start;
                        for (scan = start; scan <= previous; scan++) {
                            assertion_length += lines[scan].length;
                        }
                        for (scan = opening; scan <= closing; scan++) {
                            fence_length += lines[scan].length;
                        }
                        status = kt_proofs_add(proofs, marker_index, "Proof:",
                                               assertion, assertion_length,
                                               fence, fence_length, error);
                        if (status != KT_LEAF_OK) {
                            free(lines);
                            return status;
                        }
                        added = 1;
                        index = closing;
                    }
                }
            }
            if (!added) {
                status = kt_proofs_add(proofs, marker_index, "Proof:", NULL, 0,
                                       NULL, 0, error);
                if (status != KT_LEAF_OK) {
                    free(lines);
                    return status;
                }
            }
        }
        index++;
    }
    free(lines);
    return KT_LEAF_OK;
}

int kt_leaf_has_eligible_proof(const char *body, int *result,
                               kt_leaf_error *error)
{
    kt_leaf_proofs proofs;
    size_t index;
    int status;

    if (body == NULL || result == NULL) {
        return kt_leaf_error_set(error, KT_LEAF_ERR_INVALID,
                                 "body is required");
    }
    status = kt_leaf_proof_records(body, &proofs, error);
    if (status != KT_LEAF_OK) {
        return status;
    }
    *result = 0;
    for (index = 0; index < proofs.count; index++) {
        if (proofs.items[index].eligible) {
            *result = 1;
            break;
        }
    }
    kt_leaf_proofs_free(&proofs);
    return KT_LEAF_OK;
}

int kt_leaf_require_verifiable_proof(const char *body,
                                     const kt_leaf_metadata *fields,
                                     kt_leaf_error *error)
{
    const char *verifiable;
    int eligible = 0;
    int status;

    if (body == NULL || fields == NULL) {
        return kt_leaf_error_set(error, KT_LEAF_ERR_INVALID,
                                 "body and fields are required");
    }
    verifiable = kt_leaf_metadata_get(fields, "verifiable");
    if (verifiable == NULL || strcmp(verifiable, "true") != 0) {
        return KT_LEAF_OK;
    }
    status = kt_leaf_has_eligible_proof(body, &eligible, error);
    if (status != KT_LEAF_OK) {
        return status;
    }
    if (!eligible) {
        return kt_leaf_error_set(
            error, KT_LEAF_ERR_INVALID,
            "--verifiable requires at least one eligible proof in the answer body");
    }
    return KT_LEAF_OK;
}

/* ------------------------------------------------------------ inlining */

void kt_leaf_inline_directives_init(kt_inline_directives *directives)
{
    if (directives != NULL) {
        directives->items = NULL;
        directives->count = 0;
        directives->capacity = 0;
    }
}

void kt_leaf_inline_directives_free(kt_inline_directives *directives)
{
    size_t index;
    if (directives == NULL) {
        return;
    }
    for (index = 0; index < directives->count; index++) {
        free(directives->items[index].target);
    }
    free(directives->items);
    directives->items = NULL;
    directives->count = 0;
    directives->capacity = 0;
}

static int kt_directives_add(kt_inline_directives *directives, size_t line_index,
                             const char *target, size_t length,
                             kt_leaf_error *error)
{
    kt_inline_directive *grown;
    char *copy;

    if (directives->count == directives->capacity) {
        size_t capacity = directives->capacity ? directives->capacity * 2 : 8;
        grown = kt_realloc(directives->items,
                           capacity * sizeof(*directives->items), error);
        if (grown == NULL) {
            return KT_LEAF_ERR_NOMEM;
        }
        directives->items = grown;
        directives->capacity = capacity;
    }
    copy = kt_strndup(target, length, error);
    if (copy == NULL) {
        return KT_LEAF_ERR_NOMEM;
    }
    directives->items[directives->count].line_index = line_index;
    directives->items[directives->count].target = copy;
    directives->count++;
    return KT_LEAF_OK;
}

/* Parse `^ {0,3}!\[\[([^\[\]\r\n]+)\]\][ \t]*$` against a content line. */
static int kt_inline_line(const char *line, size_t length, const char **target,
                          size_t *target_length)
{
    size_t position = 0;
    size_t begin;
    size_t end;

    while (position < length && line[position] == ' ') {
        position++;
    }
    if (position > 3 || position + 3 > length ||
            memcmp(line + position, "![[", 3) != 0) {
        return 0;
    }
    position += 3;
    begin = position;
    while (position < length && line[position] != ']' &&
            line[position] != '[' && line[position] != '\r' &&
            line[position] != '\n') {
        position++;
    }
    if (position == begin || position + 2 > length ||
            line[position] != ']' || line[position + 1] != ']') {
        return 0;
    }
    end = position;
    position += 2;
    while (position < length && (line[position] == ' ' ||
                                 line[position] == '\t')) {
        position++;
    }
    if (position != length) {
        return 0;
    }
    while (begin < end && isspace((unsigned char)line[begin])) {
        begin++;
    }
    while (end > begin && isspace((unsigned char)line[end - 1])) {
        end--;
    }
    if (begin == end) {
        return 0;
    }
    *target = line + begin;
    *target_length = end - begin;
    return 1;
}

int kt_leaf_inline_directives_parse(const char *body,
                                    kt_inline_directives *directives,
                                    kt_leaf_error *error)
{
    kt_line_iterator iterator;
    const char *line;
    size_t line_length;
    size_t content_length;
    size_t line_index = 0;
    char fence = 0;
    size_t fence_run = 0;
    int comment = 0;
    int status;

    if (body == NULL || directives == NULL) {
        if (directives != NULL) {
            kt_leaf_inline_directives_init(directives);
        }
        return kt_leaf_error_set(error, KT_LEAF_ERR_INVALID,
                                 "leaf body is required");
    }
    kt_leaf_inline_directives_init(directives);
    iterator.text = body;
    iterator.length = strlen(body);
    iterator.position = 0;
    while (kt_line_next(&iterator, &line, &line_length, &content_length)) {
        size_t indent = kt_indent(line, content_length);
        (void)line_length;
        if (indent >= 4) {
            line_index++;
            continue;
        }
        if (fence != 0) {
            char marker = 0;
            size_t run = 0;
            size_t rest = 0;
            if (kt_fence_marker(line + indent, content_length - indent,
                                &marker, &run, &rest)) {
                size_t scan = rest;
                while (scan < content_length - indent &&
                        isspace((unsigned char)line[indent + scan])) {
                    scan++;
                }
                if (marker == fence && run >= fence_run &&
                        scan == content_length - indent) {
                    fence = 0;
                    fence_run = 0;
                }
            }
            line_index++;
            continue;
        }
        if (comment) {
            if (kt_find_bytes(line, content_length, "-->") != NULL) {
                comment = 0;
            }
            line_index++;
            continue;
        }
        {
            const char *open = kt_find_bytes(line, content_length, "<!--");
            if (open != NULL) {
                size_t open_offset = (size_t)(open - line);
                const char *close = kt_find_bytes(
                    line + open_offset + 4, content_length - open_offset - 4,
                    "-->");
                comment = close == NULL;
                line_index++;
                continue;
            }
        }
        {
            char marker = 0;
            size_t run = 0;
            size_t rest = 0;
            if (kt_fence_marker(line + indent, content_length - indent,
                                &marker, &run, &rest)) {
                fence = marker;
                fence_run = run;
                line_index++;
                continue;
            }
        }
        {
            const char *target;
            size_t target_length;
            int allowed_ending = line_length == content_length ||
                                 line[content_length] == '\n' ||
                                 (line[content_length] == '\r' &&
                                  content_length + 1 < line_length &&
                                  line[content_length + 1] == '\n');
            if (allowed_ending &&
                    kt_inline_line(line, content_length, &target,
                                   &target_length)) {
                status = kt_directives_add(directives, line_index, target,
                                           target_length, error);
                if (status != KT_LEAF_OK) {
                    return status;
                }
            }
        }
        line_index++;
    }
    return KT_LEAF_OK;
}

int kt_leaf_has_inline_directives(const char *body, int *result,
                                  kt_leaf_error *error)
{
    kt_inline_directives directives;
    int status;

    if (body == NULL || result == NULL) {
        return kt_leaf_error_set(error, KT_LEAF_ERR_INVALID,
                                 "leaf body is required");
    }
    status = kt_leaf_inline_directives_parse(body, &directives, error);
    if (status != KT_LEAF_OK) {
        return status;
    }
    *result = directives.count != 0;
    kt_leaf_inline_directives_free(&directives);
    return KT_LEAF_OK;
}

int kt_leaf_reject_rendered_inlines(const char *body, kt_leaf_error *error)
{
    kt_line_iterator iterator;
    const char *line;
    size_t line_length;
    size_t content_length;

    if (body == NULL) {
        return kt_leaf_error_set(error, KT_LEAF_ERR_INVALID,
                                 "leaf body is required");
    }
    iterator.text = body;
    iterator.length = strlen(body);
    iterator.position = 0;
    while (kt_line_next(&iterator, &line, &line_length, &content_length)) {
        (void)line_length;
        if ((content_length >= strlen(KT_LEAF_INLINE_START) &&
             memcmp(line, KT_LEAF_INLINE_START,
                    strlen(KT_LEAF_INLINE_START)) == 0) ||
                kt_range_equals(line, content_length, KT_LEAF_INLINE_END) ||
                kt_range_equals(line, content_length, KT_LEAF_REFS_START) ||
                kt_range_equals(line, content_length, KT_LEAF_REFS_END)) {
            return kt_leaf_error_set(
                error, KT_LEAF_ERR_INVALID,
                "generated inline regions cannot be stored; rewrite the unexpanded source (knowledgetrees.read raw=true or open --raw)");
        }
    }
    return KT_LEAF_OK;
}

/* -------------------------------------------------------- render state */

typedef struct {
    char *path;
    char *data;
    size_t length;
    dev_t device;
    ino_t inode;
} kt_render_cache_entry;

struct kt_render_state {
    size_t count;
    size_t bytes;
    kt_inline_record *inlines;
    size_t inline_count;
    size_t inline_capacity;
    kt_render_cache_entry *cache;
    size_t cache_count;
    size_t cache_capacity;
};

kt_render_state *kt_leaf_render_state_new(kt_leaf_error *error)
{
    kt_render_state *state = kt_alloc(sizeof(*state), error);
    if (state == NULL) {
        return NULL;
    }
    state->count = 0;
    state->bytes = 0;
    state->inlines = NULL;
    state->inline_count = 0;
    state->inline_capacity = 0;
    state->cache = NULL;
    state->cache_count = 0;
    state->cache_capacity = 0;
    return state;
}

void kt_leaf_render_state_free(kt_render_state *state)
{
    size_t index;
    if (state == NULL) {
        return;
    }
    for (index = 0; index < state->inline_count; index++) {
        free(state->inlines[index].address);
        free(state->inlines[index].revision);
    }
    free(state->inlines);
    for (index = 0; index < state->cache_count; index++) {
        free(state->cache[index].path);
        free(state->cache[index].data);
    }
    free(state->cache);
    free(state);
}

size_t kt_leaf_render_state_count(const kt_render_state *state)
{
    return state == NULL ? 0 : state->count;
}

size_t kt_leaf_render_state_bytes(const kt_render_state *state)
{
    return state == NULL ? 0 : state->bytes;
}

const kt_inline_record *
kt_leaf_render_state_inlines(const kt_render_state *state, size_t *count)
{
    if (count != NULL) {
        *count = state == NULL ? 0 : state->inline_count;
    }
    return state == NULL ? NULL : state->inlines;
}

static int kt_inline_record_add(kt_render_state *state, const char *address,
                                const char *revision, kt_leaf_error *error)
{
    kt_inline_record *grown;
    char *address_copy;
    char *revision_copy;

    if (state->inline_count == state->inline_capacity) {
        size_t capacity = state->inline_capacity ? state->inline_capacity * 2 : 8;
        grown = kt_realloc(state->inlines, capacity * sizeof(*state->inlines),
                           error);
        if (grown == NULL) {
            return KT_LEAF_ERR_NOMEM;
        }
        state->inlines = grown;
        state->inline_capacity = capacity;
    }
    address_copy = kt_strdup(address, error);
    if (address_copy == NULL) {
        return KT_LEAF_ERR_NOMEM;
    }
    revision_copy = kt_strdup(revision, error);
    if (revision_copy == NULL) {
        free(address_copy);
        return KT_LEAF_ERR_NOMEM;
    }
    state->inlines[state->inline_count].address = address_copy;
    state->inlines[state->inline_count].revision = revision_copy;
    state->inline_count++;
    return KT_LEAF_OK;
}

/* Read a whole file, NUL-terminating the returned buffer. */
static int kt_read_file(const char *path, char **data, size_t *length,
                        kt_leaf_error *error)
{
    FILE *stream;
    kt_buffer buffer;
    char chunk[8192];
    size_t read_count;
    int status;

    stream = fopen(path, "rb");
    if (stream == NULL) {
        return kt_leaf_error_set(error, KT_LEAF_ERR_IO,
                                 "kt: cannot read leaf: %s", strerror(errno));
    }
    kt_buffer_init(&buffer);
    while ((read_count = fread(chunk, 1, sizeof(chunk), stream)) != 0) {
        status = kt_buffer_append(&buffer, chunk, read_count, error);
        if (status != KT_LEAF_OK) {
            kt_buffer_free(&buffer);
            fclose(stream);
            return status;
        }
    }
    if (ferror(stream)) {
        kt_buffer_free(&buffer);
        fclose(stream);
        return kt_leaf_error_set(error, KT_LEAF_ERR_IO,
                                 "kt: cannot read leaf: %s", strerror(errno));
    }
    fclose(stream);
    if (buffer.data == NULL) {
        buffer.data = kt_strdup("", error);
        if (buffer.data == NULL) {
            return KT_LEAF_ERR_NOMEM;
        }
        buffer.length = 0;
    }
    *data = buffer.data;
    *length = buffer.length;
    return KT_LEAF_OK;
}

static int kt_resolver_read(const kt_leaf_resolver *resolver, const char *path,
                            char **data, size_t *length, kt_leaf_error *error)
{
    if (resolver != NULL && resolver->read != NULL) {
        return resolver->read(resolver->context, path, data, length, error);
    }
    return kt_read_file(path, data, length, error);
}

static int kt_resolver_resolve(const kt_leaf_resolver *resolver,
                               const char *owner_path, const char *value,
                               char **path, char **address,
                               kt_leaf_error *error)
{
    if (resolver == NULL || resolver->resolve == NULL) {
        return kt_leaf_error_set(error, KT_LEAF_ERR_INVALID,
                                 "kt: inline expansion requires an address resolver");
    }
    return resolver->resolve(resolver->context, owner_path, value, path,
                             address, error);
}

static int kt_resolver_address(const kt_leaf_resolver *resolver,
                               const char *path, char **address,
                               kt_leaf_error *error)
{
    if (resolver == NULL || resolver->address_for == NULL) {
        return kt_leaf_error_set(error, KT_LEAF_ERR_ACCESS,
                                 "kt: leaf address is unavailable");
    }
    return resolver->address_for(resolver->context, path, address, error);
}

static int kt_cache_find(kt_render_state *state, const char *path,
                         kt_render_cache_entry **entry)
{
    size_t index;
    for (index = 0; index < state->cache_count; index++) {
        if (strcmp(state->cache[index].path, path) == 0) {
            *entry = &state->cache[index];
            return 1;
        }
    }
    return 0;
}

static int kt_cache_store(kt_render_state *state, const char *path,
                          char *data, size_t length, dev_t device, ino_t inode,
                          kt_render_cache_entry **entry, kt_leaf_error *error)
{
    kt_render_cache_entry *grown;
    char *path_copy;

    if (state->cache_count == state->cache_capacity) {
        size_t capacity = state->cache_capacity ? state->cache_capacity * 2 : 8;
        grown = kt_realloc(state->cache, capacity * sizeof(*state->cache),
                           error);
        if (grown == NULL) {
            return KT_LEAF_ERR_NOMEM;
        }
        state->cache = grown;
        state->cache_capacity = capacity;
    }
    path_copy = kt_strdup(path, error);
    if (path_copy == NULL) {
        return KT_LEAF_ERR_NOMEM;
    }
    state->cache[state->cache_count].path = path_copy;
    state->cache[state->cache_count].data = data;
    state->cache[state->cache_count].length = length;
    state->cache[state->cache_count].device = device;
    state->cache[state->cache_count].inode = inode;
    *entry = &state->cache[state->cache_count];
    state->cache_count++;
    return KT_LEAF_OK;
}

typedef struct {
    dev_t device;
    ino_t inode;
} kt_identity;

static int kt_identity_in_stack(const kt_identity *stack, size_t stack_length,
                                dev_t device, ino_t inode)
{
    size_t index;
    for (index = 0; index < stack_length; index++) {
        if (stack[index].device == device && stack[index].inode == inode) {
            return 1;
        }
    }
    return 0;
}

static void kt_trim_trailing_newlines(char *value)
{
    size_t length = strlen(value);
    while (length > 0 && value[length - 1] == '\n') {
        value[--length] = '\0';
    }
}

static int kt_render_internal(const kt_leaf_resolver *resolver,
                              const char *path, const char *text, int lean,
                              kt_render_state *state, kt_identity *stack,
                              size_t stack_length, char **out,
                              kt_leaf_error *error);

static int kt_render_append_unavailable(kt_buffer *expanded,
                                        const char *line, size_t line_length,
                                        const char *reason,
                                        kt_leaf_error *error)
{
    int status = kt_buffer_append(expanded, line, line_length, error);
    if (status == KT_LEAF_OK) {
        status = kt_buffer_append_cstr(expanded, "\n" KT_LEAF_INLINE_START
                                       "unavailable -->\n", error);
    }
    if (status == KT_LEAF_OK) {
        status = kt_buffer_append_cstr(expanded, reason, error);
    }
    if (status == KT_LEAF_OK) {
        status = kt_buffer_append_cstr(expanded, "\n" KT_LEAF_INLINE_END "\n",
                                       error);
    }
    return status;
}

static int kt_render_mark_inline(const kt_leaf_resolver *resolver,
                                 const char *owner_path, const char *value,
                                 const char *line, size_t line_length,
                                 kt_render_state *state, kt_identity *stack,
                                 size_t stack_length, kt_buffer *expanded,
                                 kt_leaf_error *error)
{
    char *target_path = NULL;
    char *address = NULL;
    kt_render_cache_entry *entry = NULL;
    char *data = NULL;
    size_t data_length = 0;
    dev_t device = 0;
    ino_t inode = 0;
    char digest[65];
    char *inserted = NULL;
    int status;

    state->count++;
    if (state->count > KT_LEAF_INLINE_MAX_COUNT ||
            stack_length > KT_LEAF_INLINE_MAX_DEPTH) {
        return kt_leaf_error_set(
            error, KT_LEAF_ERR_LIMIT,
            "inline expansion limit exceeded; read the unexpanded source with open --raw");
    }
    status = kt_resolver_resolve(resolver, owner_path, value, &target_path,
                                 &address, error);
    if (status != KT_LEAF_OK) {
        const char *reason;
        if (status == KT_LEAF_ERR_NOMEM || status == KT_LEAF_ERR_LIMIT) {
            free(target_path);
            free(address);
            return status;
        }
        reason = status == KT_LEAF_ERR_INVALID
               ? "[Inline unavailable: invalid leaf address.]"
               : "[Inline unavailable: missing, unreadable or access restricted.]";
        free(target_path);
        free(address);
        kt_leaf_error_clear(error);
        return kt_render_append_unavailable(expanded, line, line_length,
                                            reason, error);
    }
    if (target_path == NULL) {
        free(address);
        kt_leaf_error_clear(error);
        return kt_render_append_unavailable(
            expanded, line, line_length,
            "[Inline unavailable: invalid leaf address.]", error);
    }
    if (address == NULL) {
        address = kt_strdup("", error);
        if (address == NULL) {
            free(target_path);
            return KT_LEAF_ERR_NOMEM;
        }
    }
    if (resolver != NULL && resolver->allowed != NULL &&
            !resolver->allowed(resolver->context, target_path)) {
        status = kt_leaf_error_set(error, KT_LEAF_ERR_ACCESS,
                                   "kt: requested leaf is unavailable");
    } else if (kt_cache_find(state, target_path, &entry)) {
        data = entry->data;
        data_length = entry->length;
        device = entry->device;
        inode = entry->inode;
    } else {
        struct stat information;
        char *owned = NULL;
        status = kt_resolver_read(resolver, target_path, &owned, &data_length,
                                  error);
        if (status == KT_LEAF_OK) {
            data = owned;
            if (stat(target_path, &information) != 0) {
                status = kt_leaf_error_set(error, KT_LEAF_ERR_IO,
                                           "kt: cannot stat leaf: %s",
                                           strerror(errno));
            }
        }
        if (status == KT_LEAF_OK) {
            device = information.st_dev;
            inode = information.st_ino;
            status = kt_cache_store(state, target_path, owned, data_length,
                                    device, inode, &entry, error);
            if (status == KT_LEAF_OK) {
                data = entry->data;
            } else {
                free(owned);
            }
        } else {
            free(owned);
            data = NULL;
        }
    }
    if (status != KT_LEAF_OK) {
        if (status == KT_LEAF_ERR_NOMEM) {
            free(target_path);
            free(address);
            return status;
        }
        kt_leaf_error_clear(error);
        free(target_path);
        free(address);
        return kt_render_append_unavailable(
            expanded, line, line_length,
            "[Inline unavailable: missing, unreadable or access restricted.]",
            error);
    }

    kt_leaf_sha256_hex(data, data_length, digest);
    status = kt_inline_record_add(state, address, digest, error);
    if (status != KT_LEAF_OK) {
        free(target_path);
        free(address);
        return status;
    }
    if (kt_identity_in_stack(stack, stack_length, device, inode)) {
        inserted = kt_strdup("[Circular inline reference stopped.]\n", error);
        if (inserted == NULL) {
            free(target_path);
            free(address);
            return KT_LEAF_ERR_NOMEM;
        }
    } else if (!kt_leaf_utf8_valid(data, data_length)) {
        status = kt_leaf_error_set(error, KT_LEAF_ERR_INVALID,
                                   "invalid UTF-8");
    } else {
        kt_identity next;
        next.device = device;
        next.inode = inode;
        stack[stack_length] = next;
        status = kt_render_internal(resolver, target_path, data, 1, state,
                                    stack, stack_length + 1, &inserted,
                                    error);
        if (status != KT_LEAF_OK) {
            free(target_path);
            free(address);
            return status;
        }
    }
    if (status != KT_LEAF_OK) {
        kt_leaf_error_clear(error);
        free(target_path);
        free(address);
        return kt_render_append_unavailable(
            expanded, line, line_length,
            "[Inline unavailable: missing, unreadable or access restricted.]",
            error);
    }
    if (inserted == NULL) {
        inserted = kt_strdup("", error);
        if (inserted == NULL) {
            free(target_path);
            free(address);
            return KT_LEAF_ERR_NOMEM;
        }
    }
    kt_trim_trailing_newlines(inserted);
    status = kt_buffer_append(expanded, line, line_length, error);
    if (status == KT_LEAF_OK) {
        status = kt_buffer_append_cstr(expanded, "\n" KT_LEAF_INLINE_START,
                                       error);
    }
    if (status == KT_LEAF_OK) {
        status = kt_buffer_append_cstr(expanded, address, error);
    }
    if (status == KT_LEAF_OK) {
        status = kt_buffer_append_cstr(expanded, " revision=", error);
    }
    if (status == KT_LEAF_OK) {
        status = kt_buffer_append_cstr(expanded, digest, error);
    }
    if (status == KT_LEAF_OK) {
        status = kt_buffer_append_cstr(expanded, " -->\n[Begin inline: ", error);
    }
    if (status == KT_LEAF_OK) {
        status = kt_buffer_append_cstr(expanded, address, error);
    }
    if (status == KT_LEAF_OK) {
        status = kt_buffer_append_cstr(expanded, "; revision=", error);
    }
    if (status == KT_LEAF_OK) {
        status = kt_buffer_append_cstr(expanded, digest, error);
    }
    if (status == KT_LEAF_OK) {
        status = kt_buffer_append_cstr(expanded, "]\n", error);
    }
    if (status == KT_LEAF_OK) {
        status = kt_buffer_append_cstr(expanded, inserted, error);
    }
    if (status == KT_LEAF_OK) {
        status = kt_buffer_append_cstr(expanded, "\n[End inline: ", error);
    }
    if (status == KT_LEAF_OK) {
        status = kt_buffer_append_cstr(expanded, address, error);
    }
    if (status == KT_LEAF_OK) {
        status = kt_buffer_append_cstr(expanded, "]\n" KT_LEAF_INLINE_END "\n",
                                       error);
    }
    free(inserted);
    free(target_path);
    free(address);
    return status;
}

static int kt_render_internal(const kt_leaf_resolver *resolver,
                              const char *path, const char *text, int lean,
                              kt_render_state *state, kt_identity *stack,
                              size_t stack_length, char **out,
                              kt_leaf_error *error)
{
    kt_leaf_parts parts;
    kt_inline_directives directives;
    kt_buffer expanded;
    kt_line_iterator iterator;
    const char *line;
    size_t line_length;
    size_t content_length;
    size_t line_index = 0;
    size_t directive_index = 0;
    int status;
    char *address = NULL;

    status = kt_leaf_parts_parse(text, &parts, error);
    if (status != KT_LEAF_OK) {
        return status;
    }
    status = kt_leaf_inline_directives_parse(parts.body, &directives, error);
    if (status != KT_LEAF_OK) {
        kt_leaf_parts_free(&parts);
        return status;
    }
    kt_buffer_init(&expanded);
    iterator.text = parts.body;
    iterator.length = strlen(parts.body);
    iterator.position = 0;
    while (kt_line_next(&iterator, &line, &line_length, &content_length)) {
        if (directive_index < directives.count &&
                directives.items[directive_index].line_index == line_index) {
            status = kt_render_mark_inline(
                resolver, path, directives.items[directive_index].target,
                line, content_length, state, stack, stack_length, &expanded,
                error);
            directive_index++;
            if (status != KT_LEAF_OK) {
                kt_buffer_free(&expanded);
                kt_leaf_inline_directives_free(&directives);
                kt_leaf_parts_free(&parts);
                return status;
            }
        } else {
            status = kt_buffer_append(&expanded, line, line_length, error);
            if (status != KT_LEAF_OK) {
                kt_buffer_free(&expanded);
                kt_leaf_inline_directives_free(&directives);
                kt_leaf_parts_free(&parts);
                return status;
            }
        }
        line_index++;
    }
    state->bytes += expanded.length;
    if (state->count != 0 && state->bytes > KT_LEAF_INLINE_MAX_BYTES) {
        kt_buffer_free(&expanded);
        kt_leaf_inline_directives_free(&directives);
        kt_leaf_parts_free(&parts);
        return kt_leaf_error_set(
            error, KT_LEAF_ERR_LIMIT,
            "inline expansion limit exceeded; read the unexpanded source with open --raw");
    }

    if (lean) {
        status = kt_resolver_address(resolver, path, &address, error);
        if (status != KT_LEAF_OK) {
            kt_buffer_free(&expanded);
            kt_leaf_inline_directives_free(&directives);
            kt_leaf_parts_free(&parts);
            return status;
        }
    }
    {
        kt_buffer result;
        const char *expanded_body = expanded.data ? expanded.data : "";
        const char *body_without_newlines = parts.body;
        size_t prefix_length;
        kt_buffer_init(&result);
        if (lean) {
            char *lean_text = NULL;
            status = kt_leaf_lean(text, address, &lean_text, error);
            if (status != KT_LEAF_OK) {
                kt_buffer_free(&result);
                kt_buffer_free(&expanded);
                free(address);
                kt_leaf_inline_directives_free(&directives);
                kt_leaf_parts_free(&parts);
                return status;
            }
            while (*body_without_newlines == '\n') {
                body_without_newlines++;
            }
            if (strlen(lean_text) >= strlen(body_without_newlines) &&
                    strcmp(lean_text + strlen(lean_text) -
                           strlen(body_without_newlines),
                           body_without_newlines) == 0) {
                prefix_length = strlen(lean_text) - strlen(body_without_newlines);
            } else {
                prefix_length = strlen(lean_text);
            }
            status = kt_buffer_append(&result, lean_text, prefix_length, error);
            free(lean_text);
            while (*expanded_body == '\n') {
                expanded_body++;
            }
        } else {
            if (strlen(text) >= strlen(parts.body) &&
                    strcmp(text + strlen(text) - strlen(parts.body),
                           parts.body) == 0) {
                prefix_length = strlen(text) - strlen(parts.body);
            } else {
                prefix_length = 0;
            }
            status = kt_buffer_append(&result, text, prefix_length, error);
        }
        if (status == KT_LEAF_OK) {
            status = kt_buffer_append_cstr(&result, expanded_body, error);
        }
        kt_buffer_free(&expanded);
        free(address);
        kt_leaf_inline_directives_free(&directives);
        kt_leaf_parts_free(&parts);
        if (status != KT_LEAF_OK) {
            kt_buffer_free(&result);
            return status;
        }
        *out = kt_buffer_steal(&result);
        return *out == NULL ? KT_LEAF_ERR_NOMEM : KT_LEAF_OK;
    }
}

int kt_leaf_render(const kt_leaf_resolver *resolver, const char *path,
                   const char *text, int lean, kt_render_state *state,
                   char **out, kt_leaf_error *error)
{
    struct stat information;
    kt_identity stack[KT_LEAF_INLINE_MAX_DEPTH + 2];

    if (path == NULL || text == NULL || state == NULL || out == NULL) {
        return kt_leaf_error_set(error, KT_LEAF_ERR_INVALID,
                                 "path, text and render state are required");
    }
    if (stat(path, &information) != 0) {
        return kt_leaf_error_set(error, KT_LEAF_ERR_IO,
                                 "kt: cannot stat leaf: %s", strerror(errno));
    }
    stack[0].device = information.st_dev;
    stack[0].inode = information.st_ino;
    return kt_render_internal(resolver, path, text, lean, state, stack, 1, out,
                              error);
}

int kt_leaf_show(const kt_leaf_resolver *resolver, const char *path,
                 const char *text, int lean, char **out,
                 kt_leaf_error *error)
{
    kt_leaf_parts parts;
    kt_inline_directives directives;
    int status;
    int has_directives;

    if (path == NULL || text == NULL || out == NULL) {
        return kt_leaf_error_set(error, KT_LEAF_ERR_INVALID,
                                 "path and text are required");
    }
    status = kt_leaf_parts_parse(text, &parts, error);
    if (status != KT_LEAF_OK) {
        return status;
    }
    status = kt_leaf_inline_directives_parse(parts.body, &directives, error);
    kt_leaf_parts_free(&parts);
    if (status != KT_LEAF_OK) {
        return status;
    }
    has_directives = directives.count != 0;
    kt_leaf_inline_directives_free(&directives);
    if (!has_directives) {
        if (!lean) {
            *out = kt_strdup(text, error);
            return *out == NULL ? KT_LEAF_ERR_NOMEM : KT_LEAF_OK;
        }
        {
            char *address = NULL;
            status = kt_resolver_address(resolver, path, &address, error);
            if (status != KT_LEAF_OK) {
                return status;
            }
            status = kt_leaf_lean(text, address, out, error);
            free(address);
            return status;
        }
    }
    {
        kt_render_state *state = kt_leaf_render_state_new(error);
        if (state == NULL) {
            return KT_LEAF_ERR_NOMEM;
        }
        status = kt_leaf_render(resolver, path, text, lean, state, out, error);
        kt_leaf_render_state_free(state);
        return status;
    }
}

/* ------------------------------------------------------------ references */

void kt_leaf_reference_list_init(kt_leaf_reference_list *references)
{
    if (references != NULL) {
        references->items = NULL;
        references->count = 0;
        references->capacity = 0;
    }
}

void kt_leaf_reference_list_free(kt_leaf_reference_list *references)
{
    size_t index;
    if (references == NULL) {
        return;
    }
    for (index = 0; index < references->count; index++) {
        free(references->items[index].path);
        free(references->items[index].address);
    }
    free(references->items);
    references->items = NULL;
    references->count = 0;
    references->capacity = 0;
}

static int kt_reference_list_add(kt_leaf_reference_list *references,
                                 const char *path, const char *address,
                                 kt_leaf_error *error)
{
    kt_leaf_reference *grown;
    char *path_copy;
    char *address_copy;

    if (references->count == references->capacity) {
        size_t capacity = references->capacity ? references->capacity * 2 : 8;
        grown = kt_realloc(references->items, capacity * sizeof(*references->items),
                           error);
        if (grown == NULL) {
            return KT_LEAF_ERR_NOMEM;
        }
        references->items = grown;
        references->capacity = capacity;
    }
    path_copy = kt_strdup(path, error);
    if (path_copy == NULL) {
        return KT_LEAF_ERR_NOMEM;
    }
    address_copy = kt_strdup(address != NULL ? address : "", error);
    if (address_copy == NULL) {
        free(path_copy);
        return KT_LEAF_ERR_NOMEM;
    }
    references->items[references->count].path = path_copy;
    references->items[references->count].address = address_copy;
    references->count++;
    return KT_LEAF_OK;
}

static int kt_reference_list_contains(const kt_leaf_reference_list *references,
                                      const char *path)
{
    size_t index;
    for (index = 0; index < references->count; index++) {
        if (strcmp(references->items[index].path, path) == 0) {
            return 1;
        }
    }
    return 0;
}

/* Token scanner for REFERENCE_TOKEN. */
static int kt_token_word(const char *line, size_t length, size_t position,
                         size_t *width)
{
    if (position >= length) {
        *width = 0;
        return 0;
    }
    if (!kt_word_at(line, position, width)) {
        return 0;
    }
    if (position + *width > length) {
        *width = 1;
        return 0;
    }
    return 1;
}

static int kt_reference_token(const char *line, size_t length, size_t position,
                              size_t *end)
{
    size_t scan;
    size_t path_start;
    size_t width;

    if (position > 0) {
        unsigned char before = (unsigned char)line[position - 1];
        if (kt_word_before(line, position) || before == '/' ||
                before == '.' || before == ':' || before == '-') {
            return 0;
        }
    }
    scan = position;
    if ((line[scan] >= 'A' && line[scan] <= 'Z') ||
            (line[scan] >= 'a' && line[scan] <= 'z')) {
        scan++;
        while (scan < length) {
            if (line[scan] == '-') {
                scan++;
                continue;
            }
            if (!kt_token_word(line, length, scan, &width)) {
                break;
            }
            scan += width;
        }
        if (scan < length && line[scan] == ':') {
            scan++;
        } else {
            scan = position;
        }
    }
    path_start = scan;
    if (path_start >= length) {
        return 0;
    }
    if (line[path_start] == '-') {
        scan = path_start + 1;
    } else if (kt_token_word(line, length, path_start, &width)) {
        scan = path_start + width;
    } else {
        return 0;
    }
    while (scan < length) {
        if (line[scan] == '.' || line[scan] == '-') {
            scan++;
            continue;
        }
        if (!kt_token_word(line, length, scan, &width)) {
            break;
        }
        scan += width;
    }
    while (scan < length && line[scan] == '/') {
        size_t next = scan + 1;
        if (next >= length) {
            break;
        }
        if (line[next] == '.' || line[next] == '-') {
            scan = next + 1;
        } else if (kt_token_word(line, length, next, &width)) {
            scan = next + width;
        } else {
            break;
        }
        while (scan < length) {
            if (line[scan] == '.' || line[scan] == '-') {
                scan++;
                continue;
            }
            if (!kt_token_word(line, length, scan, &width)) {
                break;
            }
            scan += width;
        }
    }
    {
        size_t search;
        int found = 0;
        size_t token_end = 0;
        if (scan < 3) {
            return 0;
        }
        search = scan;
        while (search > path_start + 2) {
            search--;
            if (line[search - 1] == '.' && line[search] == 'm' &&
                    search + 1 < length && line[search + 1] == 'd') {
                size_t after = search + 2;
                int blocked = 0;
                if (after < length) {
                    if (line[after] == '/' || line[after] == '-') {
                        blocked = 1;
                    } else if (kt_token_word(line, length, after, &width)) {
                        blocked = 1;
                    }
                }
                if (!blocked) {
                    token_end = after;
                    found = 1;
                    break;
                }
            }
        }
        if (!found) {
            return 0;
        }
        *end = token_end;
        return 1;
    }
}

/* Iterate prose lines: outside fenced/indented code and HTML comments. */
typedef int (*kt_prose_callback)(void *context, size_t index, const char *line,
                                 size_t length, kt_leaf_error *error);

static int kt_for_each_prose_line(const char *body, kt_prose_callback callback,
                                  void *context, kt_leaf_error *error)
{
    kt_line_iterator iterator;
    const char *line;
    size_t line_length;
    size_t content_length;
    size_t index = 0;
    char fence = 0;
    size_t fence_run = 0;
    int comment = 0;
    int status;

    iterator.text = body;
    iterator.length = strlen(body);
    iterator.position = 0;
    while (kt_line_next(&iterator, &line, &line_length, &content_length)) {
        size_t indent = kt_indent(line, content_length);
        (void)line_length;
        if (indent >= 4 && fence == 0) {
            index++;
            continue;
        }
        if (fence != 0) {
            char marker = 0;
            size_t run = 0;
            size_t rest = 0;
            if (kt_fence_marker(line + indent, content_length - indent,
                                &marker, &run, &rest)) {
                size_t scan = rest;
                while (scan < content_length - indent &&
                        isspace((unsigned char)line[indent + scan])) {
                    scan++;
                }
                if (marker == fence && run >= fence_run &&
                        scan == content_length - indent) {
                    fence = 0;
                    fence_run = 0;
                }
            }
            index++;
            continue;
        }
        if (comment) {
            if (kt_find_bytes(line, content_length, "-->") != NULL) {
                comment = 0;
            }
            index++;
            continue;
        }
        {
            const char *open = kt_find_bytes(line, content_length, "<!--");
            if (open != NULL) {
                size_t open_offset = (size_t)(open - line);
                const char *close = kt_find_bytes(
                    line + open_offset + 4, content_length - open_offset - 4,
                    "-->");
                comment = close == NULL;
                index++;
                continue;
            }
        }
        {
            char marker = 0;
            size_t run = 0;
            size_t rest = 0;
            if (kt_fence_marker(line + indent, content_length - indent,
                                &marker, &run, &rest)) {
                fence = marker;
                fence_run = run;
                index++;
                continue;
            }
        }
        status = callback(context, index, line, content_length, error);
        if (status != KT_LEAF_OK) {
            return status;
        }
        index++;
    }
    return KT_LEAF_OK;
}

typedef struct {
    const kt_leaf_resolver *resolver;
    const char *owner_path;
    const kt_inline_directives *directives;
    kt_leaf_reference_list *references;
} kt_reference_context;

static int kt_reference_line(void *opaque, size_t index, const char *line,
                             size_t length, kt_leaf_error *error)
{
    kt_reference_context *context = opaque;
    size_t position;
    size_t directive_index;
    int is_directive = 0;

    for (directive_index = 0; directive_index < context->directives->count;
            directive_index++) {
        if (context->directives->items[directive_index].line_index == index) {
            is_directive = 1;
            break;
        }
    }
    if (is_directive) {
        return KT_LEAF_OK;
    }
    position = 0;
    while (position < length) {
        size_t end = 0;
        if (!kt_reference_token(line, length, position, &end)) {
            position = kt_next_character(line, length, position);
            continue;
        }
        {
            char *token = kt_strndup(line + position, end - position, error);
            char *target_path = NULL;
            char *address = NULL;
            int status;
            if (token == NULL) {
                return KT_LEAF_ERR_NOMEM;
            }
            status = kt_resolver_resolve(context->resolver,
                                         context->owner_path, token,
                                         &target_path, &address, error);
            free(token);
            if (status == KT_LEAF_ERR_NOMEM) {
                free(target_path);
                free(address);
                return status;
            }
            if (status == KT_LEAF_OK) {
                struct stat information;
                if (target_path == NULL) {
                    kt_leaf_error_clear(error);
                    free(address);
                    free(target_path);
                    position = end;
                    continue;
                }
                if ((context->resolver == NULL ||
                     context->resolver->allowed == NULL ||
                     context->resolver->allowed(context->resolver->context,
                                                target_path)) &&
                        stat(target_path, &information) == 0 &&
                        S_ISREG(information.st_mode) &&
                        !kt_reference_list_contains(context->references,
                                                    target_path)) {
                    status = kt_reference_list_add(context->references,
                                                   target_path, address,
                                                   error);
                    if (status != KT_LEAF_OK) {
                        free(target_path);
                        free(address);
                        return status;
                    }
                }
            }
            kt_leaf_error_clear(error);
            free(target_path);
            free(address);
        }
        position = end;
    }
    return KT_LEAF_OK;
}

int kt_leaf_references(const kt_leaf_resolver *resolver,
                       const char *owner_path, const char *body,
                       kt_leaf_reference_list *references,
                       kt_leaf_error *error)
{
    kt_inline_directives directives;
    kt_reference_context context;
    int status;

    if (owner_path == NULL || body == NULL || references == NULL) {
        if (references != NULL) {
            kt_leaf_reference_list_init(references);
        }
        return kt_leaf_error_set(error, KT_LEAF_ERR_INVALID,
                                 "owner, body and output are required");
    }
    kt_leaf_reference_list_init(references);
    status = kt_leaf_inline_directives_parse(body, &directives, error);
    if (status != KT_LEAF_OK) {
        return status;
    }
    context.resolver = resolver;
    context.owner_path = owner_path;
    context.directives = &directives;
    context.references = references;
    status = kt_for_each_prose_line(body, kt_reference_line, &context, error);
    kt_leaf_inline_directives_free(&directives);
    if (status != KT_LEAF_OK) {
        kt_leaf_reference_list_free(references);
        return status;
    }
    return KT_LEAF_OK;
}

/* --------------------------------------------------- reference expansion */

void kt_leaf_expansion_init(kt_leaf_expansion *expansion)
{
    if (expansion != NULL) {
        expansion->appendix = NULL;
        expansion->included = NULL;
        expansion->included_count = 0;
        expansion->omitted = NULL;
        expansion->omitted_count = 0;
    }
}

void kt_leaf_expansion_free(kt_leaf_expansion *expansion)
{
    size_t index;
    if (expansion == NULL) {
        return;
    }
    free(expansion->appendix);
    for (index = 0; index < expansion->included_count; index++) {
        free(expansion->included[index].address);
        free(expansion->included[index].revision);
    }
    free(expansion->included);
    for (index = 0; index < expansion->omitted_count; index++) {
        free(expansion->omitted[index]);
    }
    free(expansion->omitted);
    kt_leaf_expansion_init(expansion);
}

typedef struct {
    char *path;
    char *address;
} kt_seen_entry;

typedef struct {
    kt_seen_entry *items;
    size_t count;
    size_t capacity;
} kt_seen_list;

static void kt_seen_free(kt_seen_list *seen)
{
    size_t index;
    for (index = 0; index < seen->count; index++) {
        free(seen->items[index].path);
        free(seen->items[index].address);
    }
    free(seen->items);
    seen->items = NULL;
    seen->count = 0;
    seen->capacity = 0;
}

static char *kt_canonical_path(const char *path, kt_leaf_error *error)
{
    char *resolved = realpath(path, NULL);
    if (resolved != NULL) {
        return resolved;
    }
    return kt_strdup(path, error);
}

static int kt_seen_contains(const kt_seen_list *seen, const char *path)
{
    size_t index;
    for (index = 0; index < seen->count; index++) {
        if (strcmp(seen->items[index].path, path) == 0) {
            return 1;
        }
    }
    return 0;
}

static int kt_seen_add(kt_seen_list *seen, const char *path,
                       const char *address, kt_leaf_error *error)
{
    kt_seen_entry *grown;
    char *path_copy;
    char *address_copy;

    if (kt_seen_contains(seen, path)) {
        return KT_LEAF_OK;
    }
    if (seen->count == seen->capacity) {
        size_t capacity = seen->capacity ? seen->capacity * 2 : 8;
        grown = kt_realloc(seen->items, capacity * sizeof(*seen->items),
                           error);
        if (grown == NULL) {
            return KT_LEAF_ERR_NOMEM;
        }
        seen->items = grown;
        seen->capacity = capacity;
    }
    path_copy = kt_strdup(path, error);
    if (path_copy == NULL) {
        return KT_LEAF_ERR_NOMEM;
    }
    address_copy = kt_strdup(address != NULL ? address : "", error);
    if (address_copy == NULL) {
        free(path_copy);
        return KT_LEAF_ERR_NOMEM;
    }
    seen->items[seen->count].path = path_copy;
    seen->items[seen->count].address = address_copy;
    seen->count++;
    return KT_LEAF_OK;
}

/* Python PurePath ordering compares path components, not raw strings. */
static int kt_path_compare(const char *first, const char *second)
{
    const char *a = first;
    const char *b = second;
    for (;;) {
        const char *a_end = a;
        const char *b_end = b;
        size_t a_length;
        size_t b_length;
        int compared;
        while (*a_end != '\0' && *a_end != '/') {
            a_end++;
        }
        while (*b_end != '\0' && *b_end != '/') {
            b_end++;
        }
        a_length = (size_t)(a_end - a);
        b_length = (size_t)(b_end - b);
        compared = memcmp(a, b, a_length < b_length ? a_length : b_length);
        if (compared != 0) {
            return compared;
        }
        if (a_length != b_length) {
            return a_length < b_length ? -1 : 1;
        }
        if (*a_end == '\0' || *b_end == '\0') {
            if (*a_end == *b_end) {
                return 0;
            }
            return *a_end == '\0' ? -1 : 1;
        }
        a = a_end + 1;
        b = b_end + 1;
    }
}

static void kt_sort_seen(kt_seen_entry *items, size_t count)
{
    size_t index;
    for (index = 1; index < count; index++) {
        kt_seen_entry value = items[index];
        size_t position = index;
        while (position > 0 &&
                kt_path_compare(items[position - 1].path, value.path) > 0) {
            items[position] = items[position - 1];
            position--;
        }
        items[position] = value;
    }
}

static int kt_expansion_add_included(kt_leaf_expansion *expansion,
                                     const char *address, const char *revision,
                                     int depth, kt_leaf_error *error)
{
    kt_reference_include *grown;
    size_t capacity;
    char *address_copy;
    char *revision_copy;

    capacity = expansion->included_count + 1;
    grown = kt_realloc(expansion->included,
                       capacity * sizeof(*expansion->included), error);
    if (grown == NULL) {
        return KT_LEAF_ERR_NOMEM;
    }
    expansion->included = grown;
    address_copy = kt_strdup(address, error);
    if (address_copy == NULL) {
        return KT_LEAF_ERR_NOMEM;
    }
    revision_copy = kt_strdup(revision, error);
    if (revision_copy == NULL) {
        free(address_copy);
        return KT_LEAF_ERR_NOMEM;
    }
    expansion->included[expansion->included_count].address = address_copy;
    expansion->included[expansion->included_count].revision = revision_copy;
    expansion->included[expansion->included_count].depth = depth;
    expansion->included_count++;
    return KT_LEAF_OK;
}

static int kt_expansion_add_omitted(kt_leaf_expansion *expansion,
                                    const char *address, kt_leaf_error *error)
{
    char **grown;
    char *copy;

    grown = kt_realloc(expansion->omitted,
                       (expansion->omitted_count + 1) * sizeof(char *), error);
    if (grown == NULL) {
        return KT_LEAF_ERR_NOMEM;
    }
    expansion->omitted = grown;
    copy = kt_strdup(address, error);
    if (copy == NULL) {
        return KT_LEAF_ERR_NOMEM;
    }
    expansion->omitted[expansion->omitted_count++] = copy;
    return KT_LEAF_OK;
}

static int kt_reference_section(const char *address, const char *digest,
                                int level, char *rendered,
                                kt_buffer *section, kt_leaf_error *error)
{
    int status;

    kt_buffer_init(section);
    status = kt_buffer_append_cstr(section, KT_LEAF_INLINE_START, error);
    if (status == KT_LEAF_OK) {
        status = kt_buffer_append_cstr(section, address, error);
    }
    if (status == KT_LEAF_OK) {
        status = kt_buffer_append_cstr(section, " revision=", error);
    }
    if (status == KT_LEAF_OK) {
        status = kt_buffer_append_cstr(section, digest, error);
    }
    if (status == KT_LEAF_OK) {
        status = kt_buffer_append_cstr(section, " -->\n[Begin reference: ",
                                       error);
    }
    if (status == KT_LEAF_OK) {
        status = kt_buffer_append_cstr(section, address, error);
    }
    if (status == KT_LEAF_OK) {
        status = kt_buffer_append_cstr(section, "; revision=", error);
    }
    if (status == KT_LEAF_OK) {
        status = kt_buffer_append_cstr(section, digest, error);
    }
    if (status == KT_LEAF_OK) {
        status = kt_buffer_append_format(section, error, "; depth=%d]\n",
                                         level);
    }
    if (status == KT_LEAF_OK) {
        kt_trim_trailing_newlines(rendered);
        status = kt_buffer_append_cstr(section, rendered, error);
    }
    if (status == KT_LEAF_OK) {
        status = kt_buffer_append_cstr(section, "\n[End reference: ", error);
    }
    if (status == KT_LEAF_OK) {
        status = kt_buffer_append_cstr(section, address, error);
    }
    if (status == KT_LEAF_OK) {
        status = kt_buffer_append_cstr(section, "]\n" KT_LEAF_INLINE_END "\n",
                                       error);
    }
    if (status != KT_LEAF_OK) {
        kt_buffer_free(section);
    }
    return status;
}

int kt_leaf_expand_references(const kt_leaf_resolver *resolver,
                              const char *path, const char *text,
                              const kt_inline_record *inlines,
                              size_t inline_count, int depth, size_t budget,
                              kt_leaf_expansion *expansion,
                              kt_leaf_error *error)
{
    kt_seen_list seen;
    kt_seen_list sources;
    kt_leaf_reference_list frontier;
    kt_leaf_reference_list following;
    kt_buffer sections;
    kt_buffer appendix;
    char *root_path = NULL;
    size_t used = 0;
    int level;
    int status;
    size_t index;

    if (path == NULL || text == NULL || expansion == NULL) {
        return kt_leaf_error_set(error, KT_LEAF_ERR_INVALID,
                                 "path, text and output are required");
    }
    if (inline_count != 0 && inlines == NULL) {
        return kt_leaf_error_set(error, KT_LEAF_ERR_INVALID,
                                 "inline records are required");
    }
    kt_leaf_expansion_init(expansion);
    if (depth < 1 || depth > KT_LEAF_REFS_MAX_DEPTH) {
        return kt_leaf_error_set(error, KT_LEAF_ERR_INVALID,
                                 "--refs must be between 0 and %d",
                                 KT_LEAF_REFS_MAX_DEPTH);
    }
    if (budget < 1 || budget > KT_LEAF_REFS_MAX_BUDGET) {
        return kt_leaf_error_set(error, KT_LEAF_ERR_INVALID,
                                 "--refs-budget must be between 1 and %u bytes",
                                 (unsigned)KT_LEAF_REFS_MAX_BUDGET);
    }
    memset(&seen, 0, sizeof(seen));
    memset(&sources, 0, sizeof(sources));
    kt_leaf_reference_list_init(&frontier);
    kt_leaf_reference_list_init(&following);
    kt_buffer_init(&sections);
    kt_buffer_init(&appendix);

    root_path = kt_canonical_path(path, error);
    if (root_path == NULL) {
        return KT_LEAF_ERR_NOMEM;
    }
    status = kt_seen_add(&seen, root_path, "", error);
    if (status != KT_LEAF_OK) {
        free(root_path);
        kt_seen_free(&seen);
        return status;
    }
    for (index = 0; index < inline_count; index++) {
        char *target_path = NULL;
        char *address = NULL;
        if (inlines[index].address == NULL) {
            continue;
        }
        status = kt_resolver_resolve(resolver, NULL, inlines[index].address,
                                     &target_path, &address, error);
        if (status == KT_LEAF_OK) {
            char *canonical;
            if (target_path == NULL) {
                kt_leaf_error_clear(error);
                status = KT_LEAF_OK;
                free(address);
                continue;
            }
            canonical = kt_canonical_path(target_path, error);
            if (canonical == NULL) {
                status = KT_LEAF_ERR_NOMEM;
            } else {
                status = kt_seen_add(&seen, canonical, address, error);
                free(canonical);
            }
        } else if (status != KT_LEAF_ERR_NOMEM) {
            kt_leaf_error_clear(error);
            status = KT_LEAF_OK;
        }
        free(target_path);
        free(address);
        if (status != KT_LEAF_OK) {
            free(root_path);
            kt_seen_free(&seen);
            return status;
        }
    }

    status = kt_seen_add(&sources, root_path, "", error);
    if (status == KT_LEAF_OK) {
        kt_seen_list others;
        memset(&others, 0, sizeof(others));
        for (index = 0; index < seen.count; index++) {
            if (strcmp(seen.items[index].path, root_path) != 0) {
                status = kt_seen_add(&others, seen.items[index].path,
                                     seen.items[index].address, error);
                if (status != KT_LEAF_OK) {
                    break;
                }
            }
        }
        if (status == KT_LEAF_OK) {
            kt_sort_seen(others.items, others.count);
            for (index = 0; index < others.count; index++) {
                status = kt_seen_add(&sources, others.items[index].path,
                                     others.items[index].address, error);
                if (status != KT_LEAF_OK) {
                    break;
                }
            }
        }
        kt_seen_free(&others);
    }
    if (status != KT_LEAF_OK) {
        free(root_path);
        kt_seen_free(&seen);
        kt_seen_free(&sources);
        return status;
    }

    for (index = 0; index < sources.count; index++) {
        const char *owner = sources.items[index].path;
        char *data = NULL;
        size_t length = 0;
        kt_leaf_parts parts;
        int is_root = strcmp(owner, root_path) == 0;
        if (is_root) {
            status = kt_leaf_parts_parse(text, &parts, error);
        } else {
            status = kt_resolver_read(resolver, owner, &data, &length, error);
            if (status == KT_LEAF_OK &&
                    !kt_leaf_utf8_valid(data, length)) {
                status = KT_LEAF_ERR_INVALID;
            }
            if (status == KT_LEAF_OK) {
                status = kt_leaf_parts_parse(data, &parts, error);
            }
        }
        if (status != KT_LEAF_OK) {
            free(data);
            if (status == KT_LEAF_ERR_NOMEM) {
                free(root_path);
                kt_seen_free(&seen);
                kt_seen_free(&sources);
                return status;
            }
            kt_leaf_error_clear(error);
            continue;
        }
        {
            kt_leaf_reference_list references;
            size_t reference_index;
            status = kt_leaf_references(resolver, owner, parts.body,
                                        &references, error);
            if (status == KT_LEAF_OK) {
                for (reference_index = 0; reference_index < references.count;
                        reference_index++) {
                    const kt_leaf_reference *reference =
                        &references.items[reference_index];
                    if (!kt_seen_contains(&seen, reference->path) &&
                            !kt_reference_list_contains(&frontier,
                                                        reference->path)) {
                        status = kt_reference_list_add(
                            &frontier, reference->path, reference->address,
                            error);
                        if (status != KT_LEAF_OK) {
                            break;
                        }
                    }
                }
            }
            kt_leaf_reference_list_free(&references);
        }
        kt_leaf_parts_free(&parts);
        free(data);
        if (status != KT_LEAF_OK) {
            if (status == KT_LEAF_ERR_NOMEM) {
                free(root_path);
                kt_seen_free(&seen);
                kt_seen_free(&sources);
                kt_leaf_reference_list_free(&frontier);
                return status;
            }
            kt_leaf_error_clear(error);
        }
    }

    for (level = 1; level <= depth; level++) {
        size_t target_index;
        kt_leaf_reference_list_free(&following);
        kt_leaf_reference_list_init(&following);
        for (target_index = 0; target_index < frontier.count; target_index++) {
            const kt_leaf_reference *target = &frontier.items[target_index];
            char *data = NULL;
            size_t length = 0;
            kt_leaf_parts parts;
            kt_render_state *render_state = NULL;
            char *rendered = NULL;
            const char *address = target->address;
            char digest[65];
            kt_buffer section;
            size_t section_size;
            int render_status;

            status = kt_seen_add(&seen, target->path, target->address, error);
            if (status != KT_LEAF_OK) {
                goto expansion_failure;
            }
            if (expansion->omitted_count != 0) {
                if (address == NULL || *address == '\0') {
                    char *computed = NULL;
                    status = kt_resolver_address(resolver, target->path,
                                                 &computed, error);
                    if (status == KT_LEAF_OK) {
                        status = kt_expansion_add_omitted(expansion, computed,
                                                          error);
                        free(computed);
                    } else {
                        kt_leaf_error_clear(error);
                        status = KT_LEAF_OK;
                    }
                } else {
                    status = kt_expansion_add_omitted(expansion, address,
                                                      error);
                }
                if (status != KT_LEAF_OK) {
                    goto expansion_failure;
                }
                continue;
            }
            status = kt_resolver_read(resolver, target->path, &data, &length,
                                      error);
            if (status != KT_LEAF_OK || !kt_leaf_utf8_valid(data, length)) {
                if (status == KT_LEAF_ERR_NOMEM) {
                    goto expansion_failure;
                }
                kt_leaf_error_clear(error);
                free(data);
                continue;
            }
            status = kt_leaf_parts_parse(data, &parts, error);
            if (status != KT_LEAF_OK) {
                free(data);
                if (status == KT_LEAF_ERR_NOMEM) {
                    goto expansion_failure;
                }
                kt_leaf_error_clear(error);
                continue;
            }
            render_state = kt_leaf_render_state_new(error);
            if (render_state == NULL) {
                kt_leaf_parts_free(&parts);
                free(data);
                goto expansion_failure;
            }
            render_status = kt_leaf_render(resolver, target->path, data, 1,
                                           render_state, &rendered, error);
            if (render_status != KT_LEAF_OK) {
                if (render_status == KT_LEAF_ERR_NOMEM) {
                    kt_leaf_render_state_free(render_state);
                    kt_leaf_parts_free(&parts);
                    free(data);
                    goto expansion_failure;
                }
                kt_leaf_error_clear(error);
                kt_leaf_render_state_free(render_state);
                kt_leaf_parts_free(&parts);
                free(data);
                continue;
            }
            if (address == NULL || *address == '\0') {
                char *computed = NULL;
                if (kt_resolver_address(resolver, target->path, &computed,
                                        error) != KT_LEAF_OK) {
                    kt_leaf_error_clear(error);
                    kt_leaf_render_state_free(render_state);
                    kt_leaf_parts_free(&parts);
                    free(rendered);
                    free(data);
                    continue;
                }
                kt_leaf_sha256_hex(data, length, digest);
                status = kt_reference_section(computed, digest, level,
                                              rendered, &section, error);
                if (status != KT_LEAF_OK) {
                    free(computed);
                    kt_leaf_render_state_free(render_state);
                    kt_leaf_parts_free(&parts);
                    free(rendered);
                    free(data);
                    goto expansion_failure;
                }
                section_size = section.length;
                if (section_size > budget - used) {
                    status = kt_expansion_add_omitted(expansion, computed,
                                                      error);
                } else {
                    used += section_size;
                    status = kt_buffer_append(&sections, section.data,
                                              section.length, error);
                    if (status == KT_LEAF_OK) {
                        status = kt_expansion_add_included(
                            expansion, computed, digest, level, error);
                    }
                }
                kt_buffer_free(&section);
                free(computed);
            } else {
                kt_leaf_sha256_hex(data, length, digest);
                status = kt_reference_section(address, digest, level, rendered,
                                              &section, error);
                if (status != KT_LEAF_OK) {
                    kt_leaf_render_state_free(render_state);
                    kt_leaf_parts_free(&parts);
                    free(rendered);
                    free(data);
                    goto expansion_failure;
                }
                section_size = section.length;
                if (section_size > budget - used) {
                    status = kt_expansion_add_omitted(expansion, address,
                                                      error);
                } else {
                    used += section_size;
                    status = kt_buffer_append(&sections, section.data,
                                              section.length, error);
                    if (status == KT_LEAF_OK) {
                        status = kt_expansion_add_included(
                            expansion, address, digest, level, error);
                    }
                }
                kt_buffer_free(&section);
            }
            if (status != KT_LEAF_OK) {
                kt_leaf_render_state_free(render_state);
                kt_leaf_parts_free(&parts);
                free(rendered);
                free(data);
                goto expansion_failure;
            }
            if (level < depth) {
                size_t inline_index;
                const kt_inline_record *nested = NULL;
                size_t nested_count = 0;
                nested = kt_leaf_render_state_inlines(render_state,
                                                       &nested_count);
                for (inline_index = 0; inline_index < nested_count;
                        inline_index++) {
                    char *nested_path = NULL;
                    char *nested_address = NULL;
                    int nested_status = kt_resolver_resolve(
                        resolver, NULL, nested[inline_index].address,
                        &nested_path, &nested_address, error);
                    if (nested_status == KT_LEAF_OK) {
                        char *canonical;
                        if (nested_path == NULL) {
                            kt_leaf_error_clear(error);
                            status = KT_LEAF_OK;
                            free(nested_address);
                            continue;
                        }
                        canonical = kt_canonical_path(nested_path, error);
                        if (canonical == NULL) {
                            status = KT_LEAF_ERR_NOMEM;
                        } else {
                            status = kt_seen_add(&seen, canonical,
                                                 nested_address, error);
                            free(canonical);
                        }
                    } else if (nested_status == KT_LEAF_ERR_NOMEM) {
                        status = KT_LEAF_ERR_NOMEM;
                    } else {
                        kt_leaf_error_clear(error);
                        status = KT_LEAF_OK;
                    }
                    free(nested_path);
                    free(nested_address);
                    if (status != KT_LEAF_OK) {
                        break;
                    }
                }
                if (status != KT_LEAF_OK) {
                    kt_leaf_render_state_free(render_state);
                    kt_leaf_parts_free(&parts);
                    free(rendered);
                    free(data);
                    goto expansion_failure;
                }
                {
                    kt_leaf_reference_list references;
                    size_t reference_index;
                    status = kt_leaf_references(resolver, target->path,
                                                parts.body, &references, error);
                    if (status == KT_LEAF_OK) {
                        for (reference_index = 0;
                                reference_index < references.count;
                                reference_index++) {
                            const kt_leaf_reference *reference =
                                &references.items[reference_index];
                            if (!kt_seen_contains(&seen, reference->path) &&
                                    !kt_reference_list_contains(&following,
                                                                reference->path) &&
                                    !kt_reference_list_contains(&frontier,
                                                                reference->path)) {
                                status = kt_reference_list_add(
                                    &following, reference->path,
                                    reference->address, error);
                                if (status != KT_LEAF_OK) {
                                    break;
                                }
                            }
                        }
                    } else if (status != KT_LEAF_ERR_NOMEM) {
                        kt_leaf_error_clear(error);
                        status = KT_LEAF_OK;
                    }
                    kt_leaf_reference_list_free(&references);
                }
                if (status != KT_LEAF_OK) {
                    kt_leaf_render_state_free(render_state);
                    kt_leaf_parts_free(&parts);
                    free(rendered);
                    free(data);
                    goto expansion_failure;
                }
            }
            kt_leaf_render_state_free(render_state);
            kt_leaf_parts_free(&parts);
            free(rendered);
            free(data);
        }
        if (expansion->omitted_count != 0 || following.count == 0) {
            break;
        }
        kt_leaf_reference_list_free(&frontier);
        frontier = following;
        kt_leaf_reference_list_init(&following);
    }

    if (expansion->included_count == 0 && expansion->omitted_count == 0) {
        expansion->appendix = kt_strdup("", error);
        status = expansion->appendix == NULL ? KT_LEAF_ERR_NOMEM : KT_LEAF_OK;
        goto expansion_done;
    }
    kt_buffer_init(&appendix);
    status = kt_buffer_append_cstr(&appendix, "\n" KT_LEAF_REFS_START "\n",
                                   error);
    if (status == KT_LEAF_OK) {
        status = kt_buffer_append_format(
            &appendix, error, "[Referenced leaves: depth %d; %zu included",
            depth, expansion->included_count);
    }
    if (status == KT_LEAF_OK && expansion->omitted_count != 0) {
        status = kt_buffer_append_format(
            &appendix, error, ", %zu omitted by the %zu-byte budget",
            expansion->omitted_count, budget);
    }
    if (status == KT_LEAF_OK) {
        status = kt_buffer_append_cstr(&appendix, "]\n", error);
    }
    if (status == KT_LEAF_OK) {
        status = kt_buffer_append(&appendix, sections.data, sections.length,
                                  error);
    }
    if (status == KT_LEAF_OK && expansion->omitted_count != 0) {
        status = kt_buffer_append_cstr(
            &appendix, "[Omitted by budget, read separately if needed: ",
            error);
        for (index = 0; status == KT_LEAF_OK &&
                index < expansion->omitted_count; index++) {
            if (index != 0) {
                status = kt_buffer_append_cstr(&appendix, ", ", error);
            }
            if (status == KT_LEAF_OK) {
                status = kt_buffer_append_cstr(&appendix,
                                               expansion->omitted[index],
                                               error);
            }
        }
        if (status == KT_LEAF_OK) {
            status = kt_buffer_append_cstr(&appendix, "]\n", error);
        }
    }
    if (status == KT_LEAF_OK) {
        status = kt_buffer_append_cstr(&appendix, KT_LEAF_REFS_END "\n", error);
    }
    if (status != KT_LEAF_OK) {
        kt_buffer_free(&appendix);
        goto expansion_failure;
    }
    expansion->appendix = kt_buffer_steal(&appendix);
    if (expansion->appendix == NULL) {
        status = KT_LEAF_ERR_NOMEM;
        goto expansion_failure;
    }

expansion_done:
    free(root_path);
    kt_seen_free(&seen);
    kt_seen_free(&sources);
    kt_leaf_reference_list_free(&frontier);
    kt_leaf_reference_list_free(&following);
    kt_buffer_free(&sections);
    kt_buffer_free(&appendix);
    return status;

expansion_failure:
    free(root_path);
    kt_seen_free(&seen);
    kt_seen_free(&sources);
    kt_leaf_reference_list_free(&frontier);
    kt_leaf_reference_list_free(&following);
    kt_buffer_free(&sections);
    kt_buffer_free(&appendix);
    kt_leaf_expansion_free(expansion);
    return status;
}

/* -------------------------------------------------------------- snapshots */

void kt_leaf_snapshot_init(kt_leaf_snapshot *snapshot)
{
    if (snapshot != NULL) {
        snapshot->data = NULL;
        snapshot->length = 0;
        snapshot->digest[0] = '\0';
        snapshot->device = 0;
        snapshot->inode = 0;
    }
}

void kt_leaf_snapshot_free(kt_leaf_snapshot *snapshot)
{
    if (snapshot != NULL) {
        free(snapshot->data);
        kt_leaf_snapshot_init(snapshot);
    }
}

int kt_leaf_snapshot_from_file(FILE *stream, kt_leaf_snapshot *snapshot,
                               kt_leaf_error *error)
{
    struct stat information;
    kt_buffer buffer;
    char chunk[8192];
    size_t read_count;
    int status;

    if (stream == NULL || snapshot == NULL) {
        return kt_leaf_error_set(error, KT_LEAF_ERR_INVALID,
                                 "stream is required");
    }
    kt_leaf_snapshot_init(snapshot);
    if (fseek(stream, 0, SEEK_SET) != 0) {
        return kt_leaf_error_set(error, KT_LEAF_ERR_IO,
                                 "kt: cannot seek leaf: %s", strerror(errno));
    }
    if (fstat(fileno(stream), &information) != 0) {
        return kt_leaf_error_set(error, KT_LEAF_ERR_IO,
                                 "kt: cannot stat leaf: %s", strerror(errno));
    }
    kt_buffer_init(&buffer);
    while ((read_count = fread(chunk, 1, sizeof(chunk), stream)) != 0) {
        status = kt_buffer_append(&buffer, chunk, read_count, error);
        if (status != KT_LEAF_OK) {
            kt_buffer_free(&buffer);
            return status;
        }
    }
    if (ferror(stream)) {
        kt_buffer_free(&buffer);
        return kt_leaf_error_set(error, KT_LEAF_ERR_IO,
                                 "kt: cannot read leaf: %s", strerror(errno));
    }
    if (buffer.data == NULL) {
        buffer.data = kt_strdup("", error);
        if (buffer.data == NULL) {
            return KT_LEAF_ERR_NOMEM;
        }
    }
    snapshot->data = (unsigned char *)buffer.data;
    snapshot->length = buffer.length;
    snapshot->device = information.st_dev;
    snapshot->inode = information.st_ino;
    kt_leaf_sha256_hex(snapshot->data, snapshot->length, snapshot->digest);
    return KT_LEAF_OK;
}

int kt_leaf_snapshot_read(const char *path, kt_leaf_snapshot *snapshot,
                          kt_leaf_error *error)
{
    FILE *stream;
    int status;

    if (path == NULL) {
        return kt_leaf_error_set(error, KT_LEAF_ERR_INVALID,
                                 "path is required");
    }
    if (snapshot == NULL) {
        return kt_leaf_error_set(error, KT_LEAF_ERR_INVALID,
                                 "snapshot output is required");
    }
    kt_leaf_snapshot_init(snapshot);
    stream = fopen(path, "rb");
    if (stream == NULL) {
        return kt_leaf_error_set(error, KT_LEAF_ERR_IO,
                                 "kt: cannot read leaf: %s", strerror(errno));
    }
    status = kt_leaf_snapshot_from_file(stream, snapshot, error);
    fclose(stream);
    return status;
}

int kt_leaf_snapshot_check(const char *path, const kt_leaf_snapshot *snapshot,
                           FILE *stream, const char *expected_revision,
                           const char *message, kt_leaf_error *error)
{
    kt_leaf_snapshot current;
    struct stat information;
    const char *expected;
    int status;

    if (path == NULL || snapshot == NULL) {
        return kt_leaf_error_set(error, KT_LEAF_ERR_INVALID,
                                 "path and snapshot are required");
    }
    expected = expected_revision != NULL && *expected_revision != '\0'
             ? expected_revision : snapshot->digest;
    if (stream != NULL) {
        status = kt_leaf_snapshot_from_file(stream, &current, error);
    } else {
        status = kt_leaf_snapshot_read(path, &current, error);
    }
    if (status != KT_LEAF_OK) {
        return status;
    }
    /* A replacement symlink can point straight back to the locked inode. */
    if (lstat(path, &information) != 0) {
        int err = errno;
        kt_leaf_snapshot_free(&current);
        if (err == ENOENT || err == ENOTDIR)
            return kt_leaf_error_set(
                error, KT_LEAF_ERR_CONFLICT, "%s",
                message != NULL ? message : "kt: leaf changed; source retained");
        return kt_leaf_error_set(error, KT_LEAF_ERR_IO,
                                 "kt: cannot stat leaf: %s", strerror(err));
    }
    if (strcmp(current.digest, expected) != 0 ||
            current.device != snapshot->device ||
            current.inode != snapshot->inode ||
            information.st_dev != snapshot->device ||
            information.st_ino != snapshot->inode) {
        kt_leaf_snapshot_free(&current);
        return kt_leaf_error_set(
            error, KT_LEAF_ERR_CONFLICT, "%s",
            message != NULL ? message : "kt: leaf changed; source retained");
    }
    kt_leaf_snapshot_free(&current);
    return KT_LEAF_OK;
}
