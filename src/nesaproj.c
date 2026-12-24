/*
 * nesaproj.c - Port of py/nesapu_projection.py (milestone 12):
 * the NES APU -> SCC/PSG/OPLL projection and its prepare() file
 * route, following the hucproj.c arrangement.
 */
#include "nesaproj.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "csvw.h"
#include "natdiag.h"
#include "native_internal.h"
#include "oseg.h"
#include "sha256.h"
#include "util.h"

#define TARGET_CLOCK 1789773
#define SLICE_SAMPLES 735       /* nesapu.SLICE_SAMPLES = 44100/60 */

static void sha256_hex(const uint8_t *data, size_t size, char out[65])
{
    uint8_t digest[32];
    static const char hexd[] = "0123456789abcdef";
    int i;
    Sha256 ctx;
    sha256_init(&ctx);
    sha256_update(&ctx, data, size);
    sha256_final(&ctx, digest);
    for (i = 0; i < 32; i++) {
        out[2 * i] = hexd[digest[i] >> 4];
        out[2 * i + 1] = hexd[digest[i] & 15];
    }
    out[64] = '\0';
}

static const int DUTY_HIGH_STEPS[4] = {4, 8, 16, 24};
static const int TRIANGLE_LEVELS[32] = {
    15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0,
    0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15
};
static const char *const GAIN_KINDS[NES_GAIN_COUNT] = {
    "pulse", "triangle", "noise", "dpcm", "fds"
};

/* ---------------------------------------------------------------- */
/* errors                                                            */
/* ---------------------------------------------------------------- */

typedef struct {
    char *type;                 /* owned */
    char *msg;                  /* owned */
} ProjErr;

static void perr_set(ProjErr *err, const char *type, const char *msg)
{
    free(err->type);
    free(err->msg);
    err->type = xstrdup(type);
    err->msg = xstrdup(msg ? msg : "");
}

static void perr_projection(ProjErr *err, const char *msg)
{
    perr_set(err, "ProjectionError", msg);
}

static const JVal *jv_get(const JVal *obj, const char *key)
{
    size_t i;
    if (!obj || obj->kind != JV_OBJECT)
        return NULL;
    for (i = 0; i < obj->on; i++)
        if (strcmp(obj->keys[i], key) == 0)
            return obj->vals[i];
    return NULL;
}

static void perr_free(ProjErr *err)
{
    free(err->type);
    free(err->msg);
    err->type = err->msg = NULL;
}

/* ---------------------------------------------------------------- */
/* small helpers                                                     */
/* ---------------------------------------------------------------- */

static uint32_t read_u32(const uint8_t *raw, size_t size, size_t off)
{
    if (off + 4 > size)
        return 0;
    return (uint32_t)raw[off] | ((uint32_t)raw[off + 1] << 8) |
           ((uint32_t)raw[off + 2] << 16) | ((uint32_t)raw[off + 3] << 24);
}

static uint16_t read_u16(const uint8_t *raw, size_t size, size_t off)
{
    if (off + 2 > size)
        return 0;
    return (uint16_t)(raw[off] | (raw[off + 1] << 8));
}

static void duty_wave(int duty, int out[32])
{
    int high = DUTY_HIGH_STEPS[duty & 3], i;
    for (i = 0; i < 32; i++)
        out[i] = i < high ? 124 : -124;
}

static void triangle_wave(int out[32])
{
    int i;
    for (i = 0; i < 32; i++)
        out[i] = (int)py_round((TRIANGLE_LEVELS[i] - 7.5) * 16);
}

static int wave_eq(const int *a, const int *b)
{
    return memcmp(a, b, 32 * sizeof(int)) == 0;
}

/* _scc_period: returns the clamped register; *out_hz the result. */
static long scc_period(double source_hz, double *out_hz)
{
    long reg = py_round(2.0 * TARGET_CLOCK / (32 * source_hz)) - 1;
    long clamped = reg < 9 ? 9 : reg > 4095 ? 4095 : reg;
    *out_hz = 2.0 * TARGET_CLOCK / (32 * (clamped + 1));
    return clamped;
}

static long noise_period(double rate, double *out_hz)
{
    long reg = py_round(TARGET_CLOCK / (16 * rate));
    long clamped = reg < 1 ? 1 : reg > 31 ? 31 : reg;
    *out_hz = TARGET_CLOCK / (16.0 * clamped);
    return clamped;
}

/* _opll_pitch */
static void opll_pitch(double hz, long *fnum_out, int *block_out,
                       double *hz_out)
{
    int block;
    for (block = 0; block < 8; block++) {
        long fnum = py_round(hz * 524288 / (49716 * (1 << block)));
        if (fnum <= 511) {
            if (fnum < 1)
                fnum = 1;
            *fnum_out = fnum;
            *block_out = block;
            *hz_out = (double)(49716LL * fnum * (1 << block)) / 524288;
            return;
        }
    }
    *fnum_out = 511;
    *block_out = 7;
    *hz_out = (double)(49716LL * 511 * 128) / 524288;
}

static long scaled(const double *gains, int has_gains, int kind,
                   long volume)
{
    double gain = has_gains ? gains[kind] : 1.0;
    long v;
    if (gain == 1.0 || volume <= 0)
        return volume;
    v = py_round(volume * gain);
    return v < 1 ? 1 : v > 15 ? 15 : v;
}

/* Neumaier compensated sum (CPython 3.12 float sum()). */
static double neumaier_sum(const double *values, size_t n)
{
    double sum = 0.0, c = 0.0;
    size_t i;
    for (i = 0; i < n; i++) {
        double x = values[i];
        double t = sum + x;
        if (fabs(sum) >= fabs(x))
            c += (sum - t) + x;
        else
            c += (x - t) + sum;
        sum = t;
    }
    return sum + c;
}

/* ---------------------------------------------------------------- */
/* byte buffer                                                       */
/* ---------------------------------------------------------------- */

typedef struct {
    uint8_t *data;
    size_t len, cap;
} ByteBuf;

static void bb_put(ByteBuf *b, const void *src, size_t n)
{
    if (b->len + n > b->cap) {
        size_t want = b->cap ? b->cap : 256;
        while (want < b->len + n)
            want *= 2;
        b->data = (uint8_t *)xrealloc(b->data, want);
        b->cap = want;
    }
    memcpy(b->data + b->len, src, n);
    b->len += n;
}

static void bb_byte(ByteBuf *b, uint8_t v)
{
    bb_put(b, &v, 1);
}

static void bb_u32at(ByteBuf *b, size_t off, uint32_t v)
{
    b->data[off] = (uint8_t)(v & 0xFF);
    b->data[off + 1] = (uint8_t)((v >> 8) & 0xFF);
    b->data[off + 2] = (uint8_t)((v >> 16) & 0xFF);
    b->data[off + 3] = (uint8_t)((v >> 24) & 0xFF);
}

/* ---------------------------------------------------------------- */
/* loop metadata (py/vgm_loop.py's read_loop_metadata, via natdiag)  */
/* ---------------------------------------------------------------- */

typedef struct {
    int has_address;
    long long loop_address;
    long long loop_start_samples;
    char *status;               /* owned */
} LoopInfo;

static int loop_info(const uint8_t *raw, size_t size, LoopInfo *out,
                     ProjErr *err)
{
    NatDiag diag;
    char *analyze_err = NULL;
    const JVal *loop_obj, *address, *start, *status;
    memset(out, 0, sizeof *out);
    memset(&diag, 0, sizeof diag);
    if (natdiag_analyze(raw, size, &diag, &analyze_err) != 0) {
        perr_set(err, "ValueError",
                 analyze_err ? analyze_err : "analysis failed");
        free(analyze_err);
        return -1;
    }
    /* natdiag moves the loop object into the report; read it back
     * from there (as hucproj's loop_info does). */
    loop_obj = diag.report ? jv_get(diag.report, "loop") : NULL;
    if (loop_obj) {
        address = jv_get(loop_obj, "loop_address");
        start = jv_get(loop_obj, "loop_start_samples");
        status = jv_get(loop_obj, "status");
        if (address && address->kind == JV_INT) {
            out->has_address = 1;
            out->loop_address = address->integer;
        }
        if (start && start->kind == JV_INT)
            out->loop_start_samples = start->integer;
        if (status && status->kind == JV_STRING)
            out->status = xstrdup(status->text);
    }
    if (!out->status)
        out->status = xstrdup("no_loop");
    natdiag_free(&diag);
    return 0;
}

static void loop_info_free(LoopInfo *info)
{
    free(info->status);
    info->status = NULL;
}

/* ---------------------------------------------------------------- */
/* _validate_loop                                                    */
/* ---------------------------------------------------------------- */

typedef struct {
    long long lo, hi;
    int has_values;
    NesapuView values;
} ChanRow;

typedef struct {
    long long lo, hi;
    int has_values;
    int cells[32];
    long volume;
} SliceRow;

typedef struct {
    ChanRow *rows[5];
    size_t n_rows[5], cap_rows[5];
    SliceRow *slices;
    size_t n_slices, cap_slices;
} LoopIntervals;

static void intervals_free(LoopIntervals *iv)
{
    int ch;
    for (ch = 0; ch < 5; ch++)
        free(iv->rows[ch]);
    free(iv->slices);
    memset(iv, 0, sizeof *iv);
}

static void loop_intervals(const NesapuTrace *trace, long long begin,
                           long long end, LoopIntervals *out)
{
    int ch;
    size_t i;
    memset(out, 0, sizeof *out);
    for (ch = 0; ch < 5; ch++) {
        for (i = 0; i < trace->n_segments; i++) {
            const NesapuSegment *seg = &trace->segments[i];
            long long lo, hi;
            if (seg->channel != ch)
                continue;
            if (seg->end_vgmticks <= begin ||
                seg->start_vgmticks >= end)
                continue;
            lo = (seg->start_vgmticks > begin ? seg->start_vgmticks
                                              : begin) - begin;
            hi = (seg->end_vgmticks < end ? seg->end_vgmticks : end)
                 - begin;
            if (out->n_rows[ch] &&
                out->rows[ch][out->n_rows[ch] - 1].hi == lo) {
                ChanRow *last = &out->rows[ch][out->n_rows[ch] - 1];
                int same = last->has_values == seg->state.audible &&
                    (!seg->state.audible ||
                     (last->values.kind == seg->state.kind &&
                      last->values.period == seg->state.period &&
                      last->values.duty == seg->state.duty &&
                      last->values.volume == seg->state.volume &&
                      last->values.lfsr_mode == seg->state.lfsr_mode &&
                      last->values.noise_period_index ==
                          seg->state.noise_period_index &&
                      last->values.control == seg->state.control &&
                      last->values.sweep == seg->state.sweep &&
                      last->values.wave_id == seg->state.wave_id &&
                      last->values.mod_ratio == seg->state.mod_ratio));
                if (same) {
                    last->hi = hi;
                    continue;
                }
            }
            if (out->n_rows[ch] == out->cap_rows[ch])
                out->rows[ch] = (ChanRow *)xgrow(
                    out->rows[ch], &out->cap_rows[ch],
                    sizeof *out->rows[ch]);
            {
                ChanRow *row = &out->rows[ch][out->n_rows[ch]++];
                row->lo = lo;
                row->hi = hi;
                row->has_values = seg->state.audible;
                row->values = seg->state;
            }
        }
    }
    for (i = 0; i < trace->n_slices; i++) {
        const NesapuSlice *item = &trace->slices[i];
        long long lo, hi;
        if (item->end_vgmticks <= begin ||
            item->start_vgmticks >= end)
            continue;
        lo = (item->start_vgmticks > begin ? item->start_vgmticks
                                           : begin) - begin;
        hi = (item->end_vgmticks < end ? item->end_vgmticks : end)
             - begin;
        if (out->n_slices) {
            SliceRow *last = &out->slices[out->n_slices - 1];
            if (last->hi == lo &&
                memcmp(last->cells, item->cells, sizeof item->cells) ==
                        0 &&
                last->volume == item->volume) {
                last->hi = hi;
                continue;
            }
        }
        if (out->n_slices == out->cap_slices)
            out->slices = (SliceRow *)xgrow(out->slices,
                                            &out->cap_slices,
                                            sizeof *out->slices);
        {
            SliceRow *row = &out->slices[out->n_slices++];
            row->lo = lo;
            row->hi = hi;
            row->has_values = 1;
            memcpy(row->cells, item->cells, sizeof item->cells);
            row->volume = item->volume;
        }
    }
}

static int chan_rows_match(const LoopIntervals *a, const LoopIntervals *b,
                           int ch, long tolerance)
{
    size_t i;
    if (a->n_rows[ch] != b->n_rows[ch])
        return 0;
    for (i = 0; i < a->n_rows[ch]; i++) {
        const ChanRow *x = &a->rows[ch][i], *y = &b->rows[ch][i];
        long long dx = (x->hi - x->lo) - (y->hi - y->lo);
        if (x->has_values != y->has_values)
            return 0;
        if (x->has_values &&
            (x->values.kind != y->values.kind ||
             x->values.period != y->values.period ||
             x->values.duty != y->values.duty ||
             x->values.volume != y->values.volume ||
             x->values.lfsr_mode != y->values.lfsr_mode ||
             x->values.noise_period_index !=
                 y->values.noise_period_index ||
             x->values.control != y->values.control ||
             x->values.sweep != y->values.sweep ||
             x->values.wave_id != y->values.wave_id ||
             x->values.mod_ratio != y->values.mod_ratio))
            return 0;
        if (dx < 0)
            dx = -dx;
        if (dx > tolerance)
            return 0;
    }
    return 1;
}

static int slice_rows_match(const LoopIntervals *a,
                            const LoopIntervals *b, long tolerance)
{
    size_t i;
    if (a->n_slices != b->n_slices)
        return 0;
    for (i = 0; i < a->n_slices; i++) {
        const SliceRow *x = &a->slices[i], *y = &b->slices[i];
        long long dx = (x->hi - x->lo) - (y->hi - y->lo);
        if (memcmp(x->cells, y->cells, sizeof x->cells) != 0 ||
            x->volume != y->volume)
            return 0;
        if (dx < 0)
            dx = -dx;
        if (dx > tolerance)
            return 0;
    }
    return 1;
}

/* Returns 0 and fills *diff (a JV_ARRAY of channel ints and/or the
 * string "dpcm"); -1 with err set on ProjectionError/analysis
 * failure. */
static int validate_loop(const uint8_t *raw, size_t size,
                         const NesapuTrace *trace,
                         const LoopInfo *loop, JVal **diff_out,
                         ProjErr *err)
{
    long long start = loop->loop_start_samples;
    long long end = trace->source_end_vgmticks;
    NatEvent *events = NULL;
    size_t n_events = 0;
    char *ev_err = NULL;
    ByteBuf expanded = {NULL, 0, 0};
    NesapuTrace repeated;
    char *an_err = NULL;
    long tolerance;
    LoopIntervals first, second;
    JVal *diff;
    int ch, rc = -1;

    *diff_out = NULL;
    if (end - start <= 0) {
        perr_projection(err, "NES APU loop has no positive duration");
        return -1;
    }
    if (natdiag_events(raw, size, &events, &n_events, &ev_err) != 0) {
        perr_set(err, "ValueError", ev_err ? ev_err : "walk failed");
        free(ev_err);
        return -1;
    }
    {
        size_t end_address = events[n_events - 1].address;
        size_t loop_address = (size_t)loop->loop_address;
        bb_put(&expanded, raw, end_address);
        bb_put(&expanded, raw + loop_address,
               end_address - loop_address);
        bb_byte(&expanded, 0x66);
        bb_u32at(&expanded, 4, (uint32_t)(expanded.len - 4));
        bb_u32at(&expanded, 0x14, 0);
        bb_u32at(&expanded, 0x1C, 0);
    }
    free(events);
    if (nesapu_analyze(expanded.data, expanded.len, &repeated,
                       &an_err) != 0) {
        perr_set(err, "ValueError", an_err ? an_err : "analysis failed");
        free(an_err);
        free(expanded.data);
        return -1;
    }
    free(expanded.data);
    tolerance = trace->clock_hz
                    ? (long)ceil(7457.0 * 44100 / trace->clock_hz)
                    : 184;
    loop_intervals(&repeated, start, end, &first);
    loop_intervals(&repeated, end, end + (end - start), &second);
    diff = jv_array();
    for (ch = 0; ch < 5; ch++)
        if (!chan_rows_match(&first, &second, ch, tolerance))
            jv_push(diff, jv_int(ch));
    if (!slice_rows_match(&first, &second, tolerance))
        jv_push(diff, jv_string("dpcm"));
    intervals_free(&first);
    intervals_free(&second);
    nesapu_trace_free(&repeated);
    *diff_out = diff;
    rc = 0;
    return rc;
}

/* ---------------------------------------------------------------- */
/* _validate_target_loop                                             */
/* ---------------------------------------------------------------- */

typedef struct {
    int ay[16];
    int opll[64];
    int scc[4][256];
} TargetState;

static void snapshot_serialize(const TargetState *st, StrBuf *out)
{
    int ch, n;
    for (ch = 0; ch < 3; ch++) {
        if (st->ay[ch + 8] &&
            (st->ay[7] & (9 << ch)) != (9 << ch)) {
            sb_printf(out, "(%d,%d,", st->ay[ch * 2] +
                                         256 * st->ay[ch * 2 + 1],
                      st->ay[ch + 8]);
            if (st->ay[7] & (1 << (ch + 3)))
                sb_puts(out, "N)");
            else
                sb_printf(out, "%d)", st->ay[6]);
        } else {
            sb_puts(out, "N");
        }
        sb_putc(out, '|');
    }
    for (ch = 0; ch < 5; ch++) {
        int base = ch < 3 ? ch : 3;
        if ((st->scc[3][0] & (1 << ch)) && st->scc[2][ch]) {
            sb_printf(out, "(%d,%d,(",
                      st->scc[1][ch * 2] + 256 * st->scc[1][ch * 2 + 1],
                      st->scc[2][ch]);
            for (n = 0; n < 32; n++)
                sb_printf(out, "%s%d", n ? "," : "",
                          st->scc[0][base * 32 + n]);
            sb_puts(out, "))");
        } else {
            sb_puts(out, "N");
        }
        sb_putc(out, '|');
    }
    for (ch = 0; ch < 9; ch++) {
        if (st->opll[0x20 + ch] & 16) {
            sb_printf(out, "(%d,%d,%d,", st->opll[0x10 + ch],
                      st->opll[0x20 + ch], st->opll[0x30 + ch]);
            if (st->opll[0x30 + ch] >> 4) {
                sb_puts(out, "()");
            } else {
                sb_putc(out, '(');
                for (n = 0; n < 8; n++)
                    sb_printf(out, "%s%d", n ? "," : "", st->opll[n]);
                sb_putc(out, ')');
            }
            sb_putc(out, ')');
        } else {
            sb_puts(out, "N");
        }
        sb_putc(out, '|');
    }
}

/* One traversal; appends "wait:snapshot;" entries to out.  When
 * from_loop_only is set, commands before the loop address are
 * skipped (their writes do not apply).  Returns -1 when a write
 * indexes outside the Python lists (IndexError there). */
static int target_traverse(const uint8_t *raw, const NatEvent *events,
                           size_t n_events, long long loop_address,
                           int from_loop_only, TargetState *st,
                           StrBuf *out)
{
    size_t i;
    for (i = 0; i < n_events; i++) {
        const NatEvent *command = &events[i];
        size_t pos = command->address;
        if (from_loop_only && (long long)pos < loop_address)
            continue;
        if (command->command == 0xA0) {
            int reg = raw[pos + 1];
            if (reg >= 16)
                return -1;
            st->ay[reg] = raw[pos + 2];
        } else if (command->command == 0x51) {
            int reg = raw[pos + 1];
            if (reg >= 64)
                return -1;
            st->opll[reg] = raw[pos + 2];
        } else if (command->command == 0xD2) {
            int port = raw[pos + 1];
            if (port < 4)
                st->scc[port][raw[pos + 2]] = raw[pos + 3];
        }
        if (command->wait && (long long)pos >= loop_address) {
            sb_printf(out, "%u:", command->wait);
            snapshot_serialize(st, out);
            sb_putc(out, ';');
        }
    }
    return 0;
}

/* Returns 1/0 for periodic/not, or -1 with err set. */
static int validate_target_loop(const uint8_t *raw, size_t size,
                                  ProjErr *err)
{
    LoopInfo loop;
    NatEvent *events = NULL;
    size_t n_events = 0;
    char *ev_err = NULL;
    TargetState st;
    StrBuf first, second;
    int result = -1;

    if (loop_info(raw, size, &loop, err) != 0)
        return -1;
    if (!loop.has_address) {
        loop_info_free(&loop);
        return 1;
    }
    if (natdiag_events(raw, size, &events, &n_events, &ev_err) != 0) {
        perr_set(err, "ValueError", ev_err ? ev_err : "walk failed");
        free(ev_err);
        loop_info_free(&loop);
        return -1;
    }
    memset(&st, 0, sizeof st);
    sb_init(&first);
    sb_init(&second);
    if (target_traverse(raw, events, n_events, loop.loop_address, 0,
                        &st, &first) != 0 ||
        target_traverse(raw, events, n_events, loop.loop_address, 1,
                        &st, &second) != 0) {
        perr_set(err, "IndexError",
                 "list assignment index out of range");
        goto done;
    }
    result = (first.len == second.len &&
              (first.len == 0 ||
               memcmp(first.buf, second.buf, first.len) == 0))
                 ? 1
                 : 0;
done:
    sb_free(&first);
    sb_free(&second);
    free(events);
    loop_info_free(&loop);
    return result;
}

/* ---------------------------------------------------------------- */
/* project                                                           */
/* ---------------------------------------------------------------- */

typedef struct {
    long long sample;
    long seq;
    uint8_t bytes[4];
    int len;
    long event_id;              /* -1 = None */
} EmitEvent;

typedef struct {
    int source_channel;
    long long start, end;
} GateSpan;

typedef struct {
    EmitEvent *events;
    size_t n_events, cap_events;
    long seq;
    GateSpan *gates;
    size_t n_gates, cap_gates;
    JVal *controls, *writes, *gates_j;
    ByteBuf body;
    long long cursor;
    long loop_address;          /* -1 = None */
} Project;

static void emit_event(Project *p, long long sample,
                       const uint8_t *bytes, int len, long event_id)
{
    EmitEvent *e;
    if (p->n_events == p->cap_events)
        p->events = (EmitEvent *)xgrow(p->events, &p->cap_events,
                                       sizeof *p->events);
    e = &p->events[p->n_events++];
    e->sample = sample;
    e->seq = p->seq++;
    memcpy(e->bytes, bytes, (size_t)len);
    e->len = len;
    e->event_id = event_id;
}

static void emit3(Project *p, long long sample, int b0, int b1, int b2,
                  long event_id)
{
    uint8_t bytes[3] = {(uint8_t)b0, (uint8_t)b1, (uint8_t)b2};
    emit_event(p, sample, bytes, 3, event_id);
}

static void emit_scc(Project *p, long long sample, int port, int reg,
                     int value, long event_id)
{
    uint8_t bytes[4] = {0xD2, (uint8_t)port, (uint8_t)reg,
                        (uint8_t)(value & 255)};
    emit_event(p, sample, bytes, 4, event_id);
}

static void push_gate(Project *p, int source_channel, long long start,
                      long long end, long start_id, long end_id)
{
    JVal *row = jv_object();
    GateSpan *g;
    jv_set(row, "source_channel", jv_int(source_channel));
    jv_set(row, "start_vgmticks", jv_int(start));
    jv_set(row, "end_vgmticks", jv_int(end));
    jv_set(row, "start_source_event_id",
           start_id < 0 ? jv_null() : jv_int(start_id));
    jv_set(row, "end_source_event_id",
           end_id < 0 ? jv_null() : jv_int(end_id));
    jv_push(p->gates_j, row);
    if (p->n_gates == p->cap_gates)
        p->gates = (GateSpan *)xgrow(p->gates, &p->cap_gates,
                                     sizeof *p->gates);
    g = &p->gates[p->n_gates++];
    g->source_channel = source_channel;
    g->start = start;
    g->end = end;
}

static void push_control(Project *p, long event_id, long long vgmticks,
                         int source_channel, const char *chip,
                         long target_channel, long source_period,
                         long target_period, double source_hz,
                         double target_hz, double cents, long volume,
                         const char *waveform)
{
    JVal *row = jv_object();
    jv_set(row, "source_event_id",
           event_id < 0 ? jv_null() : jv_int(event_id));
    jv_set(row, "vgmticks", jv_int(vgmticks));
    jv_set(row, "source_channel", jv_int(source_channel));
    jv_set(row, "target_chip", jv_string(chip));
    jv_set(row, "target_channel", jv_int(target_channel));
    jv_set(row, "source_period", jv_int(source_period));
    jv_set(row, "target_period", jv_int(target_period));
    jv_set(row, "source_hz", jv_double(source_hz));
    jv_set(row, "target_hz", jv_double(target_hz));
    jv_set(row, "pitch_error_cents", jv_double(cents));
    jv_set(row, "target_volume", jv_int(volume));
    jv_set(row, "enabled", jv_bool(1));
    jv_set(row, "waveform", jv_string(waveform));
    jv_push(p->controls, row);
}

static int event_cmp(const void *a, const void *b)
{
    const EmitEvent *x = (const EmitEvent *)a,
                    *y = (const EmitEvent *)b;
    if (x->sample != y->sample)
        return x->sample < y->sample ? -1 : 1;
    if (x->seq != y->seq)
        return x->seq < y->seq ? -1 : 1;
    return 0;
}

static void project_free(Project *p)
{
    free(p->events);
    free(p->gates);
    free(p->body.data);
    memset(p, 0, sizeof *p);
}

typedef struct {
    int has_key;
    long key_reg, key_vol, key_extra;
    int has_period;
    long period;
} ChanCache;

static long slice_period_value(void)
{
    return py_round(2.0 * TARGET_CLOCK / (32 * 60)) - 1;
}

int nesapu_project(const uint8_t *raw, size_t size,
                   const NesapuTrace *trace, const double *gains,
                   int has_gains, NesapuProjection *out,
                   char **err_type, char **err_msg)
{
    ProjErr err;
    NatEvent *commands = NULL;
    size_t n_commands = 0, ci;
    char *ev_err = NULL;
    Project p;
    int present[256] = {0};
    int passthrough[256] = {0};
    int ay_present;
    JVal *blocks_j = jv_array();
    long clamped_pitches = 0;
    int lanes_chip[8];          /* 0 scc, 1 psg, 2 opll, -1 none */
    long lanes_dest[8];
    int fds_audible = 0;
    int has_slices;
    long slice_period = slice_period_value();
    long noise_scc_segments = 0, noise_omitted_segments = 0,
         noise_lane_deferred = 0;
    int fds_route = 0;          /* 0 none, 1 scc, 2 opll, 3 omitted */
    long fds_opll_channels[2] = {0, 0};
    int n_fds_opll = 0;
    JVal *loop_differences = NULL;
    JVal *fds_presets_j = jv_object();
    int has_loop = 0;
    long long loop_start = 0;
    long loop_restored = 0;
    int target_loop_periodic = -1;      /* -1 = None */
    ByteBuf result = {NULL, 0, 0};
    int rc = -1;

    memset(&err, 0, sizeof err);
    memset(out, 0, sizeof *out);
    memset(&p, 0, sizeof p);
    p.controls = jv_array();
    p.writes = jv_array();
    p.gates_j = jv_array();
    p.loop_address = -1;

    if (natdiag_events(raw, size, &commands, &n_commands, &ev_err)
        != 0) {
        perr_set(&err, "ValueError", ev_err ? ev_err : "walk failed");
        free(ev_err);
        goto fail;
    }
    /* Data blocks are accounted, never emitted. */
    {
        int foreign_found = 0, foreign_type = 0;
        size_t foreign_addr = 0;
        for (ci = 0; ci < n_commands; ci++) {
            size_t address = commands[ci].address;
            int block_type;
            uint32_t block_size;
            int has_start;
            long start_address;
            JVal *row;
            if (commands[ci].command != 0x67)
                continue;
            block_type = raw[address + 2];
            block_size = read_u32(raw, size, address + 3);
            has_start = block_type >= 0xC0 && block_type <= 0xDF &&
                        block_size >= 2;
            start_address = has_start
                                ? read_u16(raw, size, address + 7)
                                : -1;
            row = jv_object();
            {
                char type_text[16];
                snprintf(type_text, sizeof type_text, "%#x",
                         block_type);
                jv_set(row, "type", jv_string(type_text));
            }
            jv_set(row, "address", jv_int((long long)address));
            jv_set(row, "size_bytes", jv_int((long long)block_size));
            jv_set(row, "start_address",
                   has_start ? jv_int(start_address) : jv_null());
            jv_set(row, "data_bytes",
                   jv_int(has_start ? (long long)block_size - 2
                                    : (long long)block_size));
            jv_push(blocks_j, row);
            if (!foreign_found && block_type != 0xC0 &&
                block_type != 0xC1 && block_type != 0xC2) {
                foreign_found = 1;
                foreign_type = block_type;
                foreign_addr = address;
            }
        }
        if (foreign_found) {
            char msg[256];
            snprintf(msg, sizeof msg,
                     "NES APU route cannot silently omit data block "
                     "type %#x at %#zx",
                     foreign_type, foreign_addr);
            perr_projection(&err, msg);
            goto fail;
        }
    }
    for (ci = 0; ci < n_commands; ci++)
        present[commands[ci].command] = 1;
    if (present[0x51])
        passthrough[0x51] = 1;
    if (present[0xA1])
        passthrough[0xA1] = 1;
    ay_present = present[0xA0];
    if (ay_present)
        passthrough[0xA0] = 1;
    for (ci = 0; ci < n_commands; ci++) {
        int cmd = commands[ci].command;
        int supported = cmd == 0xB4 || cmd == 0x61 || cmd == 0x62 ||
                        cmd == 0x63 || cmd == 0x64 || cmd == 0x66 ||
                        cmd == 0x67 || (cmd >= 0x70 && cmd <= 0x7F) ||
                        passthrough[cmd];
        if (!supported) {
            char msg[256];
            snprintf(msg, sizeof msg,
                     "NES APU route cannot silently omit "
                     "mixed/unsupported command %#x at %#zx",
                     cmd, commands[ci].address);
            perr_projection(&err, msg);
            goto fail;
        }
    }
    lanes_chip[0] = 0; lanes_dest[0] = 0;
    lanes_chip[1] = 0; lanes_dest[1] = 1;
    lanes_chip[2] = 0; lanes_dest[2] = 2;
    lanes_chip[3] = 1; lanes_dest[3] = 2;
    lanes_chip[4] = 0; lanes_dest[4] = 3;
    lanes_chip[5] = 0; lanes_dest[5] = 3;
    lanes_chip[6] = -1; lanes_dest[6] = 0;
    lanes_chip[7] = -1; lanes_dest[7] = 0;
    has_slices = trace->n_slices > 0;
    {
        size_t si;
        for (si = 0; si < trace->n_segments; si++)
            if (trace->segments[si].channel == 4 &&
                trace->segments[si].state.audible)
                fds_audible = 1;
    }
    /* Initial target state: PSG all disabled, SCC silent. */
    emit3(&p, 0, 0xA0, 7, 63, -1);
    {
        int dest, i;
        int waves[3][32];
        for (dest = 0; dest < 3; dest++)
            emit3(&p, 0, 0xA0, 8 + dest, 0, -1);
        emit_scc(&p, 0, 3, 0, 0, -1);
        duty_wave(0, waves[0]);
        duty_wave(0, waves[1]);
        triangle_wave(waves[2]);
        for (dest = 0; dest < 3; dest++)
            for (i = 0; i < 32; i++)
                emit_scc(&p, 0, 0, dest * 32 + i, waves[dest][i], -1);
        if (has_slices) {
            emit_scc(&p, 0, 1, 6, slice_period & 255, -1);
            emit_scc(&p, 0, 1, 7, slice_period >> 8, -1);
            emit_scc(&p, 0, 2, 3, 0, -1);
            for (i = 0; i < 32; i++)
                emit_scc(&p, 0, 0, 96 + i, 0, -1);
        }
    }
    /* Channels 0..2 (pulse / triangle) onto SCC. */
    {
        int channel;
        for (channel = 0; channel < 3; channel++) {
            long dest = lanes_dest[channel];
            ChanCache cache;
            int loaded_wave[32];
            int has_gate = 0;
            long long gate_at = 0;
            long gate_id = -1;
            size_t si;
            memset(&cache, 0, sizeof cache);
            if (channel < 2)
                duty_wave(0, loaded_wave);
            else
                triangle_wave(loaded_wave);
            for (si = 0; si < trace->n_segments; si++) {
                const NesapuSegment *segment = &trace->segments[si];
                const NesapuView *view = &segment->state;
                long long at = segment->start_vgmticks;
                double source_hz, target_hz;
                long reg_raw, reg;
                int wave[32];
                long mapped;
                char wave_name[32];
                if (segment->channel != channel)
                    continue;
                if (!view->audible) {
                    if (has_gate) {
                        push_gate(&p, channel, gate_at, at, gate_id,
                                  segment->start_event_id);
                        has_gate = 0;
                        emit_scc(&p, at, 2, (int)dest, 0,
                                 segment->start_event_id);
                        cache.has_key = 0;
                    }
                    continue;
                }
                if (!has_gate) {
                    has_gate = 1;
                    gate_at = at;
                    gate_id = segment->start_event_id;
                }
                source_hz = trace->clock_hz /
                            ((double)((channel < 2 ? 16 : 32) *
                                      (view->period + 1)));
                reg = scc_period(source_hz, &target_hz);
                reg_raw = py_round(2.0 * TARGET_CLOCK /
                                   (32 * source_hz)) - 1;
                if (reg != reg_raw)
                    clamped_pitches++;
                if (channel < 2)
                    duty_wave(view->duty, wave);
                else
                    triangle_wave(wave);
                if (!wave_eq(wave, loaded_wave)) {
                    int i;
                    for (i = 0; i < 32; i++)
                        emit_scc(&p, at, 0, (int)dest * 32 + i,
                                 wave[i], segment->start_event_id);
                    memcpy(loaded_wave, wave, sizeof wave);
                }
                mapped = scaled(gains, has_gains,
                                channel < 2 ? NES_GAIN_PULSE
                                            : NES_GAIN_TRIANGLE,
                                view->volume);
                if (!cache.has_key || cache.key_reg != reg ||
                    cache.key_vol != mapped) {
                    if (!cache.has_period || cache.period != reg) {
                        emit_scc(&p, at, 1, (int)dest * 2, reg & 255,
                                 segment->start_event_id);
                        emit_scc(&p, at, 1, (int)dest * 2 + 1,
                                 reg >> 8, segment->start_event_id);
                    }
                    emit_scc(&p, at, 2, (int)dest, mapped,
                             segment->start_event_id);
                    cache.has_key = 1;
                    cache.key_reg = reg;
                    cache.key_vol = mapped;
                    cache.has_period = 1;
                    cache.period = reg;
                }
                if (channel < 2)
                    snprintf(wave_name, sizeof wave_name, "duty%d",
                             view->duty);
                else
                    snprintf(wave_name, sizeof wave_name, "triangle");
                push_control(&p, segment->start_event_id, at, channel,
                             "scc", dest, view->period, reg, source_hz,
                             target_hz,
                             1200 * log2(target_hz / source_hz),
                             mapped, wave_name);
            }
            if (has_gate)
                push_gate(&p, channel, gate_at,
                          trace->source_end_vgmticks, gate_id, -1);
        }
    }
    /* Noise (channel 3): PSG in range, SCC slices when slow. */
    {
        ChanCache psg_cache;
        int scc_wave_loaded_valid = 0;
        int scc_wave_loaded[32];
        int scc_noise_volume_valid = 0;
        long scc_noise_volume = 0;
        int scc_noise_period_set = 0;
        int active_route = 0;   /* 0 none, 1 psg, 2 scc, 3 omitted */
        int has_noise_gate = 0;
        int noise_gate_channel = 0;
        long long noise_gate_at = 0;
        long noise_gate_id = -1;
        size_t si;
        memset(&psg_cache, 0, sizeof psg_cache);
        for (si = 0; si < trace->n_segments; si++) {
            const NesapuSegment *segment = &trace->segments[si];
            const NesapuView *view = &segment->state;
            long long at = segment->start_vgmticks;
            long mapped;
            double rate, cents;
            long np_reg;
            int route;
            if (segment->channel != 3)
                continue;
            if (!view->audible) {
                if (has_noise_gate) {
                    push_gate(&p, noise_gate_channel, noise_gate_at,
                              at, noise_gate_id,
                              segment->start_event_id);
                    has_noise_gate = 0;
                }
                if (active_route == 1) {
                    emit3(&p, at, 0xA0, 8 + 2, 0,
                          segment->start_event_id);
                    memset(&psg_cache, 0, sizeof psg_cache);
                } else if (active_route == 2) {
                    emit_scc(&p, at, 2, 3, 0, segment->start_event_id);
                    scc_noise_volume = 0;
                    scc_noise_volume_valid = 1;
                }
                active_route = 0;
                continue;
            }
            mapped = scaled(gains, has_gains, NES_GAIN_NOISE,
                            view->volume);
            rate = trace->clock_hz /
                   (double)nesapu_noise_periods[view->noise_period_index];
            np_reg = py_round(TARGET_CLOCK / (16 * rate));
            cents = (np_reg >= 1 && np_reg <= 31)
                        ? 1200 * log2((TARGET_CLOCK / (16.0 * np_reg)) /
                                      rate)
                        : INFINITY;
            route = fabs(cents) <= 50 ? 1 : 2;
            if (route == 2 && (has_slices || fds_audible)) {
                route = 1;
                noise_lane_deferred++;
            }
            if (ay_present && route == 1)
                route = 3;
            if (route != active_route) {
                if (has_noise_gate) {
                    push_gate(&p, noise_gate_channel, noise_gate_at,
                              at, noise_gate_id,
                              segment->start_event_id);
                    has_noise_gate = 0;
                }
                if (active_route == 1) {
                    emit3(&p, at, 0xA0, 8 + 2, 0,
                          segment->start_event_id);
                    memset(&psg_cache, 0, sizeof psg_cache);
                } else if (active_route == 2) {
                    emit_scc(&p, at, 2, 3, 0, segment->start_event_id);
                    scc_noise_volume = 0;
                    scc_noise_volume_valid = 1;
                }
                active_route = route;
                if (route != 3) {
                    has_noise_gate = 1;
                    noise_gate_channel = route == 1 ? 3 : 5;
                    noise_gate_at = at;
                    noise_gate_id = segment->start_event_id;
                }
            }
            if (route == 3) {
                noise_omitted_segments++;
                continue;
            }
            if (route == 1) {
                double target_hz;
                long reg = noise_period(rate, &target_hz);
                if (!psg_cache.has_key || psg_cache.key_reg != reg ||
                    psg_cache.key_vol != mapped ||
                    psg_cache.key_extra != view->lfsr_mode) {
                    if (!psg_cache.has_period ||
                        psg_cache.period != reg)
                        emit3(&p, at, 0xA0, 6, (int)reg,
                              segment->start_event_id);
                    emit3(&p, at, 0xA0, 7,
                          (63 & ~(1 << 5)) | (1 << 2),
                          segment->start_event_id);
                    emit3(&p, at, 0xA0, 8 + 2, (int)mapped,
                          segment->start_event_id);
                    psg_cache.has_key = 1;
                    psg_cache.key_reg = reg;
                    psg_cache.key_vol = mapped;
                    psg_cache.key_extra = view->lfsr_mode;
                    psg_cache.has_period = 1;
                    psg_cache.period = reg;
                }
                {
                    char wave_name[32];
                    snprintf(wave_name, sizeof wave_name,
                             "noise_mode%d", view->lfsr_mode);
                    push_control(&p, segment->start_event_id, at, 3,
                                 "psg", 2, view->noise_period_index,
                                 reg, rate, target_hz,
                                 1200 * log2(target_hz / rate), mapped,
                                 wave_name);
                }
            } else {
                char wave_name[40];
                long tick_count, k;
                int *cells_stream;
                noise_scc_segments++;
                if (!scc_noise_period_set) {
                    emit_scc(&p, at, 1, 6, slice_period & 255,
                             segment->start_event_id);
                    emit_scc(&p, at, 1, 7, slice_period >> 8,
                             segment->start_event_id);
                    scc_noise_period_set = 1;
                }
                tick_count = (segment->end_vgmticks - at +
                              SLICE_SAMPLES - 1) / SLICE_SAMPLES;
                cells_stream = nesapu_lfsr_tick_cells(
                    trace->clock_hz, view->noise_period_index,
                    view->lfsr_mode, tick_count);
                for (k = 0; k < tick_count; k++) {
                    long long t = at + k * SLICE_SAMPLES;
                    const int *cells = cells_stream + k * 32;
                    if (t >= segment->end_vgmticks)
                        break;
                    if (!scc_wave_loaded_valid ||
                        !wave_eq(cells, scc_wave_loaded)) {
                        int i;
                        for (i = 0; i < 32; i++)
                            emit_scc(&p, t, 0, 96 + i, cells[i],
                                     segment->start_event_id);
                        memcpy(scc_wave_loaded, cells,
                               sizeof scc_wave_loaded);
                        scc_wave_loaded_valid = 1;
                    }
                    if (!scc_noise_volume_valid ||
                        scc_noise_volume != mapped) {
                        emit_scc(&p, t, 2, 3, mapped,
                                 segment->start_event_id);
                        scc_noise_volume = mapped;
                        scc_noise_volume_valid = 1;
                    }
                }
                free(cells_stream);
                snprintf(wave_name, sizeof wave_name,
                         "lfsr_mode%d_slice", view->lfsr_mode);
                push_control(&p, segment->start_event_id, at, 3, "scc",
                             3, view->noise_period_index, slice_period,
                             rate, rate, 0.0, mapped, wave_name);
            }
        }
        if (has_noise_gate)
            push_gate(&p, noise_gate_channel, noise_gate_at,
                      trace->source_end_vgmticks, noise_gate_id, -1);
    }
    /* DPCM slices on SCC channel 3. */
    if (has_slices) {
        int loaded[32] = {0};
        long volume = 0;
        int has_previous = 0;
        long long previous_end = 0;
        int has_gate = 0;
        long gate_event = 0;
        long long gate_start = 0;
        size_t si;
        for (si = 0; si < trace->n_slices; si++) {
            const NesapuSlice *slice = &trace->slices[si];
            long slice_volume;
            if (has_gate && slice->event_index != gate_event) {
                push_gate(&p, 4, gate_start, previous_end, -1, -1);
                has_gate = 0;
            }
            if (has_previous && slice->start_vgmticks > previous_end &&
                volume) {
                emit_scc(&p, previous_end, 2, 3, 0, -1);
                volume = 0;
            }
            if (!has_gate) {
                has_gate = 1;
                gate_event = slice->event_index;
                gate_start = slice->start_vgmticks;
            }
            if (!wave_eq(slice->cells, loaded)) {
                int i;
                for (i = 0; i < 32; i++)
                    emit_scc(&p, slice->start_vgmticks, 0, 96 + i,
                             slice->cells[i], -1);
                memcpy(loaded, slice->cells, sizeof loaded);
            }
            slice_volume = scaled(gains, has_gains, NES_GAIN_DPCM,
                                  slice->volume);
            if (slice_volume != volume) {
                emit_scc(&p, slice->start_vgmticks, 2, 3,
                         slice_volume, -1);
                volume = slice_volume;
            }
            previous_end = slice->end_vgmticks;
            has_previous = 1;
        }
        if (has_gate)
            push_gate(&p, 4, gate_start, previous_end, -1, -1);
        if (volume)
            emit_scc(&p, previous_end, 2, 3, 0, -1);
    }

    /* FDS (channel 4): SCC lane when free, else OPLL presets. */
    {
        int any_audible = 0;
        size_t si;
        for (si = 0; si < trace->n_segments; si++)
            if (trace->segments[si].channel == 4 &&
                trace->segments[si].state.audible)
                any_audible = 1;
        if (any_audible) {
            if (!has_slices && !noise_scc_segments) {
                fds_route = 1;
                lanes_chip[6] = 0;
                lanes_dest[6] = 3;
            } else {
                int used[64] = {0};
                int free_channels[9], n_free = 0, c;
                for (ci = 0; ci < n_commands; ci++) {
                    int reg, val;
                    if (commands[ci].command != 0x51)
                        continue;
                    reg = raw[commands[ci].address + 1];
                    val = raw[commands[ci].address + 2];
                    if (reg == 0x0E && (val & 0x20)) {
                        used[6] = used[7] = used[8] = 1;
                    } else if (reg >= 0x10 && reg <= 0x38) {
                        int ch = reg < 0x20 ? reg % 0x10
                                 : reg < 0x30 ? reg - 0x20
                                              : reg - 0x30;
                        if (ch >= 0 && ch < 64)
                            used[ch] = 1;
                    }
                }
                for (c = 0; c < 9; c++)
                    if (!used[c])
                        free_channels[n_free++] = c;
                if (n_free) {
                    fds_route = 2;
                    n_fds_opll = n_free < 2 ? n_free : 2;
                    fds_opll_channels[0] = free_channels[0];
                    if (n_fds_opll > 1)
                        fds_opll_channels[1] = free_channels[1];
                    lanes_chip[7] = 2;
                    lanes_dest[7] = fds_opll_channels[0];
                } else {
                    fds_route = 3;
                }
            }
        }
    }
    {
        if (fds_route == 1) {
            /* SCC waveform lane. */
            int (*wave_cells)[32] = NULL;
            char *cells_done = NULL;
            int loaded_valid = 0;
            int loaded[32];
            ChanCache cache;
            int has_gate = 0;
            long long gate_at = 0;
            long gate_id = -1;
            size_t si;
            if (trace->n_fds_waves) {
                wave_cells = (int (*)[32])xmalloc(
                    trace->n_fds_waves * sizeof *wave_cells);
                cells_done = (char *)calloc(trace->n_fds_waves, 1);
            }
            memset(&cache, 0, sizeof cache);
            for (si = 0; si < trace->n_segments; si++) {
                const NesapuSegment *segment = &trace->segments[si];
                const NesapuView *view = &segment->state;
                long long at = segment->start_vgmticks;
                if (segment->channel != 4)
                    continue;
                if (!view->audible) {
                    if (has_gate) {
                        push_gate(&p, 6, gate_at, at, gate_id,
                                  segment->start_event_id);
                        has_gate = 0;
                        emit_scc(&p, at, 2, 3, 0,
                                 segment->start_event_id);
                        cache.has_key = 0;
                    }
                    continue;
                }
                if (!has_gate) {
                    has_gate = 1;
                    gate_at = at;
                    gate_id = segment->start_event_id;
                }
                if (!cells_done[view->wave_id]) {
                    const int *wave = trace->fds_waves[view->wave_id];
                    long sum = 0;
                    double mean, peak = 0.0;
                    int i;
                    for (i = 0; i < 64; i++)
                        sum += wave[i];
                    mean = sum / 64.0;
                    for (i = 0; i < 64; i++) {
                        double d = fabs(wave[i] - mean);
                        if (d > peak)
                            peak = d;
                    }
                    if (peak == 0.0)
                        peak = 1.0;
                    for (i = 0; i < 32; i++) {
                        double v = ((wave[2 * i] + wave[2 * i + 1]) /
                                    2.0 - mean) * 124 / peak;
                        wave_cells[view->wave_id][i] =
                            (int)py_round(v);
                    }
                    cells_done[view->wave_id] = 1;
                }
                {
                    const int *cells = wave_cells[view->wave_id];
                    double source_hz, target_hz;
                    long reg_raw, reg, mapped;
                    char wave_name[40];
                    if (!loaded_valid || !wave_eq(cells, loaded)) {
                        int i;
                        for (i = 0; i < 32; i++)
                            emit_scc(&p, at, 0, 96 + i, cells[i],
                                     segment->start_event_id);
                        memcpy(loaded, cells, sizeof loaded);
                        loaded_valid = 1;
                    }
                    source_hz = (double)(trace->clock_hz *
                                         view->period) *
                                view->mod_ratio / 4194304.0;
                    reg = scc_period(source_hz, &target_hz);
                    reg_raw = py_round(2.0 * TARGET_CLOCK /
                                       (32 * source_hz)) - 1;
                    if (reg != reg_raw)
                        clamped_pitches++;
                    mapped = scaled(gains, has_gains, NES_GAIN_FDS,
                                    view->volume);
                    if (!cache.has_key || cache.key_reg != reg ||
                        cache.key_vol != mapped) {
                        if (!cache.has_period || cache.period != reg) {
                            emit_scc(&p, at, 1, 6, reg & 255,
                                     segment->start_event_id);
                            emit_scc(&p, at, 1, 7, reg >> 8,
                                     segment->start_event_id);
                        }
                        emit_scc(&p, at, 2, 3, mapped,
                                 segment->start_event_id);
                        cache.has_key = 1;
                        cache.key_reg = reg;
                        cache.key_vol = mapped;
                        cache.has_period = 1;
                        cache.period = reg;
                    }
                    snprintf(wave_name, sizeof wave_name,
                             "fds_wave%d", view->wave_id);
                    push_control(&p, segment->start_event_id, at, 4,
                                 "scc", 3, view->period, reg,
                                 source_hz, target_hz,
                                 1200 * log2(target_hz / source_hz),
                                 mapped, wave_name);
                }
            }
            if (has_gate)
                push_gate(&p, 6, gate_at, trace->source_end_vgmticks,
                          gate_id, -1);
            free(wave_cells);
            free(cells_done);
        } else if (fds_route == 2) {
            /* Layered OPLL preset approximation. */
            typedef struct {
                int key_on, has_fb, has_inst, has_vol;
                long fnum;
                int block, inst;
                long vol;
            } OpllSlot;
            OpllSlot slots[2];
            int *presets_p = (int *)xmalloc(
                      (trace->n_fds_waves ? trace->n_fds_waves : 1) *
                      sizeof(int)),
                *presets_l = (int *)xmalloc(
                      (trace->n_fds_waves ? trace->n_fds_waves : 1) *
                      sizeof(int));
            size_t n_presets = trace->n_fds_waves, wi;
            int has_gate = 0;
            long long gate_at = 0;
            long gate_id = -1;
            size_t si;
            int d;
            memset(slots, 0, sizeof slots);
            for (wi = 0; wi < n_presets; wi++) {
                const int *wave = trace->fds_waves[wi];
                long sum = 0;
                double mean, centered[64];
                double mags[6];
                int i, k, distinct = 0;
                char key[24];
                JVal *pair;
                for (i = 0; i < 64; i++)
                    sum += wave[i];
                mean = sum / 64.0;
                for (i = 0; i < 64; i++)
                    centered[i] = wave[i] - mean;
                {
                    double lo = centered[0], hi = centered[0];
                    int seen[64], n_seen = 0;
                    for (i = 0; i < 64; i++) {
                        int j, found = 0;
                        if (centered[i] < lo)
                            lo = centered[i];
                        if (centered[i] > hi)
                            hi = centered[i];
                        for (j = 0; j < n_seen; j++)
                            if (seen[j] == wave[i])
                                found = 1;
                        if (!found)
                            seen[n_seen++] = wave[i];
                    }
                    distinct = n_seen;
                    if (hi - lo < 2) {
                        presets_p[wi] = 8;
                        presets_l[wi] = 4;
                        goto preset_done;
                    }
                }
                for (k = 1; k <= 6; k++) {
                    double re_terms[64], im_terms[64];
                    double re, im;
                    for (i = 0; i < 64; i++) {
                        double angle = 2 * 3.141592653589793 * k * i /
                                       64;
                        re_terms[i] = centered[i] * cos(angle);
                        im_terms[i] = centered[i] * sin(angle);
                    }
                    re = neumaier_sum(re_terms, 64);
                    im = -neumaier_sum(im_terms, 64);
                    mags[k - 1] = hypot(re, im);
                }
                {
                    double h1 = mags[0] != 0 ? mags[0] : 1e-9;
                    double ratios[6];
                    double tail;
                    for (i = 0; i < 6; i++)
                        ratios[i] = mags[i] / h1;
                    tail = neumaier_sum(ratios + 3, 3);
                    if (distinct <= 3) {
                        presets_p[wi] = 5;
                        presets_l[wi] = 10;
                    } else if (ratios[1] < 0.15 && ratios[2] < 0.15 &&
                               tail < 0.2) {
                        presets_p[wi] = 4;
                        presets_l[wi] = 8;
                    } else if (ratios[2] > 0.4 && ratios[1] < 0.3) {
                        presets_p[wi] = 5;
                        presets_l[wi] = 10;
                    } else if (ratios[1] > 0.5) {
                        presets_p[wi] = 8;
                        presets_l[wi] = 4;
                    } else {
                        presets_p[wi] = 10;
                        presets_l[wi] = 1;
                    }
                }
            preset_done:
                snprintf(key, sizeof key, "%zu", wi);
                pair = jv_array();
                jv_push(pair, jv_int(presets_p[wi]));
                jv_push(pair, jv_int(presets_l[wi]));
                jv_set(fds_presets_j, key, pair);
            }
            for (si = 0; si < trace->n_segments; si++) {
                const NesapuSegment *segment = &trace->segments[si];
                const NesapuView *view = &segment->state;
                long long at = segment->start_vgmticks;
                if (segment->channel != 4)
                    continue;
                if (!view->audible) {
                    if (has_gate) {
                        push_gate(&p, 7, gate_at, at, gate_id,
                                  segment->start_event_id);
                        has_gate = 0;
                    }
                    for (d = 0; d < n_fds_opll; d++) {
                        OpllSlot *slot = &slots[d];
                        long c = fds_opll_channels[d];
                        if (slot->key_on) {
                            emit3(&p, at, 0x51, 0x10 + (int)c,
                                  (int)(slot->fnum & 255),
                                  segment->start_event_id);
                            emit3(&p, at, 0x51, 0x20 + (int)c,
                                  (int)((slot->fnum >> 8 & 1) |
                                        (slot->block << 1)),
                                  segment->start_event_id);
                            slot->key_on = 0;
                        }
                    }
                    continue;
                }
                if (!has_gate) {
                    has_gate = 1;
                    gate_at = at;
                    gate_id = segment->start_event_id;
                }
                {
                    double source_hz, target_hz;
                    long fnum;
                    int block, primary, layer;
                    char wave_name[48];
                    source_hz = (double)(trace->clock_hz *
                                         view->period) *
                                view->mod_ratio / 4194304.0;
                    opll_pitch(source_hz, &fnum, &block, &target_hz);
                    primary = presets_p[view->wave_id];
                    layer = presets_l[view->wave_id];
                    for (d = 0; d < n_fds_opll; d++) {
                        OpllSlot *slot = &slots[d];
                        long c = fds_opll_channels[d];
                        int inst = d == 0 ? primary : layer;
                        long base = scaled(gains, has_gains,
                                           NES_GAIN_FDS, view->volume);
                        long level = d == 0 ? base
                                            : (base - 5 > 0
                                                   ? base - 5
                                                   : 0);
                        if (!slot->has_inst || slot->inst != inst ||
                            !slot->has_vol || slot->vol != level) {
                            emit3(&p, at, 0x51, 0x30 + (int)c,
                                  (inst << 4) | (int)(15 - level),
                                  segment->start_event_id);
                            slot->inst = inst;
                            slot->has_inst = 1;
                            slot->vol = level;
                            slot->has_vol = 1;
                        }
                        if (!slot->has_fb || slot->fnum != fnum ||
                            slot->block != block || !slot->key_on) {
                            emit3(&p, at, 0x51, 0x10 + (int)c,
                                  (int)(fnum & 255),
                                  segment->start_event_id);
                            emit3(&p, at, 0x51, 0x20 + (int)c,
                                  (int)((fnum >> 8 & 1) |
                                        (block << 1) | 0x10),
                                  segment->start_event_id);
                            slot->fnum = fnum;
                            slot->block = block;
                            slot->has_fb = 1;
                            slot->key_on = 1;
                        }
                    }
                    snprintf(wave_name, sizeof wave_name,
                             "fds_wave%d_preset%d", view->wave_id,
                             primary);
                    push_control(&p, segment->start_event_id, at, 4,
                                 "opll", fds_opll_channels[0],
                                 view->period, fnum, source_hz,
                                 target_hz,
                                 1200 * log2(target_hz / source_hz),
                                 view->volume, wave_name);
                }
            }
            if (has_gate)
                push_gate(&p, 7, gate_at, trace->source_end_vgmticks,
                          gate_id, -1);
            for (d = 0; d < n_fds_opll; d++) {
                OpllSlot *slot = &slots[d];
                long c = fds_opll_channels[d];
                if (slot->key_on)
                    emit3(&p, trace->source_end_vgmticks, 0x51,
                          0x20 + (int)c,
                          (int)((slot->fnum >> 8 & 1) |
                                (slot->block << 1)),
                          -1);
            }
            free(presets_p);
            free(presets_l);
        }
        /* fds_presets_j (declared at function scope) is consumed
         * by the summary assembly below. */
        (void)fds_presets_j;
    }

    /* SCC enable mask follows the union of the SCC gates. */
    {
        typedef struct {
            long long sample;
            int on;
            long dest;
            size_t idx;
        } MaskEvent;
        MaskEvent *mask_events = NULL;
        size_t n_mask = 0, cap_mask = 0, gi, mi;
        int mask = 0;
        for (gi = 0; gi < p.n_gates; gi++) {
            int ch = p.gates[gi].source_channel;
            if (lanes_chip[ch] != 0)
                continue;
            if (n_mask + 2 > cap_mask)
                mask_events = (MaskEvent *)xgrow(mask_events, &cap_mask,
                                                 sizeof *mask_events);
            mask_events[n_mask].sample = p.gates[gi].start;
            mask_events[n_mask].on = 1;
            mask_events[n_mask].dest = lanes_dest[ch];
            mask_events[n_mask].idx = n_mask;
            n_mask++;
            mask_events[n_mask].sample = p.gates[gi].end;
            mask_events[n_mask].on = 0;
            mask_events[n_mask].dest = lanes_dest[ch];
            mask_events[n_mask].idx = n_mask;
            n_mask++;
        }
        /* stable sort by (sample, on): insertion index breaks ties */
        {
            size_t a, b;
            for (a = 1; a < n_mask; a++) {
                MaskEvent t = mask_events[a];
                b = a;
                while (b > 0) {
                    MaskEvent *q = &mask_events[b - 1];
                    int before = q->sample < t.sample ||
                                 (q->sample == t.sample &&
                                  (q->on < t.on ||
                                   (q->on == t.on && q->idx < t.idx)));
                    if (before)
                        break;
                    mask_events[b] = *q;
                    b--;
                }
                mask_events[b] = t;
            }
        }
        for (mi = 0; mi < n_mask; mi++) {
            if (mask_events[mi].on)
                mask |= 1 << mask_events[mi].dest;
            else
                mask &= ~(1 << mask_events[mi].dest);
            emit_scc(&p, mask_events[mi].sample, 3, 0, mask, -1);
        }
        free(mask_events);
    }
    /* Passthrough commands, in stream order. */
    for (ci = 0; ci < n_commands; ci++) {
        if (passthrough[commands[ci].command])
            emit_event(&p, (long long)commands[ci].vgmticks,
                       raw + commands[ci].address, 3, (long)ci);
    }
    if (p.n_events)
        qsort(p.events, p.n_events, sizeof *p.events, event_cmp);
    /* Loop metadata, validation and loop-point restoration. */
    {
        LoopInfo loop;
        if (loop_info(raw, size, &loop, &err) != 0)
            goto fail;
        if (loop.has_address && strcmp(loop.status, "valid") != 0) {
            loop_info_free(&loop);
            perr_projection(
                &err, "NES APU source loop is not a valid command "
                      "boundary");
            goto fail;
        }
        has_loop = loop.has_address;
        loop_start = loop.loop_start_samples;
        if (has_loop) {
            if (validate_loop(raw, size, trace, &loop,
                              &loop_differences, &err) != 0) {
                loop_info_free(&loop);
                goto fail;
            }
        }
        loop_info_free(&loop);
    }
    if (has_loop) {
        typedef struct {
            int is_scc, cmd, a, b;
            long value;
        } RegEntry;
        RegEntry *at_loop = NULL, *at_end = NULL;
        size_t n_at_loop = 0, cap_at_loop = 0, n_at_end = 0,
               cap_at_end = 0;
        size_t ei, di;
        /* register key lookup helpers as small linear scans */
        #define REG_FIND(list, n, key)                                     \
            ({                                                             \
                long _found = -1;                                          \
                size_t _i;                                                 \
                for (_i = 0; _i < (n); _i++)                               \
                    if ((list)[_i].is_scc == (key).is_scc &&               \
                        (list)[_i].cmd == (key).cmd &&                     \
                        (list)[_i].a == (key).a &&                         \
                        (list)[_i].b == (key).b) {                         \
                        _found = (long)_i;                                 \
                        break;                                             \
                    }                                                      \
                _found;                                                    \
            })
        for (ei = 0; ei < p.n_events; ei++) {
            EmitEvent *e = &p.events[ei];
            RegEntry key;
            int is_write = 1;
            memset(&key, 0, sizeof key);
            if (e->bytes[0] == 0xD2) {
                key.is_scc = 1;
                key.a = e->bytes[1];
                key.b = e->bytes[2];
                key.value = e->bytes[3];
            } else if (e->bytes[0] == 0x51 || e->bytes[0] == 0xA1 ||
                       e->bytes[0] == 0xA0) {
                key.cmd = e->bytes[0];
                key.a = e->bytes[1];
                key.b = -1;
                key.value = e->bytes[2];
            } else {
                is_write = 0;
            }
            if (!is_write)
                continue;
            if (e->sample < loop_start) {
                long found = REG_FIND(at_loop, n_at_loop, key);
                if (found >= 0) {
                    at_loop[found].value = key.value;
                } else {
                    if (n_at_loop == cap_at_loop)
                        at_loop = (RegEntry *)xgrow(
                            at_loop, &cap_at_loop, sizeof *at_loop);
                    at_loop[n_at_loop++] = key;
                }
            }
            {
                long found = REG_FIND(at_end, n_at_end, key);
                if (found >= 0) {
                    at_end[found].value = key.value;
                } else {
                    if (n_at_end == cap_at_end)
                        at_end = (RegEntry *)xgrow(at_end, &cap_at_end,
                                                    sizeof *at_end);
                    at_end[n_at_end++] = key;
                }
            }
        }
        {
            /* differing keys, in at_end insertion order */
            RegEntry *differing = NULL;
            size_t n_diff = 0, cap_diff = 0;
            int wave_slots[8];
            int n_slots = 0;
            ByteBuf payloads = {NULL, 0, 0};
            int *payload_lens = NULL;
            size_t n_payloads = 0, cap_payloads = 0;
            for (di = 0; di < n_at_end; di++) {
                long found = REG_FIND(at_loop, n_at_loop, at_end[di]);
                long loop_value = found >= 0 ? at_loop[found].value : 0;
                if (at_end[di].value != loop_value) {
                    if (n_diff == cap_diff)
                        differing = (RegEntry *)xgrow(
                            differing, &cap_diff, sizeof *differing);
                    differing[n_diff++] = at_end[di];
                }
            }
            for (di = 0; di < n_diff; di++) {
                int slot, j, seen = 0;
                if (!differing[di].is_scc || differing[di].a != 0)
                    continue;
                slot = differing[di].b / 32;
                for (j = 0; j < n_slots; j++)
                    if (wave_slots[j] == slot)
                        seen = 1;
                if (!seen)
                    wave_slots[n_slots++] = slot;
            }
            {
                int a, b;
                for (a = 1; a < n_slots; a++) {
                    int t = wave_slots[a];
                    b = a;
                    while (b > 0 && wave_slots[b - 1] > t) {
                        wave_slots[b] = wave_slots[b - 1];
                        b--;
                    }
                    wave_slots[b] = t;
                }
            }
            {
                int s, i;
                for (s = 0; s < n_slots; s++) {
                    for (i = 0; i < 32; i++) {
                        RegEntry key;
                        uint8_t bytes[4];
                        long found;
                        memset(&key, 0, sizeof key);
                        key.is_scc = 1;
                        key.a = 0;
                        key.b = wave_slots[s] * 32 + i;
                        found = REG_FIND(at_loop, n_at_loop, key);
                        bytes[0] = 0xD2;
                        bytes[1] = 0;
                        bytes[2] = (uint8_t)key.b;
                        bytes[3] = (uint8_t)(found >= 0
                                                 ? at_loop[found].value
                                                 : 0);
                        bb_put(&payloads, bytes, 4);
                        if (n_payloads == cap_payloads)
                            payload_lens = (int *)xgrow(
                                payload_lens, &cap_payloads,
                                sizeof *payload_lens);
                        payload_lens[n_payloads++] = 4;
                    }
                }
            }
            /* the remaining differing keys, sorted by str(key) */
            {
                char (*key_strs)[40] =
                    (char (*)[40])xmalloc((n_diff ? n_diff : 1) *
                                          sizeof *key_strs);
                size_t *order = (size_t *)xmalloc(
                    (n_diff ? n_diff : 1) * sizeof *order);
                size_t a, b;
                for (di = 0; di < n_diff; di++) {
                    order[di] = di;
                    if (differing[di].is_scc)
                        snprintf(key_strs[di], 40, "('scc', %d, %d)",
                                 differing[di].a, differing[di].b);
                    else
                        snprintf(key_strs[di], 40, "(%d, %d)",
                                 differing[di].cmd, differing[di].a);
                }
                for (a = 1; a < n_diff; a++) {
                    size_t t = order[a];
                    b = a;
                    while (b > 0 &&
                           strcmp(key_strs[order[b - 1]],
                                  key_strs[t]) > 0) {
                        order[b] = order[b - 1];
                        b--;
                    }
                    order[b] = t;
                }
                for (di = 0; di < n_diff; di++) {
                    RegEntry *key = &differing[order[di]];
                    long found;
                    if (key->is_scc && key->a == 0)
                        continue;
                    found = REG_FIND(at_loop, n_at_loop, *key);
                    if (key->is_scc) {
                        uint8_t bytes[4] = {
                            0xD2, (uint8_t)key->a, (uint8_t)key->b,
                            (uint8_t)(found >= 0
                                          ? at_loop[found].value
                                          : 0)};
                        bb_put(&payloads, bytes, 4);
                        if (n_payloads == cap_payloads)
                            payload_lens = (int *)xgrow(
                                payload_lens, &cap_payloads,
                                sizeof *payload_lens);
                        payload_lens[n_payloads++] = 4;
                    } else {
                        uint8_t bytes[3] = {
                            (uint8_t)key->cmd, (uint8_t)key->a,
                            (uint8_t)(found >= 0
                                          ? at_loop[found].value
                                          : 0)};
                        bb_put(&payloads, bytes, 3);
                        if (n_payloads == cap_payloads)
                            payload_lens = (int *)xgrow(
                                payload_lens, &cap_payloads,
                                sizeof *payload_lens);
                        payload_lens[n_payloads++] = 3;
                    }
                }
                free(key_strs);
                free(order);
            }
            if (n_payloads) {
                size_t offset = 0, pi;
                for (pi = 0; pi < n_payloads; pi++) {
                    EmitEvent *e;
                    if (p.n_events == p.cap_events)
                        p.events = (EmitEvent *)xgrow(
                            p.events, &p.cap_events, sizeof *p.events);
                    e = &p.events[p.n_events++];
                    e->sample = loop_start;
                    e->seq = (long)pi - (long)n_payloads;
                    memcpy(e->bytes, payloads.data + offset,
                           (size_t)payload_lens[pi]);
                    e->len = payload_lens[pi];
                    e->event_id = -1;
                    offset += (size_t)payload_lens[pi];
                }
                if (p.n_events)
                    qsort(p.events, p.n_events, sizeof *p.events,
                          event_cmp);
            }
            loop_restored = (long)n_payloads;
            free(payloads.data);
            free(payload_lens);
            free(differing);
        }
        free(at_loop);
        free(at_end);
        #undef REG_FIND
    }
    /* Body: waits split at the loop point, writes recorded. */
    {
        size_t ei;
        long long end = trace->source_end_vgmticks;
        if (has_loop && loop_start == 0)
            p.loop_address = 256;
        for (ei = 0; ei <= p.n_events; ei++) {
            long long target = ei < p.n_events
                                   ? p.events[ei].sample
                                   : end;
            while (p.cursor < target) {
                long long step = target - p.cursor;
                if (step > 65535)
                    step = 65535;
                if (has_loop && p.cursor < loop_start &&
                    loop_start <= p.cursor + step) {
                    long long head = loop_start - p.cursor;
                    if (head) {
                        uint8_t w[3] = {0x61, (uint8_t)(head & 255),
                                        (uint8_t)((head >> 8) & 255)};
                        bb_put(&p.body, w, 3);
                        p.cursor += head;
                    }
                    p.loop_address = 256 + (long)p.body.len;
                    step -= head;
                    if (!step)
                        break;
                }
                {
                    uint8_t w[3] = {0x61, (uint8_t)(step & 255),
                                    (uint8_t)((step >> 8) & 255)};
                    bb_put(&p.body, w, 3);
                    p.cursor += step;
                }
            }
            if (ei < p.n_events) {
                const EmitEvent *e = &p.events[ei];
                JVal *row = jv_object();
                char hex[16];
                int hb;
                hex[0] = '\0';
                for (hb = 0; hb < e->len; hb++) {
                    char tmp[4];
                    snprintf(tmp, sizeof tmp, "%02x", e->bytes[hb]);
                    strcat(hex, tmp);
                }
                jv_set(row, "source_event_id",
                       e->event_id < 0 ? jv_null()
                                       : jv_int(e->event_id));
                jv_set(row, "vgmticks", jv_int(e->sample));
                jv_set(row, "target_address",
                       jv_int(256 + (long long)p.body.len));
                jv_set(row, "command_hex", jv_string(hex));
                jv_push(p.writes, row);
                bb_put(&p.body, e->bytes, (size_t)e->len);
            }
        }
        bb_byte(&p.body, 0x66);
        if (has_loop && p.loop_address < 0)
            p.loop_address = 256 + (long)p.body.len;
    }
    /* Header, GD3 and EOF. */
    {
        static const uint8_t zero_header[256] = {0};
        long opll_clock = 0;
        bb_put(&result, zero_header, 256);
        memcpy(result.data, "Vgm ", 4);
        if (passthrough[0x51] || passthrough[0xA1])
            opll_clock = (long)(read_u32(raw, size, 0x10) &
                                0x3FFFFFFFu);
        if (fds_route == 2 && !opll_clock)
            opll_clock = 3579545;
        bb_u32at(&result, 8, 0x171);
        bb_u32at(&result, 0x34, 256 - 0x34);
        bb_u32at(&result, 0x18,
                 (uint32_t)trace->source_end_vgmticks);
        bb_u32at(&result, 0x74, TARGET_CLOCK);
        bb_u32at(&result, 0x9C, TARGET_CLOCK);
        bb_u32at(&result, 0x10, (uint32_t)opll_clock);
        result.data[0x78] = 0x10;
        if (p.loop_address >= 0) {
            bb_u32at(&result, 0x1C,
                     (uint32_t)(p.loop_address - 0x1C));
            bb_u32at(&result, 0x20,
                     (uint32_t)(trace->source_end_vgmticks -
                                loop_start));
        }
        bb_put(&result, p.body.data, p.body.len);
        {
            uint32_t gd3_relative = read_u32(raw, size, 0x14);
            if (gd3_relative) {
                size_t start = 0x14 + (size_t)gd3_relative;
                if (start + 4 <= size &&
                    memcmp(raw + start, "Gd3 ", 4) == 0 &&
                    start + 12 <= size) {
                    uint32_t length = read_u32(raw, size, start + 8);
                    if (start + 12 + (size_t)length > size) {
                        perr_projection(&err,
                                        "Truncated source GD3 "
                                        "metadata");
                        goto fail;
                    }
                    bb_u32at(&result, 0x14,
                             (uint32_t)(result.len - 0x14));
                    bb_put(&result, raw + start, 12 + (size_t)length);
                }
            }
        }
        bb_u32at(&result, 4, (uint32_t)(result.len - 4));
    }
    if (p.loop_address >= 0) {
        int periodic = validate_target_loop(result.data, result.len,
                                            &err);
        if (periodic < 0)
            goto fail;
        target_loop_periodic = periodic;
    }
    /* Summary, in the Python dict's key order. */
    {
        JVal *summary = jv_object();
        JVal *allocation = jv_array();
        char sha[65];
        int ch;
        jv_set(summary, "source", jv_string("nesapu"));
        jv_set(summary, "target", jv_string("scc_plus_psg_noise"));
        {
            JVal *mg = jv_object();
            if (has_gains) {
                int k;
                for (k = 0; k < NES_GAIN_COUNT; k++)
                    jv_set(mg, GAIN_KINDS[k], jv_double(gains[k]));
            }
            jv_set(summary, "mapping_gains", mg);
        }
        for (ch = 0; ch < 8; ch++) {
            int include = ch < 4 || (ch == 4 && has_slices) ||
                          (ch == 5 && noise_scc_segments > 0) ||
                          (ch == 6 && fds_route == 1) ||
                          (ch == 7 && fds_route == 2);
            JVal *row;
            if (!include || lanes_chip[ch] < 0)
                continue;
            row = jv_object();
            jv_set(row, "source_channel", jv_int(ch));
            jv_set(row, "target_chip",
                   jv_string(lanes_chip[ch] == 0 ? "scc"
                               : lanes_chip[ch] == 1 ? "psg"
                                                     : "opll"));
            jv_set(row, "target_channel", jv_int(lanes_dest[ch]));
            jv_push(allocation, row);
        }
        jv_set(summary, "allocation", allocation);
        sha256_hex(raw, size, sha);
        jv_set(summary, "source_sha256", jv_string(sha));
        sha256_hex(result.data, result.len, sha);
        jv_set(summary, "target_sha256", jv_string(sha));
        jv_set(summary, "source_end_vgmticks",
               jv_int(trace->source_end_vgmticks));
        jv_set(summary, "target_clock_hz", jv_int(TARGET_CLOCK));
        jv_set(summary, "clamped_pitches", jv_int(clamped_pitches));
        {
            long rendered = 0, omitted;
            size_t si, sj;
            for (si = 0; si < trace->n_slices; si++) {
                int seen = 0;
                for (sj = 0; sj < si; sj++)
                    if (trace->slices[sj].event_index ==
                        trace->slices[si].event_index)
                        seen = 1;
                if (!seen)
                    rendered++;
            }
            omitted = (long)trace->n_dpcm - rendered;
            jv_set(summary, "dpcm_events_rendered", jv_int(rendered));
            jv_set(summary, "dpcm_events_omitted", jv_int(omitted));
            jv_set(summary, "dpcm_slices",
                   jv_int((long long)trace->n_slices));
            {
                long distinct = 0;
                for (si = 0; si < trace->n_slices; si++) {
                    int seen = 0;
                    for (sj = 0; sj < si; sj++)
                        if (trace->slices[sj].volume ==
                                trace->slices[si].volume &&
                            wave_eq(trace->slices[sj].cells,
                                    trace->slices[si].cells))
                            seen = 1;
                    if (!seen)
                        distinct++;
                }
                jv_set(summary, "dpcm_distinct_states",
                       jv_int(distinct));
            }
        }
        jv_set(summary, "noise_scc_segments",
               jv_int(noise_scc_segments));
        jv_set(summary, "noise_omitted_segments",
               jv_int(noise_omitted_segments));
        jv_set(summary, "noise_lane_deferred",
               jv_int(noise_lane_deferred));
        jv_set(summary, "data_blocks_omitted", blocks_j);
        blocks_j = NULL;
        jv_set(summary, "fds_omitted", jv_bool(fds_route == 3));
        jv_set(summary, "fds_route",
               jv_string(fds_route == 1 ? "scc"
                           : fds_route == 2 ? "opll"
                           : fds_route == 3 ? "omitted"
                                            : "none"));
        jv_set(summary, "fds_presets", fds_presets_j);
        fds_presets_j = NULL;
        jv_set(summary, "noise_route",
               jv_string(ay_present ? "scc_only_ay_present"
                                    : "psg+scc"));
        {
            JVal *pt = jv_array();
            char texts[3][8];
            int order[3];
            int n_pt = 0, a, b;
            if (passthrough[0x51])
                snprintf(texts[n_pt++], 8, "%#x", 0x51);
            if (passthrough[0xA0])
                snprintf(texts[n_pt++], 8, "%#x", 0xA0);
            if (passthrough[0xA1])
                snprintf(texts[n_pt++], 8, "%#x", 0xA1);
            for (a = 0; a < n_pt; a++)
                order[a] = a;
            for (a = 1; a < n_pt; a++) {
                int t = order[a];
                b = a;
                while (b > 0 &&
                       strcmp(texts[order[b - 1]], texts[t]) > 0) {
                    order[b] = order[b - 1];
                    b--;
                }
                order[b] = t;
            }
            for (a = 0; a < n_pt; a++)
                jv_push(pt, jv_string(texts[order[a]]));
            jv_set(summary, "passthrough_commands", pt);
        }
        jv_set(summary, "loop_validation",
               jv_string("two-traversal comparison of analyzed source "
                         "state and projected register state"));
        if (loop_differences)
            jv_set(summary, "loop_second_traversal_differences",
                   loop_differences);
        else
            jv_set(summary, "loop_second_traversal_differences",
                   jv_null());
        loop_differences = NULL;
        jv_set(summary, "loop_restored_registers",
               jv_int(loop_restored));
        if (target_loop_periodic >= 0)
            jv_set(summary, "target_loop_periodic",
                   jv_bool(target_loop_periodic));
        else
            jv_set(summary, "target_loop_periodic", jv_null());
        {
            JVal *limits = jv_array();
            jv_push(limits, jv_string(
                "a source loop whose analyzed state differs on the "
                "second traversal is recorded in "
                "loop_second_traversal_differences; the target loop "
                "repeats the first traversal, with register state "
                "restored at the loop point (loop_restored_registers)"));
            jv_push(limits, jv_string(
                "dpcm samples render as 1/60 s scc waveform slices "
                "(effective 1.92 khz resample) on scc channel 3; "
                "triggers without sample data stay omitted and are "
                "recorded"));
            jv_push(limits, jv_string(
                "fds renders on the scc waveform lane when free, "
                "else as a layered opll preset approximation chosen "
                "from the waveform spectrum; omitted only when "
                "neither is free"));
            jv_push(limits, jv_string(
                "psg noise covers apu lfsr rates within 50 cents; "
                "slower rates render as scc lfsr waveform slices "
                "(lfsr phase restarts per segment) on the spare scc "
                "waveform lane, which dpcm slices and the fds voice "
                "claim first; deferred slow noise falls back to the "
                "clamped psg rendering and is counted"));
            jv_push(limits, jv_string(
                "scc period clamped to 9..4095 with the error "
                "recorded"));
            jv_push(limits, jv_string(
                "when a source ay part owns the psg, in-range noise "
                "is omitted (recorded); out-of-range noise still "
                "renders on scc"));
            jv_set(summary, "limits", limits);
        }
        out->summary = summary;
    }
    out->vgm = result.data;
    out->vgm_size = result.len;
    result.data = NULL;
    out->controls = p.controls;
    out->writes = p.writes;
    out->gates = p.gates_j;
    p.controls = p.writes = p.gates_j = NULL;
    rc = 0;
fail:
    free(commands);
    if (blocks_j)
        jv_free(blocks_j);
    if (fds_presets_j)
        jv_free(fds_presets_j);
    if (loop_differences)
        jv_free(loop_differences);
    free(result.data);
    if (p.controls)
        jv_free(p.controls);
    if (p.writes)
        jv_free(p.writes);
    if (p.gates_j)
        jv_free(p.gates_j);
    project_free(&p);
    if (rc != 0) {
        *err_type = err.type;
        *err_msg = err.msg;
        err.type = err.msg = NULL;
    }
    perr_free(&err);
    return rc;
}

void nesapu_projection_free(NesapuProjection *proj)
{
    if (!proj)
        return;
    free(proj->vgm);
    jv_free(proj->controls);
    jv_free(proj->writes);
    jv_free(proj->gates);
    jv_free(proj->summary);
    memset(proj, 0, sizeof *proj);
}

/* ---------------------------------------------------------------- */
/* Projection.dump                                                   */
/* ---------------------------------------------------------------- */

static void csv_cell(FILE *fp, const JVal *value, int first)
{
    if (!value) {
        csvw_field(fp, "", first);
        return;
    }
    switch (value->kind) {
    case JV_NULL:
        csvw_field(fp, "", first);
        break;
    case JV_BOOL:
        csvw_field(fp, value->boolean ? "True" : "False", first);
        break;
    case JV_INT:
        csvw_int(fp, value->integer, first);
        break;
    case JV_DOUBLE:
        csvw_double(fp, value->number, first);
        break;
    case JV_STRING:
        csvw_field(fp, value->text, first);
        break;
    default:
        csvw_field(fp, "", first);
        break;
    }
}

static int dump_rows(const char *outdir, const char *stem,
                     const char *name, JVal *rows,
                     const char *const *base, size_t n_base)
{
    char fname[1024], path[1200];
    const char **fields = NULL;
    size_t n_fields = 0, cap_fields = 0, i, k;
    FILE *fp;
    for (i = 0; i < n_base; i++) {
        if (n_fields == cap_fields)
            fields = (const char **)xgrow((void *)fields, &cap_fields,
                                          sizeof *fields);
        fields[n_fields++] = base[i];
    }
    if (rows && rows->kind == JV_ARRAY) {
        for (i = 0; i < rows->n; i++) {
            const JVal *row = rows->items[i];
            if (row->kind != JV_OBJECT)
                continue;
            for (k = 0; k < row->on; k++) {
                size_t m;
                int seen = 0;
                for (m = 0; m < n_fields; m++)
                    if (strcmp(fields[m], row->keys[k]) == 0)
                        seen = 1;
                if (!seen) {
                    if (n_fields == cap_fields)
                        fields = (const char **)xgrow(
                            (void *)fields, &cap_fields,
                            sizeof *fields);
                    fields[n_fields++] = row->keys[k];
                }
            }
        }
    }
    snprintf(fname, sizeof fname, "%s.nesapu.%s.csv", stem, name);
    csvw_join(path, sizeof path, outdir, fname);
    fp = fopen(path, "wb");
    if (!fp) {
        free(fields);
        return -1;
    }
    for (i = 0; i < n_fields; i++)
        csvw_field(fp, fields[i], i == 0);
    csvw_endl(fp);
    if (rows && rows->kind == JV_ARRAY) {
        for (i = 0; i < rows->n; i++) {
            const JVal *row = rows->items[i];
            for (k = 0; k < n_fields; k++)
                csv_cell(fp, jv_get(row, fields[k]), k == 0);
            csvw_endl(fp);
        }
    }
    fclose(fp);
    free(fields);
    return 0;
}

int nesapu_projection_dump(const NesapuProjection *proj,
                           const char *outdir, const char *stem)
{
    static const char *const alloc_base[] = {
        "source_channel", "target_chip", "target_channel"
    };
    static const char *const controls_base[] = {
        "source_event_id", "vgmticks", "source_channel", "target_chip",
        "target_channel", "source_period", "target_period", "source_hz",
        "target_hz", "pitch_error_cents", "target_volume", "enabled",
        "waveform"
    };
    static const char *const writes_base[] = {
        "source_event_id", "vgmticks", "target_address", "command_hex"
    };
    static const char *const gates_base[] = {
        "source_channel", "start_vgmticks", "end_vgmticks",
        "start_source_event_id", "end_source_event_id"
    };
    JVal *alloc = (JVal *)jv_get(proj->summary, "allocation");
    if (dump_rows(outdir, stem, "allocation", alloc, alloc_base, 3)
        != 0)
        return -1;
    if (dump_rows(outdir, stem, "controls", proj->controls,
                  controls_base, 13) != 0)
        return -1;
    if (dump_rows(outdir, stem, "target_writes", proj->writes,
                  writes_base, 4) != 0)
        return -1;
    if (dump_rows(outdir, stem, "gates", proj->gates, gates_base, 5)
        != 0)
        return -1;
    return 0;
}

/* ---------------------------------------------------------------- */
/* prepare                                                           */
/* ---------------------------------------------------------------- */

static char *path_join2(const char *a, const char *b)
{
    StrBuf sb;
    size_t la = strlen(a);
    sb_init(&sb);
    sb_puts(&sb, a);
    if (la && a[la - 1] != '/')
        sb_putc(&sb, '/');
    sb_puts(&sb, b);
    return sb_steal(&sb);
}

static char *resolved_path(const char *path)
{
    char buf[4096];
    if (realpath(path, buf))
        return xstrdup(buf);
    /* Python Path.resolve() also resolves paths that do not exist
     * yet: resolve the existing parent prefix and append the
     * remaining components lexically. */
    {
        char tmp[4096];
        char *slash;
        snprintf(tmp, sizeof tmp, "%s", path);
        slash = strrchr(tmp, '/');
        if (slash && slash != tmp) {
            char *dir, *joined;
            *slash = '\0';
            dir = resolved_path(tmp);
            joined = path_join2(dir, slash + 1);
            free(dir);
            return joined;
        }
        if (slash == tmp) {
            /* "/name": the root exists, so this is already resolved */
            return xstrdup(path);
        }
        /* a bare relative component: resolve against the cwd */
        if (getcwd(buf, sizeof buf)) {
            char *joined = path_join2(buf, path);
            return joined;
        }
        return xstrdup(path);
    }
}

static int file_exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0;
}

static uint8_t *read_file(const char *path, size_t *size_out)
{
    FILE *fp = fopen(path, "rb");
    long size;
    uint8_t *data;
    if (!fp)
        return NULL;
    fseek(fp, 0, SEEK_END);
    size = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    data = (uint8_t *)xmalloc(size > 0 ? (size_t)size : 1);
    if (size > 0 && fread(data, 1, (size_t)size, fp) != (size_t)size) {
        fclose(fp);
        free(data);
        return NULL;
    }
    fclose(fp);
    *size_out = (size_t)size;
    return data;
}

static int write_file(const char *path, const uint8_t *data,
                      size_t size)
{
    FILE *fp = fopen(path, "wb");
    if (!fp)
        return -1;
    if (size && fwrite(data, 1, size, fp) != size) {
        fclose(fp);
        return -1;
    }
    fclose(fp);
    return 0;
}

/* Minimal JSON read-back for the previous report's target_sha256:
 * the file is one this tool wrote, so a key search is enough. */
static char *read_previous_target_sha(const char *report_path)
{
    size_t size;
    uint8_t *data = read_file(report_path, &size);
    const char *key = "\"target_sha256\": \"";
    char *hit, *end;
    StrBuf sb;
    if (!data)
        return NULL;
    hit = strstr((char *)data, key);
    if (!hit) {
        free(data);
        return NULL;
    }
    hit += strlen(key);
    end = strchr(hit, '"');
    if (!end) {
        free(data);
        return NULL;
    }
    sb_init(&sb);
    sb_putn(&sb, hit, (size_t)(end - hit));
    free(data);
    return sb_steal(&sb);
}

int nesapu_prepare(const char *source_path, const uint8_t *raw,
                   size_t size, const char *outdir, const char *stem,
                   const double *gains, int has_gains,
                   NesapuPrepare *out)
{
    NesapuTrace trace;
    char *analyze_err = NULL;
    char *target_dir, *target_name, *target_path, *report_name;
    char *report_path, *resolved_source, *resolved_root;
    JVal *report;
    ProjErr err;
    int blocked = 0;

    memset(out, 0, sizeof *out);
    memset(&err, 0, sizeof err);
    out->has_apu = 0;
    {
        size_t i;
        NatEvent *events = NULL;
        size_t n_events = 0;
        char *ev_err = NULL;
        if (natdiag_events(raw, size, &events, &n_events, &ev_err)
            != 0) {
            free(ev_err);
            return -1;
        }
        for (i = 0; i < n_events; i++)
            if (events[i].command == 0xB4)
                out->has_apu = 1;
        free(events);
    }
    if (!out->has_apu)
        return 0;
    if (nesapu_analyze(raw, size, &trace, &analyze_err) != 0) {
        free(analyze_err);
        return -1;
    }
    nesapu_trace_dump(&trace, outdir, stem);
    target_dir = path_join2(outdir, "_nesapu_target");
    {
        StrBuf sb;
        sb_init(&sb);
        sb_printf(&sb, "%s.vgm", stem);
        target_name = sb_steal(&sb);
    }
    target_path = path_join2(target_dir, target_name);
    {
        StrBuf sb;
        sb_init(&sb);
        sb_printf(&sb, "%s.nesapu.projection.json", stem);
        report_name = sb_steal(&sb);
    }
    report_path = path_join2(outdir, report_name);
    resolved_source = resolved_path(source_path);
    resolved_root = resolved_path(outdir);
    report = jv_object();
    jv_set(report, "status", jv_string("projecting"));
    jv_set(report, "source", jv_string("nesapu"));
    jv_set(report, "source_path", jv_string(resolved_source));
    /* escape check: the resolved target must stay under the
     * resolved output root */
    {
        char *resolved_target = resolved_path(target_path);
        size_t root_len = strlen(resolved_root);
        if (strncmp(resolved_target, resolved_root, root_len) != 0
            || resolved_target[root_len] != '/') {
            StrBuf sb;
            sb_init(&sb);
            sb_printf(&sb, "NES APU target path escapes the output "
                           "directory: %s", target_path);
            perr_projection(&err, sb.buf);
            sb_free(&sb);
            blocked = 1;
        }
        free(resolved_target);
    }
    if (!blocked && file_exists(target_path)) {
        char *previous_sha = read_previous_target_sha(report_path);
        size_t existing_size = 0;
        uint8_t *existing = read_file(target_path, &existing_size);
        char existing_sha[65];
        int unowned;
        existing_sha[0] = '\0';
        if (existing)
            sha256_hex(existing, existing_size, existing_sha);
        unowned = !previous_sha || !existing
            || strcmp(previous_sha, existing_sha) != 0
            || strcmp(resolved_source,
                      resolved_path(target_path)) == 0;
        if (unowned) {
            StrBuf sb;
            if (previous_sha)
                jv_set(report, "target_sha256",
                       jv_string(previous_sha));
            sb_init(&sb);
            sb_printf(&sb, "Refusing to overwrite unowned NES APU "
                           "target: %s", target_path);
            perr_projection(&err, sb.buf);
            sb_free(&sb);
            blocked = 1;
        } else {
            remove(target_path);
        }
        free(previous_sha);
        free(existing);
    }
    if (!blocked) {
        static const char *const names[4] = {
            "allocation", "controls", "target_writes", "gates"
        };
        int k;
        for (k = 0; k < 4; k++) {
            char fname[1024], path[1400];
            snprintf(fname, sizeof fname, "%s.nesapu.%s.csv", stem,
                     names[k]);
            csvw_join(path, sizeof path, outdir, fname);
            remove(path);
        }
        {
            NesapuProjection proj;
            char *etype = NULL, *emsg = NULL;
            if (nesapu_project(raw, size, &trace, gains, has_gains,
                               &proj, &etype, &emsg) != 0) {
                if (etype && strcmp(etype, "ProjectionError") == 0)
                    perr_projection(&err, emsg ? emsg : "");
                else {
                    free(err.type);
                    free(err.msg);
                    err.type = etype;
                    err.msg = emsg;
                    etype = emsg = NULL;
                }
                free(etype);
                free(emsg);
                blocked = 1;
            } else {
                mkdir(target_dir, 0777);
                nesapu_projection_dump(&proj, outdir, stem);
                write_file(target_path, proj.vgm, proj.vgm_size);
                {
                    size_t k2;
                    for (k2 = 0; k2 < proj.summary->on; k2++)
                        jv_set(report, proj.summary->keys[k2],
                               jv_clone(proj.summary->vals[k2]));
                }
                jv_set(report, "status", jv_string("projected"));
                {
                    char *resolved_target = resolved_path(target_path);
                    jv_set(report, "target_path",
                           jv_string(resolved_target));
                    free(resolved_target);
                }
                out->vgm = proj.vgm;
                out->vgm_size = proj.vgm_size;
                proj.vgm = NULL;
                nesapu_projection_free(&proj);
            }
        }
    }
    if (blocked) {
        jv_set(report, "status", jv_string("blocked"));
        jv_set(report, "detail",
               jv_string(err.msg ? err.msg : ""));
        out->blocked = 1;
        out->err_type = err.type;
        out->err_msg = err.msg;
        err.type = err.msg = NULL;
    }
    jv_write_file(report_path, report);
    if (!blocked)
        out->report = report;
    else
        jv_free(report);
    perr_free(&err);
    nesapu_trace_free(&trace);
    free(target_dir);
    free(target_name);
    free(target_path);
    free(report_name);
    free(report_path);
    free(resolved_source);
    free(resolved_root);
    return blocked ? 1 : 0;
}

void nesapu_prepare_free(NesapuPrepare *prep)
{
    if (!prep)
        return;
    free(prep->err_type);
    free(prep->err_msg);
    free(prep->vgm);
    jv_free(prep->report);
    memset(prep, 0, sizeof *prep);
}
