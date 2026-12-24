/*
 * jsonw.h - Ordered JSON values with a CPython-compatible writer
 * (milestone 9).
 *
 * The diagnostic JSON files are produced by Python's
 * json.dump(value, stream, indent=2) + '\n', or json.dumps(value)
 * for the compact evidence strings.  Byte equality therefore needs
 * CPython's exact layout: insertion-ordered object keys, ", " /
 * ": " separators in compact mode, newline + two-space steps in
 * indent mode, empty containers rendered inline, ensure_ascii
 * escaping (the Python default) and repr-style shortest
 * round-trip floats (opll_fmt_double).
 *
 * JV_RAW carries an already-serialised JSON document (the native
 * stage's canonical pair-list parameter text) and is emitted
 * verbatim in compact mode; in indent mode it is re-indented by a
 * structural pass over the text, mirroring what json.dump does
 * with the parsed value.
 */
#ifndef VGM2MML_JSONW_H
#define VGM2MML_JSONW_H

#include <stddef.h>

#include "util.h"

typedef enum {
    JV_NULL, JV_BOOL, JV_INT, JV_DOUBLE, JV_STRING, JV_RAW,
    JV_ARRAY, JV_OBJECT
} JVKind;

typedef struct JVal JVal;
struct JVal {
    JVKind kind;
    long long integer;   /* JV_INT */
    int boolean;         /* JV_BOOL */
    double number;       /* JV_DOUBLE */
    char *text;          /* JV_STRING / JV_RAW (owned) */
    JVal **items;        /* JV_ARRAY (owned) */
    size_t n, cap;
    char **keys;         /* JV_OBJECT (owned) */
    JVal **vals;
    size_t on, ocap;
};

JVal *jv_null(void);
JVal *jv_bool(int value);
JVal *jv_int(long long value);
JVal *jv_double(double value);
JVal *jv_string(const char *value);       /* copies */
JVal *jv_string_owned(char *value);       /* takes ownership */
JVal *jv_raw(const char *json_text);      /* copies; emitted as JSON */
JVal *jv_array(void);
JVal *jv_object(void);
void jv_push(JVal *array, JVal *item);    /* takes ownership of item */
void jv_set(JVal *object, const char *key, JVal *value);
void jv_free(JVal *value);
JVal *jv_clone(const JVal *value);

/* Serialise with Python json.dumps semantics.  indent > 0 selects
 * that many spaces per level (diagnostics use 2); indent == 0 is
 * the compact form with ", " and ": " separators.  ensure_ascii
 * mirrors the Python keyword (1 for json.dump/dumps defaults). */
void jv_write(StrBuf *out, const JVal *value, int indent, int ensure_ascii);
char *jv_dumps(const JVal *value, int indent, int ensure_ascii);

/* Write json.dump(value, indent=2) + '\n' to path (UTF-8). */
int jv_write_file(const char *path, const JVal *value);

#endif /* VGM2MML_JSONW_H */
