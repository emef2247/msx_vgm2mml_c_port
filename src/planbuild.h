/*
 * planbuild.h - The MusicalPlan lowering of _build_accepted_plan
 * (py/musical_conversion.py) for the debug route (milestone 9):
 * the accepted timing mapper (py/musical_timing.py), the PSG/SCC
 * execution builder (py/psg_scc_execution.py), the OPLL execution
 * builder (py/opll_execution.py), the plan assembly with its
 * metadata and dumps, and the execution report.
 */
#ifndef VGM2MML_PLANBUILD_H
#define VGM2MML_PLANBUILD_H

#include <stddef.h>
#include <stdint.h>

#include "accplan.h"
#include "jsonw.h"
#include "natdiag.h"
#include "plan.h"
#include "scoreguide.h"
#include "timing.h"
#include "vgm.h"

/* AcceptedTimingMapper plus choose_timing's report and the
 * plan_melody evidence the normalized OPLL builder consumes. */
typedef struct {
    TimingPlan *plan;           /* owned; NULL when not applied */
    NMelody *melody;            /* owned */
    NEvidenceVec evidence;
    NStateEvidenceVec state_evidence;
    JVal *report;               /* owned */
    char *error;                /* sticky mapper error (owned) */
} PlanMapper;

void plan_mapper_init(PlanMapper *mapper);
void plan_mapper_free(PlanMapper *mapper);
/* choose_timing(segments, voice_path, enabled=True,
 * normalization_ms=8, fm_state_ms=24, num_channels=9).
 * Returns 0, or -1 with *err_type / *err_msg set on a
 * non-ValueError failure Python would not catch there. */
int plan_mapper_choose(PlanMapper *mapper, const OSegSet *segs,
                       const PatchUpdates *updates_vg,
                       char **err_type, char **err_msg);

long long pm_step_sample(const PlanMapper *mapper, double step);
int pm_source_step(PlanMapper *mapper, long long sample, long *out);
int pm_source_sample(PlanMapper *mapper, long long sample,
                     long long *out);
long long pm_sample(const PlanMapper *mapper, long long tick,
                    int has_source, long long source);
/* boundaries(): -1 on a tolerance failure (mapper->error set). */
int pm_boundaries(PlanMapper *mapper, const long long *ticks,
                  const long long *sources, const int *has_source,
                  size_t n, long long *out);

/* build_psg_scc with source_raw and the accepted mapper.
 * Returns 0, or -1 with *err_msg set (a Python ValueError). */
int build_psg_scc_plan(PlanMapper *mapper, const Perf *perf,
                       const ChipSegSet *segs, const uint8_t *raw,
                       const NatDiag *diag, Plan *out, char **err_msg);

/* build_opll with source_raw and the accepted mapper. */
int build_opll_plan(PlanMapper *mapper, const OSegSet *segs,
                    const PatchUpdates *updates_ticks,
                    const uint8_t *raw, size_t raw_size,
                    const NatDiag *diag, Plan *out, char **err_msg);

/* _source_patterns rows for one accepted performance, appended
 * to the combined plan's patterns array. */
void plan_source_patterns(const Perf *perf, JVal *patterns);

/* The tail of _build_accepted_plan plus the execution report. */
typedef struct {
    const uint8_t *raw;
    size_t raw_size;
    /* When a pre-projection rewrote the input, the plan's
     * source_sha256 / source_header still describe the original
     * source: set orig_raw/orig_size to it (raw stays the
     * conversion input). */
    const uint8_t *orig_raw;
    size_t orig_size;
    /* The pre-projection report (borrowed), recorded as
     * source_projection; NULL writes null as before.  bindings is
     * its allocation array for the score-guide mapping. */
    const JVal *projection;
    const JVal *bindings;
    const NatDiag *diag;
    const char *input_path;     /* the original source path */
    const char *outdir;
    const char *stem;
    int native_profile;
    const JVal *force_inventory;    /* borrowed; NULL selects the
                                       native stub inventory */
    const ScoreGuide *guide;        /* borrowed; may be NULL */
    const JVal *performance;        /* native_music document */
    const char *source_error_type;  /* build_native_performance */
    const char *source_error;       /* failure, when it failed */
    Plan *plan_out;                 /* when non-NULL, receives the
                                       shared plan (combined, or the
                                       native stub) instead of it
                                       being freed */
    Plan *legacy_out;               /* when non-NULL, receives the
                                       legacy execution plan (the
                                       combined plan before any
                                       native stub replacement);
                                       the caller frees it */
    PlanMapper *mapper_out;         /* when non-NULL, on success
                                       receives the final decision
                                       mapper (after any abstain
                                       substitution); the caller frees
                                       it with plan_mapper_free */
} PlanPhase;

/* Returns 0 when the plan dumps and <stem>.execution.json are
 * written; -1 with *err_type / *err_msg set otherwise. */
int plan_phase_run(AccPlan *acc, const PlanPhase *ctx,
                   char **err_type, char **err_msg);

/* The _build_native_plan failure path: stub plan dump plus the
 * stub execution report, for a retained native performance. */
int plan_phase_stub(const PlanPhase *ctx, const char *err_type,
                    const char *err_msg);

#endif /* VGM2MML_PLANBUILD_H */
