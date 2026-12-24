#include "util.h"

#include <stdarg.h>
#include <stdio.h>

void *xmalloc(size_t n)
{
    void *p = malloc(n ? n : 1);
    if (!p) {
        fprintf(stderr, "fatal: out of memory\n");
        exit(1);
    }
    return p;
}

void *xrealloc(void *p, size_t n)
{
    void *q = realloc(p, n ? n : 1);
    if (!q) {
        fprintf(stderr, "fatal: out of memory\n");
        exit(1);
    }
    return q;
}

char *xstrdup(const char *s)
{
    size_t n = strlen(s) + 1;
    char *p = (char *)xmalloc(n);
    memcpy(p, s, n);
    return p;
}

char *xstrndup(const char *s, size_t n)
{
    char *p = (char *)xmalloc(n + 1);
    memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

void sb_init(StrBuf *sb)
{
    sb->cap = 256;
    sb->len = 0;
    sb->buf = (char *)xmalloc(sb->cap);
    sb->buf[0] = '\0';
}

void sb_free(StrBuf *sb)
{
    free(sb->buf);
    sb->buf = NULL;
    sb->len = sb->cap = 0;
}

void sb_reset(StrBuf *sb)
{
    sb->len = 0;
    if (sb->buf)
        sb->buf[0] = '\0';
}

static void sb_grow(StrBuf *sb, size_t extra)
{
    if (sb->len + extra + 1 > sb->cap) {
        /* a zero-initialised StrBuf (never sb_init'd) starts here;
         * doubling from cap 0 would never grow */
        if (!sb->cap)
            sb->cap = 256;
        while (sb->len + extra + 1 > sb->cap)
            sb->cap *= 2;
        sb->buf = (char *)xrealloc(sb->buf, sb->cap);
    }
}

void sb_putc(StrBuf *sb, char c)
{
    sb_grow(sb, 1);
    sb->buf[sb->len++] = c;
    sb->buf[sb->len] = '\0';
}

void sb_putn(StrBuf *sb, const char *s, size_t n)
{
    sb_grow(sb, n);
    memcpy(sb->buf + sb->len, s, n);
    sb->len += n;
    sb->buf[sb->len] = '\0';
}

void sb_puts(StrBuf *sb, const char *s)
{
    sb_putn(sb, s, strlen(s));
}

void sb_printf(StrBuf *sb, const char *fmt, ...)
{
    va_list ap;
    int need;
    va_start(ap, fmt);
    need = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (need < 0)
        return;
    sb_grow(sb, (size_t)need);
    va_start(ap, fmt);
    vsnprintf(sb->buf + sb->len, sb->cap - sb->len, fmt, ap);
    va_end(ap);
    sb->len += (size_t)need;
}

char *sb_steal(StrBuf *sb)
{
    char *r = sb->buf;
    sb->buf = NULL;
    sb->len = sb->cap = 0;
    return r ? r : xstrdup("");
}

void sv_push(StrVec *sv, char *owned)
{
    if (sv->n == sv->cap) {
        sv->cap = sv->cap ? sv->cap * 2 : 8;
        sv->v = (char **)xrealloc(sv->v, sv->cap * sizeof *sv->v);
    }
    sv->v[sv->n++] = owned;
}

void sv_push_copy(StrVec *sv, const char *s)
{
    sv_push(sv, xstrdup(s));
}

void sv_free(StrVec *sv)
{
    size_t i;
    for (i = 0; i < sv->n; i++)
        free(sv->v[i]);
    free(sv->v);
    sv->v = NULL;
    sv->n = sv->cap = 0;
}

void lv_push(LongVec *lv, long x)
{
    if (lv->n == lv->cap) {
        lv->cap = lv->cap ? lv->cap * 2 : 8;
        lv->v = (long *)xrealloc(lv->v, lv->cap * sizeof *lv->v);
    }
    lv->v[lv->n++] = x;
}

void lv_free(LongVec *lv)
{
    free(lv->v);
    lv->v = NULL;
    lv->n = lv->cap = 0;
}

/* ---- keys ---- */

static Key *key_new(KeyKind kind)
{
    Key *k = (Key *)xmalloc(sizeof *k);
    memset(k, 0, sizeof *k);
    k->kind = kind;
    return k;
}

Key *key_none(void) { return key_new(KEY_NONE); }
Key *key_int(long long v) { Key *k = key_new(KEY_INT); k->i = v; return k; }
Key *key_bool(int v)
{
    Key *k = key_new(KEY_BOOL);
    k->i = v ? 1 : 0;
    return k;
}
Key *key_dbl(double v) { Key *k = key_new(KEY_DBL); k->d = v; return k; }
Key *key_str(const char *s) { return key_owned_str(xstrdup(s)); }

Key *key_owned_str(char *s)
{
    Key *k = key_new(KEY_STR);
    k->s = s;
    return k;
}

Key *key_tup(Key **items, size_t n)
{
    Key *k = key_new(KEY_TUP);
    k->items = items;
    k->n = n;
    return k;
}

Key *key_clone(const Key *k)
{
    Key *r = key_new(k->kind);
    size_t i;
    r->i = k->i;
    r->d = k->d;
    if (k->kind == KEY_STR)
        r->s = xstrdup(k->s);
    if (k->kind == KEY_TUP) {
        r->n = k->n;
        r->items = (Key **)xmalloc((k->n ? k->n : 1) * sizeof *r->items);
        for (i = 0; i < k->n; i++)
            r->items[i] = key_clone(k->items[i]);
    }
    return r;
}

void key_free(Key *k)
{
    size_t i;
    if (!k)
        return;
    if (k->kind == KEY_STR)
        free(k->s);
    if (k->kind == KEY_TUP) {
        for (i = 0; i < k->n; i++)
            key_free(k->items[i]);
        free(k->items);
    }
    free(k);
}

static int key_is_num(const Key *k)
{
    /* Python True == 1 and hash(True) == hash(1): bools conflate
     * with ints for equality, ordering and interning. */
    return k->kind == KEY_INT || k->kind == KEY_DBL ||
           k->kind == KEY_BOOL;
}

static double key_num(const Key *k)
{
    return k->kind == KEY_DBL ? k->d : (double)k->i;
}

int key_eq(const Key *a, const Key *b)
{
    size_t i;
    if (key_is_num(a) && key_is_num(b)) {
        if (a->kind == KEY_INT && b->kind == KEY_INT)
            return a->i == b->i;
        return key_num(a) == key_num(b);
    }
    if (a->kind != b->kind)
        return 0;
    switch (a->kind) {
    case KEY_NONE:
        return 1;
    case KEY_STR:
        return strcmp(a->s, b->s) == 0;
    case KEY_TUP:
        if (a->n != b->n)
            return 0;
        for (i = 0; i < a->n; i++)
            if (!key_eq(a->items[i], b->items[i]))
                return 0;
        return 1;
    default:
        return 0;
    }
}

int key_cmp(const Key *a, const Key *b)
{
    size_t i, n;
    if (key_is_num(a) && key_is_num(b)) {
        double x = key_num(a), y = key_num(b);
        return x < y ? -1 : x > y ? 1 : 0;
    }
    if (a->kind == KEY_STR && b->kind == KEY_STR) {
        int c = strcmp(a->s, b->s);
        return c < 0 ? -1 : c > 0 ? 1 : 0;
    }
    if (a->kind == KEY_TUP && b->kind == KEY_TUP) {
        n = a->n < b->n ? a->n : b->n;
        for (i = 0; i < n; i++) {
            int c = key_cmp(a->items[i], b->items[i]);
            if (c)
                return c;
        }
        return a->n < b->n ? -1 : a->n > b->n ? 1 : 0;
    }
    /* Mixed shapes do not occur in the sorted positions the
     * pipeline uses; fall back to kind order for determinism. */
    return a->kind < b->kind ? -1 : a->kind > b->kind ? 1 : 0;
}

void key_serialize(const Key *k, StrBuf *out)
{
    size_t i;
    char tmp[40];
    switch (k->kind) {
    case KEY_NONE:
        sb_puts(out, "N;");
        break;
    case KEY_INT:
    case KEY_BOOL:
        snprintf(tmp, sizeof tmp, "I%lld;", k->i);
        sb_puts(out, tmp);
        break;
    case KEY_DBL:
        /* Integral doubles serialize as ints: Python 1 == 1.0 and
         * hash(1) == hash(1.0), so dict/set membership conflates
         * them; interning must do the same. */
        if (k->d == (double)(long long)k->d) {
            snprintf(tmp, sizeof tmp, "I%lld;", (long long)k->d);
        } else {
            snprintf(tmp, sizeof tmp, "D%.17g;", k->d);
        }
        sb_puts(out, tmp);
        break;
    case KEY_STR:
        snprintf(tmp, sizeof tmp, "S%zu:", strlen(k->s));
        sb_puts(out, tmp);
        sb_puts(out, k->s);
        sb_putc(out, ';');
        break;
    case KEY_TUP:
        snprintf(tmp, sizeof tmp, "T%zu:", k->n);
        sb_puts(out, tmp);
        for (i = 0; i < k->n; i++)
            key_serialize(k->items[i], out);
        sb_putc(out, ';');
        break;
    }
}

/* ---- interning ---- */

static unsigned long hash_str(const char *s)
{
    unsigned long h = 1469598103934665603UL;
    while (*s) {
        h ^= (unsigned char)*s++;
        h *= 1099511628211UL;
    }
    return h;
}

void intern_init(KeyIntern *t)
{
    memset(t, 0, sizeof *t);
    t->icap = 64;
    t->serial = (char **)xmalloc(t->icap * sizeof *t->serial);
    t->ids = (size_t *)xmalloc(t->icap * sizeof *t->ids);
    memset(t->serial, 0, t->icap * sizeof *t->serial);
}

void intern_free(KeyIntern *t)
{
    size_t i;
    for (i = 0; i < t->n; i++)
        key_free(t->keys[i]);
    free(t->keys);
    for (i = 0; i < t->icap; i++)
        free(t->serial[i]);
    free(t->serial);
    free(t->ids);
    memset(t, 0, sizeof *t);
}

static void intern_rehash(KeyIntern *t)
{
    size_t ncap = t->icap * 2, i;
    char **ns = (char **)xmalloc(ncap * sizeof *ns);
    size_t *ni = (size_t *)xmalloc(ncap * sizeof *ni);
    memset(ns, 0, ncap * sizeof *ns);
    for (i = 0; i < t->icap; i++) {
        size_t h;
        if (!t->serial[i])
            continue;
        h = hash_str(t->serial[i]) & (ncap - 1);
        while (ns[h])
            h = (h + 1) & (ncap - 1);
        ns[h] = t->serial[i];
        ni[h] = t->ids[i];
    }
    free(t->serial);
    free(t->ids);
    t->serial = ns;
    t->ids = ni;
    t->icap = ncap;
}

size_t intern_put(KeyIntern *t, const Key *k)
{
    StrBuf sb;
    size_t h;
    sb_init(&sb);
    key_serialize(k, &sb);
    if ((t->iused + 1) * 2 > t->icap)
        intern_rehash(t);
    h = hash_str(sb.buf) & (t->icap - 1);
    while (t->serial[h]) {
        if (strcmp(t->serial[h], sb.buf) == 0) {
            size_t id = t->ids[h];
            sb_free(&sb);
            return id;
        }
        h = (h + 1) & (t->icap - 1);
    }
    if (t->n == t->cap) {
        t->cap = t->cap ? t->cap * 2 : 16;
        t->keys = (Key **)xrealloc(t->keys, t->cap * sizeof *t->keys);
    }
    t->keys[t->n] = key_clone(k);
    t->serial[h] = sb_steal(&sb);
    t->ids[h] = t->n;
    t->iused++;
    return t->n++;
}
