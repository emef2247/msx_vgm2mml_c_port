/*
 * opll.h - YM2413 (OPLL) chip-state reconstruction (milestone 2 of
 * the C port).
 *
 * Mirrors the _OpllState tracker in py/vgm_reader.py: register
 * writes are applied to the chip state and snapshot rows are
 * accumulated for the trace CSVs the Python pipeline emits
 * (*_trace.opll.csv, *_trace.opll_regs.csv, *_trace.opll_voice.csv,
 * *_log.opll.csv), plus the pass1 dump of py/segment_utils.py
 * (*_trace.opll.pass1.csv). Rows are kept as finished strings, as
 * in the Python buffers.
 */
#ifndef VGM2MML_OPLL_H
#define VGM2MML_OPLL_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define OPLL_NUM_CH 9  /* 0..5 melody, 6..8 rhythm-capable */

/* One trace row plus the keys pass1 needs (channel, tick, samples). */
typedef struct {
    char    *text;     /* Row without line terminator */
    int      ch;
    long     ticks;
    uint64_t vgmticks; /* Source samples; meaningful with vgmticks on */
    long     l;        /* pass1: ticks until the next row on this ch */
    uint64_t vgmticks_end; /* pass1: that row's vgmticks (or its own) */
} OpllRow;

typedef struct {
    OpllRow *rows;
    size_t   count;
    size_t   cap;
} OpllRowList;

typedef struct {
    /* Register state, mirroring _OpllState's fields. */
    uint8_t fnum_low[OPLL_NUM_CH];  /* 0x10-0x18 */
    uint8_t fnum_msb[OPLL_NUM_CH];  /* 0x20-0x28 bit 0 */
    uint8_t key_blk[OPLL_NUM_CH];   /* 0x20-0x28 (masked to 0x3F) */
    uint8_t inst_vol[OPLL_NUM_CH];  /* 0x30-0x38 */
    uint8_t user_patch[8];          /* 0x00-0x07 */
    int     rhythm_mode;            /* 0x0E bit 5 of the last write */
    int     rhythm_reg;             /* Last 0x0E value (0 before any) */

    int include_vgmticks; /* Append the vgmticks column, as Python */

    OpllRowList trace;      /* *_trace.opll.csv rows */
    OpllRowList regs;       /* *_trace.opll_regs.csv rows */
    OpllRowList voice;      /* *_trace.opll_voice.csv rows */
    OpllRowList log_ch[OPLL_NUM_CH]; /* *_log.opll.csv, per channel */
} OpllState;

void opll_init(OpllState *s, int include_vgmticks);
void opll_free(OpllState *s);

/*
 * Format a double exactly like Python's repr() (shortest round-trip
 * decimal, fixed notation for decimal exponents in [-4, 16),
 * scientific outside). Shared with the pass modules, which print
 * float fields such as r_tempo the same way.
 */
void opll_fmt_double(char *out, size_t out_size, double x);

/*
 * Apply one YM2413 register write at the given source position
 * (vgmticks = 44100 Hz samples since stream start), appending any
 * trace rows the write produces, in the Python emission order.
 */
void opll_write(OpllState *s, uint64_t vgmticks, int addr, int value);

/* Full CSV writers (header + rows), mirroring output_*_csv. */
int opll_output_trace_csv(FILE *fp, const OpllState *s);
int opll_output_regs_csv(FILE *fp, const OpllState *s);
int opll_output_voice_csv(FILE *fp, const OpllState *s);
int opll_output_log_csv(FILE *fp, const OpllState *s);

/*
 * Pass 1 (py/segment_utils.py pass1_compute_l + pass1_dump_csv):
 * fill each trace row's l from the next row on the same channel,
 * then write <trace base>.pass1.csv content to fp. The Python dump
 * goes through csv.DictWriter, so lines end with "\r\n" and every
 * row gains the trailing empty field of the trace header (plus
 * vgmticks_end when vgmticks is on). Returns -1 when there are no
 * trace rows (the Python dump indexes events[0] and would fail).
 */
int opll_pass1_compute(OpllState *s);
int opll_output_pass1_csv(FILE *fp, const OpllState *s);

#endif /* VGM2MML_OPLL_H */
