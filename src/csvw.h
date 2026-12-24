/*
 * csvw.h - Python csv-module compatible field writer (milestone 9).
 *
 * Mirrors csv.writer with the default dialect: a field is quoted
 * when it contains a comma, a quote, CR or LF; quotes are doubled.
 * Row terminators are "\r\n" unless a dump passes lineterminator
 * '\n' explicitly (chip_segments).  Values are formatted the way
 * Python's csv writes them: str(value), with None as the empty
 * string.
 */
#ifndef VGM2MML_CSVW_H
#define VGM2MML_CSVW_H

#include <stdio.h>

void csvw_field(FILE *fp, const char *text, int first);
void csvw_int(FILE *fp, long long value, int first);
void csvw_double(FILE *fp, double value, int first);
void csvw_endl(FILE *fp);     /* "\r\n" */
void csvw_endl_lf(FILE *fp);  /* "\n" */

/* Join dir + name the way pathlib does for str(Path(dir) / name):
 * a single '/' separator, trailing slashes on dir folded away. */
void csvw_join(char *out, size_t out_size, const char *dir,
               const char *name);

#endif /* VGM2MML_CSVW_H */
