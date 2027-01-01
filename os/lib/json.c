/*
 * OmniOS — os/lib/json.c
 *
 * A small, dependency-free JSON reader. See json.h.
 */
#include "json.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct p {
    const char *s;
    size_t len, i;
    char *err;
    size_t errn;
};

static void fail(struct p *p, const char *msg)
{
    if (!p->err && p->errn)
        snprintf(p->err, p->errn, "%s at byte %zu", msg, p->i);
    p->i = p->len;
}

static void skip_ws(struct p *p)
{
    while (p->i < p->len && isspace((unsigned char)p->s[p->i]))
        p->i++;
}

static int lit(struct p *p, const char *s)
{
    size_t n = strlen(s);
    if (p->len - p->i < n || memcmp(p->s + p->i, s, n) != 0)
        return 0;
    p->i += n;
    return 1;
}

static char *dup_n(const char *s, size_t n)
{
    char *r = malloc(n + 1);
    if (r) {
        memcpy(r, s, n);
        r[n] = '\0';
    }
    return r;
}

static struct json *new_node(enum json_type t)
{
    struct json *j = calloc(1, sizeof(*j));
    if (j)
        j->type = t;
    return j;
}

static int push(struct json *arr, struct json *item, char *err, size_t errn)
{
    struct json **ni;
    if (!arr || arr->type != JSON_ARRAY)
        return 0;
    ni = realloc(arr->items, sizeof(*ni) * (size_t)(arr->count + 1));
    if (!ni) {
        if (err && errn)
            snprintf(err, errn, "out of memory");
        return 0;
    }
    arr->items = ni;
    arr->items[arr->count++] = item;
    return 1;
}

static struct json *parse_value(struct p *p);

static struct json *parse_string(struct p *p)
{
    struct json *j;
    size_t cap = 32, n = 0;
    char *out;

    if (p->i >= p->len || p->s[p->i] != '"') {
        fail(p, "expected string");
        return NULL;
    }
    p->i++;
    out = malloc(cap);
    if (!out) {
        fail(p, "out of memory");
        return NULL;
    }
    while (p->i < p->len && p->s[p->i] != '"') {
        unsigned char c = (unsigned char)p->s[p->i];
        if (c == '\\') {
            p->i++;
            if (p->i >= p->len)
                break;
            switch (p->s[p->i]) {
            case '"': c = '"'; break;
            case '\\': c = '\\'; break;
            case '/': c = '/'; break;
            case 'b': c = '\b'; break;
            case 'f': c = '\f'; break;
            case 'n': c = '\n'; break;
            case 'r': c = '\r'; break;
            case 't': c = '\t'; break;
            case 'u': {
                unsigned cp = 0, k;
                if (p->len - p->i < 5) { free(out); fail(p, "bad escape"); return NULL; }
                for (k = 0; k < 4; k++) {
                    char h = p->s[++p->i];
                    cp <<= 4;
                    if (h >= '0' && h <= '9') cp |= (unsigned)(h - '0');
                    else if (h >= 'a' && h <= 'f') cp |= (unsigned)(h - 'a' + 10);
                    else if (h >= 'A' && h <= 'F') cp |= (unsigned)(h - 'A' + 10);
                    else { free(out); fail(p, "bad unicode escape"); return NULL; }
                }
                /* encode UTF-8 (BMP only, good enough for app names) */
                if (cp < 0x80) {
                    if (n + 1 >= cap) { cap *= 2; char *nb = realloc(out, cap); if (!nb) { free(out); fail(p, "out of memory"); return NULL; } out = nb; }
                    out[n++] = (char)cp;
                } else if (cp < 0x800) {
                    if (n + 2 >= cap) { cap *= 2; char *nb = realloc(out, cap); if (!nb) { free(out); fail(p, "out of memory"); return NULL; } out = nb; }
                    out[n++] = (char)(0xC0 | (cp >> 6));
                    out[n++] = (char)(0x80 | (cp & 0x3F));
                } else {
                    if (n + 3 >= cap) { cap *= 2; char *nb = realloc(out, cap); if (!nb) { free(out); fail(p, "out of memory"); return NULL; } out = nb; }
                    out[n++] = (char)(0xE0 | (cp >> 12));
                    out[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                    out[n++] = (char)(0x80 | (cp & 0x3F));
                }
                continue;
            }
            default:
                free(out);
                fail(p, "bad escape");
                return NULL;
            }
        } else if (c < 0x20) {
            free(out);
            fail(p, "control character in string");
            return NULL;
        } else {
            if (n + 1 >= cap) { cap *= 2; char *nb = realloc(out, cap); if (!nb) { free(out); fail(p, "out of memory"); return NULL; } out = nb; }
            out[n++] = (char)c;
        }
        p->i++;
    }
    if (p->i >= p->len || p->s[p->i] != '"') {
        free(out);
        fail(p, "unterminated string");
        return NULL;
    }
    p->i++;
    out[n] = '\0';
    j = new_node(JSON_STRING);
    if (!j) { free(out); fail(p, "out of memory"); return NULL; }
    j->string = out;
    return j;
}

static struct json *parse_number(struct p *p)
{
    char *end = NULL;
    double v;
    struct json *j;
    size_t start = p->i;

    if (p->i < p->len && (p->s[p->i] == '-' || p->s[p->i] == '+'))
        p->i++;
    while (p->i < p->len && (isdigit((unsigned char)p->s[p->i]) ||
            p->s[p->i] == '.' || p->s[p->i] == 'e' || p->s[p->i] == 'E' ||
            p->s[p->i] == '+' || p->s[p->i] == '-'))
        p->i++;
    if (p->i == start)
        return NULL;
    v = strtod(p->s + start, &end);
    if (!end || end != p->s + p->i)
        return NULL;
    j = new_node(JSON_NUMBER);
    if (!j) { fail(p, "out of memory"); return NULL; }
    j->number = v;
    return j;
}

static struct json *parse_array(struct p *p)
{
    struct json *j = new_node(JSON_ARRAY);
    if (!j) { fail(p, "out of memory"); return NULL; }
    p->i++;                              /* [ */
    skip_ws(p);
    if (p->i < p->len && p->s[p->i] == ']') {
        p->i++;
        return j;
    }
    for (;;) {
        struct json *v = parse_value(p);
        if (!v) { json_free(j); return NULL; }
        if (!push(j, v, p->err, p->errn)) { json_free(v); json_free(j); return NULL; }
        skip_ws(p);
        if (p->i < p->len && p->s[p->i] == ',') { p->i++; continue; }
        if (p->i < p->len && p->s[p->i] == ']') { p->i++; break; }
        json_free(j);
        fail(p, "expected ',' or ']'");
        return NULL;
    }
    return j;
}

static struct json *parse_object(struct p *p)
{
    struct json *j = new_node(JSON_OBJECT);
    if (!j) { fail(p, "out of memory"); return NULL; }
    p->i++;                              /* { */
    skip_ws(p);
    if (p->i < p->len && p->s[p->i] == '}') {
        p->i++;
        return j;
    }
    for (;;) {
        struct json *k, *v;
        char **nk;
        skip_ws(p);
        k = parse_string(p);
        if (!k) { json_free(j); return NULL; }
        skip_ws(p);
        if (p->i >= p->len || p->s[p->i] != ':') {
            json_free(k);
            json_free(j);
            fail(p, "expected ':'");
            return NULL;
        }
        p->i++;
        skip_ws(p);
        v = parse_value(p);
        if (!v) { json_free(k); json_free(j); return NULL; }
        nk = realloc(j->keys, sizeof(*nk) * (size_t)(j->count + 1));
        if (!nk) { json_free(k); json_free(v); json_free(j); fail(p, "out of memory"); return NULL; }
        j->keys = nk;
        if (!push(j, v, p->err, p->errn)) { json_free(k); json_free(v); json_free(j); return NULL; }
        j->keys[j->count - 1] = k->string;
        k->string = NULL;
        json_free(k);
        skip_ws(p);
        if (p->i < p->len && p->s[p->i] == ',') { p->i++; continue; }
        if (p->i < p->len && p->s[p->i] == '}') { p->i++; break; }
        json_free(j);
        fail(p, "expected ',' or '}'");
        return NULL;
    }
    return j;
}

static struct json *parse_value(struct p *p)
{
    skip_ws(p);
    if (p->i >= p->len)
        return NULL;
    switch (p->s[p->i]) {
    case '{': return parse_object(p);
    case '[': return parse_array(p);
    case '"': return parse_string(p);
    case 't':
        if (lit(p, "true")) {
            struct json *j = new_node(JSON_BOOL);
            if (j) j->boolean = 1;
            return j;
        }
        return NULL;
    case 'f':
        if (lit(p, "false")) {
            struct json *j = new_node(JSON_BOOL);
            if (j) j->boolean = 0;
            return j;
        }
        return NULL;
    case 'n':
        if (lit(p, "null"))
            return new_node(JSON_NULL);
        return NULL;
    default:
        return parse_number(p);
    }
}

struct json *json_parse(const char *text, size_t len, char *err, size_t errn)
{
    struct p p;
    struct json *j;

    if (err && errn)
        err[0] = '\0';
    p.s = text;
    p.len = len;
    p.i = 0;
    p.err = err;
    p.errn = errn;
    j = parse_value(&p);
    if (!j)
        return NULL;
    skip_ws(&p);
    if (p.i != p.len) {
        json_free(j);
        if (err && errn)
            snprintf(err, errn, "trailing data at byte %zu", p.i);
        return NULL;
    }
    return j;
}

void json_free(struct json *j)
{
    int i;
    if (!j)
        return;
    if (j->string)
        free(j->string);
    if (j->items) {
        for (i = 0; i < j->count; i++) {
            json_free(j->items[i]);
            if (j->keys && j->keys[i])
                free(j->keys[i]);
        }
        free(j->items);
    }
    if (j->keys)
        free(j->keys);
    free(j);
}

struct json *json_object(const struct json *o, const char *key)
{
    int i;
    if (!o || o->type != JSON_OBJECT || !key)
        return NULL;
    for (i = 0; i < o->count; i++)
        if (o->keys[i] && strcmp(o->keys[i], key) == 0)
            return o->items[i];
    return NULL;
}

struct json *json_array(const struct json *a, int index)
{
    if (!a || a->type != JSON_ARRAY || index < 0 || index >= a->count)
        return NULL;
    return a->items[index];
}

int json_array_size(const struct json *a)
{
    return (a && a->type == JSON_ARRAY) ? a->count : 0;
}

const char *json_string(const struct json *v)
{
    return (v && v->type == JSON_STRING && v->string) ? v->string : "";
}

double json_number(const struct json *v)
{
    return (v && v->type == JSON_NUMBER) ? v->number : 0;
}

int json_bool(const struct json *v)
{
    return (v && v->type == JSON_BOOL) ? v->boolean : 0;
}

static int b64_val(int c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

unsigned char *json_base64_decode(const char *in, size_t n, size_t *outn)
{
    size_t cap = (n / 4) * 3 + 3, len = 0;
    unsigned char *out;
    int buf = 0, bits = 0;

    if (outn)
        *outn = 0;
    if (!in)
        return NULL;
    out = malloc(cap ? cap : 1);
    if (!out)
        return NULL;
    for (size_t i = 0; i < n; i++) {
        int v = b64_val((unsigned char)in[i]);
        if (in[i] == '=')
            continue;
        if (v < 0)
            continue;
        buf = (buf << 6) | v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out[len++] = (unsigned char)((buf >> bits) & 0xFF);
        }
    }
    if (outn)
        *outn = len;
    return out;
}
