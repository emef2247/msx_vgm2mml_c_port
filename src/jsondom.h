/* Minimal JSON DOM for the variants stage (milestone 8).

The C native stage stores voice/control parameters as canonical
JSON text (the same pair-list encoding the Python dataclasses
serialise to).  The variants projections read them back through
this parser: objects are arrays of [name, value] pairs, and a
lookup returns the LAST matching pair, matching Python's dict()
semantics on the pair list.
*/
#ifndef JSONDOM_H
#define JSONDOM_H

#include <stddef.h>

typedef enum { JD_NULL, JD_BOOL, JD_INT, JD_DOUBLE, JD_STRING, JD_ARRAY } JDType;

typedef struct JDValue JDValue;
struct JDValue {
    JDType type;
    long long integer;      /* JD_INT (and JD_BOOL as 0/1) */
    double number;          /* JD_DOUBLE */
    char *string;           /* JD_STRING (owned) */
    JDValue **items;        /* JD_ARRAY (owned) */
    size_t count;
    int is_object;          /* JD_ARRAY parsed from a JSON object:
                               items are [key, value] pairs */
};

/* Parse a NUL-terminated JSON document.  Returns NULL on error. */
JDValue *jd_parse(const char *text);
void jd_free(JDValue *value);

/* dict lookup on a pair-list array: value of the last pair whose
   first element is the string `name`, or NULL. */
const JDValue *jd_get(const JDValue *object, const char *name);
int jd_has(const JDValue *object, const char *name);

/* Typed accessors with Python-like leniency: ints accept doubles
   that are integral in range; jd_int returns `fallback` when the
   value is absent or not numeric. */
long long jd_int(const JDValue *value, long long fallback);
double jd_double(const JDValue *value, double fallback);
const char *jd_string(const JDValue *value); /* NULL when absent/not a string */

#endif
