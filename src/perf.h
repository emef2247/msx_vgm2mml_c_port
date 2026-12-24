/*
 * perf.h - the PSG/SCC performance IR of py/psg_scc_performance.py
 * (analyze) and the software volume-curve projection of
 * py/psg_scc_volume_curves.py (project), milestone 6.
 *
 * A Perf borrows the ChipSegSet it was analyzed from. Channels list
 * only the channels that produced at least one melodic note,
 * mirroring PerformanceIR.channels. Gate construction itself is
 * the milestone-5 psg_scc_gates(); here only the per-note gate id
 * lists (channel-local gate ordinals, in first-appearance order,
 * segments outside every gate skipped, as in _notes) are kept,
 * because _barrier is their only consumer on the export route.
 * The controls/boundaries evidence of the Python IR is not
 * reproduced: nothing in the export route consumes it beyond the
 * evidence dumps and the summary JSON.
 */
#ifndef VGM2MML_PERF_H
#define VGM2MML_PERF_H

#include <stddef.h>

#include "psgscc.h"
#include "util.h"

typedef struct {
    long volume, length;
} PerfRun;

typedef struct {
    int    seg_index;       /* segment that opened the partition */
    long   start, length;
    int    rest;
    PerfRun *runs;
    size_t  nruns, capruns;
    long   *indices;        /* segment_indices */
    size_t  nindices, capindices;
    long   *gate_ids;       /* channel-local gate ordinals */
    size_t  ngates, capgates;
    char  **reasons;        /* boundary_reasons (owned strings) */
    size_t  nreasons, capreasons;
} PerfNote;

typedef struct {
    int       ch;
    PerfNote *notes;
    size_t    nnotes, capnotes;
} PerfChannel;

/* One Boundary of py/psg_scc_performance.py: recorded by _notes
 * for every new partition, and retained unchanged through the
 * volume-curve projection (replace() only swaps channels), so
 * the dumps and the summary counts read this list, not the
 * projected notes. */
typedef struct {
    long    channel;
    long    segment_index;
    int     has_source;
    long long source_sample;
    long    tick;
    char  **reasons;
    size_t  nreasons;
} PerfBoundary;

typedef struct {
    int is_scc;
    const ChipSegSet *segs;     /* borrowed source segments */
    PerfChannel *chs;           /* channels with notes */
    size_t nchs, capchs;
    PerfBoundary *bounds;       /* analyze-time boundaries */
    size_t nbounds, capbounds;
} Perf;

/* Deep-copy the boundary list of src into dst (dst must be
 * zero-initialised). */
void perf_bounds_copy(Perf *dst, const Perf *src);

/* audible() / settings() of py/psg_scc_performance.py. */
int perf_audible(const ChipSeg *seg, int is_scc);
Key *perf_settings(const ChipSeg *seg, int is_scc);
/* ScoreNote.structural_key: (length, rest, settings-or-(), runs). */
Key *perf_note_key(const Perf *perf, const PerfNote *note,
                   const ChipSeg *seg);

/* analyze(): notes per channel, using the milestone-5 GateSet for
 * gate lineage. Returns 0 on success. */
int perf_analyze(const ChipSegSet *segs, const GateSet *gates,
                 int is_scc, Perf *out);
/* _barrier of py/psg_scc_volume_curves.py: NULL when the boundary
 * between two notes may join, else the static reason string. */
const char *perf_barrier(const Perf *perf, const PerfChannel *channel,
                         const PerfNote *left, const PerfNote *right,
                         int inactive_reset, int unchanged_period);
/* project() of py/psg_scc_volume_curves.py, in place. */
void perf_project_curves(Perf *perf);
void perf_free(Perf *perf);
/* Deep copy (the segment set pointer stays borrowed). Free with
 * perf_free() plus free() on the struct itself. */
Perf *perf_clone(const Perf *src);

#endif /* VGM2MML_PERF_H */
