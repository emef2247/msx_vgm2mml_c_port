/*
 * pdump.h - py/performed_patterns.py dump_units() (milestone 10):
 * writes <prefix>.performed.units.csv / .loops.csv from per-channel
 * (notes, units, report) triples and annotates the channel's
 * segments.csv with performed_unit_id / performed_unit_kind /
 * performed_loop_path columns.
 */
#ifndef VGM2MML_PDUMP_H
#define VGM2MML_PDUMP_H

#include <stddef.h>

#include "loopplan.h"
#include "util.h"

typedef struct {
    int ch;
    /* notes (members the units span) */
    size_t nnotes;
    const long *note_start, *note_length;
    size_t *const *note_indices;
    const size_t *note_nindices;
    /* units over the notes */
    size_t nunits;
    const long *unit_first_note, *unit_last_note;   /* inclusive */
    const char *const *unit_kind;
    Key *const *unit_key;                           /* borrowed */
    /* hierarchy report rows (source-plan statuses) */
    const PlanReport *report;
} PerfChannelDump;

/* dump_path is the channel's .target_notes.csv path; the performed
 * prefix and the segments.csv path derive from it. */
void pdump_units(const char *dump_path, const PerfChannelDump *channels,
                 size_t nchannels);

#endif /* VGM2MML_PDUMP_H */
