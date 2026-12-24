/*
 * scorenorm.h - py/score_normalization.py for the blueprint stage
 * (milestone 9 step 8): normalize()'s report and dump rows, the
 * DeviceClock position map, comment_header(), and the ScoreTiming
 * view used by the note-value blueprint clock.
 *
 * Fractions are exact (numerator/denominator as __int128 pairs);
 * Python's round() on a Fraction is round-half-even, mirrored by
 * frac_round().
 */
#ifndef VGM2MML_SCORENORM_H
#define VGM2MML_SCORENORM_H

#include <stddef.h>

#include "bperf.h"
#include "jsonw.h"

typedef struct {
    __int128 num, den;      /* reduced, den > 0 */
} Frac;

Frac frac_make(long long num, long long den);
Frac frac_norm(__int128 num, __int128 den);
Frac frac_add(Frac a, Frac b);
Frac frac_mul_ll(Frac a, long long m);
long long frac_floor_div(Frac a, Frac b);   /* a // b */
long long frac_round(Frac a);               /* round-half-even */
int frac_cmp_ll(Frac a, long long v);       /* sign of a - v */

typedef struct {
    long long source, target;
} Anchor;

typedef struct {
    Anchor *anchors;
    size_t n_anchors, cap_anchors;
    char *reason;           /* owned; "" = active */
    int has_end;
    long long end_sample;
    Frac quantum;
} DeviceClock;

void device_clock_init(DeviceClock *clock, Frac quantum,
                       const char *reason, long long end_sample);
void device_clock_free(DeviceClock *clock);
long long device_clock_position(DeviceClock *clock, long long sample);

/* normalize(performance, tempo=225): the report object plus the
 * three dump row sets (each a JV_ARRAY of JV_OBJECTs). */
typedef struct {
    JVal *report;
    JVal *anchors;
    JVal *intervals;
    JVal *mappings;
} NormResult;

int scorenorm_normalize(const BPerf *perf, long tempo, NormResult *out);
void scorenorm_result_free(NormResult *result);

/* Normalization.dump(): <outdir>/blueprint_score_timing/<stem>.*
 * Returns 0 on success. */
int scorenorm_dump(const NormResult *result, const char *outdir,
                   const char *stem);

/* comment_header(text, report): inserts the score-sync comment
 * block after the #tempo line when the report has sync points.
 * malloc'd. */
char *scorenorm_comment_header(const char *text, const JVal *report);

/* ScoreTiming from timing_for_devices(). */
typedef struct {
    long tempo;
    int quantize;
    int has_end;
    long long end_sample;
    Anchor *anchors;        /* (source_sample, steps) */
    size_t n_anchors, cap_anchors;
    Frac quantum;
} ScoreTiming;

void score_timing_init(ScoreTiming *timing, const JVal *report,
                       const char **device_ids, size_t n_devices,
                       int enabled);
void score_timing_free(ScoreTiming *timing);
long long score_timing_position(ScoreTiming *timing, long long sample);
void score_timing_span(ScoreTiming *timing, long long start,
                       long long stop, long long *out_start,
                       long long *out_stop);

#endif /* VGM2MML_SCORENORM_H */
