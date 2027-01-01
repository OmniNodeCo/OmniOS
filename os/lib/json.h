/*
 * OmniOS — os/lib/json.h
 *
 * A tiny JSON reader (objects, arrays, strings, numbers, true/false/null)
 * with a small DOM, used by the App Store's catalog.json. It is
 * dependency-free and deliberately small: no callbacks, no nesting
 * limits beyond the stack.
 */
#ifndef OMNI_OS_LIB_JSON_H
#define OMNI_OS_LIB_JSON_H

#include <stddef.h>

enum json_type {
    JSON_NULL = 0, JSON_BOOL, JSON_NUMBER, JSON_STRING, JSON_ARRAY, JSON_OBJECT
};

struct json {
    enum json_type type;
    int boolean;                 /* for JSON_BOOL                 */
    double number;               /* for JSON_NUMBER               */
    char *string;                /* for JSON_STRING (owned)        */
    struct json **items;         /* array elements / object values */
    char **keys;                 /* object keys, parallel to items */
    int count;                   /* number of items               */
};

struct json *json_parse(const char *text, size_t len, char *err, size_t errn);
void json_free(struct json *j);

struct json *json_object(const struct json *o, const char *key);
struct json *json_array(const struct json *a, int index);
int json_array_size(const struct json *a);
const char *json_string(const struct json *v);
double json_number(const struct json *v);
int json_bool(const struct json *v);

/* base64 (standard, with optional padding) -> malloc'd buffer, or NULL */
unsigned char *json_base64_decode(const char *in, size_t n, size_t *outn);

#endif /* OMNI_OS_LIB_JSON_H */
