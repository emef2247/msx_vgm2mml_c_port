/*
 * psgscc.h - PSG/SCC state tracking, segment construction and
 * audibility gates (milestone 5 of the C port).
 *
 * Mirrors the PSG/SCC half of py/vgm_reader.py (the _PsgState and
 * _SccState trackers and their log/trace CSVs), the segment
 * construction of py/psg.py and py/scc.py (passes 0-3 over the
 * trace rows, producing py/chip_segments.py Segments), and the
 * gate construction of py/psg_scc_performance.py (_gates over
 * audibility). Rows are kept as finished CSV line strings, as in
 * the Python buffers; segment building re-splits them, exactly
 * like the Python stages re-read the trace CSV files.
 */
#ifndef VGM2MML_PSGSCC_H
#define VGM2MML_PSGSCC_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/* A buffer of CSV row strings with the source sample position of
 * each row (the value the vgmticks column carries when present). */
typedef struct {
    char    **lines;
    uint64_t *ticks;
    size_t    n, cap;
} RowBuf;

/* ---------------------------------------------------------------- */
/* Trackers (py/vgm_reader.py)                                       */
/* ---------------------------------------------------------------- */

typedef struct {
    int include_vgmticks;
    /* Register state, mirroring _PsgState's fields. */
    int fCtrlA[3], fCtrlB[3], wNCtrl[3], vVCtrl[3], aVCtrl[3];
    int envPCtrlL[3], envPCtrlM[3], envShape[3];
    int ioParallel1[3], ioParallel2[3], psgMode[3];
    RowBuf log_ch[3];
    RowBuf trace;
} PsgState;

typedef struct {
    int scc_i;
    int include_vgmticks;
    /* Register state, mirroring _SccState's fields. */
    int f1Ctrl[5], f2Ctrl[5], vCtrl[5], enCtrl[5], enBit[5];
    int wtb_offset[5], wtb_last[5], wtbl_index[5];
    /* Current accumulating waveform per channel: 32 two-char hex
     * strings; cur_len 0 means no accumulation in progress. */
    char cur[5][32][3];
    int  cur_len[5];
    /* Global registry of completed 32-byte waveforms (hex). */
    char **wtbl;
    size_t n_wtbl, cap_wtbl;
    RowBuf log_ch[5];
    RowBuf trace;
} SccState;

void psg_init(PsgState *s, int include_vgmticks);
void psg_free(PsgState *s);
/* Apply one PSG register write (VGM command 0xA0 operands). */
void psg_write(PsgState *s, uint64_t vgmticks, int addr, int value);
int psg_output_log_csv(FILE *fp, const PsgState *s);
int psg_output_trace_csv(FILE *fp, const PsgState *s);

void scc_init(SccState *s, int scc_i, int include_vgmticks);
void scc_free(SccState *s);
/* Waveform RAM write (VGM command 0xD2 ports 0/4); offset is the
 * chip waveform address 0x00-0x9F. */
void scc_write_wave(SccState *s, uint64_t vgmticks, int offset,
                    int value);
/* Register write (ports 1-3 mapped onto 0x9880-based addresses). */
void scc_write_scc(SccState *s, uint64_t vgmticks, int address,
                   int value);
int scc_output_log_csv(FILE *fp, const SccState *s);
int scc_output_trace_csv(FILE *fp, const SccState *s);

/* ---------------------------------------------------------------- */
/* Segments (py/psg.py, py/scc.py, py/chip_segments.py)              */
/* ---------------------------------------------------------------- */

typedef struct {
    char  *ev_type;         /* owned */
    double time;
    long   ch, ticks, l, tone_period, volume, octave;
    char  *scale;           /* owned */
    long   volume_delta;
    int    has_vgmticks;
    long long vgmticks;
    int    has_vgmticks_end;
    long long vgmticks_end;
    /* The exact pass-3 row (field strings), as retained on the
     * Python Segment for evidence. */
    char **pass3_row;
    int    pass3_n;
    /* PSG-only fields (zero for SCC). */
    long   mode, noise_period, envelope_enabled, envelope_period;
    long   envelope_shape, mixer, amplitude_register;
    /* SCC-only fields (zero/empty for PSG). */
    long   previous_tone_period, enabled, volume_run_count;
    long   waveform_id;
    char  *waveform_hex;    /* owned */
    long   enable_register;
} ChipSeg;

typedef struct {
    ChipSeg *v;
    size_t   n, cap;
} ChipSegVec;

/* Segments grouped by channel, in first-appearance (trace) order.
 * waveforms is the SCC waveform registry (NULL for PSG). */
#define CHIP_MAX_CH 8
typedef struct {
    int        chs[CHIP_MAX_CH];
    int        nch;
    ChipSegVec per[CHIP_MAX_CH];
    char     **waveforms;
    size_t     n_waveforms;
} ChipSegSet;

/*
 * Build segments from a tracker's trace rows. has_vgmticks mirrors
 * the trace variant the Python build_segments call would read
 * (the legacy native route uses the vgmticks variant; the MML
 * route the plain one). When dump_dir is non-NULL, the pass 0-3
 * CSVs and the segment dump are written there under
 * <stem>.<chip>.*, mirroring build_segments(dump_passes=True).
 * Returns 0 on success.
 */
int psg_build_segments(const PsgState *s, int has_vgmticks,
                       const char *dump_dir, const char *stem,
                       ChipSegSet *out);
int scc_build_segments(const SccState *s, int has_vgmticks,
                       const char *dump_dir, const char *stem,
                       ChipSegSet *out);
void chip_segs_free(ChipSegSet *set);

/* ---------------------------------------------------------------- */
/* Gates (py/psg_scc_performance.py _gates)                          */
/* ---------------------------------------------------------------- */

typedef struct {
    size_t *idx;            /* segment indices of one gate */
    size_t  n, cap;
} GateIdx;

typedef struct {
    GateIdx *v;
    size_t   n, cap;
} GateVec;

/* Gates per channel, parallel to ChipSegSet.chs. */
typedef struct {
    GateVec per[CHIP_MAX_CH];
} GateSet;

int psg_scc_gates(const ChipSegSet *set, int is_scc, GateSet *out);
void gates_free(GateSet *g, int nch);

#endif /* VGM2MML_PSGSCC_H */
