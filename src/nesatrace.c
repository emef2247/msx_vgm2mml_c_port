/*
 * nesatrace.c - Port of py/nesapu.py for the NES APU
 * pre-projection (milestone 12): the frame-sequencer Runtime,
 * analyze() and Trace.dump.  The runtime mirrors nativewave.c's
 * NES section (kept behavior-identical by the per-route
 * equivalence harnesses); this copy additionally retains the
 * write addresses, the issue list and the DPCM slice cells the
 * projection and its evidence files need.
 */
#include "nesatrace.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "csvw.h"
#include "jsonw.h"
#include "natdiag.h"
#include "native_internal.h"
#include "oseg.h"
#include "util.h"

static const int LENGTH_TABLE[32] = {
    10, 254, 20, 2, 40, 4, 80, 6, 160, 8, 60, 10, 14, 12, 26, 14,
    12, 16, 24, 18, 48, 20, 96, 22, 192, 24, 72, 26, 16, 28, 32, 30
};
const int nesapu_noise_periods[16] = {
    4, 8, 16, 32, 64, 96, 128, 160, 202, 254, 380, 508, 762, 1016,
    2034, 4068
};
static const int DMC_RATE_PERIODS[16] = {
    428, 380, 340, 320, 286, 254, 226, 214, 190, 160, 142, 128, 106,
    84, 72, 54
};
#define SLICE_SAMPLES 735
/* (offset, quarter, half) per frame step, modes 0 and 1 */
static const int FRAME_STEPS[2][5][3] = {
    {{7457, 1, 0}, {14913, 1, 1}, {22371, 1, 0}, {29828, 1, 1},
     {0, 0, 0}},
    {{7457, 1, 0}, {14913, 1, 1}, {22371, 1, 0}, {29828, 0, 0},
     {37281, 1, 1}}
};
static const int FRAME_LEN[2] = {29828, 37281};
static const int FRAME_NSTEPS[2] = {4, 5};
static const int MOD_TABLE_STEPS[8] = {0, 1, 2, 4, 0, -4, -2, -1};
static const int MOD_TABLE_NONE[8] = {0, 0, 0, 0, 1, 0, 0, 0};
static const double FDS_MASTER_VOLUMES[4] = {1.0, 2.0 / 3, 2.0 / 4,
                                             2.0 / 5};

/* ---------------------------------------------------------------- */
/* Runtime (py/nesapu.py Runtime)                                    */
/* ---------------------------------------------------------------- */

typedef struct {
    int divider, decay, start;
} NesEnv;

static void env_clock(NesEnv *e, int param, int loop)
{
    if (e->start) {
        e->start = 0;
        e->decay = 15;
        e->divider = param;
    } else if (e->divider > 0) {
        e->divider -= 1;
    } else {
        e->divider = param;
        if (e->decay > 0)
            e->decay -= 1;
        else if (loop)
            e->decay = 15;
    }
}

typedef struct {
    int control, sweep, period, length;
    NesEnv envelope;
    int sweep_divider, sweep_reload;
} NesPulse;

static int pulse_sweep_target(const NesPulse *p)
{
    int shift = p->sweep & 7;
    int change;
    if (!shift)
        return p->period;
    change = p->period >> shift;
    if (p->sweep & 8)
        return p->period - change;
    return p->period + change;
}

static int pulse_sweep_muted(const NesPulse *p)
{
    return p->period < 8 || pulse_sweep_target(p) > 0x7FF;
}

static void pulse_clock_sweep(NesPulse *p, int ones_complement)
{
    if (p->sweep_reload) {
        p->sweep_divider = (p->sweep >> 4) & 7;
        p->sweep_reload = 0;
    } else if (p->sweep_divider > 0) {
        p->sweep_divider -= 1;
    } else {
        p->sweep_divider = (p->sweep >> 4) & 7;
        if ((p->sweep & 128) && (p->sweep & 7) &&
            !pulse_sweep_muted(p)) {
            int target = pulse_sweep_target(p);
            if ((p->sweep & 8) && ones_complement)
                target -= 1;
            p->period = target;
        }
    }
}

static int pulse_volume(const NesPulse *p)
{
    if (p->control & 16)
        return p->control & 15;
    return p->envelope.decay;
}

typedef struct {
    int vol_control, mod_control, vol_gain, mod_gain;
    double vol_next, mod_next;
    int freq, freq_high, mod_freq, mod_high;
    int mod_counter, mod_acc;
    double mod_base, carry_next;
    int mod_table[32];
    int wave[64];
    int master_volume, wave_write_enable, env_master, seen;
} NesFds;

typedef struct {
    long clock_hz;
    NesPulse pulses[2];
    int tri_period, tri_control, tri_length, tri_linear;
    int tri_reload_value, tri_reload;
    int noise_control, noise_mode_period, noise_length;
    NesEnv noise_envelope;
    int status;
    int dmc_control, dmc_level, dmc_address, dmc_length;
    long dmc_bytes_remaining;
    int frame_mode;
    double frame_start;
    int frame_step;
    NesapuDpcmEvent *dpcm_events;
    size_t n_dpcm, cap_dpcm;
    NesFds fds;
    int (*fds_waves)[64];
    size_t n_fds_waves, cap_fds_waves;
} NesRuntime;

static void runtime_init(NesRuntime *r, long clock_hz)
{
    memset(r, 0, sizeof *r);
    r->clock_hz = clock_hz;
    r->fds.vol_control = 0x80;
    r->fds.mod_control = 0x80;
    r->fds.vol_next = INFINITY;
    r->fds.mod_next = INFINITY;
    r->fds.carry_next = INFINITY;
}

static void runtime_free(NesRuntime *r)
{
    free(r->dpcm_events);
    free(r->fds_waves);
}

static double fds_pitch_ratio(int counter, int gain)
{
    int temp = counter * gain;
    if ((temp & 0x0F) && !(temp & 0x800))
        temp += 0x20;
    temp += 0x400;
    temp = (temp >> 4) & 0xFF;
    return temp / 64.0;
}

static int fds_wave_id(NesRuntime *r)
{
    size_t i;
    for (i = 0; i < r->n_fds_waves; i++)
        if (memcmp(r->fds_waves[i], r->fds.wave,
                   sizeof r->fds.wave) == 0)
            return (int)i;
    if (r->n_fds_waves == r->cap_fds_waves)
        r->fds_waves = (int (*)[64])xgrow(r->fds_waves,
                                          &r->cap_fds_waves,
                                          sizeof *r->fds_waves);
    memcpy(r->fds_waves[r->n_fds_waves], r->fds.wave,
           sizeof r->fds.wave);
    return (int)r->n_fds_waves++;
}

static int fds_env_period(const NesRuntime *r, int control)
{
    const NesFds *fds = &r->fds;
    int period;
    if ((control & 0x80) || fds->env_master == 0 ||
        (fds->freq_high & 0x40))
        return -1;
    period = 8 * ((control & 0x3F) + 1) * (fds->env_master + 1);
    if (fds->freq_high & 0x80) {
        period /= 4;
        if (period < 1)
            period = 1;
    }
    return period;
}

static void fds_schedule_env(NesRuntime *r, int which, double from_cycle)
{
    NesFds *fds = &r->fds;
    int control = which == 0 ? fds->vol_control : fds->mod_control;
    int period = fds_env_period(r, control);
    if (which == 0)
        fds->vol_next = period < 0 ? INFINITY : from_cycle + period;
    else
        fds->mod_next = period < 0 ? INFINITY : from_cycle + period;
}

static void fds_schedule_carry(NesRuntime *r, double from_cycle)
{
    NesFds *fds = &r->fds;
    long ticks;
    if (!fds->mod_freq || (fds->mod_high & 0x80) ||
        (fds->freq_high & 0x80)) {
        fds->carry_next = INFINITY;
        return;
    }
    if (fds->mod_high & 0x40) {
        ticks = 1;
    } else {
        long rem = 4096 - (fds->mod_acc % 4096);
        ticks = (rem + fds->mod_freq - 1) / fds->mod_freq;
    }
    fds->mod_base = from_cycle;
    fds->carry_next = from_cycle + (double)(ticks * 16);
}

static void fds_tick_env(NesRuntime *r, int which)
{
    NesFds *fds = &r->fds;
    int control = which == 0 ? fds->vol_control : fds->mod_control;
    int gain = which == 0 ? fds->vol_gain : fds->mod_gain;
    int period;
    if (control & 0x40) {
        if (gain < 32)
            gain += 1;
    } else {
        if (gain > 0)
            gain -= 1;
    }
    if (which == 0)
        fds->vol_gain = gain;
    else
        fds->mod_gain = gain;
    period = fds_env_period(r, control);
    if (which == 0)
        fds->vol_next = period < 0 ? INFINITY : fds->vol_next + period;
    else
        fds->mod_next = period < 0 ? INFINITY : fds->mod_next + period;
}

static void fds_carry(NesRuntime *r)
{
    NesFds *fds = &r->fds;
    long ticks = py_round((fds->carry_next - fds->mod_base) / 16);
    int entry, step;
    fds->mod_acc = (int)((fds->mod_acc + fds->mod_freq * ticks) &
                         0x3FFFF);
    entry = fds->mod_table[(fds->mod_acc >> 13) & 31];
    step = MOD_TABLE_STEPS[entry];
    if (MOD_TABLE_NONE[entry]) {
        fds->mod_counter = 0;
    } else {
        int v = fds->mod_counter + step + 64;
        v = ((v % 128) + 128) % 128;
        fds->mod_counter = v - 64;
    }
    fds_schedule_carry(r, fds->carry_next);
}

static double fds_next_at(const NesRuntime *r)
{
    double m;
    if (!r->fds.seen)
        return INFINITY;
    m = r->fds.vol_next;
    if (r->fds.mod_next < m)
        m = r->fds.mod_next;
    if (r->fds.carry_next < m)
        m = r->fds.carry_next;
    return m;
}

static void fds_process(NesRuntime *r, double at_cycle)
{
    if (r->fds.vol_next <= at_cycle)
        fds_tick_env(r, 0);
    if (r->fds.mod_next <= at_cycle)
        fds_tick_env(r, 1);
    if (r->fds.carry_next <= at_cycle)
        fds_carry(r);
}

static void clock_quarter(NesRuntime *r)
{
    int i;
    for (i = 0; i < 2; i++)
        env_clock(&r->pulses[i].envelope, r->pulses[i].control & 15,
                  (r->pulses[i].control & 32) != 0);
    env_clock(&r->noise_envelope, r->noise_control & 15,
              (r->noise_control & 32) != 0);
    if (r->tri_reload)
        r->tri_linear = r->tri_reload_value;
    else if (r->tri_linear > 0)
        r->tri_linear -= 1;
    if (!(r->tri_control & 128))
        r->tri_reload = 0;
}

static void clock_half(NesRuntime *r)
{
    int i;
    for (i = 0; i < 2; i++) {
        if (!(r->pulses[i].control & 32) && r->pulses[i].length > 0)
            r->pulses[i].length -= 1;
        pulse_clock_sweep(&r->pulses[i], i == 0);
    }
    if (!(r->tri_control & 128) && r->tri_length > 0)
        r->tri_length -= 1;
    if (!(r->noise_control & 32) && r->noise_length > 0)
        r->noise_length -= 1;
}

static double cycle_of(const NesRuntime *r, uint64_t vgmticks)
{
    return r->clock_hz ? vgmticks * r->clock_hz / 44100.0 : 0.0;
}

/* ---------------------------------------------------------------- */
/* Trace builder (py/nesapu.py analyze)                              */
/* ---------------------------------------------------------------- */

typedef struct {
    NesapuTrace *out;
    NesRuntime rt;
    int has_pending[5];
    uint64_t pending_start[5];
    long pending_id[5];
    NesapuView pending_view[5];
} TraceBuild;

static int view_eq(const NesapuView *a, const NesapuView *b)
{
    return a->channel == b->channel && a->kind == b->kind &&
           a->audible == b->audible && a->period == b->period &&
           a->duty == b->duty && a->volume == b->volume &&
           a->lfsr_mode == b->lfsr_mode &&
           a->noise_period_index == b->noise_period_index &&
           a->control == b->control && a->sweep == b->sweep &&
           a->wave_id == b->wave_id && a->mod_ratio == b->mod_ratio;
}

static void build_views(NesRuntime *r, NesapuView *views, int *n_views)
{
    int n = 0, i;
    for (i = 0; i < 2; i++) {
        NesapuView *v = &views[n++];
        int volume = pulse_volume(&r->pulses[i]);
        v->channel = i;
        v->kind = 0;
        v->audible = r->pulses[i].length > 0 &&
                     !pulse_sweep_muted(&r->pulses[i]) && volume > 0;
        v->period = r->pulses[i].period;
        v->duty = r->pulses[i].control >> 6;
        v->volume = volume;
        v->lfsr_mode = 0;
        v->noise_period_index = 0;
        v->control = r->pulses[i].control;
        v->sweep = r->pulses[i].sweep;
        v->wave_id = -1;
        v->mod_ratio = 1.0;
    }
    {
        NesapuView *v = &views[n++];
        v->channel = 2;
        v->kind = 1;
        v->audible = r->tri_length > 0 && r->tri_linear > 0;
        v->period = r->tri_period;
        v->duty = 0;
        v->volume = 15;
        v->lfsr_mode = 0;
        v->noise_period_index = 0;
        v->control = r->tri_control;
        v->sweep = 0;
        v->wave_id = -1;
        v->mod_ratio = 1.0;
    }
    {
        NesapuView *v = &views[n++];
        int volume = (r->noise_control & 16)
                         ? (r->noise_control & 15)
                         : r->noise_envelope.decay;
        v->channel = 3;
        v->kind = 2;
        v->audible = r->noise_length > 0 && volume > 0;
        v->period = 0;
        v->duty = 0;
        v->volume = volume;
        v->lfsr_mode = (r->noise_mode_period & 128) ? 1 : 0;
        v->noise_period_index = r->noise_mode_period & 15;
        v->control = r->noise_control;
        v->sweep = r->noise_mode_period;
        v->wave_id = -1;
        v->mod_ratio = 1.0;
    }
    if (r->fds.seen) {
        NesapuView *v = &views[n++];
        int gain = r->fds.vol_gain < 32 ? r->fds.vol_gain : 32;
        long volume = py_round(15 * (gain / 32.0) *
                               FDS_MASTER_VOLUMES[r->fds.master_volume]);
        int halted = (r->fds.freq_high & 0x80) ||
                     r->fds.wave_write_enable;
        v->channel = 4;
        v->kind = 3;
        v->audible = volume > 0 && r->fds.freq > 0 && !halted;
        v->period = r->fds.freq;
        v->duty = 0;
        v->volume = (int)volume;
        v->lfsr_mode = 0;
        v->noise_period_index = 0;
        v->control = r->fds.vol_control;
        v->sweep = r->fds.mod_control;
        v->wave_id = fds_wave_id(r);
        v->mod_ratio = fds_pitch_ratio(r->fds.mod_counter,
                                       r->fds.mod_gain);
    }
    *n_views = n;
}

static void checkpoint(TraceBuild *t, uint64_t sample, long event_id)
{
    NesapuView views[5];
    int n_views = 0, i;
    build_views(&t->rt, views, &n_views);
    for (i = 0; i < n_views; i++) {
        NesapuView *v = &views[i];
        int ch = v->channel;
        if (!t->has_pending[ch]) {
            t->has_pending[ch] = 1;
            t->pending_start[ch] = sample;
            t->pending_id[ch] = event_id;
            t->pending_view[ch] = *v;
        } else if (!view_eq(&t->pending_view[ch], v)) {
            if (sample > t->pending_start[ch]) {
                NesapuSegment *s;
                if (t->out->n_segments == t->out->cap_segments)
                    t->out->segments = (NesapuSegment *)xgrow(
                        t->out->segments, &t->out->cap_segments,
                        sizeof *t->out->segments);
                s = &t->out->segments[t->out->n_segments++];
                s->channel = ch;
                s->start_vgmticks = (long long)t->pending_start[ch];
                s->end_vgmticks = (long long)sample;
                s->start_event_id = t->pending_id[ch];
                s->end_event_id = event_id;
                s->state = t->pending_view[ch];
            }
            t->pending_start[ch] = sample;
            t->pending_id[ch] = event_id;
            t->pending_view[ch] = *v;
        }
    }
}

static void advance_to(TraceBuild *t, double cycle)
{
    NesRuntime *r = &t->rt;
    while (r->clock_hz) {
        double frame_at = r->frame_start +
                          FRAME_STEPS[r->frame_mode][r->frame_step][0];
        double fds_at = fds_next_at(r);
        double min_at = frame_at < fds_at ? frame_at : fds_at;
        long sample;
        if (min_at > cycle)
            break;
        if (fds_at <= frame_at) {
            fds_process(r, fds_at);
            sample = py_round(fds_at * 44100 / r->clock_hz);
            checkpoint(t, (uint64_t)sample, -1);
            continue;
        }
        {
            const int *step = FRAME_STEPS[r->frame_mode][r->frame_step];
            if (step[1])
                clock_quarter(r);
            if (step[2])
                clock_half(r);
            sample = py_round(frame_at * 44100 / r->clock_hz);
            checkpoint(t, (uint64_t)sample, -1);
            r->frame_step += 1;
            if (r->frame_step == FRAME_NSTEPS[r->frame_mode]) {
                r->frame_step = 0;
                r->frame_start += FRAME_LEN[r->frame_mode];
            }
        }
    }
}

static void runtime_write(TraceBuild *t, int reg, int value,
                          uint64_t vgmticks)
{
    NesRuntime *r = &t->rt;
    if (reg < 8) {
        int index = reg < 4 ? 0 : 1;
        NesPulse *p = &r->pulses[index];
        int slot = reg & 3;
        if (slot == 0) {
            p->control = value;
        } else if (slot == 1) {
            p->sweep = value;
            p->sweep_reload = 1;
        } else if (slot == 2) {
            p->period = (p->period & 0x700) | value;
        } else {
            p->period = (p->period & 0xFF) | ((value & 7) << 8);
            if (r->status & (1 << index))
                p->length = LENGTH_TABLE[value >> 3];
            p->envelope.start = 1;
        }
    } else if (reg == 8) {
        r->tri_control = value;
        r->tri_reload_value = value & 127;
    } else if (reg == 10) {
        r->tri_period = (r->tri_period & 0x700) | value;
    } else if (reg == 11) {
        r->tri_period = (r->tri_period & 0xFF) | ((value & 7) << 8);
        if (r->status & 4)
            r->tri_length = LENGTH_TABLE[value >> 3];
        r->tri_reload = 1;
    } else if (reg == 12) {
        r->noise_control = value;
    } else if (reg == 14) {
        r->noise_mode_period = value;
    } else if (reg == 15) {
        if (r->status & 8)
            r->noise_length = LENGTH_TABLE[value >> 3];
        r->noise_envelope.start = 1;
    } else if (reg == 16) {
        r->dmc_control = value;
    } else if (reg == 17) {
        r->dmc_level = value & 127;
    } else if (reg == 18) {
        r->dmc_address = value;
    } else if (reg == 19) {
        r->dmc_length = value;
    } else if (reg == 21) {
        r->status = value & 31;
        if (!(value & 1))
            r->pulses[0].length = 0;
        if (!(value & 2))
            r->pulses[1].length = 0;
        if (!(value & 4))
            r->tri_length = 0;
        if (!(value & 8))
            r->noise_length = 0;
        if (value & 16) {
            if (r->dmc_bytes_remaining == 0) {
                NesapuDpcmEvent *ev;
                r->dmc_bytes_remaining = r->dmc_length * 16 + 1;
                if (r->n_dpcm == r->cap_dpcm)
                    r->dpcm_events = (NesapuDpcmEvent *)xgrow(
                        r->dpcm_events, &r->cap_dpcm,
                        sizeof *r->dpcm_events);
                ev = &r->dpcm_events[r->n_dpcm++];
                ev->vgmticks = (long long)vgmticks;
                ev->address = 0xC000 + r->dmc_address * 64;
                ev->length_bytes = r->dmc_bytes_remaining;
                ev->rate_index = r->dmc_control & 15;
                ev->loop = (r->dmc_control & 64) != 0;
                ev->level = r->dmc_level;
            }
        } else {
            r->dmc_bytes_remaining = 0;
        }
    } else if (reg == 23) {
        r->frame_mode = (value & 128) ? 1 : 0;
        r->frame_start = cycle_of(r, vgmticks);
        r->frame_step = 0;
        if (value & 128) {
            clock_quarter(r);
            clock_half(r);
        }
    }
}

static void runtime_write_fds(TraceBuild *t, int reg, int value,
                              uint64_t vgmticks)
{
    NesRuntime *r = &t->rt;
    NesFds *fds = &r->fds;
    double cycle;
    fds->seen = 1;
    cycle = cycle_of(r, vgmticks);
    if (reg >= 0x40 && reg <= 0x7F) {
        if (fds->wave_write_enable)
            fds->wave[reg - 0x40] = value & 63;
        return;
    }
    if (reg == 0x20) {
        fds->vol_control = value;
        if (value & 0x80)
            fds->vol_gain = value & 0x3F;
        fds_schedule_env(r, 0, cycle);
    } else if (reg == 0x22) {
        fds->freq = (fds->freq & 0xF00) | value;
    } else if (reg == 0x23) {
        fds->freq = (fds->freq & 0xFF) | ((value & 0x0F) << 8);
        fds->freq_high = value;
        fds_schedule_env(r, 0, cycle);
        fds_schedule_env(r, 1, cycle);
        fds_schedule_carry(r, cycle);
    } else if (reg == 0x24) {
        fds->mod_control = value;
        if (value & 0x80)
            fds->mod_gain = value & 0x3F;
        fds_schedule_env(r, 1, cycle);
    } else if (reg == 0x25) {
        int counter = value & 0x7F;
        fds->mod_counter = counter >= 64 ? counter - 128 : counter;
    } else if (reg == 0x26) {
        fds->mod_freq = (fds->mod_freq & 0xF00) | value;
        fds_schedule_carry(r, cycle);
    } else if (reg == 0x27) {
        fds->mod_freq = (fds->mod_freq & 0xFF) | ((value & 0x0F) << 8);
        fds->mod_high = value;
        if (value & 0x80)
            fds->mod_acc &= 0x3E000;
        fds_schedule_carry(r, cycle);
    } else if (reg == 0x28) {
        if (fds->mod_high & 0x80) {
            fds->mod_table[(fds->mod_acc >> 13) & 31] = value & 7;
            fds->mod_acc = (fds->mod_acc + 8192) & 0x3FFFF;
        }
    } else if (reg == 0x29) {
        fds->wave_write_enable = (value & 0x80) != 0;
        fds->master_volume = value & 3;
    } else if (reg == 0x2A) {
        fds->env_master = value;
        fds_schedule_env(r, 0, cycle);
        fds_schedule_env(r, 1, cycle);
    }
}

/* ---------------------------------------------------------------- */
/* lfsr_tick_cells (py/nesapu.py)                                    */
/* ---------------------------------------------------------------- */

int *nesapu_lfsr_tick_cells(long clock_hz, int period_index, int mode,
                            long ticks)
{
    double bits_per_tick;
    long n_bits, i, tick;
    uint8_t *bits;
    int *cells, state = 1;
    if (ticks <= 0)
        return NULL;
    bits_per_tick = clock_hz / (double)nesapu_noise_periods[period_index]
                    / 60;
    n_bits = (long)(bits_per_tick * ticks) + 2;
    bits = (uint8_t *)xmalloc((size_t)(n_bits > 0 ? n_bits : 1));
    for (i = 0; i < n_bits; i++) {
        int feedback;
        bits[i] = (uint8_t)(state & 1);
        feedback = (state & 1) ^ ((state >> (mode ? 6 : 1)) & 1);
        state = (state >> 1) | (feedback << 14);
    }
    cells = (int *)xmalloc((size_t)ticks * 32 * sizeof(int));
    for (tick = 0; tick < ticks; tick++) {
        double base = tick * bits_per_tick;
        int cell;
        for (cell = 0; cell < 32; cell++) {
            double a = base + bits_per_tick * cell / 32;
            double b = base + bits_per_tick * (cell + 1) / 32;
            long lo = (long)a;
            long hi = (long)ceil(b);
            long sum = 0, count, j;
            if (hi < lo + 1)
                hi = lo + 1;
            if (hi > n_bits)
                hi = n_bits;
            if (lo < hi) {
                for (j = lo; j < hi; j++)
                    sum += bits[j];
                count = hi - lo;
            } else {
                sum = bits[n_bits - 1];
                count = 1;
            }
            cells[tick * 32 + cell] = (int)py_round(
                (sum / (double)count * 2 - 1) * 110);
        }
    }
    free(bits);
    return cells;
}

/* ---------------------------------------------------------------- */
/* DPCM slicing (py/nesapu.py _sample_memory / _dpcm_slices)        */
/* ---------------------------------------------------------------- */

static void add_issue(TraceBuild *t, const char *issue)
{
    NesapuTrace *out = t->out;
    size_t i;
    for (i = 0; i < out->n_issues; i++)
        if (strcmp(out->issues[i], issue) == 0)
            return;
    if (out->n_issues == out->cap_issues)
        out->issues = (char **)xgrow(out->issues, &out->cap_issues,
                                     sizeof *out->issues);
    out->issues[out->n_issues++] = xstrdup(issue);
}

static void build_dpcm_slices(TraceBuild *t, const uint8_t *raw,
                              size_t size, const NatEvent *events,
                              size_t n_events, uint64_t song_end)
{
    NesRuntime *r = &t->rt;
    uint8_t *memory, *covered;
    int missing = 0;
    size_t i;
    if (!r->n_dpcm || !t->out->clock_hz)
        return;
    memory = (uint8_t *)calloc(0x10000, 1);
    covered = (uint8_t *)calloc(0x10000, 1);
    for (i = 0; i < n_events; i++) {
        size_t pos = events[i].address;
        uint32_t bsize;
        int start, off;
        if (events[i].command != 0x67)
            continue;
        if (pos + 9 > size)
            continue;
        if (raw[pos + 2] < 0xC0 || raw[pos + 2] > 0xC2)
            continue;
        bsize = (uint32_t)raw[pos + 3] | ((uint32_t)raw[pos + 4] << 8) |
                ((uint32_t)raw[pos + 5] << 16) |
                ((uint32_t)raw[pos + 6] << 24);
        if (bsize < 2)
            continue;
        start = raw[pos + 7] | (raw[pos + 8] << 8);
        for (off = 0; off + 2 < (long)bsize; off++) {
            long at = start + off;
            long mapped = at <= 0xFFFF ? at : 0x8000 + at - 0x10000;
            if (pos + 9 + (size_t)off >= size)
                break;
            memory[mapped] = raw[pos + 9 + off];
            covered[mapped] = 1;
        }
    }
    for (i = 0; i < r->n_dpcm; i++) {
        const NesapuDpcmEvent *ev = &r->dpcm_events[i];
        double rate_hz = t->out->clock_hz /
                         (double)DMC_RATE_PERIODS[ev->rate_index];
        long total_bits = ev->length_bytes * 8;
        uint64_t start = (uint64_t)ev->vgmticks;
        uint64_t natural = start + (uint64_t)py_round(
                                       total_bits * 44100 / rate_hz);
        uint64_t cut = song_end, end, at;
        int any_covered = 0;
        int32_t *levels;
        long k;
        if (i + 1 < r->n_dpcm &&
            r->dpcm_events[i + 1].vgmticks < (long long)cut)
            cut = (uint64_t)r->dpcm_events[i + 1].vgmticks;
        {
            size_t wi;
            for (wi = 0; wi < t->out->n_writes; wi++) {
                uint64_t dt;
                if (t->out->writes[wi].register_ != 21 ||
                    (t->out->writes[wi].value & 16))
                    continue;
                dt = (uint64_t)t->out->writes[wi].vgmticks;
                if (start < dt && dt < cut) {
                    cut = dt;
                    break;
                }
            }
        }
        end = ev->loop ? cut : (natural < cut ? natural : cut);
        if (end <= start)
            continue;
        for (k = 0; k < ev->length_bytes; k++) {
            long addr = ev->address + k;
            long mapped = addr <= 0xFFFF ? addr : 0x8000 + addr - 0x10000;
            if (covered[mapped])
                any_covered = 1;
        }
        if (!any_covered) {
            missing = 1;
            continue;
        }
        levels = (int32_t *)xmalloc(
            (size_t)(total_bits ? total_bits : 1) * sizeof(int32_t));
        {
            long level = ev->level, n = 0;
            for (k = 0; k < ev->length_bytes; k++) {
                long addr = ev->address + k;
                long mapped = addr <= 0xFFFF ? addr
                                             : 0x8000 + addr - 0x10000;
                int byte = memory[mapped];
                int bit;
                for (bit = 0; bit < 8; bit++) {
                    if ((byte >> bit) & 1)
                        level = level + 2 > 127 ? 127 : level + 2;
                    else
                        level = level - 2 < 0 ? 0 : level - 2;
                    levels[n++] = (int32_t)level;
                }
            }
        }
        at = start;
        while (at < end) {
            uint64_t slice_end = at + SLICE_SAMPLES < end
                                     ? at + SLICE_SAMPLES : end;
            double bit_a = (at - start) * rate_hz / 44100;
            double bit_b = (slice_end - start) * rate_hz / 44100;
            long peak = 0, lo;
            NesapuSlice *s;
            int cell;
            if (ev->loop) {
                long count, j;
                bit_a = fmod(bit_a, (double)total_bits);
                bit_b = bit_a + (slice_end - at) * rate_hz / 44100;
                lo = (long)bit_a;
                count = (long)(bit_b - bit_a);
                if (count < 1)
                    count = 1;
                for (j = 0; j < count; j++) {
                    long v = levels[(lo + j) % total_bits];
                    if (v > peak)
                        peak = v;
                }
            } else {
                long hi;
                lo = (long)bit_a;
                hi = (long)ceil(bit_b);
                if (hi < lo + 1)
                    hi = lo + 1;
                if (hi > total_bits)
                    hi = total_bits;
                if (lo < total_bits) {
                    long j;
                    for (j = lo; j < hi; j++)
                        if (levels[j] > peak)
                            peak = levels[j];
                }
            }
            if (t->out->n_slices == t->out->cap_slices)
                t->out->slices = (NesapuSlice *)xgrow(
                    t->out->slices, &t->out->cap_slices,
                    sizeof *t->out->slices);
            s = &t->out->slices[t->out->n_slices++];
            s->start_vgmticks = (long long)at;
            s->end_vgmticks = (long long)slice_end;
            s->volume = py_round(peak * 15 / 127.0);
            s->event_index = (long)i;
            for (cell = 0; cell < 32; cell++) {
                double a = bit_a + (bit_b - bit_a) * cell / 32;
                double b = bit_a + (bit_b - bit_a) * (cell + 1) / 32;
                long clo = (long)a;
                double average;
                if (ev->loop) {
                    long count = (long)(b - a), j;
                    long sum = 0;
                    clo %= total_bits;
                    if (count < 1)
                        count = 1;
                    for (j = 0; j < count; j++)
                        sum += levels[(clo + j) % total_bits];
                    average = sum / (double)count;
                } else {
                    long chi = (long)ceil(b), j;
                    long sum = 0, count;
                    if (chi < clo + 1)
                        chi = clo + 1;
                    if (chi > total_bits)
                        chi = total_bits;
                    if (clo < chi) {
                        for (j = clo; j < chi; j++)
                            sum += levels[j];
                        count = chi - clo;
                    } else {
                        sum = levels[total_bits - 1];
                        count = 1;
                    }
                    average = sum / (double)count;
                }
                {
                    long v = py_round((average - 63.5) * 1.9);
                    s->cells[cell] = (int)(v < -127 ? -127
                                          : v > 127 ? 127 : v);
                }
            }
            at = slice_end;
        }
        free(levels);
    }
    free(memory);
    free(covered);
    if (missing)
        add_issue(t, "dpcm_trigger_without_sample_data");
}

/* ---------------------------------------------------------------- */
/* analyze                                                           */
/* ---------------------------------------------------------------- */

static int seg_cmp(const void *a, const void *b)
{
    const NesapuSegment *x = (const NesapuSegment *)a,
                        *y = (const NesapuSegment *)b;
    if (x->channel != y->channel)
        return x->channel - y->channel;
    if (x->start_vgmticks != y->start_vgmticks)
        return x->start_vgmticks < y->start_vgmticks ? -1 : 1;
    return 0;
}

static uint32_t read_u32(const uint8_t *raw, size_t size, size_t off)
{
    if (off + 4 > size)
        return 0;
    return (uint32_t)raw[off] | ((uint32_t)raw[off + 1] << 8) |
           ((uint32_t)raw[off + 2] << 16) | ((uint32_t)raw[off + 3] << 24);
}

int nesapu_has_apu(const uint8_t *raw, size_t size)
{
    NatEvent *events = NULL;
    size_t n_events = 0, i;
    char *err = NULL;
    int found = 0;
    if (natdiag_events(raw, size, &events, &n_events, &err) != 0) {
        free(err);
        return 0;
    }
    for (i = 0; i < n_events; i++)
        if (events[i].command == 0xB4)
            found = 1;
    free(events);
    return found;
}

int nesapu_analyze(const uint8_t *raw, size_t size, NesapuTrace *trace,
                   char **err)
{
    NatEvent *events = NULL;
    size_t n_events = 0, i;
    TraceBuild t;
    uint32_t version, clock_raw;
    uint64_t end = 0;
    int has_4015 = 0;

    memset(trace, 0, sizeof *trace);
    if (natdiag_events(raw, size, &events, &n_events, err) != 0)
        return -1;
    version = read_u32(raw, size, 8);
    clock_raw = version >= 0x161 ? read_u32(raw, size, 0x84) : 0;
    trace->clock_raw = clock_raw;
    trace->clock_hz = (long)(clock_raw & 0x3FFFFFFFu);
    memset(&t, 0, sizeof t);
    t.out = trace;
    runtime_init(&t.rt, trace->clock_hz);
    for (i = 0; i < n_events; i++)
        if (events[i].command == 0xB4 &&
            raw[events[i].address + 1] == 21)
            has_4015 = 1;
    if (!has_4015) {
        t.rt.status = 0x0F;
        add_issue(&t, "no_4015_writes_channels_assumed_enabled");
    }
    checkpoint(&t, 0, -1);
    for (i = 0; i < n_events; i++) {
        const NatEvent *e = &events[i];
        size_t pos = e->address;
        int reg, value;
        end = e->vgmticks + e->wait;
        advance_to(&t, trace->clock_hz
                           ? e->vgmticks * trace->clock_hz / 44100.0
                           : 0.0);
        if (e->command != 0xB4)
            continue;
        reg = raw[pos + 1];
        value = raw[pos + 2];
        if (trace->n_writes == trace->cap_writes)
            trace->writes = (NesapuWrite *)xgrow(
                trace->writes, &trace->cap_writes,
                sizeof *trace->writes);
        {
            NesapuWrite *w = &trace->writes[trace->n_writes++];
            w->event_id = (long)i;
            w->source_event_id = (long)i;
            w->address = pos;
            w->vgmticks = (long long)e->vgmticks;
            w->register_ = reg;
            w->value = value;
        }
        if (reg >= 0x80)
            add_issue(&t, "nes_apu_high_register_bit_observed");
        if ((reg >= 0x20 && reg <= 0x2A) ||
            (reg >= 0x40 && reg <= 0x7F)) {
            add_issue(&t, "fds_registers_present");
            runtime_write_fds(&t, reg, value, e->vgmticks);
            checkpoint(&t, e->vgmticks, (long)i);
            continue;
        }
        if (reg >= 0x2B && reg <= 0x2F) {
            add_issue(&t, "fds_unknown_register_observed");
            continue;
        }
        runtime_write(&t, reg, value, e->vgmticks);
        if (reg == 3 || reg == 7 || reg == 11 || reg == 15) {
            int ch = reg / 4;
            if (t.has_pending[ch]) {
                if (e->vgmticks > t.pending_start[ch]) {
                    NesapuSegment *s;
                    if (trace->n_segments == trace->cap_segments)
                        trace->segments = (NesapuSegment *)xgrow(
                            trace->segments, &trace->cap_segments,
                            sizeof *trace->segments);
                    s = &trace->segments[trace->n_segments++];
                    s->channel = ch;
                    s->start_vgmticks =
                        (long long)t.pending_start[ch];
                    s->end_vgmticks = (long long)e->vgmticks;
                    s->start_event_id = t.pending_id[ch];
                    s->end_event_id = (long)i;
                    s->state = t.pending_view[ch];
                }
                {
                    NesapuView views[5];
                    int n_views = 0, vi;
                    build_views(&t.rt, views, &n_views);
                    for (vi = 0; vi < n_views; vi++)
                        if (views[vi].channel == ch) {
                            t.pending_start[ch] = e->vgmticks;
                            t.pending_id[ch] = (long)i;
                            t.pending_view[ch] = views[vi];
                        }
                }
            }
        }
        checkpoint(&t, e->vgmticks, (long)i);
    }
    advance_to(&t, trace->clock_hz
                       ? end * trace->clock_hz / 44100.0
                       : 0.0);
    {
        int ch;
        for (ch = 0; ch < 5; ch++) {
            if (t.has_pending[ch] && end > t.pending_start[ch]) {
                NesapuSegment *s;
                if (trace->n_segments == trace->cap_segments)
                    trace->segments = (NesapuSegment *)xgrow(
                        trace->segments, &trace->cap_segments,
                        sizeof *trace->segments);
                s = &trace->segments[trace->n_segments++];
                s->channel = ch;
                s->start_vgmticks = (long long)t.pending_start[ch];
                s->end_vgmticks = (long long)end;
                s->start_event_id = t.pending_id[ch];
                s->end_event_id = -1;
                s->state = t.pending_view[ch];
            }
        }
    }
    if (trace->n_segments)
        qsort(trace->segments, trace->n_segments,
              sizeof *trace->segments, seg_cmp);
    trace->source_end_vgmticks = (long long)end;
    if (t.rt.n_dpcm)
        add_issue(&t, "dpcm_sample_playback_observed");
    build_dpcm_slices(&t, raw, size, events, n_events, end);
    /* The runtime's DPCM events move to the trace. */
    trace->dpcm_events = t.rt.dpcm_events;
    trace->n_dpcm = t.rt.n_dpcm;
    trace->cap_dpcm = t.rt.cap_dpcm;
    t.rt.dpcm_events = NULL;
    t.rt.n_dpcm = t.rt.cap_dpcm = 0;
    /* FDS wave-id compaction over the sorted segments. */
    {
        int *remap = NULL;
        size_t n_remap = 0, cap_remap = 0, k;
        int (*waves)[64] = NULL;
        size_t n_waves = 0, cap_waves = 0;
        for (k = 0; k < trace->n_segments; k++) {
            NesapuSegment *s = &trace->segments[k];
            int old, j;
            if (s->channel != 4 || s->state.wave_id < 0)
                continue;
            old = s->state.wave_id;
            for (j = 0; j < (long)n_remap; j++)
                if (remap[j] == old)
                    break;
            if (j == (long)n_remap) {
                if (n_remap == cap_remap)
                    remap = (int *)xgrow(remap, &cap_remap,
                                         sizeof *remap);
                remap[n_remap++] = old;
                if (n_waves == cap_waves)
                    waves = (int (*)[64])xgrow(waves, &cap_waves,
                                               sizeof *waves);
                memcpy(waves[n_waves++], t.rt.fds_waves[old],
                       sizeof *waves);
            }
            s->state.wave_id = j;
        }
        trace->fds_waves = waves;
        trace->n_fds_waves = n_waves;
        trace->cap_fds_waves = cap_waves;
        free(remap);
    }
    runtime_free(&t.rt);
    free(events);
    return 0;
}

void nesapu_trace_free(NesapuTrace *trace)
{
    size_t i;
    if (!trace)
        return;
    free(trace->writes);
    free(trace->segments);
    free(trace->dpcm_events);
    free(trace->slices);
    free(trace->fds_waves);
    for (i = 0; i < trace->n_issues; i++)
        free(trace->issues[i]);
    free(trace->issues);
    memset(trace, 0, sizeof *trace);
}

/* ---------------------------------------------------------------- */
/* Trace.dump                                                        */
/* ---------------------------------------------------------------- */

static FILE *dump_open(const char *outdir, const char *stem,
                       const char *suffix)
{
    char name[1024], path[1400];
    snprintf(name, sizeof name, "%s%s", stem, suffix);
    csvw_join(path, sizeof path, outdir, name);
    return fopen(path, "wb");
}

static void header_line(FILE *fp, const char *const *fields, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++)
        csvw_field(fp, fields[i], i == 0);
    csvw_endl(fp);
}

static void cell_none_int(FILE *fp, long value, int is_none, int first)
{
    if (is_none)
        csvw_field(fp, "", first);
    else
        csvw_int(fp, value, first);
}

static const char *const KIND_NAMES[4] = {"pulse", "triangle", "noise",
                                          "fds"};

int nesapu_trace_dump(const NesapuTrace *trace, const char *outdir,
                      const char *stem)
{
    FILE *fp;
    size_t i;
    /* writes */
    fp = dump_open(outdir, stem, ".nesapu.writes.csv");
    if (!fp)
        return -1;
    if (!trace->n_writes) {
        header_line(fp, (const char *const[]){"event_id"}, 1);
    } else {
        static const char *const fields[] = {
            "event_id", "source_event_id", "address", "vgmticks",
            "register", "value"
        };
        header_line(fp, fields, 6);
        for (i = 0; i < trace->n_writes; i++) {
            const NesapuWrite *w = &trace->writes[i];
            csvw_int(fp, w->event_id, 1);
            csvw_int(fp, w->source_event_id, 0);
            csvw_int(fp, (long long)w->address, 0);
            csvw_int(fp, w->vgmticks, 0);
            csvw_int(fp, w->register_, 0);
            csvw_int(fp, w->value, 0);
            csvw_endl(fp);
        }
    }
    fclose(fp);
    /* segments */
    fp = dump_open(outdir, stem, ".nesapu.segments.csv");
    if (!fp)
        return -1;
    if (!trace->n_segments) {
        header_line(fp, (const char *const[]){"channel"}, 1);
    } else {
        static const char *const fields[] = {
            "start_vgmticks", "end_vgmticks", "start_event_id",
            "end_event_id", "channel", "kind", "audible", "period",
            "duty", "volume", "lfsr_mode", "noise_period_index",
            "control", "sweep", "wave_id", "mod_ratio"
        };
        header_line(fp, fields, 16);
        for (i = 0; i < trace->n_segments; i++) {
            const NesapuSegment *s = &trace->segments[i];
            csvw_int(fp, s->start_vgmticks, 1);
            csvw_int(fp, s->end_vgmticks, 0);
            cell_none_int(fp, s->start_event_id,
                          s->start_event_id < 0, 0);
            cell_none_int(fp, s->end_event_id, s->end_event_id < 0, 0);
            csvw_int(fp, s->state.channel, 0);
            csvw_field(fp, KIND_NAMES[s->state.kind], 0);
            csvw_field(fp, s->state.audible ? "True" : "False", 0);
            csvw_int(fp, s->state.period, 0);
            csvw_int(fp, s->state.duty, 0);
            csvw_int(fp, s->state.volume, 0);
            csvw_int(fp, s->state.lfsr_mode, 0);
            csvw_int(fp, s->state.noise_period_index, 0);
            csvw_int(fp, s->state.control, 0);
            csvw_int(fp, s->state.sweep, 0);
            csvw_int(fp, s->state.wave_id, 0);
            csvw_double(fp, s->state.mod_ratio, 0);
            csvw_endl(fp);
        }
    }
    fclose(fp);
    /* dpcm events */
    fp = dump_open(outdir, stem, ".nesapu.dpcm.csv");
    if (!fp)
        return -1;
    if (!trace->n_dpcm) {
        header_line(fp, (const char *const[]){"vgmticks"}, 1);
    } else {
        static const char *const fields[] = {
            "vgmticks", "address", "length_bytes", "rate_index", "loop",
            "level"
        };
        header_line(fp, fields, 6);
        for (i = 0; i < trace->n_dpcm; i++) {
            const NesapuDpcmEvent *e = &trace->dpcm_events[i];
            csvw_int(fp, e->vgmticks, 1);
            csvw_int(fp, e->address, 0);
            csvw_int(fp, e->length_bytes, 0);
            csvw_int(fp, e->rate_index, 0);
            csvw_field(fp, e->loop ? "True" : "False", 0);
            csvw_int(fp, e->level, 0);
            csvw_endl(fp);
        }
    }
    fclose(fp);
    /* dpcm slices */
    fp = dump_open(outdir, stem, ".nesapu.dpcm_slices.csv");
    if (!fp)
        return -1;
    if (!trace->n_slices) {
        header_line(fp, (const char *const[]){"start_vgmticks"}, 1);
    } else {
        static const char *const fields[] = {
            "start_vgmticks", "end_vgmticks", "volume", "event_index",
            "cells"
        };
        header_line(fp, fields, 5);
        for (i = 0; i < trace->n_slices; i++) {
            const NesapuSlice *s = &trace->slices[i];
            StrBuf sb;
            int c;
            csvw_int(fp, s->start_vgmticks, 1);
            csvw_int(fp, s->end_vgmticks, 0);
            csvw_int(fp, s->volume, 0);
            csvw_int(fp, s->event_index, 0);
            sb_init(&sb);
            for (c = 0; c < 32; c++) {
                if (c)
                    sb_putc(&sb, ' ');
                sb_printf(&sb, "%d", s->cells[c]);
            }
            csvw_field(fp, sb.buf ? sb.buf : "", 0);
            sb_free(&sb);
            csvw_endl(fp);
        }
    }
    fclose(fp);
    /* fds waves */
    fp = dump_open(outdir, stem, ".nesapu.fds_waves.csv");
    if (!fp)
        return -1;
    if (!trace->n_fds_waves) {
        header_line(fp, (const char *const[]){"wave_id"}, 1);
    } else {
        static const char *const fields[] = {"wave_id", "values"};
        header_line(fp, fields, 2);
        for (i = 0; i < trace->n_fds_waves; i++) {
            StrBuf sb;
            int c;
            csvw_int(fp, (long long)i, 1);
            sb_init(&sb);
            for (c = 0; c < 64; c++) {
                if (c)
                    sb_putc(&sb, ' ');
                sb_printf(&sb, "%d", trace->fds_waves[i][c]);
            }
            csvw_field(fp, sb.buf ? sb.buf : "", 0);
            sb_free(&sb);
            csvw_endl(fp);
        }
    }
    fclose(fp);
    /* source.json */
    {
        char name[1024], path[1400];
        JVal *report = jv_object();
        JVal *limits = jv_array();
        JVal *issues = jv_array();
        size_t k;
        jv_set(report, "clock_raw", jv_int((long long)trace->clock_raw));
        jv_set(report, "clock_hz", jv_int(trace->clock_hz));
        jv_set(report, "tick_clock_hz", jv_int(44100));
        jv_set(report, "source_end_vgmticks",
               jv_int(trace->source_end_vgmticks));
        jv_set(report, "write_count", jv_int((long long)trace->n_writes));
        jv_set(report, "segment_count",
               jv_int((long long)trace->n_segments));
        jv_set(report, "dpcm_event_count",
               jv_int((long long)trace->n_dpcm));
        jv_set(report, "dpcm_slice_count",
               jv_int((long long)trace->n_slices));
        jv_set(report, "fds_wave_count",
               jv_int((long long)trace->n_fds_waves));
        jv_set(report, "semantics",
               jv_string("ordered native writes replayed through the "
                         "frame sequencer; intervals of derived channel "
                         "state, not target notes"));
        jv_push(limits, jv_string(
            "frame sequencer write delay after $4017 is ignored"));
        jv_push(limits, jv_string(
            "dpcm playback is sliced into 1/60 s waveform cells; dma "
            "cycle stealing is not modeled"));
        jv_push(limits, jv_string(
            "fds volume gain changes are applied at segment "
            "resolution, not latched to wave position 0; the fds "
            "output lowpass (~2 khz) is not modeled"));
        jv_push(limits, jv_string(
            "initial sequencer phase assumes a reset at the first "
            "sample"));
        jv_set(report, "limitations", limits);
        for (k = 0; k < trace->n_issues; k++)
            jv_push(issues, jv_string(trace->issues[k]));
        jv_set(report, "issues", issues);
        snprintf(name, sizeof name, "%s.nesapu.source.json", stem);
        csvw_join(path, sizeof path, outdir, name);
        if (jv_write_file(path, report) != 0) {
            jv_free(report);
            return -1;
        }
        jv_free(report);
    }
    return 0;
}
