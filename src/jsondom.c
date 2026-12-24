#include "jsondom.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
    const char *p;
} Parser;

static JDValue *parse_value(Parser *ps);

static void skip_ws(Parser *ps) {
    while (*ps->p == ' ' || *ps->p == '\t' || *ps->p == '\n' || *ps->p == '\r')
        ps->p++;
}

static JDValue *jd_new(JDType type) {
    JDValue *v = calloc(1, sizeof *v);
    if (v) v->type = type;
    return v;
}

static int hex4(const char *p, unsigned *out) {
    unsigned value = 0;
    for (int i = 0; i < 4; i++) {
        char c = p[i];
        value <<= 4;
        if (c >= '0' && c <= '9') value |= (unsigned)(c - '0');
        else if (c >= 'a' && c <= 'f') value |= (unsigned)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') value |= (unsigned)(c - 'A' + 10);
        else return 0;
    }
    *out = value;
    return 1;
}

static void utf8_encode(char **out, unsigned cp) {
    char *w = *out;
    if (cp < 0x80) {
        *w++ = (char)cp;
    } else if (cp < 0x800) {
        *w++ = (char)(0xc0 | (cp >> 6));
        *w++ = (char)(0x80 | (cp & 0x3f));
    } else if (cp < 0x10000) {
        *w++ = (char)(0xe0 | (cp >> 12));
        *w++ = (char)(0x80 | ((cp >> 6) & 0x3f));
        *w++ = (char)(0x80 | (cp & 0x3f));
    } else {
        *w++ = (char)(0xf0 | (cp >> 18));
        *w++ = (char)(0x80 | ((cp >> 12) & 0x3f));
        *w++ = (char)(0x80 | ((cp >> 6) & 0x3f));
        *w++ = (char)(0x80 | (cp & 0x3f));
    }
    *out = w;
}

static JDValue *parse_string(Parser *ps) {
    /* ps->p at the opening quote.  Two passes: measure, then fill. */
    const char *p = ps->p + 1;
    size_t cap = 16, len = 0;
    char *buf = malloc(cap);
    if (!buf) return NULL;
    while (*p && *p != '"') {
        unsigned cp;
        if (*p == '\\') {
            p++;
            switch (*p) {
            case 'n': cp = '\n'; p++; break;
            case 't': cp = '\t'; p++; break;
            case 'r': cp = '\r'; p++; break;
            case 'b': cp = '\b'; p++; break;
            case 'f': cp = '\f'; p++; break;
            case '/': cp = '/'; p++; break;
            case '\\': cp = '\\'; p++; break;
            case '"': cp = '"'; p++; break;
            case 'u': {
                unsigned u;
                if (!hex4(p + 1, &u)) { free(buf); return NULL; }
                p += 5;
                if (u >= 0xd800 && u <= 0xdbff && p[0] == '\\' && p[1] == 'u') {
                    unsigned lo;
                    if (hex4(p + 2, &lo) && lo >= 0xdc00 && lo <= 0xdfff) {
                        u = 0x10000 + ((u - 0xd800) << 10) + (lo - 0xdc00);
                        p += 6;
                    }
                }
                cp = u;
                break;
            }
            default: free(buf); return NULL;
            }
        } else {
            cp = (unsigned char)*p++;
        }
        if (len + 5 > cap) {
            cap *= 2;
            char *grown = realloc(buf, cap);
            if (!grown) { free(buf); return NULL; }
            buf = grown;
        }
        char *w = buf + len;
        utf8_encode(&w, cp);
        len = (size_t)(w - buf);
    }
    if (*p != '"') { free(buf); return NULL; }
    buf[len] = '\0';
    ps->p = p + 1;
    JDValue *v = jd_new(JD_STRING);
    if (!v) { free(buf); return NULL; }
    v->string = buf;
    return v;
}

static JDValue *parse_number(Parser *ps) {
    const char *start = ps->p;
    char *end = NULL;
    double d = strtod(start, &end);
    if (end == start) return NULL;
    ps->p = end;
    /* Python json keeps ints as ints; the canonical parameter text
       uses plain integers for integral values.  Treat a token with
       no '.', 'e' or 'E' as an integer. */
    int is_int = 1;
    for (const char *p = start; p < end; p++)
        if (*p == '.' || *p == 'e' || *p == 'E') is_int = 0;
    JDValue *v = jd_new(is_int ? JD_INT : JD_DOUBLE);
    if (!v) return NULL;
    if (is_int) {
        v->integer = strtoll(start, NULL, 10);
        v->number = (double)v->integer;
    } else {
        v->number = d;
        v->integer = (long long)d;
    }
    return v;
}

static JDValue *parse_array(Parser *ps) {
    ps->p++; /* '[' */
    JDValue *v = jd_new(JD_ARRAY);
    if (!v) return NULL;
    size_t cap = 0;
    skip_ws(ps);
    if (*ps->p == ']') { ps->p++; return v; }
    for (;;) {
        JDValue *item = parse_value(ps);
        if (!item) { jd_free(v); return NULL; }
        if (v->count == cap) {
            cap = cap ? cap * 2 : 8;
            JDValue **grown = realloc(v->items, cap * sizeof *grown);
            if (!grown) { jd_free(item); jd_free(v); return NULL; }
            v->items = grown;
        }
        v->items[v->count++] = item;
        skip_ws(ps);
        if (*ps->p == ',') { ps->p++; continue; }
        if (*ps->p == ']') { ps->p++; return v; }
        jd_free(v);
        return NULL;
    }
}

static JDValue *parse_object(Parser *ps) {
    /* Objects become pair-list arrays, the same representation
       the native stage uses for parameter dicts; is_object keeps
       the empty-object / empty-array distinction the pair list
       alone cannot express. */
    ps->p++; /* '{' */
    JDValue *v = jd_new(JD_ARRAY);
    if (!v) return NULL;
    v->is_object = 1;
    size_t cap = 0;
    skip_ws(ps);
    if (*ps->p == '}') { ps->p++; return v; }
    for (;;) {
        skip_ws(ps);
        if (*ps->p != '"') { jd_free(v); return NULL; }
        JDValue *key = parse_string(ps);
        if (!key) { jd_free(v); return NULL; }
        skip_ws(ps);
        if (*ps->p != ':') { jd_free(key); jd_free(v); return NULL; }
        ps->p++;
        JDValue *item = parse_value(ps);
        if (!item) { jd_free(key); jd_free(v); return NULL; }
        JDValue *pair = jd_new(JD_ARRAY);
        if (!pair) { jd_free(key); jd_free(item); jd_free(v); return NULL; }
        pair->items = malloc(2 * sizeof *pair->items);
        if (!pair->items) { jd_free(key); jd_free(item); jd_free(pair); jd_free(v); return NULL; }
        pair->items[0] = key;
        pair->items[1] = item;
        pair->count = 2;
        if (v->count == cap) {
            cap = cap ? cap * 2 : 8;
            JDValue **grown = realloc(v->items, cap * sizeof *grown);
            if (!grown) { jd_free(pair); jd_free(v); return NULL; }
            v->items = grown;
        }
        v->items[v->count++] = pair;
        skip_ws(ps);
        if (*ps->p == ',') { ps->p++; continue; }
        if (*ps->p == '}') { ps->p++; return v; }
        jd_free(v);
        return NULL;
    }
}

static JDValue *parse_value(Parser *ps) {
    skip_ws(ps);
    char c = *ps->p;
    if (c == '"') return parse_string(ps);
    if (c == '[') return parse_array(ps);
    if (c == '{') return parse_object(ps);
    if (c == 't' && strncmp(ps->p, "true", 4) == 0) {
        ps->p += 4;
        JDValue *v = jd_new(JD_BOOL);
        if (v) { v->integer = 1; v->number = 1; }
        return v;
    }
    if (c == 'f' && strncmp(ps->p, "false", 5) == 0) {
        ps->p += 5;
        return jd_new(JD_BOOL);
    }
    if (c == 'n' && strncmp(ps->p, "null", 4) == 0) {
        ps->p += 4;
        return jd_new(JD_NULL);
    }
    if (c == '-' || (c >= '0' && c <= '9')) return parse_number(ps);
    return NULL;
}

JDValue *jd_parse(const char *text) {
    Parser ps = { text };
    JDValue *v = parse_value(&ps);
    if (!v) return NULL;
    skip_ws(&ps);
    if (*ps.p != '\0') { jd_free(v); return NULL; }
    return v;
}

void jd_free(JDValue *v) {
    if (!v) return;
    if (v->type == JD_STRING) free(v->string);
    if (v->type == JD_ARRAY) {
        for (size_t i = 0; i < v->count; i++) jd_free(v->items[i]);
        free(v->items);
    }
    free(v);
}

const JDValue *jd_get(const JDValue *object, const char *name) {
    if (!object || object->type != JD_ARRAY) return NULL;
    const JDValue *found = NULL;
    for (size_t i = 0; i < object->count; i++) {
        const JDValue *pair = object->items[i];
        if (pair->type == JD_ARRAY && pair->count == 2 &&
            pair->items[0]->type == JD_STRING &&
            strcmp(pair->items[0]->string, name) == 0)
            found = pair->items[1];
    }
    return found;
}

int jd_has(const JDValue *object, const char *name) {
    return jd_get(object, name) != NULL;
}

long long jd_int(const JDValue *value, long long fallback) {
    if (!value) return fallback;
    if (value->type == JD_INT || value->type == JD_BOOL) return value->integer;
    if (value->type == JD_DOUBLE) return (long long)value->number;
    return fallback;
}

double jd_double(const JDValue *value, double fallback) {
    if (!value) return fallback;
    if (value->type == JD_DOUBLE || value->type == JD_INT ||
        value->type == JD_BOOL)
        return value->number;
    return fallback;
}

const char *jd_string(const JDValue *value) {
    if (!value || value->type != JD_STRING) return NULL;
    return value->string;
}
