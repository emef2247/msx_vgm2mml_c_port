/*
 * segment.h - Segment construction for the OPLL path.
 *
 * Mirrors the segment-building half of py/opll.py's
 * _build_segments: the pass-4-processed events are grouped per
 * channel and turned into _Segment records (py/segment_utils.py).
 *
 * The Python pipeline's own file form for segments
 * (process_opll_csv's <stem>.opll.pass0.csv) is written after
 * _assign_voice_ids, a later stage; it carries voice_id and
 * at_token values that do not exist yet here. The C dump
 * (*_trace.opll.segments.csv) therefore uses its own layout: one
 * row per segment, channels ascending, with every field
 * _build_segments determines, in _Segment.__slots__ order.
 * voice_id is -1 and at_token empty at this stage, exactly as
 * _Segment.__init__ leaves them.
 */
#ifndef VGM2MML_SEGMENT_H
#define VGM2MML_SEGMENT_H

#include <stdio.h>

#include "pass.h"

#define SEG_NFIELDS 68
enum {
    S_EV_TYPE = 0, S_VGMTICKS, S_VGMTICKS_END, S_TIME, S_CH,
    S_TICKS, S_TICK_START, S_TICK_END, S_TEMPO, S_ONSET,
    S_KEY_ON_EDGE, S_IOI, S_MIN_IOI, S_MODE_IOI, S_L, S_FL, S_KL,
    S_VL, S_MIN_L, S_BEAT_START, S_BEAT_END, S_BEAT_POS, S_BEAT,
    S_FB, S_KB, S_VB, S_KEYON, S_IS_LEGATO, S_IS_VIBRATO,
    S_IS_PORTAMENTO, S_IS_ENVELOPE, S_FNUM, S_BLOCK, S_INST,
    S_VOL, S_SUS, S_SCALE, S_VOICE_ID, S_ODIFF, S_VDIFF, S_IS_RYT,
    S_R_TEMPO, S_R_IOI, S_R_MODE_IOI, S_R_HH_IOI, S_R_HH_MODE_IOI,
    S_BD, S_SD, S_TOM, S_TC, S_HH, S_FNUM_CH6, S_VOL_CH6,
    S_SUS_CH6, S_BLOCK_CH6, S_FNUM_CH7, S_VOL_CH7, S_SUS_CH7,
    S_BLOCK_CH7, S_FNUM_CH8, S_VOL_CH8, S_SUS_CH8, S_BLOCK_CH8,
    S_MS2_VOL, S_MS2_LEN, S_BEAT_SZ, S_GRID_SZ, S_AT_TOKEN
};

typedef struct {
    char *vals[SEG_NFIELDS]; /* Owned formatted strings */
} Segment;

typedef struct {
    Segment *segs;
    size_t   count;
    size_t   cap;
} SegmentList;

/*
 * Build segments from the pass-4 event list. Call after
 * pass4_run. Returns 0 on success.
 */
int segments_build(const PassList *list, const Pass4Info *info,
                   SegmentList *out);

/* Write the segment dump (CRLF line endings, header always
 * written, even for an empty list). */
int segments_write_csv(FILE *fp, const SegmentList *list);

void segments_free(SegmentList *list);

#endif /* VGM2MML_SEGMENT_H */
