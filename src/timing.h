/*
 * timing.h - the accepted shared clock and normalized melody
 * decisions (py/note_normalization.py, py/musical_timing.py,
 * py/fm_state_runs.py), milestone 6.
 *
 * Only the production decisions are ported: infer_timing,
 * plan_melody, render_melody with a decision plan, retime_controls,
 * compact_melody, the timeline equality checks, retime_rhythm and
 * choose_timing. Reports/evidence JSON are not reproduced.
 */
#ifndef VGM2MML_TIMING_H
#define VGM2MML_TIMING_H

#include <stddef.h>

#include "loopplan.h"
#include "oplltarget.h"
#include "oseg.h"
#include "psgscc.h"

typedef struct {
    long tempo;
    long grid;                  /* 12 or 6 */
    double samples_per_grid;    /* the fitted period */
    double phase_samples;
    double coverage;
    double tolerance_samples;
} TimingPlan;

double plan_sps(const TimingPlan *plan);        /* samples per step */
long plan_origin_step(const TimingPlan *plan);
double plan_position(const TimingPlan *plan, double sample);
long plan_onset(const TimingPlan *plan, double sample);

/* infer_timing(): NULL when no confident shared clock exists. */
TimingPlan *infer_timing(const OSegSet *segs, long bound_samples);

/* ---- normalized melody ---- */

typedef struct {
    long long source_start, source_end;
    long start_step, end_step;
    double gate_end_step;
    long gate;
    long octave, voice, volume, sus;
    const char *note;           /* static name */
    char *patch_hex;            /* owned; "" when not a user patch */
    long *source_indices;       /* owned; member segment indices */
    size_t n_source_indices;
} NState;

typedef struct {
    long start_step, end_step;
    double gate_end_step;
    int has_source_end;         /* note.end is not None in Python */
    long long source_start, source_end;
    long note_index;
    long *source_indices;       /* owned; member segment indices */
    size_t n_source_indices;
    NState *states;
    size_t nstates;
} NNote;

typedef struct {
    int channel;
    long default_gate, default_volume;
    int constant_voice, constant_volume;
    long voice;
    NNote *notes;
    size_t nnotes;
} NTrack;

typedef struct {
    uint8_t patch[8];
    long voice;
} NPatch;

typedef struct {
    NTrack *tracks;
    size_t ntracks;
    NPatch *patches;
    size_t npatches;
} NMelody;

void nmelody_free(NMelody *melody);

/* plan_melody(): NULL on a ValueError from the Python stage. */
NMelody *plan_melody(const OSegSet *segs, const PatchUpdates *updates_vg,
                     const TimingPlan *plan, int num_channels,
                     long threshold_samples);

/* Evidence rows of plan_melody (py/musical_timing.py): the
 * per-note record and the per-run state record the diagnostic
 * dumps and the timing report consume. */
typedef struct {
    long offset;
    double gate_offset;
    int gate_offset_is_int;     /* Python keeps an int when gate==0 */
    long octave;
    const char *note;           /* static name */
    long voice, volume, sus;
    char patch_hex[17];
} NKeptRun;

typedef struct {
    long channel, note_index;
    char *segment_indices;      /* owned ';'-joined member indices */
    long long source_start, source_end;
    int has_source_end;
    long target_start_step, target_end_step;
    double target_gate_end_step;
    int gate_end_is_int;        /* Python keeps an int when gate==0 */
    double onset_delta;
    int has_gate_delta;
    double gate_delta;
    int terminal_unclosed;
    long *dropped;              /* owned run indices */
    size_t ndropped;
    NKeptRun *kept;             /* owned */
    size_t nkept;
} NEvidence;

typedef struct {
    long channel, note_index, run_index;
    long long start, stop;
    char *segment_indices;      /* owned ';'-joined member indices */
    long octave;
    const char *note;           /* static name */
    long voice, volume, sus;
    char patch_hex[17];
    int omitted, protected_;
    long threshold;
} NStateEvidence;

typedef struct {
    NEvidence *v;
    size_t n, cap;
} NEvidenceVec;

typedef struct {
    NStateEvidence *v;
    size_t n, cap;
} NStateEvidenceVec;

void nevidence_free(NEvidenceVec *vec);
void nstate_evidence_free(NStateEvidenceVec *vec);

/* The Python exception text of the last plan_melody /
 * retime_rhythm failure (choose_timing's report carries it).
 * plan_melody_error_is_value() is 0 for the TypeError-class
 * failures Python would not catch as ValueError. */
const char *plan_melody_error(void);
int plan_melody_error_is_value(void);
const char *retime_rhythm_error(void);

/* plan_melody with evidence collection (either out vector may be
 * NULL).  On failure both vectors are emptied. */
NMelody *plan_melody_ex(const OSegSet *segs, const PatchUpdates *updates_vg,
                        const TimingPlan *plan, int num_channels,
                        long threshold_samples,
                        NEvidenceVec *evidence, NStateEvidenceVec *state_evidence);

/* choose_timing(): the accepted mapper; plan NULL means abstain. */
typedef struct {
    TimingPlan *plan;
    NMelody *melody;
    int applied;
} TimingMapper;

TimingMapper choose_timing(const OSegSet *segs,
                           const PatchUpdates *updates_vg,
                           long bound_samples, long threshold_samples);
void timing_mapper_free(TimingMapper *mapper);

/* length_token() of py/note_normalization.py (malloc'd; NULL when
 * steps < minimum). */
char *norm_length_token(const char *note, long steps, long minimum);

/*
 * render_melody() with a decision plan and structural source
 * loops. Returns 0 and fills both texts (malloc'd), or -1 on a
 * ValueError.
 */
int render_melody(const NMelody *melody, const TimingPlan *plan,
                  int num_channels, char **out_melody, char **out_expanded);

/* One render report row tagged with its track channel, as in
 * normalize_outputs' loop_rows (dict(ch=track.channel, **row)). */
typedef struct { PlanRow row; long ch; } NLoopRow;
typedef struct { NLoopRow *v; size_t n, cap; } NLoopRows;
void nloop_rows_free(NLoopRows *rows);
/* render_melody() additionally collecting the per-track source
 * loop render report rows into loops (may be NULL). */
int render_melody_r(const NMelody *melody, const TimingPlan *plan,
                    int num_channels, char **out_melody,
                    char **out_expanded, NLoopRows *loops);

/* compact_melody() (malloc'd; NULL on a parse error). */
char *compact_melody(const char *text);
/* melodic_timeline() equality between two texts. */
int melodic_timeline_equal(const char *a, const char *b);
/* The analyze_mml leaf timeline equality normalize_outputs uses. */
int text_timeline_equal(const char *a, const char *b);

/* control_boundary_step(): -1 on a tolerance ValueError. */
long control_boundary_step(double tick, const TimingPlan *plan,
                           long previous, int has_sample, double sample);

/* retime_controls() (malloc'd; NULL on error). */
char *retime_controls(const char *text, const TimingPlan *plan,
                      const ChipSegSet *segs);

/*
 * retime_rhythm(): fills proxies (an OSegSet whose rhythm rows
 * carry retimed ticks; other channels are shallow copies) and
 * *maximum (the largest boundary shift in samples). Returns 0, or
 * -1 on a ValueError. Caller frees proxies with oseg_free plus the
 * row arrays it owns (see timing.c).
 */
int retime_rhythm(const OSegSet *segs, const TimingPlan *plan,
                  OSegSet *proxies, double *maximum);
void retime_proxies_free(OSegSet *proxies);

#endif /* VGM2MML_TIMING_H */
