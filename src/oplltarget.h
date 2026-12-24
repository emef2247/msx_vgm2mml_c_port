/*
 * oplltarget.h - the OPLL target renderer (py/opll_target.py with
 * py/melody_patterns.py, py/opll_note_units.py and
 * py/opll_inner_loops.py) and the rhythm projection
 * (py/rhythm_patterns.py, py/rhythm_mml.py, py/rhythm_notation.py),
 * milestone 6.
 *
 * Only the production route is ported: source_loops with the
 * structural strategy and no score timing. The legacy performed-
 * pattern route and the score-guided variants stay Python-only.
 */
#ifndef VGM2MML_OPLLTARGET_H
#define VGM2MML_OPLLTARGET_H

#include <stddef.h>
#include <stdint.h>

#include "oseg.h"
#include "util.h"

/* decode_patch(): the 24 MGSDRV voice fields of an 8-byte patch. */
void ot_decode_patch(const uint8_t patch[8], long values[24]);
/* target_note(): MGSDRV octave (clamped 1..8) and note name. */
void ot_target_note(long fnum, long block, long *octave,
                    const char **note);
/* Patch-definition header lines for one user voice. */
void ot_patch_header(StrVec *header, const uint8_t patch[8], long voice);

/*
 * opll_target.render() on the production route. updates are the
 * ticks-keyed voice-CSV patch updates in file order. Returns the
 * target MML text (malloc'd), or NULL on error (too many voices).
 */
char *opll_target_render(const OSegSet *segs,
                         const PatchUpdates *updates, int num_channels);

/* opll_target.render() with the milestone-10 debug dumps written
 * into outdir (target_notes, source-loop plans, performed dumps,
 * segment annotations, melody projection dumps). */
char *opll_target_render_d(const OSegSet *segs,
                           const PatchUpdates *updates, int num_channels,
                           const char *outdir, const char *stem);

/* rhythm_mml._target_groups() collision scan: writes the
 * collisions CSV at path (header only when there are none) and
 * returns -1 with the ValueError message in errbuf when a
 * retrigger cannot be represented. */
int rhythm_collisions_write(const OSegSet *segs, const char *path,
                            char *errbuf, size_t errbuf_size);

/* ---- shared analysis pieces (also used by the plan builder) ---- */

typedef struct {
    long duration, advance;
    Key *state;                 /* owned 13-tuple */
    char *patch;                /* owned hex or NULL (None) */
    Key *changes;               /* owned tuple of (offset, hex) */
} MelItem;

typedef struct {
    MelItem *items[9];
    size_t n[9];
    int present[9];
} MelAnalysis;

/* melody_patterns.analyze items; updates must be sorted by tick.
 * Returns 0 on success, -1 on the invalid-timing ValueError. */
int ot_mel_analyze(const OSegSet *segs, const PatchUpdates *sorted,
                   MelAnalysis *an);
void ot_mel_analysis_free(MelAnalysis *an);
Key *ot_item_signature(const MelItem *item);

typedef struct {
    long start, length;
    size_t seg_begin, seg_end;  /* segment index range */
    const char *kind;           /* "note" / "rest" */
    long duration;              /* last.tick_end - first.tick_start */
    Key *trajectory;            /* owned */
} NoteMember;

typedef struct {
    NoteMember *v;
    size_t n, cap;
} MemberVec;

/* opll_note_units.group_notes. */
void ot_group_notes(const OSegSet *segs, const MelAnalysis *an, int ch,
                    MemberVec *out);
void ot_members_free(MemberVec *mv);

typedef struct {
    int edge;
    long octave;
    const char *note;
    int has_patch;
    uint8_t patch[8];
    int continuation;
} OtDecision;

/* opll_target.segment_decisions. */
void ot_segment_decisions(const OSeg *rows, size_t n,
                          const PatchUpdates *updates, OtDecision *out);

/* ---- rhythm ---- */

typedef struct {
    const char *instrument;     /* "BD" / "SD" / "TOM" / "CYM" / "HH" */
    char letter;                /* MGSDRV rhythm letter */
    int channel;
    size_t segment_index;
    double source_time;
    long interval;
    Key *state;                 /* owned 10-tuple */
} RHit;

typedef struct {
    long tick;
    int has_gap;
    long gap;
    RHit *hits;
    size_t nhits, caphits;
} RGroup;

/* group_segments(): hits grouped by tick, ticks ascending. */
RGroup *rhythm_group_segments(const OSegSet *segs, size_t *out_n);
/* Group.signature(): (gap-or-None, hit signatures). */
Key *rhythm_group_signature(const RGroup *group);
void rhythm_groups_free(RGroup *groups, size_t n);

/*
 * rhythm_mml.render() without score timing: end is the source end
 * raised to end_tick when end_tick >= 0. Returns the rhythm text
 * (malloc'd, "" when there are no groups) or NULL on a
 * representation error.
 */
char *rhythm_render(const OSegSet *segs, int raw_ticks, long end_tick,
                    long minimum_steps);
/* render_groups() over pre-grouped (e.g. retimed proxy) segments. */
char *rhythm_render_groups(RGroup *groups, size_t ngroups,
                           int raw_ticks, long end_tick,
                           long minimum_steps);

/* rhythm_notation.optimize(). */
char *rhythm_optimize(const char *text, int raw_ticks);

#endif /* VGM2MML_OPLLTARGET_H */
