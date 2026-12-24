/*
 * accplan.h - The front half of _build_accepted_plan
 * (py/musical_conversion.py) for the debug route (milestone 9):
 * the parse_vgm outputs, the PSG/SCC segment builds, the OPLL
 * segment build, the native performance analyses and the
 * volume-curve projections, with every diagnostic dump.
 *
 * The MusicalPlan lowering that consumes the accepted
 * performances lives in planbuild.c; this stage keeps the
 * performances and segment sets alive for it.
 */
#ifndef VGM2MML_ACCPLAN_H
#define VGM2MML_ACCPLAN_H

#include <stddef.h>
#include <stdint.h>

#include "natdiag.h"
#include "oseg.h"
#include "perf.h"
#include "psgscc.h"
#include "segment.h"
#include "vgm.h"

typedef struct {
    ChipSegSet  psg_segs, scc_segs;
    GateSet     psg_gates, scc_gates;
    Perf       *native_psg, *native_scc;
    Perf       *accepted_psg, *accepted_scc;
    SegmentList opll_segs;
    int         has_opll_segs;
    /* The OPLL register state, retained for the legacy MML writers
     * (voice-CSV patch timeline) in the debug route. */
    OpllState   opll_state;
    int         has_opll_state;
    /* For the MusicalPlan lowering: the OPLL segments grouped by
     * channel and the voice-CSV patch updates in both keyings. */
    OSegSet     opll_osegs;
    PatchUpdates opll_updates_ticks;
    PatchUpdates opll_updates_vg;
} AccPlan;

/* Returns 0 on success.  diag supplies the walked event list and
 * loop metadata (the parse_vgm side outputs). */
int accplan_run(const uint8_t *data, size_t size, const VgmHeader *header,
                const NatDiag *diag, const char *outdir, const char *stem,
                int dump_passes, AccPlan *out);
void accplan_free(AccPlan *plan);

/* The native_legacy/ folder of build_native_performance's
 * _legacy_performances (milestone 9 step 7): when the source uses
 * AY, SCC or OPLL writes and no legacy performances were supplied,
 * the source is copied to <outdir>/native_legacy/<stem>.source.vgm
 * and re-parsed there with the PSG/SCC pass dumps.  Returns 0 when
 * the folder was produced, 1 when the branch does not apply. */
int accplan_legacy_run(const uint8_t *data, size_t size,
                       const VgmHeader *header, const NatDiag *diag,
                       const char *outdir, const char *stem);

#endif /* VGM2MML_ACCPLAN_H */
