/*
 * hucproj.c - see hucproj.h.  A line-by-line port of
 * py/huc6280_projection.py and py/huc6280_extended.py for the
 * production (force=False) route.
 */
#include "hucproj.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "csvw.h"
#include "hucpresets.h"
#include "natdiag.h"
#include "native_internal.h"
#include "sha256.h"
#include "util.h"

#define TARGET_CLOCK 1789773
#define OPLL_CLOCK_HZ 3579545
#define PSG_RELATIVE_GAIN 0.7968

static double py_round_d(double x)
{
    return nearbyint(x);
}

/* Python 3.12's built-in sum() uses Neumaier compensated
 * summation for floats (and per-part for complex); the fit math
 * below reproduces it so last-ulp results agree. */
typedef struct {
    double sum, comp;
} NSum;

static void nsum_push(NSum *s, double x)
{
    double t = s->sum + x;
    if (fabs(s->sum) >= fabs(x))
        s->comp += (s->sum - t) + x;
    else
        s->comp += (x - t) + s->sum;
    s->sum = t;
}

static double nsum_finish(const NSum *s)
{
    return s->sum + s->comp;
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

/* ---------------------------------------------------------------- */
/* errors                                                            */
/* ---------------------------------------------------------------- */

typedef struct {
    char *type;
    char *msg;
} ProjErr;

static void perr_set(ProjErr *err, const char *msg)
{
    free(err->type);
    free(err->msg);
    err->type = xstrdup("ProjectionError");
    err->msg = xstrdup(msg);
}

static void perr_free(ProjErr *err)
{
    free(err->type);
    free(err->msg);
    err->type = err->msg = NULL;
}

/* ---------------------------------------------------------------- */
/* loop metadata (py/vgm_loop.py's read_loop_metadata, via natdiag)  */
/* ---------------------------------------------------------------- */

typedef struct {
    int has_address;
    long long loop_address;
    long long loop_start_samples;
    const char *status;
    NatDiag diag;
    int has_diag;
} LoopInfo;

static int loop_info(const uint8_t *raw, size_t size, LoopInfo *out,
                     char **err)
{
    const JVal *loop_obj, *address, *start, *status;
    memset(out, 0, sizeof *out);
    if (natdiag_analyze(raw, size, &out->diag, err) != 0)
        return -1;
    out->has_diag = 1;
    loop_obj = jv_get(out->diag.report, "loop");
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
            out->status = status->text;
    }
    return 0;
}

static void loop_info_free(LoopInfo *info)
{
    if (info->has_diag)
        natdiag_free(&info->diag);
    memset(info, 0, sizeof *info);
}

/* ---------------------------------------------------------------- */
/* shared helpers                                                    */
/* ---------------------------------------------------------------- */

static int square_wave(const int wave[32])
{
    int i, low = 32, high = -1, nlow = 0, transitions = 0, distinct = 0;
    int seen[32];
    for (i = 0; i < 32; i++) {
        if (wave[i] < 0)
            return 0;
        if (wave[i] < low)
            low = wave[i];
        if (wave[i] > high)
            high = wave[i];
    }
    {
        int vals[32], nv = 0;
        for (i = 0; i < 32; i++) {
            int j, found = 0;
            for (j = 0; j < nv; j++)
                if (vals[j] == wave[i])
                    found = 1;
            if (!found)
                vals[nv++] = wave[i];
        }
        distinct = nv;
        (void)seen;
    }
    if (distinct != 2)
        return 0;
    for (i = 0; i < 32; i++) {
        if (wave[i] == low)
            nlow++;
        if (wave[i] != wave[(i + 1) % 32])
            transitions++;
    }
    return nlow == 16 && transitions == 2;
}

/* _pitch: returns register; source/target Hz are floats. */
static long pitch_calc(long clock, int period, int is_scc,
                       double *source_out, double *target_out)
{
    double source_hz = (double)clock / (32.0 * (period ? period : 4096));
    long reg;
    double out_hz;
    if (is_scc) {
        reg = (long)py_round_d(2.0 * TARGET_CLOCK / (32.0 * source_hz))
              - 1;
        if (reg < 9)
            reg = 9;
        if (reg > 4095)
            reg = 4095;
        out_hz = 2.0 * TARGET_CLOCK / (32.0 * (reg + 1));
    } else {
        reg = (long)py_round_d(TARGET_CLOCK / (16.0 * source_hz));
        if (reg < 1)
            reg = 1;
        if (reg > 4095)
            reg = 4095;
        out_hz = TARGET_CLOCK / (16.0 * reg);
    }
    *source_out = source_hz;
    *target_out = out_hz;
    return reg;
}

/* _gain with an explicit target ('scc' levels or 'psg' levels). */
static void gain_calc(const HucChanState *state, int global_balance,
                      int is_scc, const int table[32], long *level_out,
                      int *left_out, int *right_out, double *mono_out,
                      double *gain_out)
{
    int att[2];
    double mono, levels[16];
    long level = 0;
    int i;
    huc_attenuation_levels(state->control, state->balance,
                           global_balance, att);
    mono = (double)(table[att[0]] + table[att[1]])
           / (2.0 * table[0]);
    if (is_scc) {
        for (i = 0; i < 16; i++)
            levels[i] = i / 15.0;
    } else {
        int complete = 1, mn = 32, mx = -1;
        levels[0] = 0.0;
        for (i = 1; i < 16; i++)
            levels[i] = pow(10.0, (i - 15) * 3.0 / 20.0);
        for (i = 0; i < 32; i++) {
            if (state->waveform[i] < 0)
                complete = 0;
            else {
                if (state->waveform[i] < mn)
                    mn = state->waveform[i];
                if (state->waveform[i] > mx)
                    mx = state->waveform[i];
            }
        }
        if (!complete)
            mono = 0.0;
        else
            mono *= PSG_RELATIVE_GAIN * (mx - mn) / 31.0;
    }
    for (i = 0; i < 16; i++)
        if (i == 0 || fabs(levels[i] - mono) < fabs(levels[level] - mono))
            level = i;
    *level_out = level;
    *left_out = att[0];
    *right_out = att[1];
    *mono_out = mono;
    *gain_out = levels[level];
}

static int chan_active(const HucChanState *state, int global_balance)
{
    int att[2];
    if (!(state->control & 128))
        return 0;
    huc_attenuation_levels(state->control, state->balance,
                           global_balance, att);
    return att[0] < 31 || att[1] < 31;
}

static int wave_eq(const int a[32], const int b[32])
{
    return memcmp(a, b, 32 * sizeof(int)) == 0;
}

/* ---------------------------------------------------------------- */
/* _validate_loop                                                    */
/* ---------------------------------------------------------------- */

typedef struct {
    long long lo, hi;
    int has_values;
    int frequency, control, balance, noise_control, dda;
    int waveform[32];
    int waveform_known[32];
    int global_balance, lfo_frequency, lfo_control;
} IntervalRow;

typedef struct {
    IntervalRow *v;
    size_t n, cap;
} IntervalVec;

static void intervals_for(const HucTraceFull *trace, long long begin,
                          long long end, int channel, IntervalVec *out)
{
    size_t i;
    memset(out, 0, sizeof *out);
    for (i = 0; i < trace->n_segments; i++) {
        const HucSegmentFull *seg = &trace->segments[i];
        IntervalRow row;
        if (seg->channel != channel)
            continue;
        if (seg->end_vgmticks <= begin || seg->start_vgmticks >= end)
            continue;
        memset(&row, 0, sizeof row);
        row.lo = (seg->start_vgmticks > begin ? seg->start_vgmticks
                                              : begin) - begin;
        row.hi = (seg->end_vgmticks < end ? seg->end_vgmticks : end)
                 - begin;
        if (huc_segment_active(seg)) {
            row.has_values = 1;
            row.frequency = seg->state.frequency;
            row.control = seg->state.control;
            row.balance = seg->state.balance;
            row.noise_control = seg->state.noise_control;
            row.dda = seg->state.dda;
            memcpy(row.waveform, seg->state.waveform,
                   sizeof row.waveform);
            memcpy(row.waveform_known, seg->state.waveform_known,
                   sizeof row.waveform_known);
            row.global_balance = seg->global_balance;
            row.lfo_frequency = seg->lfo_frequency;
            row.lfo_control = seg->lfo_control;
        }
        if (out->n) {
            IntervalRow *prev = &out->v[out->n - 1];
            if (prev->hi == row.lo
                && prev->has_values == row.has_values
                && (!row.has_values
                    || (prev->frequency == row.frequency
                        && prev->control == row.control
                        && prev->balance == row.balance
                        && prev->noise_control == row.noise_control
                        && prev->dda == row.dda
                        && wave_eq(prev->waveform, row.waveform)
                        && memcmp(prev->waveform_known,
                                  row.waveform_known,
                                  sizeof row.waveform_known) == 0
                        && prev->global_balance == row.global_balance
                        && prev->lfo_frequency == row.lfo_frequency
                        && prev->lfo_control == row.lfo_control))) {
                prev->hi = row.hi;
                continue;
            }
        }
        if (out->n == out->cap)
            out->v = (IntervalRow *)xgrow(out->v, &out->cap,
                                          sizeof *out->v);
        out->v[out->n++] = row;
    }
}

static int intervals_equal(const IntervalVec *a, const IntervalVec *b)
{
    size_t i;
    if (a->n != b->n)
        return 0;
    for (i = 0; i < a->n; i++) {
        const IntervalRow *x = &a->v[i], *y = &b->v[i];
        if (x->lo != y->lo || x->hi != y->hi
            || x->has_values != y->has_values)
            return 0;
        if (x->has_values
            && (x->frequency != y->frequency || x->control != y->control
                || x->balance != y->balance
                || x->noise_control != y->noise_control
                || x->dda != y->dda
                || !wave_eq(x->waveform, y->waveform)
                || memcmp(x->waveform_known, y->waveform_known,
                          sizeof x->waveform_known) != 0
                || x->global_balance != y->global_balance
                || x->lfo_frequency != y->lfo_frequency
                || x->lfo_control != y->lfo_control))
            return 0;
    }
    return 1;
}

/* commands: the full command_times walk (for the last address). */
static int validate_loop(const uint8_t *raw, size_t size,
                         const HucTraceFull *trace,
                         const NatEvent *events, size_t n_events,
                         const LoopInfo *loop, ProjErr *err)
{
    long long start = loop->loop_start_samples;
    long long length = trace->source_end_vgmticks - start;
    int reset_pointer[6] = {0, 0, 0, 0, 0, 0};
    size_t i, end_address, exp_len;
    uint8_t *expanded;
    HucTraceFull repeated;
    char *analyze_err = NULL;
    int equal = 1, ch;

    if (length <= 0) {
        perr_set(err, "HuC6280 loop has no positive duration");
        return -1;
    }
    for (i = 0; i < trace->n_states; i++) {
        const HucStateEvent *event = &trace->states[i];
        int channel = event->state.selected_channel;
        const HucChanState *state;
        if ((long long)event->write.address < loop->loop_address)
            continue;
        if (channel >= 6)
            continue;
        state = &event->state.channels[channel];
        if (event->write.register_ == 4) {
            if (state->control & 128)
                reset_pointer[channel] = 0;
            else if (event->dda_reset_edge)
                reset_pointer[channel] = 1;
        }
        if (event->write.register_ == 6 && !state->dda) {
            if ((state->control & 128) || !reset_pointer[channel]) {
                perr_set(err, "HuC6280 loop waveform write depends on "
                              "oscillator phase; disabled upload with "
                              "an explicit in-loop pointer reset is "
                              "required");
                return -1;
            }
        }
    }
    end_address = events[n_events - 1].address;
    exp_len = end_address + (end_address - (size_t)loop->loop_address)
              + 1;
    expanded = (uint8_t *)xmalloc(exp_len);
    memcpy(expanded, raw, end_address);
    memcpy(expanded + end_address, raw + loop->loop_address,
           end_address - (size_t)loop->loop_address);
    expanded[exp_len - 1] = 0x66;
    {
        uint32_t v = (uint32_t)(exp_len - 4);
        expanded[4] = (uint8_t)v;
        expanded[5] = (uint8_t)(v >> 8);
        expanded[6] = (uint8_t)(v >> 16);
        expanded[7] = (uint8_t)(v >> 24);
        expanded[0x14] = expanded[0x15] = expanded[0x16]
            = expanded[0x17] = 0;
    }
    if (huc_analyze(expanded, exp_len, &repeated, &analyze_err) != 0) {
        free(expanded);
        free(analyze_err);
        perr_set(err, "HuC6280 loop analysis failed");
        return -1;
    }
    free(expanded);
    for (ch = 0; ch < 6 && equal; ch++) {
        IntervalVec a, b;
        intervals_for(&repeated, start, trace->source_end_vgmticks,
                      ch, &a);
        intervals_for(&repeated, trace->source_end_vgmticks,
                      trace->source_end_vgmticks + length, ch, &b);
        equal = intervals_equal(&a, &b);
        free(a.v);
        free(b.v);
    }
    huc_trace_free(&repeated);
    if (!equal) {
        perr_set(err, "HuC6280 loop state/waveform dependency changes "
                      "on second traversal; a dynamic loop-state "
                      "projection is required");
        return -1;
    }
    (void)size;
    return 0;
}

/* ---------------------------------------------------------------- */
/* _validate_target_loop                                             */
/* ---------------------------------------------------------------- */

static void snap_serialize(StrBuf *sb, const int ay[16],
                           const int frequency[10], const int volume[5],
                           const int waves[128], int enabled,
                           const int opll[64])
{
    int ch, i;
    for (ch = 0; ch < 5; ch++) {
        if ((enabled & (1 << ch)) && volume[ch]) {
            int slot = ch < 3 ? ch : 3;
            sb_printf(sb, "S%d,%d,", frequency[2 * ch]
                      + 256 * frequency[2 * ch + 1], volume[ch]);
            for (i = 0; i < 32; i++)
                sb_printf(sb, "%d.", waves[slot * 32 + i]);
            sb_putc(sb, ';');
        } else {
            sb_puts(sb, "S-;");
        }
    }
    for (ch = 0; ch < 3; ch++) {
        int cond = ay[8 + ch]
            && ((ay[7] & (9 << ch)) != (9 << ch));
        if (cond) {
            sb_puts(sb, "P");
            if (ay[7] & (1 << ch))
                sb_puts(sb, "-,");
            else
                sb_printf(sb, "%d,", ay[2 * ch] + 256 * ay[2 * ch + 1]);
            if (ay[7] & (1 << (ch + 3)))
                sb_puts(sb, "-,");
            else
                sb_printf(sb, "%d,", ay[6]);
            sb_printf(sb, "%d;", ay[8 + ch]);
        } else {
            sb_puts(sb, "P-;");
        }
    }
    for (ch = 0; ch < 9; ch++) {
        if (opll[0x20 + ch] & 16) {
            sb_printf(sb, "F%d,%d,%d,", opll[0x10 + ch],
                      opll[0x20 + ch], opll[0x30 + ch]);
            if (!(opll[0x30 + ch] >> 4)) {
                for (i = 0; i < 8; i++)
                    sb_printf(sb, "%d.", opll[i]);
                sb_putc(sb, ';');
            } else {
                sb_puts(sb, "-;");
            }
        } else {
            sb_puts(sb, "F-;");
        }
    }
    sb_printf(sb, "R%d", opll[14]);
}

static int validate_target_loop(const uint8_t *raw, size_t size,
                                  ProjErr *err)
{
    LoopInfo loop;
    char *diag_err = NULL;
    const NatEvent *events;
    size_t n_events, i;
    int ay[16] = {0}, frequency[10] = {0}, volume[5] = {0};
    int waves[128] = {0}, opll[64] = {0}, enabled = 0;
    StrVec first, second;
    int equal, pass;
    memset(&first, 0, sizeof first);
    memset(&second, 0, sizeof second);
    if (loop_info(raw, size, &loop, &diag_err) != 0) {
        free(diag_err);
        perr_set(err, "HuC6280 target loop analysis failed");
        return -1;
    }
    if (!loop.has_address) {
        loop_info_free(&loop);
        return 0;
    }
    events = loop.diag.events;
    n_events = loop.diag.n_events;
    for (pass = 0; pass < 2; pass++) {
        StrVec *out = pass == 0 ? &first : &second;
        for (i = 0; i < n_events; i++) {
            const NatEvent *command = &events[i];
            size_t addr = command->address;
            int b0 = raw[addr], b1 = 0, b2 = 0, b3 = 0;
            if (pass == 1 && (long long)addr < loop.loop_address)
                continue;
            if (addr + 1 < size)
                b1 = raw[addr + 1];
            if (addr + 2 < size)
                b2 = raw[addr + 2];
            if (addr + 3 < size)
                b3 = raw[addr + 3];
            if (b0 == 0xA0) {
                if (b1 < 16)
                    ay[b1] = b2;
            } else if (b0 == 0x51) {
                if (b1 < 64)
                    opll[b1] = b2;
            } else if (b0 == 0xD2) {
                if (b1 == 0) {
                    if (b2 < 128)
                        waves[b2] = b3;
                } else if (b1 == 1) {
                    if (b2 < 10)
                        frequency[b2] = b3;
                } else if (b1 == 2) {
                    if (b2 < 5)
                        volume[b2] = b3;
                } else if (b1 == 3) {
                    enabled = b3;
                }
            }
            if (command->wait && (long long)addr >= loop.loop_address) {
                StrBuf sb;
                sb_init(&sb);
                sb_printf(&sb, "%u|", command->wait);
                snap_serialize(&sb, ay, frequency, volume, waves,
                               enabled, opll);
                sv_push(out, sb_steal(&sb));
            }
        }
    }
    equal = first.n == second.n;
    for (i = 0; equal && i < first.n; i++)
        if (strcmp(first.v[i], second.v[i]) != 0)
            equal = 0;
    sv_free(&first);
    sv_free(&second);
    loop_info_free(&loop);
    if (!equal) {
        perr_set(err, "HuC6280 projected target loop register "
                      "dependencies are not periodic");
        return -1;
    }
    return 0;
}

/* ---------------------------------------------------------------- */
/* source command walk                                               */
/* ---------------------------------------------------------------- */

typedef struct {
    size_t index;               /* enumerate(commands) position */
    size_t address;
    long long ticks;
    int command;
    long wait;
    long b1, b2;                /* 0xB9 address/value bytes */
    size_t state_idx;           /* trace states index or (size_t)-1 */
} SrcCmd;

typedef struct {
    SrcCmd *v;
    size_t n, cap;
} SrcCmdVec;

static int build_src_cmds(const uint8_t *raw, size_t size,
                          const HucTraceFull *trace, SrcCmdVec *out,
                          char **err)
{
    NatEvent *events = NULL;
    size_t n_events = 0, i, si = 0;
    memset(out, 0, sizeof *out);
    if (natdiag_events(raw, size, &events, &n_events, err) != 0)
        return -1;
    for (i = 0; i < n_events; i++) {
        SrcCmd cmd;
        memset(&cmd, 0, sizeof cmd);
        cmd.index = i;
        cmd.address = events[i].address;
        cmd.ticks = events[i].vgmticks;
        cmd.command = events[i].command;
        cmd.wait = events[i].wait;
        cmd.state_idx = (size_t)-1;
        if (cmd.command == 0xB9) {
            cmd.b1 = raw[cmd.address + 1];
            cmd.b2 = raw[cmd.address + 2];
            if (si < trace->n_states
                && trace->states[si].write.address == cmd.address)
                cmd.state_idx = si++;
        }
        if (out->n == out->cap)
            out->v = (SrcCmd *)xgrow(out->v, &out->cap,
                                     sizeof *out->v);
        out->v[out->n++] = cmd;
    }
    free(events);
    (void)size;
    return 0;
}

static int command_allowed(int command)
{
    return command == 0xB9 || command == 0x61 || command == 0x62
        || command == 0x63 || command == 0x64 || command == 0x66
        || (command >= 0x70 && command <= 0x7F);
}

/* ---------------------------------------------------------------- */
/* target body builder                                               */
/* ---------------------------------------------------------------- */

typedef struct {
    StrBuf body;
    JVal *controls, *writes, *gates;
} BodyOut;

static void body_init(BodyOut *o)
{
    sb_init(&o->body);
    o->controls = jv_array();
    o->writes = jv_array();
    o->gates = jv_array();
}

static void body_emit(BodyOut *o, const uint8_t *bytes, size_t n,
                      long long tick, long source_id, int has_id)
{
    JVal *row = jv_object();
    char hex[16];
    size_t i;
    jv_set(row, "source_event_id",
           has_id ? jv_int(source_id) : jv_null());
    jv_set(row, "vgmticks", jv_int(tick));
    jv_set(row, "target_address", jv_int(256 + (long long)o->body.len));
    hex[0] = '\0';
    for (i = 0; i < n; i++)
        sprintf(hex + 2 * i, "%02x", bytes[i]);
    jv_set(row, "command_hex", jv_string(hex));
    jv_push(o->writes, row);
    sb_putn(&o->body, (const char *)bytes, n);
}

static void body_emit3(BodyOut *o, int b0, int b1, int b2,
                       long long tick, long source_id, int has_id)
{
    uint8_t b[3];
    b[0] = (uint8_t)b0;
    b[1] = (uint8_t)b1;
    b[2] = (uint8_t)b2;
    body_emit(o, b, 3, tick, source_id, has_id);
}

static void body_scc(BodyOut *o, int port, int reg, int value,
                     long long tick, long source_id, int has_id)
{
    uint8_t b[4];
    b[0] = 0xD2;
    b[1] = (uint8_t)port;
    b[2] = (uint8_t)reg;
    b[3] = (uint8_t)(value & 255);
    body_emit(o, b, 4, tick, source_id, has_id);
}

static void body_wait(BodyOut *o, long wait)
{
    long remaining = wait;
    while (remaining > 0) {
        long length = remaining < 65535 ? remaining : 65535;
        uint8_t b[3];
        b[0] = 0x61;
        b[1] = (uint8_t)(length & 0xFF);
        b[2] = (uint8_t)((length >> 8) & 0xFF);
        sb_putn(&o->body, (const char *)b, 3);
        remaining -= length;
    }
}

/* Assemble header + body + verbatim GD3 copy; validate the target
 * loop.  loop_address is the absolute file offset of the target
 * loop point or -1. */
static int finish_vgm(const uint8_t *raw, size_t size, BodyOut *o,
                      long long source_end, long long loop_address,
                      long long loop_start_samples, int opll_clock,
                      uint8_t **out, size_t *out_size, ProjErr *err)
{
    uint8_t hdr[256];
    StrBuf full;
    memset(hdr, 0, sizeof hdr);
    memcpy(hdr, "Vgm ", 4);
    {
        static const struct { int off; uint32_t val; } fixed[5] = {
            {8, 0x171}, {0x34, 256 - 0x34}, {0x74, TARGET_CLOCK},
            {0x9C, TARGET_CLOCK}, {0x10, 0}
        };
        int i;
        for (i = 0; i < 5; i++) {
            uint32_t v = fixed[i].val;
            if (fixed[i].off == 0x10 && opll_clock)
                v = OPLL_CLOCK_HZ;
            hdr[fixed[i].off] = (uint8_t)v;
            hdr[fixed[i].off + 1] = (uint8_t)(v >> 8);
            hdr[fixed[i].off + 2] = (uint8_t)(v >> 16);
            hdr[fixed[i].off + 3] = (uint8_t)(v >> 24);
        }
    }
    {
        uint32_t v = (uint32_t)source_end;
        hdr[0x18] = (uint8_t)v;
        hdr[0x19] = (uint8_t)(v >> 8);
        hdr[0x1A] = (uint8_t)(v >> 16);
        hdr[0x1B] = (uint8_t)(v >> 24);
    }
    hdr[0x78] = 0x10;
    if (loop_address >= 0) {
        uint32_t rel = (uint32_t)(loop_address - 0x1C);
        uint32_t samples = (uint32_t)(source_end - loop_start_samples);
        hdr[0x1C] = (uint8_t)rel;
        hdr[0x1D] = (uint8_t)(rel >> 8);
        hdr[0x1E] = (uint8_t)(rel >> 16);
        hdr[0x1F] = (uint8_t)(rel >> 24);
        hdr[0x20] = (uint8_t)samples;
        hdr[0x21] = (uint8_t)(samples >> 8);
        hdr[0x22] = (uint8_t)(samples >> 16);
        hdr[0x23] = (uint8_t)(samples >> 24);
    }
    sb_init(&full);
    sb_putn(&full, (const char *)hdr, 256);
    sb_putn(&full, o->body.buf, o->body.len);
    {
        uint32_t gd3_rel = 0;
        if (size >= 0x18)
            gd3_rel = (uint32_t)raw[0x14] | ((uint32_t)raw[0x15] << 8)
                | ((uint32_t)raw[0x16] << 16)
                | ((uint32_t)raw[0x17] << 24);
        if (gd3_rel) {
            size_t start = 0x14 + (size_t)gd3_rel;
            if (start + 12 <= size
                && memcmp(raw + start, "Gd3 ", 4) == 0) {
                size_t length = (size_t)raw[start + 8]
                    | ((size_t)raw[start + 9] << 8)
                    | ((size_t)raw[start + 10] << 16)
                    | ((size_t)raw[start + 11] << 24);
                uint32_t rel;
                if (start + 12 + length > size) {
                    sb_free(&full);
                    perr_set(err, "Truncated source GD3 metadata");
                    return -1;
                }
                rel = (uint32_t)(full.len - 0x14);
                full.buf[0x14] = (char)(rel & 0xFF);
                full.buf[0x15] = (char)((rel >> 8) & 0xFF);
                full.buf[0x16] = (char)((rel >> 16) & 0xFF);
                full.buf[0x17] = (char)((rel >> 24) & 0xFF);
                sb_putn(&full, (const char *)raw + start,
                          12 + length);
            }
        }
    }
    {
        uint32_t eof = (uint32_t)(full.len - 4);
        full.buf[4] = (char)(eof & 0xFF);
        full.buf[5] = (char)((eof >> 8) & 0xFF);
        full.buf[6] = (char)((eof >> 16) & 0xFF);
        full.buf[7] = (char)((eof >> 24) & 0xFF);
    }
    if (validate_target_loop((const uint8_t *)full.buf, full.len, err)
        != 0) {
        sb_free(&full);
        return -1;
    }
    *out = (uint8_t *)full.buf;
    *out_size = full.len;
    return 0;
}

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

/* ---------------------------------------------------------------- */
/* static _allocate                                                  */
/* ---------------------------------------------------------------- */

typedef struct {
    int channel;
    int is_scc;
    int dest;
} RouteEntry;

typedef struct {
    RouteEntry *v;
    size_t n, cap;
} RouteVec;

static void route_push(RouteVec *rv, int channel, int is_scc, int dest)
{
    if (rv->n == rv->cap)
        rv->v = (RouteEntry *)xgrow(rv->v, &rv->cap, sizeof *rv->v);
    rv->v[rv->n].channel = channel;
    rv->v[rv->n].is_scc = is_scc;
    rv->v[rv->n].dest = dest;
    rv->n++;
}

static const RouteEntry *route_find(const RouteVec *rv, int channel)
{
    size_t i;
    for (i = 0; i < rv->n; i++)
        if (rv->v[i].channel == channel)
            return &rv->v[i];
    return NULL;
}

/* waves per channel: distinct waveforms of active wave segments */
typedef struct {
    int present;
    int n_waves;
    int waves[40][32];
} ChanWaves;

static int allocate_static(const HucTraceFull *trace, ProjErr *err,
                           RouteVec *out)
{
    ChanWaves cw[6];
    int channels[6], n_channels = 0;
    int i, count;
    memset(cw, 0, sizeof cw);
    memset(out, 0, sizeof *out);
    {
        size_t s;
        for (s = 0; s < trace->n_segments; s++) {
            const HucSegmentFull *seg = &trace->segments[s];
            const HucChanState *state = &seg->state;
            int k, found = 0;
            if (!huc_segment_active(seg))
                continue;
            if (huc_channel_mode(state, seg->channel) != 3
                || (seg->lfo_control & 3)) {
                StrBuf sb;
                sb_init(&sb);
                sb_printf(&sb, "HuC6280 channel %d: active %s/LFO is "
                               "outside periodic SCC+PSG projection",
                          seg->channel + 1,
                          huc_mode_name(huc_channel_mode(
                              state, seg->channel)));
                perr_set(err, sb.buf);
                sb_free(&sb);
                return -1;
            }
            if (!huc_waveform_complete(state)) {
                StrBuf sb;
                sb_init(&sb);
                sb_printf(&sb, "HuC6280 channel %d: audible waveform "
                               "RAM is not fully observed at %lld",
                          seg->channel + 1,
                          (long long)seg->start_vgmticks);
                perr_set(err, sb.buf);
                sb_free(&sb);
                return -1;
            }
            cw[seg->channel].present = 1;
            for (k = 0; k < cw[seg->channel].n_waves; k++)
                if (wave_eq(cw[seg->channel].waves[k], state->waveform))
                    found = 1;
            if (!found && cw[seg->channel].n_waves < 40) {
                memcpy(cw[seg->channel].waves[cw[seg->channel].n_waves],
                       state->waveform, sizeof state->waveform);
                cw[seg->channel].n_waves++;
            }
        }
    }
    for (i = 0; i < 6; i++) {
        if (!cw[i].present)
            continue;
        if (cw[i].n_waves != 1) {
            StrBuf sb;
            sb_init(&sb);
            sb_printf(&sb, "HuC6280 channel %d: changing audible "
                           "waveforms require a dynamic wave-memory "
                           "allocator", i + 1);
            perr_set(err, sb.buf);
            sb_free(&sb);
            return -1;
        }
        channels[n_channels++] = i;
    }
    for (count = (n_channels < 5 ? n_channels : 5); count >= 0;
         count--) {
        /* itertools.combinations(channels, count) in order */
        int idx[6];
        int j;
        for (j = 0; j < count; j++)
            idx[j] = j;
        for (;;) {
            int selected[6], n_selected = 0;
            int spill[6], n_spill = 0;
            int ok = 1;
            for (j = 0; j < count; j++)
                selected[n_selected++] = channels[idx[j]];
            for (j = 0; j < n_channels; j++) {
                int ch = channels[j], k, in = 0;
                for (k = 0; k < n_selected; k++)
                    if (selected[k] == ch)
                        in = 1;
                if (!in)
                    spill[n_spill++] = ch;
            }
            if (n_spill > 3)
                ok = 0;
            for (j = 0; ok && j < n_spill; j++)
                if (!square_wave(cw[spill[j]].waves[0]))
                    ok = 0;
            if (ok) {
                int ordered[6], n_ordered = 0;
                for (j = 0; j < n_selected; j++)
                    ordered[n_ordered++] = selected[j];
                if (count == 5) {
                    int pa = -1, pb = -1, a, b;
                    for (a = 0; a < n_selected && pa < 0; a++)
                        for (b = a + 1; b < n_selected; b++)
                            if (wave_eq(cw[selected[a]].waves[0],
                                        cw[selected[b]].waves[0])) {
                                pa = selected[a];
                                pb = selected[b];
                                break;
                            }
                    if (pa < 0) {
                        ok = 0;
                    } else {
                        n_ordered = 0;
                        for (j = 0; j < n_selected; j++)
                            if (selected[j] != pa && selected[j] != pb)
                                ordered[n_ordered++] = selected[j];
                        ordered[n_ordered++] = pa;
                        ordered[n_ordered++] = pb;
                    }
                }
                if (ok) {
                    for (j = 0; j < n_ordered; j++)
                        route_push(out, ordered[j], 1, j);
                    for (j = 0; j < n_spill; j++)
                        route_push(out, spill[j], 0, j);
                    return 0;
                }
            }
            /* next combination */
            {
                int p = count - 1;
                while (p >= 0 && idx[p] == n_channels - count + p)
                    p--;
                if (p < 0)
                    break;
                idx[p]++;
                for (j = p + 1; j < count; j++)
                    idx[j] = idx[j - 1] + 1;
            }
        }
    }
    perr_set(err, "HuC6280 periodic voices do not fit ordinary SCC "
                  "shared RAM plus three square-wave PSG parts; OPLL "
                  "spill is not implemented");
    return -1;
}

/* ---------------------------------------------------------------- */
/* static _project_static                                            */
/* ---------------------------------------------------------------- */
/* static _project_static                                            */
/* ---------------------------------------------------------------- */

typedef struct {
    int has;
    int active;
    long period;
    long volume;
    int has_wave;
    int wave[32];
} StaticCache;

typedef struct {
    int open;
    long long start;
    long start_id;
} GateStart;

static int cache_key_eq(const StaticCache *a, const StaticCache *b)
{
    return a->has == b->has && a->active == b->active
        && a->period == b->period && a->volume == b->volume
        && a->has_wave == b->has_wave
        && (!a->has_wave || wave_eq(a->wave, b->wave));
}

static int project_static(const uint8_t *raw, size_t size,
                          const HucTraceFull *trace, SrcCmdVec *cmds,
                          HucProjection *out, ProjErr *err)
{
    int table[32];
    RouteVec routes;
    BodyOut bo;
    StaticCache cache[6];
    int loaded_has[4] = {0, 0, 0, 0};
    int loaded[4][32];
    GateStart gates[6];
    int gate_order[6], n_gate_order = 0;
    int restored[6] = {0, 0, 0, 0, 0, 0};
    int enable_scc = 0, mixer_psg = 63;
    long long loop_address = -1;
    LoopInfo loop;
    char *diag_err = NULL;
    size_t i;
    int ch;
    int audible_wave[6][32];
    int audible_has[6] = {0, 0, 0, 0, 0, 0};
    uint8_t *vgm = NULL;
    size_t vgm_size = 0;
    JVal *summary, *alloc_arr;
    char src_sha[65], tgt_sha[65];
    int scc_count = 0, psg_count = 0;

    huc_volume_table(table);
    memset(cache, 0, sizeof cache);
    memset(gates, 0, sizeof gates);
    memset(&routes, 0, sizeof routes);
    memset(&loop, 0, sizeof loop);
    if (trace->n_issues) {
        StrBuf sb;
        sb_init(&sb);
        sb_puts(&sb, "HuC6280 source issues: ");
        for (i = 0; i < trace->n_issues; i++) {
            if (i)
                sb_puts(&sb, ", ");
            sb_puts(&sb, trace->issues[i]);
        }
        perr_set(err, sb.buf);
        sb_free(&sb);
        return -1;
    }
    for (i = 0; i < cmds->n; i++) {
        if (!command_allowed(cmds->v[i].command)) {
            StrBuf sb;
            sb_init(&sb);
            sb_printf(&sb, "HuC6280 hybrid route cannot silently omit "
                           "mixed/unsupported command 0x%x at 0x%zx",
                      cmds->v[i].command, cmds->v[i].address);
            perr_set(err, sb.buf);
            sb_free(&sb);
            return -1;
        }
    }
    if (allocate_static(trace, err, &routes) != 0) {
        free(routes.v);
        return -1;
    }
    for (i = 0; i < trace->n_segments; i++) {
        const HucSegmentFull *seg = &trace->segments[i];
        if (!huc_segment_active(seg))
            continue;
        memcpy(audible_wave[seg->channel], seg->state.waveform,
               sizeof seg->state.waveform);
        audible_has[seg->channel] = 1;
    }
    body_init(&bo);
    body_emit3(&bo, 0xA0, 7, 63, 0, 0, 0);
    for (ch = 0; ch < 3; ch++)
        body_emit3(&bo, 0xA0, 8 + ch, 0, 0, 0, 0);
    body_scc(&bo, 3, 0, 0, 0, 0, 0);
    if (loop_info(raw, size, &loop, &diag_err) != 0) {
        free(diag_err);
        perr_set(err, "HuC6280 loop analysis failed");
        goto fail;
    }
    if (loop.has_address) {
        NatEvent *evs = NULL;
        size_t n_evs = 0;
        char *ev_err = NULL;
        if (!loop.status || strcmp(loop.status, "valid") != 0) {
            perr_set(err, "HuC6280 source loop is not a valid command "
                          "boundary");
            loop_info_free(&loop);
            goto fail;
        }
        if (natdiag_events(raw, size, &evs, &n_evs, &ev_err) != 0) {
            free(ev_err);
            perr_set(err, "HuC6280 loop analysis failed");
            loop_info_free(&loop);
            goto fail;
        }
        if (validate_loop(raw, size, trace, evs, n_evs, &loop, err)
            != 0) {
            free(evs);
            loop_info_free(&loop);
            goto fail;
        }
        free(evs);
    }
    for (i = 0; i < cmds->n; i++) {
        SrcCmd *command = &cmds->v[i];
        long long tick = command->ticks;
        const HucStateEvent *event;
        if (loop.has_address
            && (long long)command->address == loop.loop_address)
            loop_address = 256 + (long long)bo.body.len;
        if (command->command == 0xB9) {
            event = &trace->states[command->state_idx];
            for (ch = 0; ch < 6; ch++) {
                const RouteEntry *route = route_find(&routes, ch);
                const HucChanState *state =
                    &event->state.channels[ch];
                int active, ready;
                long period = 0;
                double source_hz = 0, target_hz = 0;
                long volume;
                int la, ra;
                double mono, tgain;
                StaticCache key, prev;
                int had_prev, in_loop, affected, replay_write;
                int restore, replay_pitch;
                if (!route)
                    continue;
                active = chan_active(state, event->state.global_balance);
                ready = huc_waveform_complete(state)
                    && huc_channel_mode(state, ch) == 3
                    && audible_has[ch]
                    && wave_eq(state->waveform, audible_wave[ch]);
                if (active)
                    period = pitch_calc(trace->clock_hz, state->frequency,
                                        route->is_scc, &source_hz,
                                        &target_hz);
                gain_calc(state, event->state.global_balance,
                          route->is_scc, table, &volume, &la, &ra, &mono,
                          &tgain);
                memset(&key, 0, sizeof key);
                key.has = 1;
                key.active = active;
                key.period = period;
                key.volume = volume;
                if (ready) {
                    key.has_wave = 1;
                    memcpy(key.wave, state->waveform, sizeof key.wave);
                }
                prev = cache[ch];
                had_prev = prev.has;
                in_loop = loop_address >= 0;
                affected = event->write.register_ == 1
                    || (event->state.selected_channel == ch
                        && (event->write.register_ == 2
                            || event->write.register_ == 3
                            || event->write.register_ == 4
                            || event->write.register_ == 5
                            || event->write.register_ == 7));
                replay_write = in_loop && affected;
                restore = replay_write && active
                    && (event->write.register_ == 1
                        || event->write.register_ == 4
                        || event->write.register_ == 5)
                    && !restored[ch];
                if (restore)
                    restored[ch] = 1;
                replay_pitch = (replay_write
                                && (event->write.register_ == 2
                                    || event->write.register_ == 3))
                    || restore;
                if (had_prev && cache_key_eq(&key, &prev)
                    && !replay_write)
                    continue;
                cache[ch] = key;
                if (active && !gates[ch].open) {
                    gates[ch].open = 1;
                    gates[ch].start = tick;
                    gates[ch].start_id = (long)command->index;
                    gate_order[n_gate_order++] = ch;
                } else if (!active && gates[ch].open) {
                    JVal *row = jv_object();
                    int gi;
                    gates[ch].open = 0;
                    for (gi = 0; gi < n_gate_order; gi++)
                        if (gate_order[gi] == ch) {
                            memmove(&gate_order[gi], &gate_order[gi + 1],
                                    (size_t)(n_gate_order - gi - 1)
                                        * sizeof(int));
                            n_gate_order--;
                            break;
                        }
                    jv_set(row, "source_channel", jv_int(ch));
                    jv_set(row, "start_vgmticks",
                           jv_int(gates[ch].start));
                    jv_set(row, "end_vgmticks", jv_int(tick));
                    jv_set(row, "start_source_event_id",
                           jv_int(gates[ch].start_id));
                    jv_set(row, "end_source_event_id",
                           jv_int((long long)command->index));
                    jv_push(bo.gates, row);
                }
                if (active && ready && route->is_scc) {
                    int slot = route->dest < 3 ? route->dest : 3;
                    int wave[32], k;
                    for (k = 0; k < 32; k++)
                        wave[k] = (state->waveform[k] - 16) * 8;
                    if (!loaded_has[slot]
                        || !wave_eq(loaded[slot], wave)) {
                        for (k = 0; k < 32; k++)
                            body_scc(&bo, 0, slot * 32 + k, wave[k],
                                     tick, (long)command->index, 1);
                        memcpy(loaded[slot], wave, sizeof wave);
                        loaded_has[slot] = 1;
                    }
                }
                if (active && (replay_pitch || !had_prev || !prev.active
                               || prev.period != period)) {
                    if (route->is_scc) {
                        if (replay_pitch || !had_prev || !prev.active
                            || (prev.period & 255) != (period & 255))
                            body_scc(&bo, 1, route->dest * 2,
                                     period & 255, tick,
                                     (long)command->index, 1);
                        if (replay_pitch || !had_prev || !prev.active
                            || (prev.period >> 8) != (period >> 8))
                            body_scc(&bo, 1, route->dest * 2 + 1,
                                     period >> 8, tick,
                                     (long)command->index, 1);
                    } else {
                        if (replay_pitch || !had_prev || !prev.active
                            || (prev.period & 255) != (period & 255))
                            body_emit3(&bo, 0xA0, route->dest * 2,
                                       period & 255, tick,
                                       (long)command->index, 1);
                        if (replay_pitch || !had_prev || !prev.active
                            || (prev.period >> 8) != (period >> 8))
                            body_emit3(&bo, 0xA0, route->dest * 2 + 1,
                                       period >> 8, tick,
                                       (long)command->index, 1);
                    }
                }
                if (route->is_scc) {
                    body_scc(&bo, 2, route->dest, active ? volume : 0,
                             tick, (long)command->index, 1);
                    if (active)
                        enable_scc |= (1 << route->dest);
                    else
                        enable_scc &= ~(1 << route->dest);
                    body_scc(&bo, 3, 0, enable_scc, tick,
                             (long)command->index, 1);
                } else {
                    body_emit3(&bo, 0xA0, 8 + route->dest,
                               active ? volume : 0, tick,
                               (long)command->index, 1);
                    if (active)
                        mixer_psg &= ~(1 << route->dest);
                    else
                        mixer_psg |= (1 << route->dest);
                    body_emit3(&bo, 0xA0, 7, mixer_psg, tick,
                               (long)command->index, 1);
                }
                {
                    JVal *row = jv_object();
                    jv_set(row, "source_event_id",
                           jv_int((long long)command->index));
                    jv_set(row, "vgmticks", jv_int(tick));
                    jv_set(row, "source_channel", jv_int(ch));
                    jv_set(row, "target_chip",
                           jv_string(route->is_scc ? "scc" : "psg"));
                    jv_set(row, "target_channel", jv_int(route->dest));
                    jv_set(row, "source_period",
                           jv_int(state->frequency));
                    jv_set(row, "target_period", jv_int(period));
                    if (active) {
                        jv_set(row, "source_hz", jv_double(source_hz));
                        jv_set(row, "target_hz", jv_double(target_hz));
                        jv_set(row, "pitch_error_cents",
                               jv_double(1200.0
                                         * log2(target_hz / source_hz)));
                    } else {
                        jv_set(row, "source_hz", jv_int(0));
                        jv_set(row, "target_hz", jv_int(0));
                        jv_set(row, "pitch_error_cents", jv_int(0));
                    }
                    jv_set(row, "attenuation_left", jv_int(la));
                    jv_set(row, "attenuation_right", jv_int(ra));
                    jv_set(row, "mono_gain", jv_double(mono));
                    jv_set(row, "target_volume",
                           jv_int(active ? volume : 0));
                    jv_set(row, "target_gain",
                           active ? jv_double(tgain) : jv_int(0));
                    jv_set(row, "enabled", jv_bool(active));
                    jv_set(row, "waveform_id",
                           state->waveform_id >= 0
                               ? jv_int(state->waveform_id)
                               : jv_null());
                    jv_set(row, "quiet_rounded_to_zero",
                           jv_bool(active && volume == 0));
                    jv_push(bo.controls, row);
                }
            }
        } else if (command->wait) {
            body_wait(&bo, command->wait);
        } else if (command->command == 0x66) {
            sb_putc(&bo.body, 0x66);
        }
    }
    {
        int gi;
        for (gi = 0; gi < n_gate_order; gi++) {
            JVal *row = jv_object();
            ch = gate_order[gi];
            jv_set(row, "source_channel", jv_int(ch));
            jv_set(row, "start_vgmticks", jv_int(gates[ch].start));
            jv_set(row, "end_vgmticks",
                   jv_int(trace->source_end_vgmticks));
            jv_set(row, "start_source_event_id",
                   jv_int(gates[ch].start_id));
            jv_set(row, "end_source_event_id", jv_null());
            jv_push(bo.gates, row);
        }
    }
    if (finish_vgm(raw, size, &bo, trace->source_end_vgmticks,
                   loop_address,
                   loop.has_address ? loop.loop_start_samples : 0, 0,
                   &vgm, &vgm_size, err) != 0) {
        loop_info_free(&loop);
        goto fail;
    }
    loop_info_free(&loop);
    sha256_hex(raw, size, src_sha);
    sha256_hex(vgm, vgm_size, tgt_sha);
    alloc_arr = jv_array();
    {
        RouteEntry sorted[6];
        size_t n_sorted = routes.n, a, b;
        memcpy(sorted, routes.v, routes.n * sizeof *sorted);
        for (a = 0; a < n_sorted; a++)
            for (b = a + 1; b < n_sorted; b++)
                if (sorted[b].channel < sorted[a].channel) {
                    RouteEntry tmp = sorted[a];
                    sorted[a] = sorted[b];
                    sorted[b] = tmp;
                }
        for (a = 0; a < n_sorted; a++) {
            JVal *row = jv_object();
            jv_set(row, "source_channel", jv_int(sorted[a].channel));
            jv_set(row, "target_chip",
                   jv_string(sorted[a].is_scc ? "scc" : "psg"));
            jv_set(row, "target_channel", jv_int(sorted[a].dest));
            jv_push(alloc_arr, row);
            if (sorted[a].is_scc)
                scc_count++;
            else
                psg_count++;
        }
    }
    summary = jv_object();
    jv_set(summary, "source", jv_string("huc6280"));
    jv_set(summary, "target", jv_string("ordinary_scc_plus_psg"));
    jv_set(summary, "allocation", alloc_arr);
    jv_set(summary, "source_sha256", jv_string(src_sha));
    jv_set(summary, "target_sha256", jv_string(tgt_sha));
    jv_set(summary, "source_end_vgmticks",
           jv_int(trace->source_end_vgmticks));
    jv_set(summary, "target_clock_hz", jv_int(TARGET_CLOCK));
    jv_set(summary, "source_channels", jv_int((long long)routes.n));
    jv_set(summary, "scc_channels", jv_int(scc_count));
    jv_set(summary, "psg_channels", jv_int(psg_count));
    jv_set(summary, "stereo_fold",
           jv_string("arithmetic mean of native left/right linear "
                     "gain"));
    jv_set(summary, "gain_policy",
           jv_string("nearest SCC linear / AY approximate 3-dB fixed "
                     "volume; no per-wave normalization"));
    jv_set(summary, "psg_relative_gain", jv_double(PSG_RELATIVE_GAIN));
    jv_set(summary, "loop_validation",
           jv_string(loop_address >= 0
                         ? "two native traversals; ordered dependent "
                           "writes retained"
                         : "no declared loop"));
    {
        JVal *limits = jv_array();
        jv_push(limits, jv_string("static audible wave per source "
                                  "channel"));
        jv_push(limits, jv_string("PSG spill requires 50% square"));
        jv_push(limits, jv_string("phase/reset and target mixer gain "
                                  "are approximate"));
        jv_push(limits, jv_string("active noise, DDA, LFO, mixed "
                                  "chips and OPLL spill unsupported"));
        jv_set(summary, "limits", limits);
    }
    out->vgm = vgm;
    out->vgm_size = vgm_size;
    out->allocation = alloc_arr;
    out->controls = bo.controls;
    out->writes = bo.writes;
    out->gates = bo.gates;
    out->summary = summary;
    free(routes.v);
    return 0;
fail:
    jv_free(bo.controls);
    jv_free(bo.writes);
    jv_free(bo.gates);
    sb_free(&bo.body);
    free(routes.v);
    return -1;
}

/* ---------------------------------------------------------------- */
/* extended: catalog fit, pitches, allocation                        */
/* ---------------------------------------------------------------- */

static int fit_preset(const int wave[32], long *preset_out,
                      double *error_out, double *dc_out, ProjErr *err)
{
    double mean = 0, harmonics[16], norm = 0;
    int i, h, p, prof;
    long best_preset = -1;
    double best_error = 0;
    for (i = 0; i < 32; i++)
        mean += wave[i];
    mean /= 32.0;
    {
        NSum nacc;
        memset(&nacc, 0, sizeof nacc);
        for (h = 1; h <= 16; h++) {
            /* Python's sum() over complex values accumulates the
             * parts plainly (verified against the reference fits);
             * only the float sums use compensation. */
            double re = 0, im = 0;
            for (i = 0; i < 32; i++) {
                double angle = -2.0 * M_PI * h * i / 32.0;
                re += (wave[i] - mean) * cos(angle);
                im += (wave[i] - mean) * sin(angle);
            }
            harmonics[h - 1] = hypot(re, im);
            nsum_push(&nacc, harmonics[h - 1] * harmonics[h - 1]);
        }
        norm = sqrt(nsum_finish(&nacc));
    }
    for (h = 0; h < 16; h++)
        harmonics[h] = norm ? harmonics[h] / norm : 0;
    for (p = 0; p < HUC_N_PRESETS; p++) {
        double error;
        NSum outer;
        int sustained = 1;
        memset(&outer, 0, sizeof outer);
        for (prof = 0; prof < HUC_N_PROFILES; prof++)
            if (HUC_PRESET_SUSTAIN[p][prof] < 0.65)
                sustained = 0;
        if (!sustained)
            continue;
        for (prof = 0; prof < HUC_N_PROFILES; prof++) {
            NSum inner;
            memset(&inner, 0, sizeof inner);
            for (h = 0; h < 16; h++) {
                double d = harmonics[h]
                    - HUC_PRESET_HARMONICS[p][prof][h];
                nsum_push(&inner, d * d);
            }
            nsum_push(&outer, nsum_finish(&inner));
        }
        error = nsum_finish(&outer) / HUC_N_PROFILES;
        if (best_preset < 0 || error < best_error
            || (error == best_error && p + 1 < best_preset)) {
            best_error = error;
            best_preset = p + 1;
        }
    }
    if (best_preset < 0) {
        perr_set(err, "OPLL catalog has no sustained ROM preset");
        return -1;
    }
    *preset_out = best_preset;
    *error_out = best_error;
    *dc_out = mean - 16.0;
    return 0;
}

static void noise_pitch(long clock, int control, long *period_out,
                        double *source_out, double *target_out)
{
    double source = (double)clock / (64.0 * (32 - (control & 31)));
    long period = (long)py_round_d(TARGET_CLOCK / (16.0 * source));
    if (period < 1)
        period = 1;
    if (period > 31)
        period = 31;
    *period_out = period;
    *source_out = source;
    *target_out = TARGET_CLOCK / (16.0 * period);
}

static void opll_best(double hz, long *period_out, double *target_out,
                      double *cents_out)
{
    double best_err = -1, best_target = 0;
    long best_period = 0;
    int block;
    for (block = 0; block < 8; block++) {
        long fnum = (long)py_round_d(hz * 72.0 * 524288.0
                                     / (OPLL_CLOCK_HZ
                                        * (double)(1 << block)));
        double target, err;
        if (fnum < 1)
            fnum = 1;
        if (fnum > 511)
            fnum = 511;
        target = OPLL_CLOCK_HZ * (double)fnum * (double)(1 << block)
                 / (72.0 * 524288.0);
        err = fabs(log2(target / hz));
        if (best_err < 0 || err < best_err) {
            best_err = err;
            best_target = target;
            best_period = (block << 9) | fnum;
        }
    }
    *period_out = best_period;
    *target_out = best_target;
    *cents_out = fabs(1200.0 * log2(best_target / hz));
}

static void opll_gain_calc(const HucChanState *state, double mono,
                           long preset, double hz, long *att_out,
                           int *audible_out, double *gain_out)
{
    double mean = 0, rms = 0, desired;
    const double *harm_row = NULL;
    double base = 0, values[16];
    long att = 0;
    int i, prof, best_prof = 0;
    double best_diff = -1;
    for (i = 0; i < 32; i++)
        mean += state->waveform[i];
    mean /= 32.0;
    {
        NSum racc;
        memset(&racc, 0, sizeof racc);
        for (i = 0; i < 32; i++) {
            double d = (state->waveform[i] - mean) * 8.0;
            nsum_push(&racc, d * d);
        }
        rms = sqrt(nsum_finish(&racc) / 32.0);
    }
    desired = rms * HUC_SCC_RMS_PER_WAVE_UNIT * mono;
    for (prof = 0; prof < HUC_N_PROFILES; prof++) {
        double diff = fabs(log2(hz / HUC_PRESET_FREQ_HZ[preset - 1][prof]));
        if (best_diff < 0 || diff < best_diff) {
            best_diff = diff;
            best_prof = prof;
        }
    }
    harm_row = HUC_PRESET_HARMONICS[preset - 1][best_prof];
    (void)harm_row;
    base = HUC_PRESET_LATE_RMS[preset - 1][best_prof];
    for (i = 0; i < 16; i++)
        values[i] = base * pow(10.0, -i * 3.0 / 20.0);
    for (i = 0; i < 16; i++)
        if (i == 0 || fabs(values[i] - desired) < fabs(values[att] - desired))
            att = i;
    *att_out = att;
    *audible_out = desired >= values[15] / 2.0;
    *gain_out = *audible_out ? values[att] : 0;
}

static int compatible_pair(const HucTraceFull *trace, int a, int b)
{
    size_t i = 0, j = 0;
    /* collect active wave segments per channel in order */
    const HucSegmentFull **left =
        (const HucSegmentFull **)xmalloc(
            (trace->n_segments + 1) * sizeof *left);
    const HucSegmentFull **right =
        (const HucSegmentFull **)xmalloc(
            (trace->n_segments + 1) * sizeof *right);
    size_t nl = 0, nr = 0, k;
    int result = 1;
    for (k = 0; k < trace->n_segments; k++) {
        const HucSegmentFull *seg = &trace->segments[k];
        if (!huc_segment_active(seg))
            continue;
        if (huc_channel_mode(&seg->state, seg->channel) != 3)
            continue;
        if (seg->channel == a)
            left[nl++] = seg;
        else if (seg->channel == b)
            right[nr++] = seg;
    }
    while (i < nl && j < nr) {
        const HucSegmentFull *x = left[i], *y = right[j];
        long long lo = x->start_vgmticks > y->start_vgmticks
            ? x->start_vgmticks : y->start_vgmticks;
        long long hi = x->end_vgmticks < y->end_vgmticks
            ? x->end_vgmticks : y->end_vgmticks;
        if (lo < hi && !wave_eq(x->state.waveform, y->state.waveform)) {
            result = 0;
            break;
        }
        if (x->end_vgmticks <= y->end_vgmticks)
            i++;
        else
            j++;
    }
    free(left);
    free(right);
    return result;
}

/* Extended routes: keyed by (channel, mode) with mode 1=noise,
 * 3=wave; chip: 0=scc, 1=psg, 2=opll.  Insertion order mirrors
 * Python's merged dict: noise routes, SCC, PSG square, OPLL. */
typedef struct {
    int channel;
    int mode;                   /* 1 noise, 3 wave */
    int chip;                   /* 0 scc, 1 psg, 2 opll */
    int dest;
} XRoute;

typedef struct {
    XRoute *v;
    size_t n, cap;
} XRouteVec;

static void xroute_push(XRouteVec *rv, int channel, int mode, int chip,
                        int dest)
{
    if (rv->n == rv->cap)
        rv->v = (XRoute *)xgrow(rv->v, &rv->cap, sizeof *rv->v);
    rv->v[rv->n].channel = channel;
    rv->v[rv->n].mode = mode;
    rv->v[rv->n].chip = chip;
    rv->v[rv->n].dest = dest;
    rv->n++;
}

static int allocate_extended(const HucTraceFull *trace, ProjErr *err,
                             XRouteVec *out)
{
    ChanWaves cw[6];
    int noises[6], n_noises = 0;
    int is_noise[6] = {0, 0, 0, 0, 0, 0};
    int periods[6][64];
    int n_periods[6] = {0, 0, 0, 0, 0, 0};
    int channels[6], n_channels = 0;
    int prefer_analog[6] = {0, 0, 0, 0, 0, 0};
    int i, count;
    size_t s;
    memset(cw, 0, sizeof cw);
    memset(out, 0, sizeof *out);
    for (s = 0; s < trace->n_segments; s++) {
        const HucSegmentFull *seg = &trace->segments[s];
        const HucChanState *state = &seg->state;
        int mode, k, found = 0;
        if (!huc_segment_active(seg))
            continue;
        mode = huc_channel_mode(state, seg->channel);
        if (mode == 2 || (seg->lfo_control & 3)) {
            perr_set(err, "HuC6280 DDA/LFO is preserved in native "
                          "VGM; no MGSDRV projection is defined");
            return -1;
        }
        if (mode == 1) {
            if (!is_noise[seg->channel]) {
                is_noise[seg->channel] = 1;
                noises[n_noises++] = seg->channel;
            }
            continue;
        }
        if (!huc_waveform_complete(state)) {
            perr_set(err, "HuC6280 audible waveform RAM is not fully "
                          "observed");
            return -1;
        }
        cw[seg->channel].present = 1;
        for (k = 0; k < cw[seg->channel].n_waves; k++)
            if (wave_eq(cw[seg->channel].waves[k], state->waveform))
                found = 1;
        if (!found && cw[seg->channel].n_waves < 40) {
            memcpy(cw[seg->channel].waves[cw[seg->channel].n_waves],
                   state->waveform, sizeof state->waveform);
            cw[seg->channel].n_waves++;
        }
        found = 0;
        for (k = 0; k < n_periods[seg->channel]; k++)
            if (periods[seg->channel][k] == state->frequency)
                found = 1;
        if (!found && n_periods[seg->channel] < 64)
            periods[seg->channel][n_periods[seg->channel]++] =
                state->frequency;
    }
    for (s = 0; s < trace->n_states; s++) {
        const HucStateEvent *event = &trace->states[s];
        int channel = event->state.selected_channel;
        const HucChanState *state;
        if (event->write.register_ != 6 || channel >= 6)
            continue;
        state = &event->state.channels[channel];
        if ((state->control & 128) && !state->dda) {
            perr_set(err, "HuC6280 enabled waveform RAM writes "
                          "require a phase-aware target projection");
            return -1;
        }
    }
    for (i = 0; i < 6; i++)
        if (cw[i].present)
            channels[n_channels++] = i;
    /* sort noises ascending (insertion was segment order) */
    for (i = 0; i < n_noises; i++) {
        int j;
        for (j = i + 1; j < n_noises; j++)
            if (noises[j] < noises[i]) {
                int t = noises[i];
                noises[i] = noises[j];
                noises[j] = t;
            }
    }
    for (i = 0; i < n_channels; i++) {
        int ch = channels[i], k;
        for (k = 0; k < n_periods[ch]; k++) {
            double hz = (double)trace->clock_hz
                / (32.0 * (periods[ch][k] ? periods[ch][k] : 4096));
            long reg;
            double scc_hz, cents;
            opll_best(hz, &reg, &scc_hz, &cents);
            if (cents > 100.0) {
                long sreg = (long)py_round_d(2.0 * TARGET_CLOCK
                                             / (32.0 * hz)) - 1;
                double out_hz, scc_cents;
                if (sreg < 9)
                    sreg = 9;
                if (sreg > 4095)
                    sreg = 4095;
                out_hz = 2.0 * TARGET_CLOCK / (32.0 * (sreg + 1));
                scc_cents = fabs(1200.0 * log2(out_hz / hz));
                if (scc_cents < cents)
                    prefer_analog[ch] = 1;
            }
        }
    }
    for (count = (n_channels < 5 ? n_channels : 5); count >= 0;
         count--) {
        /* combinations sorted by (-prefer count, tuple) */
        int combos[64][6];
        int combo_pref[64];
        int n_combos = 0;
        int idx[6], j;
        for (j = 0; j < count; j++)
            idx[j] = j;
        for (;;) {
            int pref = 0;
            for (j = 0; j < count; j++) {
                combos[n_combos][j] = channels[idx[j]];
                if (prefer_analog[channels[idx[j]]])
                    pref++;
            }
            combo_pref[n_combos++] = pref;
            {
                int p = count - 1;
                while (p >= 0 && idx[p] == n_channels - count + p)
                    p--;
                if (p < 0)
                    break;
                idx[p]++;
                for (j = p + 1; j < count; j++)
                    idx[j] = idx[j - 1] + 1;
            }
            if (count == 0)
                break;
        }
        /* stable sort by (-pref, tuple lexicographic) */
        for (i = 0; i < n_combos; i++) {
            int a;
            for (a = i + 1; a < n_combos; a++) {
                int better = 0, k;
                if (combo_pref[a] > combo_pref[i])
                    better = 1;
                else if (combo_pref[a] == combo_pref[i]) {
                    for (k = 0; k < count; k++) {
                        if (combos[a][k] < combos[i][k]) {
                            better = 1;
                            break;
                        }
                        if (combos[a][k] > combos[i][k])
                            break;
                    }
                }
                if (better) {
                    int tmp[6], tp;
                    memcpy(tmp, combos[i], sizeof tmp);
                    memcpy(combos[i], combos[a], sizeof tmp);
                    memcpy(combos[a], tmp, sizeof tmp);
                    tp = combo_pref[i];
                    combo_pref[i] = combo_pref[a];
                    combo_pref[a] = tp;
                }
            }
        }
        for (i = 0; i < n_combos; i++) {
            int selected[6], n_selected = count;
            int ordered[6], n_ordered = 0;
            int spill[6], n_spill = 0;
            int square[6], n_square = 0;
            int fm[6], n_fm = 0;
            int limit, k;
            for (j = 0; j < count; j++)
                selected[j] = combos[i][j];
            if (count == 5) {
                int pa = -1, pb = -1, a, b;
                for (a = 0; a < n_selected && pa < 0; a++)
                    for (b = a + 1; b < n_selected; b++)
                        if (compatible_pair(trace, selected[a],
                                            selected[b])) {
                            pa = selected[a];
                            pb = selected[b];
                            break;
                        }
                if (pa < 0)
                    continue;
                for (j = 0; j < n_selected; j++)
                    if (selected[j] != pa && selected[j] != pb)
                        ordered[n_ordered++] = selected[j];
                ordered[n_ordered++] = pa;
                ordered[n_ordered++] = pb;
            } else {
                for (j = 0; j < n_selected; j++)
                    ordered[n_ordered++] = selected[j];
            }
            for (j = 0; j < n_channels; j++) {
                int ch = channels[j], in = 0;
                for (k = 0; k < n_selected; k++)
                    if (selected[k] == ch)
                        in = 1;
                if (!in)
                    spill[n_spill++] = ch;
            }
            /* square spill sorted by (not prefer_analog, ch) */
            {
                int cand[6], n_cand = 0;
                for (j = 0; j < n_spill; j++) {
                    int ch = spill[j], w, all = 1;
                    for (w = 0; w < cw[ch].n_waves; w++)
                        if (!square_wave(cw[ch].waves[w]))
                            all = 0;
                    if (all)
                        cand[n_cand++] = ch;
                }
                for (j = 0; j < n_cand; j++) {
                    int a;
                    for (a = j + 1; a < n_cand; a++) {
                        int ka = prefer_analog[cand[a]] ? 0 : 1;
                        int kj = prefer_analog[cand[j]] ? 0 : 1;
                        if (ka < kj || (ka == kj && cand[a] < cand[j])) {
                            int t = cand[j];
                            cand[j] = cand[a];
                            cand[a] = t;
                        }
                    }
                }
                limit = 3 - n_noises;
                if (limit < 0)
                    limit = n_cand + limit;
                if (limit < 0)
                    limit = 0;
                for (j = 0; j < n_cand && j < limit; j++)
                    square[n_square++] = cand[j];
            }
            for (j = 0; j < n_spill; j++) {
                int ch = spill[j], in = 0;
                for (k = 0; k < n_square; k++)
                    if (square[k] == ch)
                        in = 1;
                if (!in)
                    fm[n_fm++] = ch;
            }
            for (j = 0; j < n_noises; j++)
                xroute_push(out, noises[j], 1, 1, j);
            for (j = 0; j < n_ordered; j++)
                xroute_push(out, ordered[j], 3, 0, j);
            for (j = 0; j < n_square; j++)
                xroute_push(out, square[j], 3, 1, n_noises + j);
            for (j = 0; j < n_fm; j++)
                xroute_push(out, fm[j], 3, 2, j);
            return 0;
        }
    }
    perr_set(err, "HuC6280 target resources cannot be allocated");
    return -1;
}

/* ---------------------------------------------------------------- */
/* extended project_extended                                         */
/* ---------------------------------------------------------------- */

typedef struct {
    int has;
    int active;
    long period;
    long level;
    int has_wave;
    int wave[32];
    long preset;
    long attenuation;
    int target_active;
} XCache;

typedef struct {
    int open;
    long long start;
    long start_id;
} XGate;

typedef struct {
    long waveform_id;
    long preset;
    double error;
    double dc;
} FitRec;

static int project_extended(const uint8_t *raw, size_t size,
                            const HucTraceFull *trace, SrcCmdVec *cmds,
                            HucProjection *out, ProjErr *err)
{
    int table[32];
    XRouteVec routes;
    BodyOut bo;
    XCache cache[12];
    XGate starts[12];
    int start_order[12], n_start_order = 0;
    int loaded_has[4] = {0, 0, 0, 0};
    int loaded[4][32];
    long opll_periods[9];
    int opll_has[9] = {0};
    int enable = 0, mixer = 63;
    long long loop_address = -1;
    LoopInfo loop;
    char *diag_err = NULL;
    const HucStateEvent *current_event = NULL;
    long current_event_id = 0;
    int noise_loaded_has = 0;
    long noise_loaded = 0;
    long shared_restorations = 0;
    long long noise_since[6];
    int noise_since_has[6] = {0, 0, 0, 0, 0, 0};
    JVal *conflicts;
    JVal *open_conflict = NULL;
    FitRec fits[64];
    size_t n_fits = 0;
    size_t i;
    int r;
    uint8_t *vgm = NULL;
    size_t vgm_size = 0;
    JVal *summary, *alloc_arr;
    char src_sha[65], tgt_sha[65];
    int any_opll = 0;

    huc_volume_table(table);
    memset(cache, 0, sizeof cache);
    memset(starts, 0, sizeof starts);
    memset(opll_periods, 0, sizeof opll_periods);
    memset(&routes, 0, sizeof routes);
    memset(&loop, 0, sizeof loop);
    conflicts = jv_array();
    if (trace->n_issues) {
        StrBuf sb;
        sb_init(&sb);
        sb_puts(&sb, "HuC6280 source issues: ");
        for (i = 0; i < trace->n_issues; i++) {
            if (i)
                sb_puts(&sb, ", ");
            sb_puts(&sb, trace->issues[i]);
        }
        perr_set(err, sb.buf);
        sb_free(&sb);
        jv_free(conflicts);
        return -1;
    }
    for (i = 0; i < cmds->n; i++) {
        if (!command_allowed(cmds->v[i].command)) {
            perr_set(err, "HuC6280 hybrid route cannot silently omit "
                          "mixed/unsupported commands");
            jv_free(conflicts);
            return -1;
        }
    }
    for (i = 0; i < trace->n_segments; i++) {
        const HucSegmentFull *seg = &trace->segments[i];
        if (huc_segment_active(seg)
            && (huc_channel_mode(&seg->state, seg->channel) == 2
                || (seg->lfo_control & 3))) {
            perr_set(err, "HuC6280 DDA/LFO is preserved in native "
                          "VGM; no MGSDRV projection is defined");
            jv_free(conflicts);
            return -1;
        }
    }
    if (loop_info(raw, size, &loop, &diag_err) != 0) {
        free(diag_err);
        perr_set(err, "HuC6280 loop analysis failed");
        jv_free(conflicts);
        return -1;
    }
    if (loop.has_address) {
        NatEvent *evs = NULL;
        size_t n_evs = 0;
        char *ev_err = NULL;
        if (!loop.status || strcmp(loop.status, "valid") != 0) {
            perr_set(err, "HuC6280 source loop is not a valid command "
                          "boundary");
            loop_info_free(&loop);
            jv_free(conflicts);
            return -1;
        }
        if (natdiag_events(raw, size, &evs, &n_evs, &ev_err) != 0) {
            free(ev_err);
            perr_set(err, "HuC6280 loop analysis failed");
            loop_info_free(&loop);
            jv_free(conflicts);
            return -1;
        }
        if (validate_loop(raw, size, trace, evs, n_evs, &loop, err)
            != 0) {
            free(evs);
            loop_info_free(&loop);
            jv_free(conflicts);
            return -1;
        }
        free(evs);
    }
    if (allocate_extended(trace, err, &routes) != 0) {
        loop_info_free(&loop);
        jv_free(conflicts);
        free(routes.v);
        return -1;
    }
    for (i = 0; i < routes.n; i++)
        if (routes.v[i].chip == 2)
            any_opll = 1;
    body_init(&bo);
    body_emit3(&bo, 0xA0, 7, mixer, 0, 0, 0);
    for (r = 0; r < 3; r++)
        body_emit3(&bo, 0xA0, 8 + r, 0, 0, 0, 0);
    body_scc(&bo, 3, 0, 0, 0, 0, 0);
    for (i = 0; i < cmds->n; i++) {
        SrcCmd *command = &cmds->v[i];
        long long tick = command->ticks;
        if (loop.has_address
            && (long long)command->address == loop.loop_address)
            loop_address = 256 + (long long)bo.body.len;
        if (command->command == 0xB9) {
            const HucStateEvent *event =
                &trace->states[command->state_idx];
            /* route iteration order: sort route indices by
             * (mode matches and enabled, channel, mode) stable */
            int order[12];
            size_t n_routes = routes.n, a, b;
            current_event = event;
            current_event_id = (long)command->index;
            for (a = 0; a < n_routes; a++)
                order[a] = (int)a;
            for (a = 0; a < n_routes; a++)
                for (b = a + 1; b < n_routes; b++) {
                    const XRoute *ra = &routes.v[order[a]];
                    const XRoute *rb = &routes.v[order[b]];
                    const HucChanState *sa =
                        &event->state.channels[ra->channel];
                    const HucChanState *sb =
                        &event->state.channels[rb->channel];
                    int ka = (huc_channel_mode(sa, ra->channel)
                                  == ra->mode
                              && (sa->control & 128)) ? 1 : 0;
                    int kb = (huc_channel_mode(sb, rb->channel)
                                  == rb->mode
                              && (sb->control & 128)) ? 1 : 0;
                    int swap = 0;
                    if (kb < ka)
                        swap = 1;
                    else if (ka == kb) {
                        if (rb->channel < ra->channel)
                            swap = 1;
                        else if (rb->channel == ra->channel
                                 && rb->mode < ra->mode)
                            swap = 1;
                    }
                    if (swap) {
                        int t = order[a];
                        order[a] = order[b];
                        order[b] = t;
                    }
                }
            for (a = 0; a < n_routes; a++) {
                const XRoute *route = &routes.v[order[a]];
                int ch = route->channel, mode = route->mode;
                int ri = order[a];
                const HucChanState *state =
                    &event->state.channels[ch];
                int source_active, active;
                long level;
                int la2, ra2;
                double mono, gain_scc;
                long period = 0, preset = 0;
                double source_hz = 0, target_hz = 0, fit_error = 0;
                double dc = 0;
                long attenuation = 15;
                int target_active;
                double target_gain;
                XCache key, prev;
                int had_prev, affected, replay;
                source_active = chan_active(state,
                                            event->state.global_balance);
                active = source_active
                    && huc_channel_mode(state, ch) == mode;
                if (active && mode == 3
                    && !huc_waveform_complete(state))
                    continue;
                gain_calc(state, event->state.global_balance, 1, table,
                          &level, &la2, &ra2, &mono, &gain_scc);
                target_active = active;
                target_gain = gain_scc;
                if (active) {
                    if (mode == 1) {
                        double values[16];
                        int k;
                        noise_pitch(trace->clock_hz,
                                    state->noise_control, &period,
                                    &source_hz, &target_hz);
                        values[0] = 0.0;
                        for (k = 1; k < 16; k++)
                            values[k] = pow(10.0, (k - 15) * 3.0 / 20.0);
                        level = 0;
                        for (k = 0; k < 16; k++)
                            if (k == 0
                                || fabs(values[k]
                                        - mono * PSG_RELATIVE_GAIN)
                                       < fabs(values[level]
                                              - mono
                                                    * PSG_RELATIVE_GAIN))
                                level = k;
                        target_gain = values[level];
                    } else if (route->chip == 2) {
                        long att;
                        int audible;
                        double ogain;
                        source_hz = (double)trace->clock_hz
                            / (32.0 * (state->frequency
                                       ? state->frequency : 4096));
                        {
                            double thz, cents;
                            opll_best(source_hz, &period, &thz, &cents);
                            target_hz = thz;
                        }
                        if (fit_preset(state->waveform, &preset,
                                       &fit_error, &dc, err) != 0)
                            goto fail;
                        opll_gain_calc(state, mono, preset, source_hz,
                                       &att, &audible, &ogain);
                        attenuation = att;
                        target_active = audible;
                        target_gain = ogain;
                        {
                            size_t f;
                            int found = 0;
                            for (f = 0; f < n_fits; f++)
                                if (fits[f].waveform_id
                                    == state->waveform_id)
                                    found = 1;
                            if (!found && n_fits < 64) {
                                fits[n_fits].waveform_id =
                                    state->waveform_id;
                                fits[n_fits].preset = preset;
                                fits[n_fits].error = fit_error;
                                fits[n_fits].dc = dc;
                                n_fits++;
                            } else if (found) {
                                for (f = 0; f < n_fits; f++)
                                    if (fits[f].waveform_id
                                        == state->waveform_id) {
                                        fits[f].preset = preset;
                                        fits[f].error = fit_error;
                                        fits[f].dc = dc;
                                    }
                            }
                        }
                    } else {
                        double shz, thz;
                        period = pitch_calc(trace->clock_hz,
                                            state->frequency,
                                            route->chip == 0, &shz,
                                            &thz);
                        source_hz = shz;
                        target_hz = thz;
                        gain_calc(state, event->state.global_balance,
                                  route->chip == 0, table, &level,
                                  &la2, &ra2, &mono, &target_gain);
                    }
                }
                memset(&key, 0, sizeof key);
                key.has = 1;
                key.active = active;
                key.period = period;
                key.level = level;
                if (active && mode == 3) {
                    key.has_wave = 1;
                    memcpy(key.wave, state->waveform, sizeof key.wave);
                }
                key.preset = preset;
                key.attenuation = attenuation;
                key.target_active = target_active;
                prev = cache[ri];
                had_prev = prev.has;
                affected = event->write.register_ == 1
                    || (event->state.selected_channel == ch
                        && event->write.register_ >= 2
                        && event->write.register_ <= 7);
                replay = loop_address >= 0 && affected;
                if (had_prev && key.active == prev.active
                    && key.period == prev.period
                    && key.level == prev.level
                    && key.has_wave == prev.has_wave
                    && (!key.has_wave
                        || wave_eq(key.wave, prev.wave))
                    && key.preset == prev.preset
                    && key.attenuation == prev.attenuation
                    && key.target_active == prev.target_active
                    && !replay)
                    continue;
                cache[ri] = key;
                if (active && !starts[ri].open) {
                    starts[ri].open = 1;
                    starts[ri].start = tick;
                    starts[ri].start_id = (long)command->index;
                    start_order[n_start_order++] = ri;
                }
                if (!active && starts[ri].open) {
                    JVal *row = jv_object();
                    int gi;
                    starts[ri].open = 0;
                    for (gi = 0; gi < n_start_order; gi++)
                        if (start_order[gi] == ri) {
                            memmove(&start_order[gi],
                                    &start_order[gi + 1],
                                    (size_t)(n_start_order - gi - 1)
                                        * sizeof(int));
                            n_start_order--;
                            break;
                        }
                    jv_set(row, "source_channel", jv_int(ch));
                    jv_set(row, "source_mode",
                           jv_string(mode == 1 ? "noise" : "wave"));
                    jv_set(row, "start_vgmticks",
                           jv_int(starts[ri].start));
                    jv_set(row, "end_vgmticks", jv_int(tick));
                    jv_set(row, "start_source_event_id",
                           jv_int(starts[ri].start_id));
                    jv_set(row, "end_source_event_id",
                           jv_int((long long)command->index));
                    jv_push(bo.gates, row);
                }
                if (route->chip == 0) {
                    if (active) {
                        int slot = route->dest < 3 ? route->dest : 3;
                        int wave[32], k;
                        int reload = replay
                            && (event->write.register_ == 1
                                || event->write.register_ == 4
                                || event->write.register_ == 5
                                || event->write.register_ == 6);
                        for (k = 0; k < 32; k++)
                            wave[k] = (state->waveform[k] - 16) * 8;
                        if (!loaded_has[slot]
                            || !wave_eq(loaded[slot], wave) || reload) {
                            for (k = 0; k < 32; k++)
                                body_scc(&bo, 0, slot * 32 + k, wave[k],
                                         tick, (long)command->index,
                                         1);
                            memcpy(loaded[slot], wave, sizeof wave);
                            loaded_has[slot] = 1;
                        }
                        if (replay || !had_prev
                            || prev.active != key.active
                            || prev.period != key.period) {
                            body_scc(&bo, 1, route->dest * 2,
                                     period & 255, tick,
                                     (long)command->index, 1);
                            body_scc(&bo, 1, route->dest * 2 + 1,
                                     period >> 8, tick,
                                     (long)command->index, 1);
                        }
                    }
                    body_scc(&bo, 2, route->dest, active ? level : 0,
                             tick, (long)command->index, 1);
                    if (active)
                        enable |= (1 << route->dest);
                    else
                        enable &= ~(1 << route->dest);
                    body_scc(&bo, 3, 0, enable, tick,
                             (long)command->index, 1);
                } else if (route->chip == 1) {
                    if (active) {
                        if (mode == 1) {
                            body_emit3(&bo, 0xA0, 6, period, tick,
                                       (long)command->index, 1);
                            noise_loaded = period;
                            noise_loaded_has = 1;
                        } else {
                            body_emit3(&bo, 0xA0, route->dest * 2,
                                       period & 255, tick,
                                       (long)command->index, 1);
                            body_emit3(&bo, 0xA0, route->dest * 2 + 1,
                                       period >> 8, tick,
                                       (long)command->index, 1);
                        }
                    }
                    body_emit3(&bo, 0xA0, 8 + route->dest,
                               active ? level : 0, tick,
                               (long)command->index, 1);
                    {
                        int tone = 1 << route->dest;
                        int noise_bit = 1 << (route->dest + 3);
                        mixer |= tone | noise_bit;
                        if (active)
                            mixer &= ~(mode == 1 ? noise_bit : tone);
                    }
                    body_emit3(&bo, 0xA0, 7, mixer, tick,
                               (long)command->index, 1);
                } else {
                    long release_period;
                    int high;
                    if (active) {
                        body_emit3(&bo, 0x51, 0x30 + route->dest,
                                   (preset << 4) | attenuation, tick,
                                   (long)command->index, 1);
                        body_emit3(&bo, 0x51, 0x10 + route->dest,
                                   period & 255, tick,
                                   (long)command->index, 1);
                        opll_periods[route->dest] = period;
                        opll_has[route->dest] = 1;
                    }
                    release_period = opll_has[route->dest]
                        ? opll_periods[route->dest] : 0;
                    high = (int)(((release_period >> 8) & 15) | 0x20
                                 | (target_active ? 0x10 : 0));
                    body_emit3(&bo, 0x51, 0x20 + route->dest, high,
                               tick, (long)command->index, 1);
                }
                {
                    JVal *row = jv_object();
                    jv_set(row, "source_event_id",
                           jv_int((long long)command->index));
                    jv_set(row, "vgmticks", jv_int(tick));
                    jv_set(row, "source_channel", jv_int(ch));
                    jv_set(row, "source_mode",
                           jv_string(mode == 1 ? "noise" : "wave"));
                    jv_set(row, "target_chip",
                           jv_string(route->chip == 0 ? "scc"
                                       : route->chip == 1 ? "psg"
                                                          : "opll"));
                    jv_set(row, "target_channel", jv_int(route->dest));
                    jv_set(row, "source_period",
                           jv_int(state->frequency));
                    jv_set(row, "target_period", jv_int(period));
                    if (active) {
                        jv_set(row, "source_hz", jv_double(source_hz));
                        jv_set(row, "target_hz", jv_double(target_hz));
                        jv_set(row, "pitch_error_cents",
                               jv_double(1200.0
                                         * log2(target_hz / source_hz)));
                    } else {
                        jv_set(row, "source_hz", jv_int(0));
                        jv_set(row, "target_hz", jv_int(0));
                        jv_set(row, "pitch_error_cents", jv_int(0));
                    }
                    jv_set(row, "attenuation_left", jv_int(la2));
                    jv_set(row, "attenuation_right", jv_int(ra2));
                    jv_set(row, "mono_gain", jv_double(mono));
                    jv_set(row, "target_volume",
                           jv_int(route->chip == 2
                                      ? 15 - attenuation
                                      : (active ? level : 0)));
                    jv_set(row, "target_gain",
                           target_active ? jv_double(target_gain)
                                         : jv_int(0));
                    jv_set(row, "enabled", jv_bool(active));
                    jv_set(row, "waveform_id",
                           state->waveform_id >= 0
                               ? jv_int(state->waveform_id)
                               : jv_null());
                    jv_set(row, "quiet_rounded_to_zero",
                           jv_bool(active
                                   && (route->chip == 2
                                           ? !target_active
                                           : level == 0)));
                    jv_set(row, "opll_preset", jv_int(preset));
                    if (route->chip == 2 && active)
                        jv_set(row, "harmonic_error",
                               jv_double(fit_error));
                    else
                        jv_set(row, "harmonic_error", jv_int(0));
                    jv_push(bo.controls, row);
                }
            }
        } else if (command->wait) {
            if (current_event) {
                long demands[6];
                int has_demand[6] = {0, 0, 0, 0, 0, 0};
                int n_demands = 0, ch2;
                for (ch2 = 4; ch2 < 6; ch2++) {
                    const HucChanState *state =
                        &current_event->state.channels[ch2];
                    int att[2];
                    if (huc_channel_mode(state, ch2) != 1)
                        continue;
                    huc_attenuation_levels(
                        state->control, state->balance,
                        current_event->state.global_balance, att);
                    if (att[0] >= 31 && att[1] >= 31)
                        continue;
                    noise_pitch(trace->clock_hz, state->noise_control,
                                &demands[ch2], &(double){0},
                                &(double){0});
                    has_demand[ch2] = 1;
                    n_demands++;
                }
                for (ch2 = 0; ch2 < 6; ch2++)
                    if (has_demand[ch2] && !noise_since_has[ch2]) {
                        noise_since[ch2] = tick;
                        noise_since_has[ch2] = 1;
                    }
                for (ch2 = 0; ch2 < 6; ch2++)
                    if (noise_since_has[ch2] && !has_demand[ch2])
                        noise_since_has[ch2] = 0;
                if (n_demands) {
                    int owner = -1, distinct = 0;
                    long chosen = 0;
                    for (ch2 = 0; ch2 < 6; ch2++) {
                        int k2;
                        if (!has_demand[ch2])
                            continue;
                        if (owner < 0
                            || noise_since[ch2] < noise_since[owner]
                            || (noise_since[ch2] == noise_since[owner]
                                && ch2 < owner))
                            owner = ch2;
                        for (k2 = 0; k2 < 6; k2++)
                            if (has_demand[k2]
                                && demands[k2] != demands[ch2])
                                distinct = 1;
                    }
                    chosen = demands[owner];
                    if (distinct) {
                        if (!open_conflict) {
                            JVal *demanded = jv_object();
                            open_conflict = jv_object();
                            jv_set(open_conflict, "start_vgmticks",
                                   jv_int(tick));
                            jv_set(open_conflict, "end_vgmticks",
                                   jv_null());
                            jv_set(open_conflict, "owner_channel",
                                   jv_int(owner));
                            for (ch2 = 0; ch2 < 6; ch2++)
                                if (has_demand[ch2]) {
                                    char kb[16];
                                    snprintf(kb, sizeof kb, "%d", ch2);
                                    jv_set(demanded, kb,
                                           jv_int(demands[ch2]));
                                }
                            jv_set(open_conflict, "demanded_periods",
                                   demanded);
                            jv_set(open_conflict, "chosen_period",
                                   jv_int(chosen));
                            jv_push(conflicts, open_conflict);
                        }
                    } else if (open_conflict) {
                        jv_set(open_conflict, "end_vgmticks",
                               jv_int(tick));
                        open_conflict = NULL;
                    }
                    if (!noise_loaded_has || noise_loaded != chosen) {
                        if (noise_loaded_has)
                            shared_restorations++;
                        noise_loaded = chosen;
                        noise_loaded_has = 1;
                        body_emit3(&bo, 0xA0, 6, chosen, tick,
                                   current_event_id, 1);
                    }
                } else if (open_conflict) {
                    jv_set(open_conflict, "end_vgmticks", jv_int(tick));
                    open_conflict = NULL;
                }
                for (r = 0; r < (int)routes.n; r++) {
                    const XRoute *route = &routes.v[r];
                    const HucChanState *state =
                        &current_event->state.channels[route->channel];
                    int att[2];
                    int wave[32], k, slot;
                    if (route->chip != 0)
                        continue;
                    if (huc_channel_mode(state, route->channel)
                        != route->mode)
                        continue;
                    if (!(state->control & 128))
                        continue;
                    huc_attenuation_levels(
                        state->control, state->balance,
                        current_event->state.global_balance, att);
                    if (att[0] == 31 && att[1] == 31)
                        continue;
                    for (k = 0; k < 32; k++)
                        wave[k] = (state->waveform[k] - 16) * 8;
                    slot = route->dest < 3 ? route->dest : 3;
                    if (!loaded_has[slot]
                        || !wave_eq(loaded[slot], wave)) {
                        for (k = 0; k < 32; k++)
                            body_scc(&bo, 0, slot * 32 + k, wave[k],
                                     tick, current_event_id, 1);
                        memcpy(loaded[slot], wave, sizeof wave);
                        loaded_has[slot] = 1;
                        shared_restorations++;
                    }
                }
            }
            body_wait(&bo, command->wait);
        } else if (command->command == 0x66) {
            sb_putc(&bo.body, 0x66);
        }
    }
    if (open_conflict)
        jv_set(open_conflict, "end_vgmticks",
               jv_int(trace->source_end_vgmticks));
    {
        int gi;
        for (gi = 0; gi < n_start_order; gi++) {
            JVal *row = jv_object();
            int ri = start_order[gi];
            jv_set(row, "source_channel",
                   jv_int(routes.v[ri].channel));
            jv_set(row, "source_mode",
                   jv_string(routes.v[ri].mode == 1 ? "noise" : "wave"));
            jv_set(row, "start_vgmticks", jv_int(starts[ri].start));
            jv_set(row, "end_vgmticks",
                   jv_int(trace->source_end_vgmticks));
            jv_set(row, "start_source_event_id",
                   jv_int(starts[ri].start_id));
            jv_set(row, "end_source_event_id", jv_null());
            jv_push(bo.gates, row);
        }
    }
    if (finish_vgm(raw, size, &bo, trace->source_end_vgmticks,
                   loop_address,
                   loop.has_address ? loop.loop_start_samples : 0,
                   any_opll, &vgm, &vgm_size, err) != 0)
        goto fail;
    loop_info_free(&loop);
    sha256_hex(raw, size, src_sha);
    sha256_hex(vgm, vgm_size, tgt_sha);
    alloc_arr = jv_array();
    {
        XRoute sorted[12];
        size_t n_sorted = routes.n, a, b;
        int scc_count = 0, psg_count = 0, opll_count = 0;
        int distinct_channels[6] = {0, 0, 0, 0, 0, 0};
        int n_distinct = 0;
        memcpy(sorted, routes.v, routes.n * sizeof *sorted);
        for (a = 0; a < n_sorted; a++)
            for (b = a + 1; b < n_sorted; b++) {
                int swap = 0;
                if (sorted[b].channel < sorted[a].channel)
                    swap = 1;
                else if (sorted[b].channel == sorted[a].channel
                         && sorted[b].mode < sorted[a].mode)
                    swap = 1;
                if (swap) {
                    XRoute t = sorted[a];
                    sorted[a] = sorted[b];
                    sorted[b] = t;
                }
            }
        for (a = 0; a < n_sorted; a++) {
            JVal *row = jv_object();
            jv_set(row, "source_channel", jv_int(sorted[a].channel));
            jv_set(row, "source_mode",
                   jv_string(sorted[a].mode == 1 ? "noise" : "wave"));
            jv_set(row, "source_device", jv_string("huc6280:0"));
            jv_set(row, "target_chip",
                   jv_string(sorted[a].chip == 0 ? "scc"
                               : sorted[a].chip == 1 ? "psg" : "opll"));
            jv_set(row, "target_channel", jv_int(sorted[a].dest));
            jv_push(alloc_arr, row);
            if (sorted[a].chip == 0)
                scc_count++;
            else if (sorted[a].chip == 1)
                psg_count++;
            else
                opll_count++;
            if (!distinct_channels[sorted[a].channel]) {
                distinct_channels[sorted[a].channel] = 1;
                n_distinct++;
            }
        }
        summary = jv_object();
        jv_set(summary, "source", jv_string("huc6280"));
        jv_set(summary, "target",
               jv_string("ordinary_scc_psg_opll"));
        jv_set(summary, "allocation", alloc_arr);
        jv_set(summary, "source_sha256", jv_string(src_sha));
        jv_set(summary, "target_sha256", jv_string(tgt_sha));
        jv_set(summary, "source_end_vgmticks",
               jv_int(trace->source_end_vgmticks));
        jv_set(summary, "target_clock_hz", jv_int(TARGET_CLOCK));
        jv_set(summary, "source_channels", jv_int(n_distinct));
        jv_set(summary, "scc_channels", jv_int(scc_count));
        jv_set(summary, "psg_channels", jv_int(psg_count));
        jv_set(summary, "opll_channels", jv_int(opll_count));
        {
            JVal *fits_arr = jv_array();
            size_t f;
            for (f = 0; f < n_fits; f++) {
                JVal *row = jv_object();
                jv_set(row, "waveform_id", jv_int(fits[f].waveform_id));
                jv_set(row, "preset", jv_int(fits[f].preset));
                jv_set(row, "harmonic_error",
                       jv_double(fits[f].error));
                jv_set(row, "removed_dc_u5", jv_double(fits[f].dc));
                jv_push(fits_arr, row);
            }
            jv_set(summary, "waveform_fits", fits_arr);
        }
        jv_set(summary, "noise_rate_policy",
               jv_string("nearest AY shift rate; shared generator; "
                         "first audible channel owns the rate during "
                         "a conflict and the other channel sounds at "
                         "that rate; conflict windows are recorded; "
                         "spectrum differs"));
        jv_set(summary, "noise_rate_conflicts", conflicts);
        jv_set(summary, "shared_resource_restorations",
               jv_int(shared_restorations));
        jv_set(summary, "gain_policy",
               jv_string("SCC/PSG fixed gain; OPLL nearest 3dB "
                         "attenuation using pinned reference RMS"));
        jv_set(summary, "loop_validation",
               jv_string(loop_address >= 0
                             ? "source and target repeated traversal"
                             : "no declared loop"));
        {
            JVal *limits = jv_array();
            jv_push(limits, jv_string("OPLL is a harmonic-amplitude "
                                      "approximation, not "
                                      "waveform/phase equivalence"));
            jv_push(limits, jv_string("noise sequence and stereo fold "
                                      "differ"));
            jv_push(limits, jv_string("DDA/LFO remain native VGM "
                                      "only"));
            jv_push(limits, jv_string("enabled waveform writes and "
                                      "mixed-chip MGS lowering remain "
                                      "unsupported"));
            jv_set(summary, "limits", limits);
        }
    }
    out->vgm = vgm;
    out->vgm_size = vgm_size;
    out->allocation = alloc_arr;
    out->controls = bo.controls;
    out->writes = bo.writes;
    out->gates = bo.gates;
    out->summary = summary;
    free(routes.v);
    return 0;
fail:
    loop_info_free(&loop);
    jv_free(conflicts);
    jv_free(bo.controls);
    jv_free(bo.writes);
    jv_free(bo.gates);
    sb_free(&bo.body);
    free(routes.v);
    return -1;
}

/* ---------------------------------------------------------------- */
/* project() / dump / prepare                                        */
/* ---------------------------------------------------------------- */

void huc_projection_free(HucProjection *proj)
{
    if (!proj)
        return;
    free(proj->vgm);
    jv_free(proj->controls);
    jv_free(proj->writes);
    jv_free(proj->gates);
    jv_free(proj->summary);     /* owns the allocation array */
    memset(proj, 0, sizeof *proj);
}

int huc_project(const uint8_t *raw, size_t size,
                const HucTraceFull *trace, HucProjection *out,
                char **err_type, char **err_msg)
{
    SrcCmdVec cmds;
    char *cmd_err = NULL;
    ProjErr err;
    int rc;
    memset(out, 0, sizeof *out);
    memset(&err, 0, sizeof err);
    if (err_type)
        *err_type = NULL;
    if (err_msg)
        *err_msg = NULL;
    if (build_src_cmds(raw, size, trace, &cmds, &cmd_err) != 0) {
        if (err_type)
            *err_type = xstrdup("ValueError");
        if (err_msg)
            *err_msg = cmd_err;
        else
            free(cmd_err);
        return -1;
    }
    rc = project_static(raw, size, trace, &cmds, out, &err);
    if (rc != 0) {
        perr_free(&err);
        memset(&err, 0, sizeof err);
        rc = project_extended(raw, size, trace, &cmds, out, &err);
    }
    free(cmds.v);
    if (rc != 0) {
        if (err_type)
            *err_type = err.type;
        else
            free(err.type);
        if (err_msg)
            *err_msg = err.msg;
        else
            free(err.msg);
        return -1;
    }
    perr_free(&err);
    return 0;
}

/* Projection.dump: fields are the base list plus any extra row
 * keys in first-seen order; values render the way Python's csv
 * module writes them (None -> empty, bool -> True/False, float ->
 * repr). */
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
    snprintf(fname, sizeof fname, "%s.huc6280.%s.csv", stem, name);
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

int huc_projection_dump(const HucProjection *proj, const char *outdir,
                        const char *stem)
{
    static const char *const alloc_base[] = {
        "source_channel", "target_chip", "target_channel"
    };
    static const char *const controls_base[] = {
        "source_event_id", "vgmticks", "source_channel", "target_chip",
        "target_channel", "source_period", "target_period", "source_hz",
        "target_hz", "pitch_error_cents", "attenuation_left",
        "attenuation_right", "mono_gain", "target_volume", "target_gain",
        "enabled", "waveform_id", "quiet_rounded_to_zero"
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
                  controls_base, 18) != 0)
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
    return xstrdup(path);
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

int huc_prepare(const char *source_path, const uint8_t *raw,
                size_t size, const char *outdir, const char *stem,
                HucPrepare *out)
{
    HucTraceFull trace;
    char *analyze_err = NULL;
    char *target_dir, *target_name, *target_path, *report_name;
    char *report_path, *resolved_source, *resolved_root;
    JVal *report;
    ProjErr err;
    int blocked = 0;

    memset(out, 0, sizeof *out);
    memset(&err, 0, sizeof err);
    out->has_huc = 0;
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
            if (events[i].command == 0xB9)
                out->has_huc = 1;
        free(events);
    }
    if (!out->has_huc)
        return 0;
    if (huc_analyze(raw, size, &trace, &analyze_err) != 0) {
        free(analyze_err);
        return -1;
    }
    huc_trace_dump(&trace, outdir, stem);
    target_dir = path_join2(outdir, "_huc6280_target");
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
        sb_printf(&sb, "%s.huc6280.projection.json", stem);
        report_name = sb_steal(&sb);
    }
    report_path = path_join2(outdir, report_name);
    resolved_source = resolved_path(source_path);
    resolved_root = resolved_path(outdir);
    report = jv_object();
    jv_set(report, "status", jv_string("projecting"));
    jv_set(report, "source", jv_string("huc6280"));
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
            sb_printf(&sb, "HuC6280 target path escapes the output "
                           "directory: %s", target_path);
            perr_set(&err, sb.buf);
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
            || strcmp(resolved_source, resolved_path(target_path)) == 0;
        if (unowned) {
            StrBuf sb;
            if (previous_sha)
                jv_set(report, "target_sha256",
                       jv_string(previous_sha));
            sb_init(&sb);
            sb_printf(&sb, "Refusing to overwrite unowned HuC6280 "
                           "target: %s", target_path);
            perr_set(&err, sb.buf);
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
            snprintf(fname, sizeof fname, "%s.huc6280.%s.csv", stem,
                     names[k]);
            csvw_join(path, sizeof path, outdir, fname);
            remove(path);
        }
        {
            HucProjection proj;
            char *etype = NULL, *emsg = NULL;
            if (huc_project(raw, size, &trace, &proj, &etype, &emsg)
                != 0) {
                if (etype && strcmp(etype, "ProjectionError") == 0)
                    perr_set(&err, emsg ? emsg : "");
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
                huc_projection_dump(&proj, outdir, stem);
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
                huc_projection_free(&proj);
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
    huc_trace_free(&trace);
    free(target_dir);
    free(target_name);
    free(target_path);
    free(report_name);
    free(report_path);
    free(resolved_source);
    free(resolved_root);
    return blocked ? 1 : 0;
}

void huc_prepare_free(HucPrepare *prep)
{
    if (!prep)
        return;
    free(prep->err_type);
    free(prep->err_msg);
    free(prep->vgm);
    jv_free(prep->report);
    memset(prep, 0, sizeof *prep);
}
