/*
 * oseg.h - typed view over the OPLL SegmentList (milestone 6).
 *
 * The Python stages read _Segment attributes directly; the C
 * Segment stores formatted strings, so this view parses the fields
 * the target/timing stages consume, grouped by channel the way
 * py/opll.py's _build_segments returns them (melody 0..8, rhythm
 * expansion rows 9..13). vgmticks presence mirrors the Python
 * None: an empty string field means "no value".
 */
#ifndef VGM2MML_OSEG_H
#define VGM2MML_OSEG_H

#include <stddef.h>
#include <stdint.h>

#include "opll.h"
#include "segment.h"

#define OSEG_MAX_CH 14

typedef struct {
    const Segment *seg;         /* borrowed */
    const char *ev_type;
    double time;
    long ch, ticks, tick_start, tick_end;
    long onset;
    int keyon, key_on_edge, is_legato, is_vibrato, is_portamento,
        is_envelope, is_ryt;
    long fnum, block, inst, vol, sus;
    long fnum_ch6, block_ch6, fnum_ch7, block_ch7, fnum_ch8, block_ch8;
    int has_vgmticks, has_vgmticks_end;
    long long vgmticks, vgmticks_end;
} OSeg;

typedef struct {
    OSeg  *rows[OSEG_MAX_CH];
    size_t n[OSEG_MAX_CH];
} OSegSet;

/* Group a built SegmentList by channel. Returns 0 on success. */
int oseg_build(const SegmentList *list, OSegSet *out);
void oseg_free(OSegSet *set);

/* One voice-CSV patch update: (key, 8 patch bytes). The key is the
 * ticks column for the target renderer, the vgmticks column for
 * the timing planner. */
typedef struct {
    long long key;
    uint8_t patch[8];
} PatchUpdate;

typedef struct {
    PatchUpdate *v;
    size_t n, cap;
} PatchUpdates;

/* Collect patch updates from the voice rows, in row order.
 * key_field: 3 = ticks, 7 = vgmticks. Rows without the field are
 * skipped (the Python readers index the CSV columns by name). */
void patch_updates_collect(const OpllState *opll, int key_field,
                           PatchUpdates *out);
void patch_updates_free(PatchUpdates *updates);
/* Stable sort by key (py/melody_patterns.analyze sorts its copy). */
void patch_updates_sort(PatchUpdates *updates);
/* updates[bisect_right(keys, key) - 1], or the zero patch. */
void patch_at(const PatchUpdates *updates, long long key, uint8_t out[8]);

/* Python round() on a double: round half to even. */
long py_round(double x);
/* round() of a non-negative rational num/den, half to even. */
long long py_round_frac(long long num, long long den);

#endif /* VGM2MML_OSEG_H */
