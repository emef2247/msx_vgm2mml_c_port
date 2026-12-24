/*
 * util.h - shared helpers for the milestone-6 stages: growable
 * string buffers, string vectors, and Python-tuple-like key values
 * used wherever the Python stages compare, sort, intern or hash
 * tuples (structural keys, settings, signatures, runs).
 *
 * Key equality mirrors Python: bools compare equal to the ints
 * 0/1, ints and doubles compare numerically, strings compare by
 * content, tuples compare elementwise. Serialization (for hashing
 * and interning) is exact for the value shapes the pipeline uses.
 */
#ifndef VGM2MML_UTIL_H
#define VGM2MML_UTIL_H

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

void *xmalloc(size_t n);
void *xrealloc(void *p, size_t n);
char *xstrdup(const char *s);
char *xstrndup(const char *s, size_t n);

/* Growable byte string. */
typedef struct {
    char  *buf;
    size_t len, cap;
} StrBuf;

void sb_init(StrBuf *sb);
void sb_free(StrBuf *sb);
void sb_reset(StrBuf *sb);
void sb_putc(StrBuf *sb, char c);
void sb_puts(StrBuf *sb, const char *s);
void sb_putn(StrBuf *sb, const char *s, size_t n);
void sb_printf(StrBuf *sb, const char *fmt, ...);
/* Detach the buffer (NUL-terminated); caller owns it. */
char *sb_steal(StrBuf *sb);

/* Vector of owned strings. */
typedef struct {
    char **v;
    size_t n, cap;
} StrVec;

void sv_push(StrVec *sv, char *owned);
void sv_push_copy(StrVec *sv, const char *s);
void sv_free(StrVec *sv);

/* Vector of longs. */
typedef struct {
    long *v;
    size_t n, cap;
} LongVec;

void lv_push(LongVec *lv, long x);
void lv_free(LongVec *lv);

/* ---- Python-like key values ---- */

typedef enum { KEY_NONE, KEY_INT, KEY_DBL, KEY_STR, KEY_TUP, KEY_BOOL } KeyKind;

typedef struct Key Key;
struct Key {
    KeyKind kind;
    long long i;        /* KEY_INT (bools are stored as ints) */
    double    d;        /* KEY_DBL */
    char     *s;        /* KEY_STR (owned) */
    Key     **items;    /* KEY_TUP (owned) */
    size_t    n;        /* KEY_TUP length */
};

Key *key_none(void);
Key *key_int(long long v);
Key *key_bool(int v);
Key *key_dbl(double v);
Key *key_str(const char *s);
Key *key_owned_str(char *s);
/* Tuple builder: takes ownership of the items array and elements. */
Key *key_tup(Key **items, size_t n);
Key *key_clone(const Key *k);
void key_free(Key *k);
/* Python == on the supported shapes. */
int key_eq(const Key *a, const Key *b);
/* Python < ordering on the supported shapes (tuples of ints,
 * strings and nested tuples; ints/doubles compare numerically). */
int key_cmp(const Key *a, const Key *b);
/* Canonical serialization; equal keys serialize identically. */
void key_serialize(const Key *k, StrBuf *out);

/* Interning table: returns a stable id per distinct key. */
typedef struct {
    Key  **keys;
    size_t n, cap;
    /* open-addressing index over serialized keys */
    char **serial;
    size_t *ids;
    size_t icap, iused;
} KeyIntern;

void intern_init(KeyIntern *t);
void intern_free(KeyIntern *t);
/* Intern a clone of k; returns the id (index into t->keys). */
size_t intern_put(KeyIntern *t, const Key *k);

#endif /* VGM2MML_UTIL_H */
