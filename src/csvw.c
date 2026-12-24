#include "csvw.h"

#include <string.h>

extern void opll_fmt_double(char *out, size_t out_size, double x);

void csvw_field(FILE *fp, const char *text, int first)
{
    if (!first)
        fputc(',', fp);
    if (!strpbrk(text, ",\"\r\n")) {
        fputs(text, fp);
        return;
    }
    fputc('"', fp);
    for (; *text; text++) {
        if (*text == '"')
            fputc('"', fp);
        fputc(*text, fp);
    }
    fputc('"', fp);
}

void csvw_int(FILE *fp, long long value, int first)
{
    char tmp[32];
    snprintf(tmp, sizeof tmp, "%lld", value);
    csvw_field(fp, tmp, first);
}

void csvw_double(FILE *fp, double value, int first)
{
    char tmp[64];
    opll_fmt_double(tmp, sizeof tmp, value);
    csvw_field(fp, tmp, first);
}

void csvw_endl(FILE *fp) { fputs("\r\n", fp); }
void csvw_endl_lf(FILE *fp) { fputc('\n', fp); }

void csvw_join(char *out, size_t out_size, const char *dir,
               const char *name)
{
    size_t len = strlen(dir);
    while (len > 1 && dir[len - 1] == '/')
        len--;
    if (len == 1 && dir[0] == '/')
        snprintf(out, out_size, "/%s", name);
    else if (len == 0)
        snprintf(out, out_size, "%s", name);
    else
        snprintf(out, out_size, "%.*s/%s", (int)len, dir, name);
}
