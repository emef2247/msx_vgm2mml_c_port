#include "pyfmt.h"

#include <stdio.h>

#include "csvw.h"
#include <stdlib.h>
#include <string.h>

extern void opll_fmt_double(char *out, size_t out_size, double x);

/* ---- Python str()/repr() of Key trees ---- */

void py_repr_str(const char *s, StrBuf *out)
{
    int has_single = strchr(s, '\'') != NULL;
    int has_double = strchr(s, '"') != NULL;
    char quote = (has_single && !has_double) ? '"' : '\'';
    const unsigned char *p = (const unsigned char *)s;
    sb_putc(out, quote);
    for (; *p; p++) {
        unsigned char c = *p;
        if (c == '\\') {
            sb_puts(out, "\\\\");
        } else if (c == (unsigned char)quote) {
            sb_putc(out, '\\');
            sb_putc(out, (char)c);
        } else if (c == '\n') {
            sb_puts(out, "\\n");
        } else if (c == '\r') {
            sb_puts(out, "\\r");
        } else if (c == '\t') {
            sb_puts(out, "\\t");
        } else if (c < 0x20 || c == 0x7f) {
            sb_printf(out, "\\x%02x", c);
        } else {
            sb_putc(out, (char)c);
        }
    }
    sb_putc(out, quote);
}

static void str_key_rec(const Key *k, StrBuf *out)
{
    size_t i;
    char tmp[64];
    switch (k->kind) {
    case KEY_NONE:
        sb_puts(out, "None");
        break;
    case KEY_BOOL:
        sb_puts(out, k->i ? "True" : "False");
        break;
    case KEY_INT:
        snprintf(tmp, sizeof tmp, "%lld", k->i);
        sb_puts(out, tmp);
        break;
    case KEY_DBL:
        opll_fmt_double(tmp, sizeof tmp, k->d);
        sb_puts(out, tmp);
        break;
    case KEY_STR:
        py_repr_str(k->s, out);
        break;
    case KEY_TUP:
        sb_putc(out, '(');
        for (i = 0; i < k->n; i++) {
            if (i)
                sb_puts(out, ", ");
            str_key_rec(k->items[i], out);
        }
        if (k->n == 1)
            sb_putc(out, ',');
        sb_putc(out, ')');
        break;
    }
}

char *py_str_key(const Key *k)
{
    StrBuf out;
    sb_init(&out);
    str_key_rec(k, &out);
    return sb_steal(&out);
}

JVal *key_to_jval(const Key *k)
{
    size_t i;
    JVal *arr;
    switch (k->kind) {
    case KEY_NONE:
        return jv_null();
    case KEY_BOOL:
        return jv_bool(k->i != 0);
    case KEY_INT:
        return jv_int(k->i);
    case KEY_DBL:
        return jv_double(k->d);
    case KEY_STR:
        return jv_string(k->s);
    case KEY_TUP:
        arr = jv_array();
        for (i = 0; i < k->n; i++)
            jv_push(arr, key_to_jval(k->items[i]));
        return arr;
    }
    return jv_null();
}

char *py_json_key(const Key *k)
{
    JVal *value = key_to_jval(k);
    char *text = jv_dumps(value, 0, 1);
    jv_free(value);
    return text;
}

/* ---- CSV tables ---- */

static char *read_whole_file(const char *path, size_t *out_len)
{
    FILE *fp = fopen(path, "rb");
    StrBuf buf;
    char chunk[8192];
    size_t n;
    if (!fp)
        return NULL;
    sb_init(&buf);
    while ((n = fread(chunk, 1, sizeof chunk, fp)) > 0)
        sb_putn(&buf, chunk, n);
    fclose(fp);
    *out_len = buf.len;
    return sb_steal(&buf);
}

static void table_push_row(CsvTable *t, char **cells)
{
    if (t->nrows == t->caprows) {
        t->caprows = t->caprows ? t->caprows * 2 : 16;
        t->rows = (char ***)xrealloc(t->rows, t->caprows * sizeof *t->rows);
    }
    t->rows[t->nrows++] = cells;
}

int csvtab_read(const char *path, CsvTable *t)
{
    size_t len = 0, pos = 0;
    char *data = read_whole_file(path, &len);
    int first = 1;
    memset(t, 0, sizeof *t);
    if (!data)
        return -1;
    while (pos < len) {
        /* one record: fields up to an unquoted newline */
        char **cells = NULL;
        size_t ncells = 0, capcells = 0;
        int record_done = 0;
        while (!record_done) {
            StrBuf field;
            sb_init(&field);
            if (pos < len && data[pos] == '"') {
                pos++;
                while (pos < len) {
                    char c = data[pos];
                    if (c == '"') {
                        if (pos + 1 < len && data[pos + 1] == '"') {
                            sb_putc(&field, '"');
                            pos += 2;
                        } else {
                            pos++;
                            break;
                        }
                    } else {
                        sb_putc(&field, c);
                        pos++;
                    }
                }
                /* skip to the delimiter */
                while (pos < len && data[pos] != ',' && data[pos] != '\n' &&
                       data[pos] != '\r')
                    pos++;
            } else {
                while (pos < len && data[pos] != ',' && data[pos] != '\n' &&
                       data[pos] != '\r') {
                    sb_putc(&field, data[pos]);
                    pos++;
                }
            }
            if (ncells == capcells) {
                capcells = capcells ? capcells * 2 : 8;
                cells = (char **)xrealloc(cells, capcells * sizeof *cells);
            }
            cells[ncells++] = sb_steal(&field);
            if (pos < len && data[pos] == ',') {
                pos++;
                continue;
            }
            if (pos < len && data[pos] == '\r')
                pos++;
            if (pos < len && data[pos] == '\n')
                pos++;
            record_done = 1;
        }
        if (first) {
            t->fields = cells;
            t->nfields = ncells;
            first = 0;
        } else {
            /* pad / truncate to the header width, as DictReader
             * fills missing values and the annotate writers only
             * ever emit the declared fields */
            size_t c;
            if (ncells < t->nfields) {
                cells = (char **)xrealloc(cells,
                                          t->nfields * sizeof *cells);
                for (c = ncells; c < t->nfields; c++)
                    cells[c] = xstrdup("");
            } else if (ncells > t->nfields) {
                for (c = t->nfields; c < ncells; c++)
                    free(cells[c]);
            }
            table_push_row(t, cells);
        }
    }
    free(data);
    return 0;
}

int csvtab_write(const char *path, const CsvTable *t)
{
    FILE *fp = fopen(path, "wb");
    size_t r, c;
    if (!fp)
        return -1;
    for (c = 0; c < t->nfields; c++)
        csvw_field(fp, t->fields[c], c == 0);
    csvw_endl(fp);
    for (r = 0; r < t->nrows; r++) {
        for (c = 0; c < t->nfields; c++)
            csvw_field(fp, t->rows[r][c], c == 0);
        csvw_endl(fp);
    }
    fclose(fp);
    return 0;
}

long csvtab_col(const CsvTable *t, const char *name)
{
    size_t c;
    for (c = 0; c < t->nfields; c++)
        if (strcmp(t->fields[c], name) == 0)
            return (long)c;
    return -1;
}

long csvtab_ensure_col(CsvTable *t, const char *name)
{
    long existing = csvtab_col(t, name);
    size_t r;
    if (existing >= 0)
        return existing;
    t->fields = (char **)xrealloc(t->fields,
                                  (t->nfields + 1) * sizeof *t->fields);
    t->fields[t->nfields] = xstrdup(name);
    for (r = 0; r < t->nrows; r++) {
        t->rows[r] = (char **)xrealloc(t->rows[r],
                                       (t->nfields + 1) * sizeof *t->rows[r]);
        t->rows[r][t->nfields] = xstrdup("");
    }
    return (long)t->nfields++;
}

const char *csvtab_get(const CsvTable *t, size_t row, long col)
{
    if (col < 0 || row >= t->nrows)
        return "";
    return t->rows[row][col];
}

void csvtab_set(CsvTable *t, size_t row, long col, const char *value)
{
    if (col < 0 || row >= t->nrows)
        return;
    free(t->rows[row][col]);
    t->rows[row][col] = xstrdup(value);
}

void csvtab_free(CsvTable *t)
{
    size_t r, c;
    for (c = 0; c < t->nfields; c++)
        free(t->fields[c]);
    free(t->fields);
    for (r = 0; r < t->nrows; r++) {
        for (c = 0; c < t->nfields; c++)
            free(t->rows[r][c]);
        free(t->rows[r]);
    }
    free(t->rows);
    memset(t, 0, sizeof *t);
}
