/*
 * melpat.h - py/melody_patterns.py and py/rhythm_patterns.py
 * dump_analysis ports (milestone 10): exact tandem-repeat pattern
 * candidates over per-channel Segment items, their CSV dumps, and
 * the segments.csv pattern annotation.
 */
#ifndef VGM2MML_MELPAT_H
#define VGM2MML_MELPAT_H

#include <stddef.h>

#include "oplltarget.h"
#include "psgscc.h"
#include "util.h"

typedef struct {
    long pattern_id, group_start, repeats;
} MelOccurrence;

typedef struct {
    Key ***patterns;        /* patterns[p][s] borrowed signature keys */
    size_t *pattern_len;
    size_t npatterns, cappatterns;
    MelOccurrence *occurrences;
    size_t noccurrences, capoccurrences;
} MelPatterns;

/* rhythm_patterns.find_patterns over signature keys (borrowed). */
void mel_find_patterns(Key **signatures, size_t n, MelPatterns *out);
void mel_patterns_free(MelPatterns *patterns);

/* melody_patterns.dump_analysis for the PSG/SCC legacy segments.
 * Returns 0, or -1 with err filled on the invalid-timing
 * ValueError. */
int melpat_dump_psg_scc(const ChipSegSet *segs, int is_scc,
                        const char *outdir, const char *stem,
                        char *err, size_t err_size);
/* melody_patterns.dump_analysis for OPLL (items from the melody
 * analysis the target render also uses). */
int melpat_dump_opll(const OSegSet *segs, const MelAnalysis *an,
                     const char *outdir, const char *stem,
                     char *err, size_t err_size);
/* rhythm_patterns.dump_analysis for OPLL rhythm segments. */
int melpat_dump_rhythm(const OSegSet *segs, const char *outdir,
                       const char *stem);

#endif /* VGM2MML_MELPAT_H */
