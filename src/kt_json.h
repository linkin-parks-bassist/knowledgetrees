/*
 * kt_json.h - small, self-contained RFC 8259 JSON parser and serializer.
 *
 * The implementation is C11 and deliberately does not depend on any other
 * project header.  Values are reference-count-free trees: a value is owned by
 * whoever created it, and ownership transfers into an array or object when it
 * is inserted.
 */

#ifndef KT_JSON_H
#define KT_JSON_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    KT_JSON_NULL = 0,
    KT_JSON_BOOL,
    KT_JSON_NUMBER,
    KT_JSON_STRING,
    KT_JSON_ARRAY,
    KT_JSON_OBJECT
} kt_json_type_t;

typedef struct kt_json kt_json_t;

/* ------------------------------------------------------------------------- */
/* Constructors                                                              */
/* ------------------------------------------------------------------------- */

/* Every constructor returns NULL on allocation failure. */
kt_json_t *kt_json_null(void);
kt_json_t *kt_json_bool(bool value);

/* Integer and floating-point numbers are kept distinct so that integers round
 * trip exactly and retain their integer representation when stringified. */
kt_json_t *kt_json_int(int64_t value);
kt_json_t *kt_json_double(double value);

/* kt_json_string() accepts a NUL-terminated UTF-8 string.
 * kt_json_string_n() accepts a byte string of the given length and supports
 * embedded NUL bytes.  The data is copied.  NULL is rejected.  Constructed
 * strings should contain valid UTF-8; the parser enforces this, but the
 * constructors trust their input in order to stay allocation-light. */
kt_json_t *kt_json_string(const char *value);
kt_json_t *kt_json_string_n(const char *value, size_t length);

kt_json_t *kt_json_array(void);
kt_json_t *kt_json_object(void);

/* ------------------------------------------------------------------------- */
/* Introspection                                                             */
/* ------------------------------------------------------------------------- */

/* Returns KT_JSON_NULL for a NULL pointer. */
kt_json_type_t kt_json_type(const kt_json_t *value);

bool kt_json_is_null(const kt_json_t *value);

/* Scalar coercion helpers.  They return the supplied default when the value is
 * NULL or of the wrong type.  kt_json_as_int() truncates finite doubles that
 * fit in int64_t; kt_json_as_double() converts integer values exactly when
 * possible. */
bool kt_json_as_bool(const kt_json_t *value, bool default_value);
int64_t kt_json_as_int(const kt_json_t *value, int64_t default_value);
double kt_json_as_double(const kt_json_t *value, double default_value);

/* Returns the internal NUL-terminated buffer for a string value, or NULL.
 * The returned pointer is borrowed and remains valid until the value is freed.
 * Use kt_json_string_len() to obtain the byte length (which may include
 * embedded NUL bytes). */
const char *kt_json_as_string(const kt_json_t *value);
size_t kt_json_string_len(const kt_json_t *value);

/* ------------------------------------------------------------------------- */
/* Mutators                                                                  */
/* ------------------------------------------------------------------------- */

/* Append a value to an array.  On success the array owns `value`; on failure
 * ownership remains with the caller. */
bool kt_json_array_push(kt_json_t *array, kt_json_t *value);

/* Insert or replace a member in an object, preserving insertion order.  On
 * success the object owns `value`; on failure ownership remains with the
 * caller.  A replaced value is freed. */
bool kt_json_object_set(kt_json_t *object, const char *key, kt_json_t *value);

/* Remove a member.  Returns true when the key was present. */
bool kt_json_object_del(kt_json_t *object, const char *key);

/* ------------------------------------------------------------------------- */
/* Accessors                                                                 */
/* ------------------------------------------------------------------------- */

/* Return borrowed pointers, or NULL when absent / of the wrong type. */
kt_json_t *kt_json_object_get(const kt_json_t *object, const char *key);
const char *kt_json_get_string(const kt_json_t *object, const char *key);
bool kt_json_get_bool(const kt_json_t *object, const char *key,
                      bool default_value);
int64_t kt_json_get_int(const kt_json_t *object, const char *key,
                        int64_t default_value);

size_t kt_json_array_len(const kt_json_t *array);
kt_json_t *kt_json_array_get(const kt_json_t *array, size_t index);

/* ------------------------------------------------------------------------- */
/* Parsing and serialization                                                 */
/* ------------------------------------------------------------------------- */

/* Parse `len` bytes of UTF-8 JSON.  The input does not need to be
 * NUL-terminated.  On success returns a newly allocated root value.  On
 * failure returns NULL and, when errbuf is non-NULL and errlen is non-zero,
 * writes a human-readable diagnostic there.  Nesting is limited internally. */
kt_json_t *kt_json_parse(const char *text, size_t len, char *errbuf,
                         size_t errlen);

/* Serialize a value to a newly allocated, NUL-terminated JSON string.  When
 * `pretty` is true the output is indented with two spaces.  Returns NULL on
 * allocation failure or if nesting exceeds the serializer's safety limit.
 * Non-finite doubles are emitted as `null` so the result stays valid JSON. */
char *kt_json_stringify(const kt_json_t *value, bool pretty);

/* Recursively release a value and everything it owns.  NULL is ignored. */
void kt_json_free(kt_json_t *value);

#ifdef __cplusplus
}
#endif

#endif /* KT_JSON_H */
