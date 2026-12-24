/*
 * nativefm.h - Milestone-7 source families for the C native stage.
 *
 * Mirrors the input side of py/native_source_music.py beyond
 * OPLL/PSG/SCC: the register decoders of py/native_registers.py
 * for the remaining chips, the FM segment analyses of
 * py/native_imports (opm/opn/opna/opn2), the shared FM gate
 * builder, the SSG auxiliary builders, and the Y8950/YMF262
 * register builders. DCSG, PCM and HuC6280/NES builders follow
 * in the same unit.
 */
#ifndef VGM2MML_NATIVEFM_H
#define VGM2MML_NATIVEFM_H

#include "native_internal.h"

/* Per-device HuC6280 latch state for decode (py/native_registers
 * keeps it in a dict keyed by device). */
typedef struct {
    int select;      /* latched channel select, default 0 */
    int control[8];  /* last control register per channel */
    int noise[8];    /* last noise register per channel */
} HucLatch;

void nfm_huc_latch_init(HucLatch *l);

/* Decode one register command into a native control
 * (py/native_registers.decode_control) for the milestone-7
 * chips: opm, opn, opna, opn2, dcsg, y8950, ymf262, huc6280,
 * nesapu. dcsg_latch (indexed by device) and huc_latch carry the
 * cross-command latch state decode_control keeps in its dict. */
void nfm_decode(Builder *b, const char *chip, int device, int cmd,
                const uint8_t *raw, size_t pos, uint64_t sample,
                long order, int *dcsg_latch, HucLatch *huc_latch);

/* The FM analyses + shared FM builder (builder.fm) for opm,
 * opna, opn2, opn, in that order. events is the walked event
 * list (address/command/vgmticks per event). */
void nfm_fm_build_all(Builder *b, const NativeEvent *events,
                      size_t n_events);

/* _opna_aux / _opn_aux: SSG units (and OPNA rhythm percussion)
 * from the decoded controls. */
void nfm_opna_aux_build(Builder *b);
void nfm_opn_aux_build(Builder *b);

/* _y8950 / _ymf262: register-state gate builders over the
 * decoded controls. */
void nfm_y8950_build(Builder *b);
void nfm_ymf262_build(Builder *b);

/* The DCSG analysis (py/native_imports/dcsg.py) and its gate
 * builder (_Builder.dcsg). */
void nfm_dcsg_build(Builder *b, const NativeEvent *events,
                    size_t n_events);

/* native_pcm.add_opn2_pcm(): YM2612 DAC PCM assets. */
void nfm_opn2_pcm_build(Builder *b, const NativeEvent *events,
                        size_t n_events);

#endif /* VGM2MML_NATIVEFM_H */
