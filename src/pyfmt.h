/*
 * pyfmt.h - Python-compatible formatting helpers for the legacy
 * debug dumps (milestone 10): str()/json.dumps() renderings of Key
 * trees, and a CSV table reader/writer mirroring the csv module's
 * DictReader/DictWriter round trips the Python annotate steps use.
 */
#ifndef VGM2MML_PYFMT_H
#define VGM2MML_PYFMT_H

#include <stddef.h>

#include "jsonw.h"
#include "util.h"

/* str() of the Python value the Key mirrors: tuples as "(a, b)",
 * one-tuples with a trailing comma, strings via repr(), bools as
 * True/False, None as None. */
char *py_str_key(const Key *k);
/* repr() of a Python str. */
void py_repr_str(const char *s, StrBuf *out);
/* The Key tree as a JVal tree (tuples become arrays). */
JVal *key_to_jval(const Key *k);
/* json.dumps() of the Key tree with default separators. */
char *py_json_key(const Key *k);

/* ---- CSV tables (csv.DictReader / DictWriter semantics) ---- */

typedef struct {
    char **fields;
    size_t nfields;
    char ***rows;       /* rows[r][c] owned strings */
    size_t nrows, caprows;
} CsvTable;

/* 0 on success; a missing file yields an empty table with no
 * fields (callers check existence the way the Python code does). */
int csvtab_read(const char *path, CsvTable *t);
/* csv.writer with QUOTE_MINIMAL and \r\n line endings. */
int csvtab_write(const char *path, const CsvTable *t);
long csvtab_col(const CsvTable *t, const char *name);
/* Append the column (existing rows get "") when absent. */
long csvtab_ensure_col(CsvTable *t, const char *name);
const char *csvtab_get(const CsvTable *t, size_t row, long col);
void csvtab_set(CsvTable *t, size_t row, long col, const char *value);
void csvtab_free(CsvTable *t);

#endif /* VGM2MML_PYFMT_H */
