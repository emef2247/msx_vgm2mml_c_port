/*
 * jsonw.c - see jsonw.h.  The string escaper mirrors CPython's
 * json.encoder: with ensure_ascii, every code point outside
 * 0x20..0x7e is escaped (\uXXXX, surrogate pairs above the BMP);
 * without it, only the quote, backslash and control characters
 * are.  Short escapes \b \f \n \r \t apply in both modes.
 */
#include "jsonw.h"

#include <stdio.h>
#include <string.h>

extern void opll_fmt_double(char *out, size_t out_size, double x);

static JVal *jv_new(JVKind kind)
{
    JVal *v = (JVal *)xmalloc(sizeof *v);
    memset(v, 0, sizeof *v);
    v->kind = kind;
    return v;
}

JVal *jv_null(void) { return jv_new(JV_NULL); }
JVal *jv_bool(int value) { JVal *v = jv_new(JV_BOOL); v->boolean = !!value; return v; }
JVal *jv_int(long long value) { JVal *v = jv_new(JV_INT); v->integer = value; return v; }
JVal *jv_double(double value) { JVal *v = jv_new(JV_DOUBLE); v->number = value; return v; }
JVal *jv_string(const char *value) { JVal *v = jv_new(JV_STRING); v->text = xstrdup(value); return v; }
JVal *jv_string_owned(char *value) { JVal *v = jv_new(JV_STRING); v->text = value; return v; }
JVal *jv_raw(const char *json_text) { JVal *v = jv_new(JV_RAW); v->text = xstrdup(json_text); return v; }
JVal *jv_array(void) { return jv_new(JV_ARRAY); }
JVal *jv_object(void) { return jv_new(JV_OBJECT); }

void jv_push(JVal *array, JVal *item)
{
    if (array->n == array->cap) {
        array->cap = array->cap ? array->cap * 2 : 8;
        array->items = (JVal **)xrealloc(array->items,
                                         array->cap * sizeof *array->items);
    }
    array->items[array->n++] = item;
}

void jv_set(JVal *object, const char *key, JVal *value)
{
    size_t i;
    for (i = 0; i < object->on; i++) {
        if (strcmp(object->keys[i], key) == 0) {
            jv_free(object->vals[i]);
            object->vals[i] = value;
            return;
        }
    }
    if (object->on == object->ocap) {
        object->ocap = object->ocap ? object->ocap * 2 : 8;
        object->keys = (char **)xrealloc(object->keys,
                                         object->ocap * sizeof *object->keys);
        object->vals = (JVal **)xrealloc(object->vals,
                                         object->ocap * sizeof *object->vals);
    }
    object->keys[object->on] = xstrdup(key);
    object->vals[object->on] = value;
    object->on++;
}

JVal *jv_clone(const JVal *value)
{
    JVal *out;
    size_t i;
    if (!value)
        return NULL;
    out = jv_new(value->kind);
    out->integer = value->integer;
    out->boolean = value->boolean;
    out->number = value->number;
    if (value->text)
        out->text = xstrdup(value->text);
    for (i = 0; i < value->n; i++)
        jv_push(out, jv_clone(value->items[i]));
    for (i = 0; i < value->on; i++)
        jv_set(out, value->keys[i], jv_clone(value->vals[i]));
    return out;
}

void jv_free(JVal *value)
{
    size_t i;
    if (!value)
        return;
    free(value->text);
    for (i = 0; i < value->n; i++)
        jv_free(value->items[i]);
    free(value->items);
    for (i = 0; i < value->on; i++) {
        free(value->keys[i]);
        jv_free(value->vals[i]);
    }
    free(value->keys);
    free(value->vals);
    free(value);
}

/* ---------------------------------------------------------------- */
/* String escaping                                                   */
/* ---------------------------------------------------------------- */

/* Decode one UTF-8 code point; returns the byte length consumed
 * (1 for an invalid byte, which is passed through escaped). */
static size_t utf8_decode(const unsigned char *s, size_t avail,
                          unsigned long *cp)
{
    unsigned char c = s[0];
    if (c < 0x80) { *cp = c; return 1; }
    if ((c & 0xe0) == 0xc0 && avail >= 2 && (s[1] & 0xc0) == 0x80) {
        *cp = ((unsigned long)(c & 0x1f) << 6) | (s[1] & 0x3f);
        return 2;
    }
    if ((c & 0xf0) == 0xe0 && avail >= 3 && (s[1] & 0xc0) == 0x80
        && (s[2] & 0xc0) == 0x80) {
        *cp = ((unsigned long)(c & 0x0f) << 12)
            | ((unsigned long)(s[1] & 0x3f) << 6) | (s[2] & 0x3f);
        return 3;
    }
    if ((c & 0xf8) == 0xf0 && avail >= 4 && (s[1] & 0xc0) == 0x80
        && (s[2] & 0xc0) == 0x80 && (s[3] & 0xc0) == 0x80) {
        *cp = ((unsigned long)(c & 0x07) << 18)
            | ((unsigned long)(s[1] & 0x3f) << 12)
            | ((unsigned long)(s[2] & 0x3f) << 6) | (s[3] & 0x3f);
        return 4;
    }
    *cp = c;
    return 1;
}

static void escape_char(StrBuf *out, unsigned long cp)
{
    char tmp[16];
    switch (cp) {
    case '"': sb_puts(out, "\\\""); return;
    case '\\': sb_puts(out, "\\\\"); return;
    case '\b': sb_puts(out, "\\b"); return;
    case '\f': sb_puts(out, "\\f"); return;
    case '\n': sb_puts(out, "\\n"); return;
    case '\r': sb_puts(out, "\\r"); return;
    case '\t': sb_puts(out, "\\t"); return;
    default: break;
    }
    if (cp < 0x20 || cp == 0x7f) {
        snprintf(tmp, sizeof tmp, "\\u%04lx", cp);
        sb_puts(out, tmp);
    } else if (cp <= 0xffff) {
        snprintf(tmp, sizeof tmp, "\\u%04lx", cp);
        sb_puts(out, tmp);
    } else {
        unsigned long v = cp - 0x10000;
        snprintf(tmp, sizeof tmp, "\\u%04lx\\u%04lx",
                 0xd800 + (v >> 10), 0xdc00 + (v & 0x3ff));
        sb_puts(out, tmp);
    }
}

static void write_json_string(StrBuf *out, const char *text, int ensure_ascii)
{
    const unsigned char *s = (const unsigned char *)text;
    size_t len = strlen(text), i = 0;
    sb_putc(out, '"');
    while (i < len) {
        unsigned long cp;
        size_t used = utf8_decode(s + i, len - i, &cp);
        if (!ensure_ascii && cp >= 0x20 && cp != '"' && cp != '\\') {
            sb_putn(out, text + i, used);
        } else if (ensure_ascii && cp >= 0x20 && cp <= 0x7e
                   && cp != '"' && cp != '\\') {
            sb_putc(out, (char)cp);
        } else {
            escape_char(out, cp);
        }
        i += used;
    }
    sb_putc(out, '"');
}

/* ---------------------------------------------------------------- */
/* Raw JSON re-indentation (for JV_RAW inside indented documents)    */
/* ---------------------------------------------------------------- */

/* The raw text is compact JSON produced by this codebase (", " and
 * ": " separators).  Re-indent it the way json.dump would render
 * the parsed value: structural characters outside strings drive
 * the layout; scalar text is copied verbatim. */
static void write_raw_indented(StrBuf *out, const char *text,
                               int indent, int level, int ensure_ascii)
{
    /* Compact ", " separators in the source become "," + newline;
     * scalars keep their exact source spelling, so the only safe
     * route is a token pass that copies strings verbatim (they are
     * already ASCII-escaped in our canonical text) and rewrites
     * the separators. */
    const char *p = text;
    int cur = level;
    (void)ensure_ascii;
    while (*p) {
        char c = *p;
        if (c == '"') {
            sb_putc(out, *p++);
            while (*p && *p != '"') {
                if (*p == '\\' && p[1])
                    sb_putc(out, *p++);
                sb_putc(out, *p++);
            }
            if (*p)
                sb_putc(out, *p++);
        } else if (c == '[' || c == '{') {
            char open = c, close = (c == '[') ? ']' : '}';
            const char *q = p + 1;
            while (*q == ' ')
                q++;
            sb_putc(out, open);
            p++;
            if (*q == close) {
                sb_putc(out, close);
                p = q + 1;
            } else {
                int i;
                cur++;
                sb_putc(out, '\n');
                for (i = 0; i < cur * indent; i++)
                    sb_putc(out, ' ');
            }
        } else if (c == ']' || c == '}') {
            int i;
            cur--;
            sb_putc(out, '\n');
            for (i = 0; i < cur * indent; i++)
                sb_putc(out, ' ');
            sb_putc(out, c);
            p++;
        } else if (c == ',') {
            int i;
            sb_putc(out, ',');
            p++;
            while (*p == ' ')
                p++;
            sb_putc(out, '\n');
            for (i = 0; i < cur * indent; i++)
                sb_putc(out, ' ');
        } else if (c == ':') {
            sb_puts(out, ": ");
            p++;
            while (*p == ' ')
                p++;
        } else {
            sb_putc(out, *p++);
        }
    }
}

/* ---------------------------------------------------------------- */
/* Serializer                                                        */
/* ---------------------------------------------------------------- */

static void write_indent(StrBuf *out, int indent, int level)
{
    int i;
    sb_putc(out, '\n');
    for (i = 0; i < level * indent; i++)
        sb_putc(out, ' ');
}

static void write_value(StrBuf *out, const JVal *value, int indent,
                        int level, int ensure_ascii)
{
    char tmp[64];
    size_t i;
    switch (value->kind) {
    case JV_NULL:
        sb_puts(out, "null");
        break;
    case JV_BOOL:
        sb_puts(out, value->boolean ? "true" : "false");
        break;
    case JV_INT:
        snprintf(tmp, sizeof tmp, "%lld", value->integer);
        sb_puts(out, tmp);
        break;
    case JV_DOUBLE:
        opll_fmt_double(tmp, sizeof tmp, value->number);
        sb_puts(out, tmp);
        break;
    case JV_STRING:
        write_json_string(out, value->text, ensure_ascii);
        break;
    case JV_RAW:
        if (indent > 0)
            write_raw_indented(out, value->text, indent, level, ensure_ascii);
        else
            sb_puts(out, value->text);
        break;
    case JV_ARRAY:
        if (value->n == 0) {
            sb_puts(out, "[]");
            break;
        }
        sb_putc(out, '[');
        for (i = 0; i < value->n; i++) {
            if (i)
                sb_putc(out, ',');
            if (indent > 0)
                write_indent(out, indent, level + 1);
            else if (i && indent == 0)
                sb_putc(out, ' ');
            write_value(out, value->items[i], indent, level + 1, ensure_ascii);
        }
        if (indent > 0)
            write_indent(out, indent, level);
        sb_putc(out, ']');
        break;
    case JV_OBJECT:
        if (value->on == 0) {
            sb_puts(out, "{}");
            break;
        }
        sb_putc(out, '{');
        for (i = 0; i < value->on; i++) {
            if (i)
                sb_putc(out, ',');
            if (indent > 0)
                write_indent(out, indent, level + 1);
            else if (i && indent == 0)
                sb_putc(out, ' ');
            write_json_string(out, value->keys[i], ensure_ascii);
            sb_puts(out, indent < 0 ? ":" : ": ");
            write_value(out, value->vals[i], indent, level + 1, ensure_ascii);
        }
        if (indent > 0)
            write_indent(out, indent, level);
        sb_putc(out, '}');
        break;
    }
}

void jv_write(StrBuf *out, const JVal *value, int indent, int ensure_ascii)
{
    write_value(out, value, indent, 0, ensure_ascii);
}

char *jv_dumps(const JVal *value, int indent, int ensure_ascii)
{
    StrBuf sb;
    sb_init(&sb);
    jv_write(&sb, value, indent, ensure_ascii);
    return sb_steal(&sb);
}

int jv_write_file(const char *path, const JVal *value)
{
    FILE *fp = fopen(path, "wb");
    char *text;
    if (!fp)
        return -1;
    text = jv_dumps(value, 2, 1);
    fputs(text, fp);
    fputc('\n', fp);
    free(text);
    return fclose(fp) == 0 ? 0 : -1;
}
