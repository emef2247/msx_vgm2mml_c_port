/*
 * pass.h - Inspectable analysis passes over OPLL trace events.
 *
 * The Python passes (py/segment_utils.py) operate on event dicts
 * read back from the trace CSV (pass0_read_csv). The C port mirrors
 * that: PassEvent values are the same field strings, in the same
 * key order, and passes mutate them in place. Milestone 2 covers
 * pass 1 (in opll.c) and pass 2 here; milestone 3 adds the
 * pre-pass-3 tick_start/tick_end assignment, the pass 3 dump
 * (pass-through in the live path) and pass 4.
 */
#ifndef VGM2MML_PASS_H
#define VGM2MML_PASS_H

#include <stdio.h>

#include "opll.h"

/* Key slots. 0..55 are the trace columns, 56 is the trace header's
 * unnamed trailing field, 57/58 exist only in the vgmticks variant,
 * 59 is appended by pass 2 (py/segment_utils.py sets the dict key
 * 'key_on_edge' during pass2_compute_onsets_and_ioi), 60/61 are
 * appended by py/opll.py's _build_segments just before the pass 3
 * dump ('tick_start' / 'tick_end'). */
#define PASS_MAXKEYS 62
enum {
    P_TYPE = 0, P_TIME, P_CH, P_TICKS, P_L, P_FL, P_KL, P_VL,
    P_BEAT_POS, P_BEAT, P_FB, P_KB, P_VB, P_KEYON, P_IS_LEGATO,
    P_IS_VIBRATO, P_IS_PORTAMENTO, P_IS_ENVELOPE, P_FNUM, P_BLOCK,
    P_INST, P_VOL, P_SUS, P_SCALE, P_IOI, P_ONSET, P_TEMPO, P_IS_RYT,
    P_R_TEMPO, P_R_IOI, P_R_MODE_IOI, P_R_HH_IOI, P_R_HH_MODE_IOI,
    P_BDSDTOMTCHH, P_BD, P_SD, P_TOM, P_TC, P_HH, P_BD_VOL, P_SD_VOL,
    P_TOM_VOL, P_TC_VOL, P_HH_VOL, P_FNUM_CH6, P_VOL_CH6, P_SUS_CH6,
    P_BLOCK_CH6, P_FNUM_CH7, P_VOL_CH7, P_SUS_CH7, P_BLOCK_CH7,
    P_FNUM_CH8, P_VOL_CH8, P_SUS_CH8, P_BLOCK_CH8,
    P_UNNAMED = 56, P_VGMTICKS, P_VGMTICKS_END, P_KEY_ON_EDGE,
    P_TICK_START, P_TICK_END
};

typedef struct {
    char *vals[PASS_MAXKEYS]; /* Owned strings; NULL prints as '' */
} PassEvent;

typedef struct {
    PassEvent *evs;
    size_t     count;
    size_t     cap;
    int        include_vgmticks;
    int        key_order[PASS_MAXKEYS]; /* Dump column order */
    int        nkeys;
} PassList;

/*
 * Build the event list from the tracker's trace rows, applying the
 * pass-1 results (call after opll_pass1_compute). Mirrors
 * pass0_read_csv + pass1_compute_l's value state.
 */
int pass_build_events(const OpllState *s, PassList *out);

void pass_free(PassList *list);

/*
 * Pass 2 (py/segment_utils.py, in py/opll.py's call order):
 * pass2_compute_fl_kl_vl, pass2_expand_rhythm,
 * pass2_compute_onsets_and_ioi,
 * pass2_mark_legato_vibrato_portamento_envelope. The last step
 * reorders the list channel-major, as in Python.
 */
void pass2_run(PassList *list);

/*
 * Write a pass dump (csv module semantics: CRLF line endings).
 * Returns -1 without writing when the list is empty, mirroring
 * the *_dump_csv functions' early return.
 */
int pass_write_csv(FILE *fp, const PassList *list);

/*
 * The pre-pass-3 step of py/opll.py's _build_segments: assign
 * tick_start (= ticks) and tick_end (= ticks + l) on every event.
 * The two keys are appended to the dump column order, after
 * key_on_edge, matching the Python dict insertion order. Call
 * after the pass 2 dump has been written.
 */
void pass3_prepare(PassList *list);

/* Results of pass4_compute_beats that _build_segments also needs
 * for the segment fields (min_ioi / mode_ioi / min_l naming follows
 * py/segment_utils.py; mode_ioi is an int unless the median
 * fallback produced a float). */
typedef struct {
    double min_l;            /* float: int(min_l_base) + 0.4 */
    long   base;             /* compute_min_l's base */
    long   min_ioi;
    long   mode_ioi;
    double mode_ioi_float;
    int    mode_ioi_is_float;
    long   bpm;
    long   ticks_per_step;
} Pass4Info;

/*
 * Pass 4 (py/segment_utils.py pass4_compute_beats, with
 * compute_min_l): beat / beat_pos from min_l, fb/kb/vb, and the
 * IOI-derived min_ioi / mode_ioi / tempo broadcast. Pass 3 itself
 * is dump-only in the live path (the events pass through
 * unchanged), so there is no pass 3 computation to run.
 */
void pass4_run(PassList *list, Pass4Info *info);

/* Value accessors shared with the segment stage. pass_ev_int
 * mirrors the passes' _ival (''/missing/unparseable -> default). */
long pass_ev_int_d(const PassEvent *ev, int key, long dflt);
long pass_ev_int(const PassEvent *ev, int key);
const char *pass_ev_str(const PassEvent *ev, int key);

#endif /* VGM2MML_PASS_H */
