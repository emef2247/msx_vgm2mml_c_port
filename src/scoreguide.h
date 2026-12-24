/*
 * scoreguide.h - py/score_structure.py's build() (repeats off),
 * dump() and map_partitions() for the debug route (milestone 9).
 *
 * The guide is derived from the native performance (the C Builder)
 * exactly as score_structure.build derives it from the Python
 * NativePerformance: per-unit pitch points become attack/hold
 * score events per (device, section, channel) part, rests fill the
 * gaps, and overlapping parts abstain from repeat guidance.
 */
#ifndef VGM2MML_SCOREGUIDE_H
#define VGM2MML_SCOREGUIDE_H

#include <stddef.h>

#include "jsonw.h"
#include "native.h"
#include "perf.h"
#include "psgscc.h"

typedef struct {
    char   *event_id;
    char   *device_id;
    char   *section;
    long    channel;
    long long start, end;
    int     has_midi;
    long    midi;
    char   *articulation;
    char  **unit_ids;
    size_t  n_unit_ids;
    long   *source_indices;
    size_t  n_indices;
} SgEvent;

typedef struct {
    SgEvent *events;
    size_t   n_events, cap_events;
    JVal    *json;          /* the score_guide.json document */
} ScoreGuide;

/* build(performance, repeats=False).  Returns 0 on success. */
int scoreguide_build(const Builder *b, const char *source_sha256,
                     ScoreGuide *out);
/* dump(): <stem>.score_guide.json + <stem>.score_guide.events.csv. */
int scoreguide_dump(const ScoreGuide *guide, const char *outdir,
                    const char *stem);
void scoreguide_free(ScoreGuide *guide);

/* map_partitions(guide, performance, bindings=()): the mapping
 * rows as a JV_ARRAY of JV_OBJECTs in Python dict order. */
JVal *scoreguide_map_partitions(const ScoreGuide *guide,
                                const Perf *perf,
                                const ChipSegSet *segs);
/* Write <stem>.<chip>.score_guide.mapping.json for one accepted
 * performance. */
int scoreguide_write_mapping(const ScoreGuide *guide, const Perf *perf,
                             const ChipSegSet *segs, const char *outdir,
                             const char *stem, const char *chip);

/* map_partitions with projection bindings (the allocation rows of
 * a source_projection report): guide events are matched through
 * each binding route's (source_device, source_channel) key and
 * optional source_mode section filter. */
JVal *scoreguide_map_partitions_ex(const ScoreGuide *guide,
                                   const Perf *perf,
                                   const ChipSegSet *segs,
                                   const JVal *bindings);
int scoreguide_write_mapping_ex(const ScoreGuide *guide,
                                const Perf *perf, const ChipSegSet *segs,
                                const char *outdir, const char *stem,
                                const char *chip, const JVal *bindings);

#endif /* VGM2MML_SCOREGUIDE_H */
