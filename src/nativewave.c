/*
 * nativewave.c - Milestone-7 HuC6280 and NES APU unit builders.
 *
 * Ports py/huc6280.py + py/native_huc6280.py and py/nesapu.py +
 * py/native_nesapu.py, including their PCM asset helpers from
 * py/native_pcm.py (add_huc_pcm / add_nes_pcm). Only the parts
 * that feed the compared native dumps (units, voices,
 * pcm_assets) are modelled. Python float behaviour is
 * reproduced with IEEE doubles in the same operation order;
 * Python's round() is round-half-even (nearbyint).
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "jsonw.h"
#include "native_internal.h"
#include "nativewave.h"
#include "nesatrace.h"
#include "sha256.h"

static long py_round(double x)
{
    return (long)nearbyint(x);
}

/* Python json.dumps float formatting is shared with the pitch
 * curves (nsb_add_double); integers-as-floats in pair values use
 * the same path. */

/* ------------------------------------------------------------------ */
/* HuC6280 (py/huc6280.py Runtime + analyze, native_huc6280).      */
/* ------------------------------------------------------------------ */

static const int HUC_BALANCE_SCALE[16] = {
    0, 3, 5, 7, 9, 11, 13, 15, 16, 19, 21, 23, 25, 27, 29, 31
};

static void huc_attenuation(int control, int balance,
                            int global_balance, int out[2])
{
    int i;
    for (i = 0; i < 2; i++) {
        int shift = i == 0 ? 4 : 0;
        int v = 93 -
                HUC_BALANCE_SCALE[(global_balance >> shift) & 15] -
                HUC_BALANCE_SCALE[(balance >> shift) & 15] -
                (control & 31);
        out[i] = v > 31 ? 31 : v;
    }
}

typedef struct {
    int frequency, control, balance, noise_control, dda;
    int waveform[32];
    int waveform_known[32];
    int waveform_id;       /* -1 = None */
    int index;             /* -1 = None */
    int counter;           /* -1 = None */
} HucChannel;

typedef struct {
    int selected, global_balance, lfo_frequency, lfo_control;
    long native_frame;
    HucChannel channels[8];
} HucSnapshot;

typedef struct {
    long clock_hz, rate_hz;
    int selected, global_balance, lfo_frequency, lfo_control;
    long native_frame;
    HucChannel channels[8];
    /* interned waveforms for waveform_id assignment */
    int (*waveforms)[32];
    size_t n_waveforms, cap_waveforms;
} HucRuntime;

static void huc_snapshot(const HucRuntime *r, HucSnapshot *s)
{
    s->selected = r->selected;
    s->global_balance = r->global_balance;
    s->lfo_frequency = r->lfo_frequency;
    s->lfo_control = r->lfo_control;
    s->native_frame = r->native_frame;
    memcpy(s->channels, r->channels, sizeof s->channels);
}

static void huc_advance(HucRuntime *r, long frames)
{
    int ch;
    if (!frames)
        return;
    for (ch = 0; ch < 6; ch++) {
        HucChannel *st = &r->channels[ch];
        int period, step;
        if (!(st->control & 128))
            continue;
        if (ch >= 4 && (st->noise_control & 128))
            continue;
        if (st->control & 64)
            continue;
        if (ch < 2 && (r->lfo_control & 3)) {
            st->index = -1;
            st->counter = -1;
            continue;
        }
        if (st->counter < 0) {
            st->index = -1;
            continue;
        }
        period = st->frequency ? st->frequency : 4096;
        step = (int)(((r->clock_hz / (double)r->rate_hz) * 4096) /
                     period);
        st->counter = (int)((st->counter +
                             (long long)step * frames) &
                            0x1FFFF);
        st->index = (st->counter >> 12) & 31;
    }
    r->native_frame += frames;
}

static void huc_write(HucRuntime *r, int reg, int value)
{
    HucChannel *st = &r->channels[r->selected];
    reg &= 15;
    value &= 255;
    switch (reg) {
    case 0:
        r->selected = value & 7;
        break;
    case 1:
        r->global_balance = value;
        break;
    case 2:
        st->frequency = (st->frequency & 0xF00) | value;
        break;
    case 3:
        st->frequency = (st->frequency & 0xFF) | ((value & 15) << 8);
        break;
    case 4:
        if ((st->control & 64) && !(value & 64))
            st->index = 0;
        if (!(st->control & 128) && (value & 128))
            st->counter = 0;
        st->control = value;
        break;
    case 5:
        st->balance = value;
        break;
    case 6:
        if (st->control & 64) {
            st->dda = value & 31;
        } else if (st->index < 0) {
            int i;
            for (i = 0; i < 32; i++) {
                st->waveform[i] = -1;
                st->waveform_known[i] = 0;
            }
            st->waveform_id = -1;
        } else {
            int idx = st->index & 31;
            int i, all = 1;
            st->waveform[idx] = value & 31;
            st->waveform_known[idx] = 1;
            for (i = 0; i < 32; i++)
                if (!st->waveform_known[i])
                    all = 0;
            if (all) {
                size_t k;
                int found = -1;
                for (k = 0; k < r->n_waveforms; k++)
                    if (memcmp(r->waveforms[k], st->waveform,
                               sizeof st->waveform) == 0)
                        found = (int)k;
                if (found < 0) {
                    if (r->n_waveforms == r->cap_waveforms)
                        r->waveforms = (int (*)[32])xgrow(
                            r->waveforms, &r->cap_waveforms,
                            sizeof *r->waveforms);
                    memcpy(r->waveforms[r->n_waveforms],
                           st->waveform, sizeof st->waveform);
                    found = (int)r->n_waveforms++;
                }
                st->waveform_id = found;
            } else {
                st->waveform_id = -1;
            }
            if (!(st->control & 128))
                st->index = (idx + 1) & 31;
        }
        break;
    case 7:
        st->noise_control = value;
        break;
    case 8:
        r->lfo_frequency = value;
        break;
    case 9:
        r->lfo_control = value;
        break;
    default:
        break;
    }
}

static int huc_mode(const HucChannel *st, int channel)
{
    if (!(st->control & 128))
        return 0;   /* disabled */
    if (channel >= 4 && (st->noise_control & 128))
        return 1;   /* noise */
    if (st->control & 64)
        return 2;   /* dda */
    return 3;       /* wave */
}

static const char *HUC_MODE_NAMES[4] = {"disabled", "noise", "dda",
                                        "wave"};

typedef struct {
    int channel;
    uint64_t start, end;
    long start_event_id;   /* -1 = None */
    HucChannel state;
    int global_balance, lfo_frequency, lfo_control;
    long index;            /* global segment index after sorting */
} HucSegment;

typedef struct {
    uint64_t tick;
    long source_event_id;
    int selected_channel;
} HucStateEvent;

typedef struct {
    HucRuntime rt;
    HucSegment *segments;
    size_t n_segments, cap_segments;
    HucStateEvent *states;
    size_t n_states, cap_states;
    /* key-on edges per channel: (tick, source_event_id) */
    uint64_t *edge_tick[6];
    long *edge_id[6];
    size_t n_edges[6], cap_edges[6];
    long clock_hz;
} HucTrace;

static void huc_close(HucTrace *t, const HucSnapshot *pending_snap,
                      int channel, uint64_t start, long start_id,
                      uint64_t tick, const HucRuntime *rt)
{
    HucSegment *s;
    if (tick <= start)
        return;
    if (t->n_segments == t->cap_segments)
        t->segments = (HucSegment *)xgrow(t->segments, &t->cap_segments,
                                          sizeof *t->segments);
    s = &t->segments[t->n_segments++];
    s->channel = channel;
    s->start = start;
    s->end = tick;
    s->start_event_id = start_id;
    s->state = pending_snap->channels[channel];
    s->global_balance = pending_snap->global_balance;
    s->lfo_frequency = pending_snap->lfo_frequency;
    s->lfo_control = pending_snap->lfo_control;
    (void)rt;
}

static int huc_seg_cmp(const void *a, const void *b)
{
    const HucSegment *x = (const HucSegment *)a,
                     *y = (const HucSegment *)b;
    if (x->start != y->start)
        return x->start < y->start ? -1 : 1;
    if (x->channel != y->channel)
        return x->channel - y->channel;
    return 0;
}

static void huc_analyze(Builder *b, const NativeEvent *events,
                        size_t n_events, HucTrace *t)
{
    uint32_t clock_raw;
    size_t i;
    int ch;
    HucSnapshot pending_snap[6];
    uint64_t pending_start[6];
    long pending_id[6];
    uint64_t end = 0;
    memset(t, 0, sizeof *t);
    clock_raw = native_field(b, 0xA4, 4, 0x161);
    t->clock_hz = (long)(clock_raw & 0x3FFFFFFFu);
    t->rt.clock_hz = t->clock_hz;
    t->rt.rate_hz = t->clock_hz / 16;
    for (ch = 0; ch < 8; ch++) {
        t->rt.channels[ch].waveform_id = -1;
        /* waveform starts as (0,)*32 with known all False */
    }
    {
        HucSnapshot initial;
        huc_snapshot(&t->rt, &initial);
        for (ch = 0; ch < 6; ch++) {
            pending_snap[ch] = initial;
            pending_start[ch] = 0;
            pending_id[ch] = -1;
        }
    }
    for (i = 0; i < n_events; i++) {
        const NativeEvent *e = &events[i];
        size_t pos = e->address;
        int address, value, reg, instance, selected, previous;
        int affected[6];
        int n_affected = 0, k;
        HucSnapshot snap;
        if (e->command != 0xB9)
            continue;
        if (t->rt.rate_hz > 0) {
            long target = (long)(((__int128)e->vgmticks *
                                  t->rt.rate_hz + 44099) /
                                 44100);
            huc_advance(&t->rt, target - t->rt.native_frame);
        }
        address = b->raw[pos + 1];
        value = b->raw[pos + 2];
        reg = address & 127;
        instance = address >> 7;
        if (instance)
            continue;
        selected = t->rt.selected;
        if (reg == 1) {
            for (ch = 0; ch < 6; ch++)
                affected[n_affected++] = ch;
        } else if (reg == 8 || reg == 9) {
            affected[n_affected++] = 0;
            affected[n_affected++] = 1;
        } else if (reg >= 2 && reg <= 7 && selected < 6) {
            affected[n_affected++] = selected;
        }
        for (k = 0; k < n_affected; k++) {
            ch = affected[k];
            huc_close(t, &pending_snap[ch], ch, pending_start[ch],
                      pending_id[ch], e->vgmticks, &t->rt);
        }
        previous = t->rt.channels[selected].control;
        huc_write(&t->rt, reg, value);
        huc_snapshot(&t->rt, &snap);
        if (t->n_states == t->cap_states)
            t->states = (HucStateEvent *)xgrow(t->states,
                                               &t->cap_states,
                                               sizeof *t->states);
        t->states[t->n_states].tick = e->vgmticks;
        t->states[t->n_states].source_event_id = (long)i;
        t->states[t->n_states].selected_channel = snap.selected;
        t->n_states++;
        if (reg == 4 && !(previous & 128) && (value & 128) &&
            snap.selected < 6) {
            ch = snap.selected;
            if (t->n_edges[ch] == t->cap_edges[ch]) {
                t->cap_edges[ch] =
                    t->cap_edges[ch] ? t->cap_edges[ch] * 2 : 16;
                t->edge_tick[ch] = (uint64_t *)realloc(
                    t->edge_tick[ch],
                    t->cap_edges[ch] * sizeof *t->edge_tick[ch]);
                t->edge_id[ch] = (long *)realloc(
                    t->edge_id[ch],
                    t->cap_edges[ch] * sizeof *t->edge_id[ch]);
            }
            t->edge_tick[ch][t->n_edges[ch]] = e->vgmticks;
            t->edge_id[ch][t->n_edges[ch]] = (long)i;
            t->n_edges[ch]++;
        }
        for (k = 0; k < n_affected; k++) {
            ch = affected[k];
            pending_snap[ch] = snap;
            pending_start[ch] = e->vgmticks;
            pending_id[ch] = (long)i;
        }
    }
    end = b->end_sample;
    if (t->rt.rate_hz > 0) {
        long target = (long)(((__int128)end * t->rt.rate_hz +
                              44099) / 44100);
        huc_advance(&t->rt, target - t->rt.native_frame);
    }
    for (ch = 0; ch < 6; ch++)
        huc_close(t, &pending_snap[ch], ch, pending_start[ch],
                  pending_id[ch], end, &t->rt);
    /* stable sort by (start, channel) */
    {
        size_t a, c;
        for (a = 0; a < t->n_segments; a++)
            for (c = a + 1; c < t->n_segments; c++)
                if (huc_seg_cmp(&t->segments[c],
                                &t->segments[a]) < 0) {
                    HucSegment tmp = t->segments[a];
                    t->segments[a] = t->segments[c];
                    t->segments[c] = tmp;
                }
        for (a = 0; a < t->n_segments; a++)
            t->segments[a].index = (long)a;
    }
    (void)end;
}

static int huc_segment_active(const HucSegment *s)
{
    int att[2];
    if (!(s->state.control & 128))
        return 0;
    huc_attenuation(s->state.control, s->state.balance,
                    s->global_balance, att);
    return att[0] < 31 || att[1] < 31;
}

/* VOLUME_TABLE of py/huc6280.py (float iteration, truncated). */
static void huc_volume_table(int table[32])
{
    double level = 65536.0 / 6.0 / 32.0;
    int i;
    for (i = 0; i < 31; i++) {
        table[i] = (int)level;
        level /= pow(10.0, 1.5 / 20.0);
    }
    table[31] = 0;
}

static void huc_add_pcm(Builder *b, const HucTrace *t, int device,
                        int channel, const HucSegment **active,
                        size_t n_active, long number)
{
    int table[32];
    uint64_t start, end;
    long *changes_at;
    long *changes_v;
    size_t i;
    PcmAsset *a;
    if (!n_active)
        return;
    start = active[0]->start;
    end = active[n_active - 1]->end;
    if (end <= start)
        return;
    huc_volume_table(table);
    changes_at = (long *)malloc(n_active * sizeof(long));
    changes_v = (long *)malloc(n_active * sizeof(long));
    if (b->n_assets == b->cap_assets)
        b->assets = (PcmAsset *)xgrow(b->assets, &b->cap_assets,
                                      sizeof *b->assets);
    a = &b->assets[b->n_assets++];
    memset(a, 0, sizeof *a);
    {
        char id[160];
        snprintf(id, sizeof id, "%s:dda:%d:%ld",
                 b->devices[device].device_id, channel, number);
        a->asset_id = nxstrdup(id);
    }
    a->device = device;
    a->start = start;
    a->end = end;
    a->rate_hz = 44100;
    a->rate_is_int = 1;
    for (i = 0; i < n_active; i++) {
        const HucSegment *s = active[i];
        int att[2];
        double gain;
        huc_attenuation(s->state.control, s->state.balance,
                        s->global_balance, att);
        gain = (double)(table[att[0]] + table[att[1]]) /
               (2.0 * table[0]);
        changes_at[i] = (long)s->start;
        changes_v[i] = py_round((s->state.dda - 16) * 2048 * gain);
    }
    /* zero-order hold over [start, end) */
    a->n_samples = (size_t)(end - start);
    a->cap_samples = a->n_samples;
    a->samples = (int32_t *)malloc(
        (a->n_samples ? a->n_samples : 1) * sizeof(int32_t));
    {
        uint64_t cursor = start;
        long value = changes_v[0];
        size_t out = 0, k;
        for (k = 0; k < n_active; k++) {
            uint64_t at = (uint64_t)changes_at[k];
            if (at < start)
                at = start;
            if (at > end)
                at = end;
            while (cursor < at) {
                a->samples[out++] = (int32_t)value;
                cursor++;
            }
            value = changes_v[k];
        }
        while (cursor < end) {
            a->samples[out++] = (int32_t)value;
            cursor++;
        }
        a->n_samples = out;
    }
    /* source ids: state events on this channel inside [start, end] */
    for (i = 0; i < t->n_states; i++) {
        const HucStateEvent *se = &t->states[i];
        if (se->tick >= start && se->tick <= end &&
            se->selected_channel == channel) {
            if (a->n_ids == a->cap_ids)
                a->source_ids = (long *)xgrow(a->source_ids,
                                              &a->cap_ids,
                                              sizeof *a->source_ids);
            a->source_ids[a->n_ids++] = se->source_event_id;
        }
    }
    {
        NStrBuf pb;
        nsb_init(&pb);
        nsb_adds(&pb, "[[\"source_encoding\", \"unsigned5_dda\"], "
                      "[\"channel\", ");
        nsb_addi(&pb, channel);
        nsb_adds(&pb, "], [\"source_level_and_stereo_attenuation_"
                      "curve\", [");
        for (i = 0; i < n_active; i++) {
            const HucSegment *s = active[i];
            int att[2];
            huc_attenuation(s->state.control, s->state.balance,
                            s->global_balance, att);
            if (i)
                nsb_adds(&pb, ", ");
            nsb_addc(&pb, '[');
            nsb_addi(&pb, (long long)s->start);
            nsb_adds(&pb, ", ");
            nsb_addi(&pb, s->state.dda);
            nsb_adds(&pb, ", ");
            nsb_addi(&pb, att[0]);
            nsb_adds(&pb, ", ");
            nsb_addi(&pb, att[1]);
            nsb_addc(&pb, ']');
        }
        nsb_adds(&pb, "]], [\"stereo_fold_down\", "
                      "\"mean_left_right_amplitude\"], "
                      "[\"reconstruction\", "
                      "\"original_sample_grid_zero_order_hold\"]]");
        a->params_json = pb.buf;
    }
    free(changes_at);
    free(changes_v);
}

static char *huc_voice_json(const HucTrace *t, int device_mode,
                            const HucSegment *s, int channel)
{
    const HucChannel *st = &s->state;
    NStrBuf pb;
    int i;
    nsb_init(&pb);
    nsb_adds(&pb, "[[\"waveform_u5\", [");
    for (i = 0; i < 32; i++) {
        if (i)
            nsb_adds(&pb, ", ");
        if (st->waveform[i] < 0)
            nsb_adds(&pb, "null");
        else
            nsb_addi(&pb, st->waveform[i]);
    }
    nsb_adds(&pb, "]], [\"waveform_known\", [");
    for (i = 0; i < 32; i++) {
        if (i)
            nsb_adds(&pb, ", ");
        nsb_adds(&pb, st->waveform_known[i] ? "true" : "false");
    }
    nsb_adds(&pb, "]], [\"waveform_id\", ");
    if (st->waveform_id < 0)
        nsb_adds(&pb, "null");
    else
        nsb_addi(&pb, st->waveform_id);
    nsb_adds(&pb, "], [\"noise_control\", ");
    nsb_addi(&pb, st->noise_control);
    nsb_adds(&pb, "], [\"native_noise_rate_hz\", ");
    if (t->clock_hz && device_mode == 1)
        nsb_add_double(&pb, t->clock_hz /
                                (64.0 * (32 - (st->noise_control &
                                               31))));
    else
        nsb_adds(&pb, "null");
    nsb_adds(&pb, "], [\"lfo_frequency\", ");
    nsb_addi(&pb, s->lfo_frequency);
    nsb_adds(&pb, "], [\"lfo_control\", ");
    nsb_addi(&pb, s->lfo_control);
    nsb_adds(&pb, "], [\"base_frequency_hz\", ");
    if (t->clock_hz && device_mode == 3)
        nsb_add_double(&pb, t->clock_hz /
                                (32.0 * (st->frequency
                                             ? st->frequency
                                             : 4096)));
    else
        nsb_adds(&pb, "null");
    nsb_adds(&pb, "]]");
    (void)channel;
    return pb.buf;
}

void nfm_huc6280_units_build(Builder *b, const NativeEvent *events,
                             size_t n_events)
{
    int has = 0;
    size_t i;
    int device, channel;
    HucTrace t;
    for (i = 0; i < n_events; i++)
        if (events[i].command == 0xB9)
            has = 1;
    if (!has)
        return;
    huc_analyze(b, events, n_events, &t);
    device = device_get(b, "huc6280", 0);
    for (channel = 0; channel < 6; channel++) {
        const HucSegment **active = NULL;
        size_t n_active = 0, cap_active = 0;
        long number = 0;
        size_t si;
        /* finish() as a loop over segment indices of this channel */
        for (si = 0; si <= t.n_segments; si++) {
            const HucSegment *seg =
                si < t.n_segments ? &t.segments[si] : NULL;
            int do_finish = 0, append = 0;
            if (seg && seg->channel != channel)
                continue;
            if (!seg) {
                do_finish = 1;
            } else if (!huc_segment_active(seg)) {
                do_finish = 1;
            } else {
                int retrigger = 0;
                if (n_active) {
                    const HucSegment *last = active[n_active - 1];
                    size_t ei;
                    for (ei = 0; ei < t.n_edges[channel]; ei++) {
                        uint64_t at = t.edge_tick[channel][ei];
                        long identity = t.edge_id[channel][ei];
                        if (last->start < at && at <= seg->start &&
                            (seg->start_event_id < 0 ||
                             identity <= seg->start_event_id))
                            retrigger = 1;
                    }
                    if (last->end != seg->start ||
                        huc_mode(&last->state, channel) !=
                            huc_mode(&seg->state, channel) ||
                        retrigger)
                        do_finish = 1;
                }
                append = 1;
            }
            if (do_finish && n_active) {
                const HucSegment *first = active[0];
                const HucSegment *last = active[n_active - 1];
                int mode = huc_mode(&first->state, channel);
                Unit *u;
                DCurve pitch;
                VCurve voice;
                NStrBuf vol;
                int last_tuple[3] = {0, 0, 0};
                int has_tuple = 0;
                size_t k;
                memset(&pitch, 0, sizeof pitch);
                memset(&voice, 0, sizeof voice);
                nsb_init(&vol);
                nsb_addc(&vol, '[');
                for (k = 0; k < n_active; k++) {
                    const HucSegment *s = active[k];
                    int att[2];
                    int tup[3];
                    char *vj;
                    int vi;
                    if (t.clock_hz && mode == 3 &&
                        !(channel < 2 && (s->lfo_control & 3)))
                        dcurve_add(&pitch, s->start, 1,
                                   t.clock_hz /
                                       (32.0 * (s->state.frequency
                                                    ? s->state
                                                          .frequency
                                                    : 4096)));
                    else
                        dcurve_add(&pitch, s->start, 0, 0);
                    huc_attenuation(s->state.control,
                                    s->state.balance,
                                    s->global_balance, att);
                    tup[0] = s->state.control & 31;
                    tup[1] = att[0];
                    tup[2] = att[1];
                    if (!has_tuple || memcmp(tup, last_tuple,
                                             sizeof tup) != 0) {
                        if (has_tuple)
                            nsb_adds(&vol, ", ");
                        nsb_addc(&vol, '[');
                        nsb_addi(&vol, (long long)s->start);
                        nsb_adds(&vol, ", [");
                        nsb_addi(&vol, tup[0]);
                        nsb_adds(&vol, ", ");
                        nsb_addi(&vol, tup[1]);
                        nsb_adds(&vol, ", ");
                        nsb_addi(&vol, tup[2]);
                        nsb_adds(&vol, "]]");
                        memcpy(last_tuple, tup, sizeof tup);
                        has_tuple = 1;
                    }
                    vj = huc_voice_json(&t, mode, s, channel);
                    vi = voice_intern(b, device,
                                      HUC_MODE_NAMES[mode], vj);
                    free(vj);
                    vcurve_add(&voice, s->start, vi);
                }
                nsb_addc(&vol, ']');
                if (b->n_units == b->cap_units)
                    b->units = (Unit *)xgrow(b->units,
                                             &b->cap_units,
                                             sizeof *b->units);
                u = &b->units[b->n_units++];
                memset(u, 0, sizeof *u);
                {
                    char id[160];
                    snprintf(id, sizeof id, "%s:%d:gate:%ld",
                             b->devices[device].device_id, channel,
                             number);
                    u->unit_id = nxstrdup(id);
                }
                u->device = device;
                u->section = mode == 2 ? "pcm_dda"
                                       : HUC_MODE_NAMES[mode];
                u->channel = channel;
                u->start = first->start;
                u->end = last->end;
                u->pitch = pitch;
                u->voice = voice;
                u->volume_json = vol.buf;
                u->role = mode == 2 ? "pcm"
                                    : mode == 1 ? "noise" : "melody";
                /* identities: device controls with channel None
                 * or this channel inside [start, end] */
                for (i = 0; i < b->n_controls; i++) {
                    Control *c = &b->controls[i];
                    if (c->device != device)
                        continue;
                    if (c->channel >= 0 && c->channel != channel)
                        continue;
                    if (c->sample < u->start || c->sample > u->end)
                        continue;
                    int_push(&u->cids, &u->n_cids, &u->cap_cids,
                             (int)i);
                }
                {
                    NStrBuf ib;
                    nsb_init(&ib);
                    nsb_addc(&ib, '[');
                    for (k = 0; k < n_active; k++) {
                        if (k)
                            nsb_adds(&ib, ", ");
                        nsb_addi(&ib, active[k]->index);
                    }
                    nsb_addc(&ib, ']');
                    u->source_indices_json = ib.buf;
                }
                {
                    Pj pj;
                    int any_lfo = 0;
                    for (k = 0; k < n_active; k++)
                        if (active[k]->lfo_control & 3)
                            any_lfo = 1;
                    pj_init(&pj);
                    pj_str(&pj, "boundary_origin",
                           "source_audibility_or_mode_transition");
                    pj_str(&pj, "volume_domain",
                           "native_control_level_and_left_right_"
                           "attenuation");
                    pj_bool(&pj, "dda_samples_retained_in_"
                                 "control_ids",
                            mode == 2);
                    pj_bool(&pj, "lfo_pitch_phase_unmodeled",
                            any_lfo);
                    if (b->score_boundaries && mode == 3) {
                        /* _unit_score_boundaries of
                         * py/native_huc6280.py: segment-state
                         * judgments over this unit's segments. */
                        ScbList sb;
                        size_t k2;
                        memset(&sb, 0, sizeof sb);
                        for (k2 = 1; k2 < n_active; k2++) {
                            const HucSegment *cur = active[k2];
                            const HucSegment *prev =
                                active[k2 - 1];
                            const char *reasons[3];
                            size_t nr = 0;
                            int att_cur[2], att_prev[2];
                            double eff_cur, eff_prev;
                            if (cur->state.frequency !=
                                prev->state.frequency)
                                reasons[nr++] = "pitch_write";
                            if (cur->state.waveform_id !=
                                    prev->state.waveform_id ||
                                memcmp(cur->state.waveform,
                                       prev->state.waveform,
                                       sizeof cur->state.waveform) !=
                                    0)
                                reasons[nr++] = "settings_change";
                            huc_attenuation(cur->state.control,
                                            cur->state.balance,
                                            cur->global_balance,
                                            att_cur);
                            huc_attenuation(prev->state.control,
                                            prev->state.balance,
                                            prev->global_balance,
                                            att_prev);
                            eff_cur = (pow(10.0, -1.5 * att_cur[0] /
                                                     20.0) +
                                       pow(10.0, -1.5 * att_cur[1] /
                                                     20.0)) /
                                      2;
                            eff_prev = (pow(10.0, -1.5 * att_prev[0] /
                                                      20.0) +
                                        pow(10.0, -1.5 * att_prev[1] /
                                                      20.0)) /
                                       2;
                            if (eff_cur > eff_prev)
                                reasons[nr++] = "volume_rise";
                            if (nr)
                                scb_add(&sb, cur->start, reasons,
                                       nr);
                        }
                        scb_sort(&sb);
                        if (sb.n)
                            pj_score_boundaries(&pj, &sb);
                        scb_free(&sb);
                    }
                    u->params_json = pj_finish(&pj);
                }
                if (mode == 2)
                    huc_add_pcm(b, &t, device, channel, active,
                                n_active, number);
                number++;
                n_active = 0;
            }
            if (append) {
                if (n_active == cap_active)
                    active = (const HucSegment **)xgrow(
                        active, &cap_active, sizeof *active);
                active[n_active++] = seg;
            }
        }
        free(active);
    }
    free(t.segments);
    free(t.states);
    free(t.rt.waveforms);
    for (channel = 0; channel < 6; channel++) {
        free(t.edge_tick[channel]);
        free(t.edge_id[channel]);
    }
}

/* NES APU builder: appended below (kept as a separate section). */

/* ------------------------------------------------------------------ */
/* NES APU (py/nesapu.py Runtime + analyze + _dpcm_slices,       */
/* native_nesapu.add_units, native_pcm.add_nes_pcm).              */
/* ------------------------------------------------------------------ */

static const int NES_LENGTH_TABLE[32] = {
    10, 254, 20, 2, 40, 4, 80, 6, 160, 8, 60, 10, 14, 12, 26, 14,
    12, 16, 24, 18, 48, 20, 96, 22, 192, 24, 72, 26, 16, 28, 32, 30
};
static const int NES_NOISE_PERIODS[16] = {
    4, 8, 16, 32, 64, 96, 128, 160, 202, 254, 380, 508, 762, 1016,
    2034, 4068
};
static const int NES_DMC_RATES[16] = {
    428, 380, 340, 320, 286, 254, 226, 214, 190, 160, 142, 128, 106,
    84, 72, 54
};
/* (offset, quarter, half) per frame step, modes 0 and 1 */
static const int NES_FRAME_STEPS[2][5][3] = {
    {{7457, 1, 0}, {14913, 1, 1}, {22371, 1, 0}, {29828, 1, 1},
     {0, 0, 0}},
    {{7457, 1, 0}, {14913, 1, 1}, {22371, 1, 0}, {29828, 0, 0},
     {37281, 1, 1}}
};
static const int NES_FRAME_LEN[2] = {29828, 37281};
static const int NES_FRAME_NSTEPS[2] = {4, 5};

typedef struct {
    int divider, decay, start;
} NesEnv;

static void nes_env_clock(NesEnv *e, int param, int loop)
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

static int nes_sweep_target(const NesPulse *p)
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

static int nes_sweep_muted(const NesPulse *p)
{
    return p->period < 8 || nes_sweep_target(p) > 0x7FF;
}

static void nes_pulse_sweep_clock(NesPulse *p, int ones_complement)
{
    if (p->sweep_reload) {
        p->sweep_divider = (p->sweep >> 4) & 7;
        p->sweep_reload = 0;
    } else if (p->sweep_divider > 0) {
        p->sweep_divider -= 1;
    } else {
        p->sweep_divider = (p->sweep >> 4) & 7;
        if ((p->sweep & 128) && (p->sweep & 7) &&
            !nes_sweep_muted(p)) {
            int target = nes_sweep_target(p);
            if ((p->sweep & 8) && ones_complement)
                target -= 1;
            p->period = target;
        }
    }
}

static int nes_pulse_volume(const NesPulse *p)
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
    int channel, kind;   /* kind: 0 pulse, 1 triangle, 2 noise, 3 fds */
    int audible, period, duty, volume, lfsr_mode, noise_period_index;
    int control, sweep, wave_id;
    double mod_ratio;
} NesView;

static int nes_view_eq(const NesView *a, const NesView *b)
{
    return a->channel == b->channel && a->kind == b->kind &&
           a->audible == b->audible && a->period == b->period &&
           a->duty == b->duty && a->volume == b->volume &&
           a->lfsr_mode == b->lfsr_mode &&
           a->noise_period_index == b->noise_period_index &&
           a->control == b->control && a->sweep == b->sweep &&
           a->wave_id == b->wave_id && a->mod_ratio == b->mod_ratio;
}

typedef struct {
    uint64_t vgmticks;
    int address, length_bytes, rate_index, loop, level;
} NesDpcmEvent;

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
    NesDpcmEvent *dpcm_events;
    size_t n_dpcm, cap_dpcm;
    NesFds fds;
    int (*fds_waves)[64];
    size_t n_fds_waves, cap_fds_waves;
} NesRuntime;

static double nes_fds_pitch_ratio(int counter, int gain)
{
    int temp = counter * gain;
    if ((temp & 0x0F) && !(temp & 0x800))
        temp += 0x20;
    temp += 0x400;
    temp = (temp >> 4) & 0xFF;
    return temp / 64.0;
}

static int nes_fds_wave_id(NesRuntime *r)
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

static int nes_fds_env_period(const NesRuntime *r, int control)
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

static void nes_fds_schedule_env(NesRuntime *r, int which,
                                 double from_cycle)
{
    NesFds *fds = &r->fds;
    int control = which == 0 ? fds->vol_control : fds->mod_control;
    int period = nes_fds_env_period(r, control);
    if (which == 0)
        fds->vol_next = period < 0 ? INFINITY
                                   : from_cycle + period;
    else
        fds->mod_next = period < 0 ? INFINITY
                                   : from_cycle + period;
}

static void nes_fds_schedule_carry(NesRuntime *r, double from_cycle)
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

static void nes_fds_tick_env(NesRuntime *r, int which)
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
    period = nes_fds_env_period(r, control);
    if (which == 0)
        fds->vol_next = period < 0 ? INFINITY
                                   : fds->vol_next + period;
    else
        fds->mod_next = period < 0 ? INFINITY
                                   : fds->mod_next + period;
}

static void nes_fds_carry(NesRuntime *r)
{
    static const int steps[8] = {0, 1, 2, 4, 0, -4, -2, -1};
    static const int is_none[8] = {0, 0, 0, 0, 1, 0, 0, 0};
    NesFds *fds = &r->fds;
    long ticks = py_round((fds->carry_next - fds->mod_base) / 16);
    int entry, step;
    fds->mod_acc = (int)((fds->mod_acc + fds->mod_freq * ticks) &
                         0x3FFFF);
    entry = fds->mod_table[(fds->mod_acc >> 13) & 31];
    step = steps[entry];
    if (is_none[entry]) {
        fds->mod_counter = 0;
    } else {
        int v = fds->mod_counter + step + 64;
        v = ((v % 128) + 128) % 128;
        fds->mod_counter = v - 64;
    }
    nes_fds_schedule_carry(r, fds->carry_next);
}

static double nes_fds_next_at(const NesRuntime *r)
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

static void nes_fds_process(NesRuntime *r, double at_cycle)
{
    if (r->fds.vol_next <= at_cycle)
        nes_fds_tick_env(r, 0);
    if (r->fds.mod_next <= at_cycle)
        nes_fds_tick_env(r, 1);
    if (r->fds.carry_next <= at_cycle)
        nes_fds_carry(r);
}

static void nes_clock_quarter(NesRuntime *r)
{
    int i;
    for (i = 0; i < 2; i++)
        nes_env_clock(&r->pulses[i].envelope,
                      r->pulses[i].control & 15,
                      (r->pulses[i].control & 32) != 0);
    nes_env_clock(&r->noise_envelope, r->noise_control & 15,
                  (r->noise_control & 32) != 0);
    if (r->tri_reload)
        r->tri_linear = r->tri_reload_value;
    else if (r->tri_linear > 0)
        r->tri_linear -= 1;
    if (!(r->tri_control & 128))
        r->tri_reload = 0;
}

static void nes_clock_half(NesRuntime *r)
{
    int i;
    for (i = 0; i < 2; i++) {
        if (!(r->pulses[i].control & 32) && r->pulses[i].length > 0)
            r->pulses[i].length -= 1;
        nes_pulse_sweep_clock(&r->pulses[i], i == 0);
    }
    if (!(r->tri_control & 128) && r->tri_length > 0)
        r->tri_length -= 1;
    if (!(r->noise_control & 32) && r->noise_length > 0)
        r->noise_length -= 1;
}

static double nes_cycle(const NesRuntime *r, uint64_t vgmticks)
{
    return r->clock_hz ? vgmticks * r->clock_hz / 44100.0 : 0.0;
}

typedef struct {
    int channel;
    uint64_t start, end;
    long start_event_id, end_event_id;
    NesView state;
    long index;
} NesSegment;

typedef struct {
    NesRuntime rt;
    long clock_hz;
    /* pending checkpoints per channel 0..4 */
    int has_pending[5];
    uint64_t pending_start[5];
    long pending_id[5];
    NesView pending_view[5];
    NesSegment *segments;
    size_t n_segments, cap_segments;
    /* writes (register, value, tick, source_event_id) */
    int *w_reg;
    int *w_value;
    uint64_t *w_tick;
    long *w_event;
    size_t n_writes, cap_writes;
    /* retriggers per channel: ticks */
    uint64_t *retrig[4];
    size_t n_retrig[4], cap_retrig[4];
    /* dpcm slices (cells not modelled) */
    uint64_t *slice_start, *slice_end;
    long *slice_volume, *slice_event;
    size_t n_slices, cap_slices;
} NesTrace;

static void nes_checkpoint(NesTrace *t, uint64_t sample, long event_id)
{
    NesRuntime *r = &t->rt;
    NesView views[5];
    int n_views = 0, i;
    for (i = 0; i < 2; i++) {
        NesView *v = &views[n_views++];
        int volume = nes_pulse_volume(&r->pulses[i]);
        v->channel = i;
        v->kind = 0;
        v->audible = r->pulses[i].length > 0 &&
                     !nes_sweep_muted(&r->pulses[i]) && volume > 0;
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
        NesView *v = &views[n_views++];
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
        NesView *v = &views[n_views++];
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
        static const double master[4] = {1.0, 2.0 / 3, 2.0 / 4,
                                         2.0 / 5};
        NesView *v = &views[n_views++];
        int gain = r->fds.vol_gain < 32 ? r->fds.vol_gain : 32;
        long volume = py_round(15 * (gain / 32.0) *
                               master[r->fds.master_volume]);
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
        v->wave_id = nes_fds_wave_id(r);
        v->mod_ratio = nes_fds_pitch_ratio(r->fds.mod_counter,
                                           r->fds.mod_gain);
    }
    for (i = 0; i < n_views; i++) {
        NesView *v = &views[i];
        int ch = v->channel;
        if (!t->has_pending[ch]) {
            t->has_pending[ch] = 1;
            t->pending_start[ch] = sample;
            t->pending_id[ch] = event_id;
            t->pending_view[ch] = *v;
        } else if (!nes_view_eq(&t->pending_view[ch], v)) {
            if (sample > t->pending_start[ch]) {
                NesSegment *s;
                if (t->n_segments == t->cap_segments)
                    t->segments = (NesSegment *)xgrow(
                        t->segments, &t->cap_segments,
                        sizeof *t->segments);
                s = &t->segments[t->n_segments++];
                s->channel = ch;
                s->start = t->pending_start[ch];
                s->end = sample;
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

static void nes_advance_to(NesTrace *t, double cycle)
{
    NesRuntime *r = &t->rt;
    while (r->clock_hz) {
        double frame_at = r->frame_start +
                          NES_FRAME_STEPS[r->frame_mode]
                                         [r->frame_step][0];
        double fds_at = nes_fds_next_at(r);
        double min_at = frame_at < fds_at ? frame_at : fds_at;
        long sample;
        if (min_at > cycle)
            break;
        if (fds_at <= frame_at) {
            nes_fds_process(r, fds_at);
            sample = py_round(fds_at * 44100 / r->clock_hz);
            nes_checkpoint(t, (uint64_t)sample, -1);
            continue;
        }
        {
            const int *step =
                NES_FRAME_STEPS[r->frame_mode][r->frame_step];
            if (step[1])
                nes_clock_quarter(r);
            if (step[2])
                nes_clock_half(r);
            sample = py_round(frame_at * 44100 / r->clock_hz);
            nes_checkpoint(t, (uint64_t)sample, -1);
            r->frame_step += 1;
            if (r->frame_step ==
                NES_FRAME_NSTEPS[r->frame_mode]) {
                r->frame_step = 0;
                r->frame_start += NES_FRAME_LEN[r->frame_mode];
            }
        }
    }
}

static void nes_write(NesTrace *t, int reg, int value,
                      uint64_t vgmticks)
{
    NesRuntime *r = &t->rt;
    if (reg < 4 || (reg >= 4 && reg < 8)) {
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
                p->length = NES_LENGTH_TABLE[value >> 3];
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
            r->tri_length = NES_LENGTH_TABLE[value >> 3];
        r->tri_reload = 1;
    } else if (reg == 12) {
        r->noise_control = value;
    } else if (reg == 14) {
        r->noise_mode_period = value;
    } else if (reg == 15) {
        if (r->status & 8)
            r->noise_length = NES_LENGTH_TABLE[value >> 3];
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
                NesDpcmEvent *ev;
                r->dmc_bytes_remaining = r->dmc_length * 16 + 1;
                if (r->n_dpcm == r->cap_dpcm)
                    r->dpcm_events = (NesDpcmEvent *)xgrow(
                        r->dpcm_events, &r->cap_dpcm,
                        sizeof *r->dpcm_events);
                ev = &r->dpcm_events[r->n_dpcm++];
                ev->vgmticks = vgmticks;
                ev->address = 0xC000 + r->dmc_address * 64;
                ev->length_bytes = (int)r->dmc_bytes_remaining;
                ev->rate_index = r->dmc_control & 15;
                ev->loop = (r->dmc_control & 64) != 0;
                ev->level = r->dmc_level;
            }
        } else {
            r->dmc_bytes_remaining = 0;
        }
    } else if (reg == 23) {
        r->frame_mode = (value & 128) ? 1 : 0;
        r->frame_start = nes_cycle(r, vgmticks);
        r->frame_step = 0;
        if (value & 128) {
            nes_clock_quarter(r);
            nes_clock_half(r);
        }
    }
}

static void nes_write_fds(NesRuntime *r, int reg, int value,
                          uint64_t vgmticks)
{
    NesFds *fds = &r->fds;
    double cycle;
    fds->seen = 1;
    cycle = nes_cycle(r, vgmticks);
    if (reg >= 0x40 && reg <= 0x7F) {
        if (fds->wave_write_enable)
            fds->wave[reg - 0x40] = value & 63;
        return;
    }
    if (reg == 0x20) {
        fds->vol_control = value;
        if (value & 0x80)
            fds->vol_gain = value & 0x3F;
        nes_fds_schedule_env(r, 0, cycle);
    } else if (reg == 0x22) {
        fds->freq = (fds->freq & 0xF00) | value;
    } else if (reg == 0x23) {
        fds->freq = (fds->freq & 0xFF) | ((value & 0x0F) << 8);
        fds->freq_high = value;
        nes_fds_schedule_env(r, 0, cycle);
        nes_fds_schedule_env(r, 1, cycle);
        nes_fds_schedule_carry(r, cycle);
    } else if (reg == 0x24) {
        fds->mod_control = value;
        if (value & 0x80)
            fds->mod_gain = value & 0x3F;
        nes_fds_schedule_env(r, 1, cycle);
    } else if (reg == 0x25) {
        int counter = value & 0x7F;
        fds->mod_counter = counter >= 64 ? counter - 128 : counter;
    } else if (reg == 0x26) {
        fds->mod_freq = (fds->mod_freq & 0xF00) | value;
        nes_fds_schedule_carry(r, cycle);
    } else if (reg == 0x27) {
        fds->mod_freq = (fds->mod_freq & 0xFF) | ((value & 0x0F) << 8);
        fds->mod_high = value;
        if (value & 0x80)
            fds->mod_acc &= 0x3E000;
        nes_fds_schedule_carry(r, cycle);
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
        nes_fds_schedule_env(r, 0, cycle);
        nes_fds_schedule_env(r, 1, cycle);
    }
}

static int nes_seg_cmp(const void *a, const void *b)
{
    const NesSegment *x = (const NesSegment *)a,
                     *y = (const NesSegment *)b;
    if (x->channel != y->channel)
        return x->channel - y->channel;
    if (x->start != y->start)
        return x->start < y->start ? -1 : 1;
    return 0;
}

/* DPCM sample memory image (nesapu._sample_memory). */
typedef struct {
    uint8_t *memory;       /* 0x10000 bytes, 0-filled */
    uint8_t *covered;
} NesMemory;

static void nes_memory_build(Builder *b, const NativeEvent *events,
                             size_t n_events, NesMemory *m)
{
    size_t i;
    m->memory = (uint8_t *)calloc(0x10000, 1);
    m->covered = (uint8_t *)calloc(0x10000, 1);
    for (i = 0; i < n_events; i++) {
        size_t pos = events[i].address;
        uint32_t size;
        int start, off;
        if (events[i].command != 0x67)
            continue;
        if (b->raw[pos + 2] < 0xC0 || b->raw[pos + 2] > 0xC2)
            continue;
        size = (uint32_t)b->raw[pos + 3] |
               ((uint32_t)b->raw[pos + 4] << 8) |
               ((uint32_t)b->raw[pos + 5] << 16) |
               ((uint32_t)b->raw[pos + 6] << 24);
        if (size < 2)
            continue;
        start = b->raw[pos + 7] | (b->raw[pos + 8] << 8);
        for (off = 0; off + 9 < (long)size + 7 && off + 2 < (long)size;
             off++) {
            long at = start + off;
            long mapped = at <= 0xFFFF ? at : 0x8000 + at - 0x10000;
            if (pos + 9 + off >= b->raw_size)
                break;
            m->memory[mapped] = b->raw[pos + 9 + off];
            m->covered[mapped] = 1;
        }
    }
}

static void nes_dpcm_slices(Builder *b, NesTrace *t,
                            const NativeEvent *events,
                            size_t n_events)
{
    NesRuntime *r = &t->rt;
    NesMemory mem;
    size_t i;
    if (!r->n_dpcm || !t->clock_hz)
        return;
    nes_memory_build(b, events, n_events, &mem);
    for (i = 0; i < r->n_dpcm; i++) {
        const NesDpcmEvent *ev = &r->dpcm_events[i];
        double rate_hz = t->clock_hz /
                         (double)NES_DMC_RATES[ev->rate_index];
        long total_bits = (long)ev->length_bytes * 8;
        uint64_t start = ev->vgmticks;
        uint64_t natural = start + (uint64_t)py_round(
                                       total_bits * 44100 / rate_hz);
        uint64_t cut = b->end_sample, end;
        int any_covered = 0;
        int32_t *levels;
        uint64_t at;
        if (i + 1 < r->n_dpcm)
            cut = cut < r->dpcm_events[i + 1].vgmticks
                      ? cut
                      : r->dpcm_events[i + 1].vgmticks;
        {
            size_t wi;
            for (wi = 0; wi < t->n_writes; wi++) {
                uint64_t dt;
                if (t->w_reg[wi] != 21 || (t->w_value[wi] & 16))
                    continue;
                dt = t->w_tick[wi];
                if (start < dt && dt < cut) {
                    cut = dt;
                    break;
                }
            }
        }
        end = ev->loop ? cut : (natural < cut ? natural : cut);
        if (end <= start)
            continue;
        {
            long k;
            for (k = 0; k < ev->length_bytes; k++) {
                long addr = (long)ev->address + k;
                long mapped = addr <= 0xFFFF
                                  ? addr
                                  : 0x8000 + addr - 0x10000;
                if (mem.covered[mapped])
                    any_covered = 1;
            }
        }
        if (!any_covered)
            continue;
        /* decoded levels (cache key is (address, length, level);
         * songs rarely repeat triggers, decode directly) */
        levels = (int32_t *)malloc(
            (total_bits ? total_bits : 1) * sizeof(int32_t));
        {
            long level = ev->level, n = 0, k;
            for (k = 0; k < ev->length_bytes; k++) {
                long addr = (long)ev->address + k;
                long mapped = addr <= 0xFFFF
                                  ? addr
                                  : 0x8000 + addr - 0x10000;
                int byte = mem.memory[mapped];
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
            uint64_t slice_end = at + 735 < end ? at + 735 : end;
            double bit_a = (at - start) * rate_hz / 44100;
            double bit_b = (slice_end - start) * rate_hz / 44100;
            long peak = 0, lo;
            if (ev->loop) {
                double span;
                long count, j;
                bit_a = fmod(bit_a, (double)total_bits);
                bit_b = bit_a + (slice_end - at) * rate_hz / 44100;
                lo = (long)bit_a;
                span = bit_b - bit_a;
                count = (long)span;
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
            if (t->n_slices == t->cap_slices) {
                t->cap_slices =
                    t->cap_slices ? t->cap_slices * 2 : 16;
                t->slice_start = (uint64_t *)realloc(
                    t->slice_start,
                    t->cap_slices * sizeof *t->slice_start);
                t->slice_end = (uint64_t *)realloc(
                    t->slice_end,
                    t->cap_slices * sizeof *t->slice_end);
                t->slice_volume = (long *)realloc(
                    t->slice_volume,
                    t->cap_slices * sizeof *t->slice_volume);
                t->slice_event = (long *)realloc(
                    t->slice_event,
                    t->cap_slices * sizeof *t->slice_event);
            }
            t->slice_start[t->n_slices] = at;
            t->slice_end[t->n_slices] = slice_end;
            t->slice_volume[t->n_slices] =
                py_round(peak * 15 / 127.0);
            t->slice_event[t->n_slices] = (long)i;
            t->n_slices++;
            at = slice_end;
        }
        free(levels);
    }
    free(mem.memory);
    free(mem.covered);
}

static void nes_analyze(Builder *b, const NativeEvent *events,
                        size_t n_events, NesTrace *t)
{
    uint32_t clock_raw;
    size_t i;
    int has_4015 = 0;
    memset(t, 0, sizeof *t);
    clock_raw = native_field(b, 0x84, 4, 0x161);
    t->clock_hz = (long)(clock_raw & 0x3FFFFFFFu);
    t->rt.clock_hz = t->clock_hz;
    t->rt.fds.vol_control = 0x80;
    t->rt.fds.mod_control = 0x80;
    t->rt.fds.vol_next = INFINITY;
    t->rt.fds.mod_next = INFINITY;
    t->rt.fds.carry_next = INFINITY;
    for (i = 0; i < n_events; i++)
        if (events[i].command == 0xB4 &&
            b->raw[events[i].address + 1] == 21)
            has_4015 = 1;
    if (!has_4015)
        t->rt.status = 0x0F;
    nes_checkpoint(t, 0, -1);
    for (i = 0; i < n_events; i++) {
        const NativeEvent *e = &events[i];
        size_t pos = e->address;
        int reg, value;
        nes_advance_to(t, t->clock_hz
                              ? e->vgmticks * t->clock_hz / 44100.0
                              : 0.0);
        if (e->command != 0xB4)
            continue;
        reg = b->raw[pos + 1];
        value = b->raw[pos + 2];
        if (t->n_writes == t->cap_writes) {
            t->cap_writes =
                t->cap_writes ? t->cap_writes * 2 : 16;
            t->w_reg = (int *)realloc(
                t->w_reg, t->cap_writes * sizeof *t->w_reg);
            t->w_value = (int *)realloc(
                t->w_value, t->cap_writes * sizeof *t->w_value);
            t->w_tick = (uint64_t *)realloc(
                t->w_tick, t->cap_writes * sizeof *t->w_tick);
            t->w_event = (long *)realloc(
                t->w_event, t->cap_writes * sizeof *t->w_event);
        }
        t->w_reg[t->n_writes] = reg;
        t->w_value[t->n_writes] = value;
        t->w_tick[t->n_writes] = e->vgmticks;
        t->w_event[t->n_writes] = (long)i;
        t->n_writes++;
        if ((reg >= 0x20 && reg <= 0x2A) ||
            (reg >= 0x40 && reg <= 0x7F)) {
            nes_write_fds(&t->rt, reg, value, e->vgmticks);
            nes_checkpoint(t, e->vgmticks, (long)i);
            continue;
        }
        if (reg >= 0x2B && reg <= 0x2F)
            continue;
        if (reg == 3 || reg == 7 || reg == 11 || reg == 15) {
            int ch = reg / 4;
            if (t->n_retrig[ch] == t->cap_retrig[ch]) {
                t->cap_retrig[ch] =
                    t->cap_retrig[ch] ? t->cap_retrig[ch] * 2 : 16;
                t->retrig[ch] = (uint64_t *)realloc(
                    t->retrig[ch],
                    t->cap_retrig[ch] * sizeof *t->retrig[ch]);
            }
            t->retrig[ch][t->n_retrig[ch]++] = e->vgmticks;
        }
        nes_write(t, reg, value, e->vgmticks);
        if (reg == 3 || reg == 7 || reg == 11 || reg == 15) {
            int ch = reg / 4;
            if (t->has_pending[ch]) {
                if (e->vgmticks > t->pending_start[ch]) {
                    NesSegment *s;
                    if (t->n_segments == t->cap_segments)
                        t->segments = (NesSegment *)xgrow(
                            t->segments, &t->cap_segments,
                            sizeof *t->segments);
                    s = &t->segments[t->n_segments++];
                    s->channel = ch;
                    s->start = t->pending_start[ch];
                    s->end = e->vgmticks;
                    s->start_event_id = t->pending_id[ch];
                    s->end_event_id = (long)i;
                    s->state = t->pending_view[ch];
                }
                /* refresh the pending view from current state */
                {
                    /* recompute the channel's view via a
                     * checkpoint into a scratch pending: emulate
                     * Python's views() lookup directly. */
                    NesView cur;
                    int found = 0;
                    /* build views and pick this channel */
                    NesRuntime *r = &t->rt;
                    if (ch < 2) {
                        int volume = nes_pulse_volume(&r->pulses[ch]);
                        cur.channel = ch;
                        cur.kind = 0;
                        cur.audible = r->pulses[ch].length > 0 &&
                                      !nes_sweep_muted(
                                          &r->pulses[ch]) &&
                                      volume > 0;
                        cur.period = r->pulses[ch].period;
                        cur.duty = r->pulses[ch].control >> 6;
                        cur.volume = volume;
                        cur.lfsr_mode = 0;
                        cur.noise_period_index = 0;
                        cur.control = r->pulses[ch].control;
                        cur.sweep = r->pulses[ch].sweep;
                        cur.wave_id = -1;
                        cur.mod_ratio = 1.0;
                        found = 1;
                    } else if (ch == 2) {
                        cur.channel = 2;
                        cur.kind = 1;
                        cur.audible = r->tri_length > 0 &&
                                      r->tri_linear > 0;
                        cur.period = r->tri_period;
                        cur.duty = 0;
                        cur.volume = 15;
                        cur.lfsr_mode = 0;
                        cur.noise_period_index = 0;
                        cur.control = r->tri_control;
                        cur.sweep = 0;
                        cur.wave_id = -1;
                        cur.mod_ratio = 1.0;
                        found = 1;
                    } else if (ch == 3) {
                        int volume = (r->noise_control & 16)
                                         ? (r->noise_control & 15)
                                         : r->noise_envelope.decay;
                        cur.channel = 3;
                        cur.kind = 2;
                        cur.audible = r->noise_length > 0 &&
                                      volume > 0;
                        cur.period = 0;
                        cur.duty = 0;
                        cur.volume = volume;
                        cur.lfsr_mode =
                            (r->noise_mode_period & 128) ? 1 : 0;
                        cur.noise_period_index =
                            r->noise_mode_period & 15;
                        cur.control = r->noise_control;
                        cur.sweep = r->noise_mode_period;
                        cur.wave_id = -1;
                        cur.mod_ratio = 1.0;
                        found = 1;
                    }
                    if (found) {
                        t->pending_start[ch] = e->vgmticks;
                        t->pending_id[ch] = (long)i;
                        t->pending_view[ch] = cur;
                    }
                }
            }
        }
        nes_checkpoint(t, e->vgmticks, (long)i);
    }
    nes_advance_to(t, t->clock_hz
                          ? b->end_sample * t->clock_hz / 44100.0
                          : 0.0);
    {
        int ch;
        for (ch = 0; ch < 5; ch++) {
            if (t->has_pending[ch] &&
                b->end_sample > t->pending_start[ch]) {
                NesSegment *s;
                if (t->n_segments == t->cap_segments)
                    t->segments = (NesSegment *)xgrow(
                        t->segments, &t->cap_segments,
                        sizeof *t->segments);
                s = &t->segments[t->n_segments++];
                s->channel = ch;
                s->start = t->pending_start[ch];
                s->end = b->end_sample;
                s->start_event_id = t->pending_id[ch];
                s->end_event_id = -1;
                s->state = t->pending_view[ch];
            }
        }
    }
    qsort(t->segments, t->n_segments, sizeof *t->segments,
          nes_seg_cmp);
    {
        size_t k;
        for (k = 0; k < t->n_segments; k++)
            t->segments[k].index = (long)k;
    }
    /* FDS wave-id compaction over the sorted segments */
    {
        int *remap = NULL;
        size_t n_remap = 0, cap_remap = 0, k;
        int (*waves)[64] = NULL;
        size_t n_waves = 0, cap_waves = 0;
        for (k = 0; k < t->n_segments; k++) {
            NesSegment *s = &t->segments[k];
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
                memcpy(waves[n_waves++],
                       t->rt.fds_waves[old], sizeof *waves);
            }
            s->state.wave_id = j;
        }
        free(t->rt.fds_waves);
        t->rt.fds_waves = waves;
        t->rt.n_fds_waves = n_waves;
        t->rt.cap_fds_waves = cap_waves;
        free(remap);
    }
    nes_dpcm_slices(b, t, events, n_events);
}

static double nes_pitch_hz(const NesTrace *t, const NesView *v)
{
    if (!t->clock_hz)
        return 0;
    if (v->kind == 2)
        return t->clock_hz /
               (double)NES_NOISE_PERIODS[v->noise_period_index];
    if (v->kind == 3)
        return t->clock_hz * v->period * v->mod_ratio / 4194304.0;
    return t->clock_hz /
           ((v->kind == 0 ? 16.0 : 32.0) * (v->period + 1));
}

static char *nes_voice_json(const NesTrace *t, const NesView *v)
{
    NStrBuf pb;
    nsb_init(&pb);
    if (v->kind == 0) {
        nsb_adds(&pb, "[[\"duty\", ");
        nsb_addi(&pb, v->duty);
        nsb_adds(&pb, "]]");
    } else if (v->kind == 2) {
        nsb_adds(&pb, "[[\"lfsr_mode\", ");
        nsb_addi(&pb, v->lfsr_mode);
        nsb_adds(&pb, "]]");
    } else if (v->kind == 3) {
        int i;
        nsb_adds(&pb, "[[\"wave_id\", ");
        nsb_addi(&pb, v->wave_id);
        nsb_adds(&pb, "], [\"waveform_u6\", [");
        for (i = 0; i < 64; i++) {
            if (i)
                nsb_adds(&pb, ", ");
            nsb_addi(&pb, t->rt.fds_waves[v->wave_id][i]);
        }
        nsb_adds(&pb, "]]]");
    } else {
        nsb_adds(&pb, "[[\"waveform\", \"triangle\"]]");
    }
    return pb.buf;
}

/* The memory image needs the event list; nes_add_pcm is therefore
 * driven from nfm_nesapu_units_build with events available. */
static void nes_add_pcm_full(Builder *b, NesTrace *t, int device,
                             const NativeEvent *events,
                             size_t n_events)
{
    NesRuntime *r = &t->rt;
    NesMemory mem;
    size_t i;
    if (!r->n_dpcm || !t->clock_hz)
        return;
    nes_memory_build(b, events, n_events, &mem);
    for (i = 0; i < r->n_dpcm; i++) {
        const NesDpcmEvent *ev = &r->dpcm_events[i];
        double rate = t->clock_hz /
                      (double)NES_DMC_RATES[ev->rate_index];
        long count = (long)ev->length_bytes * 8;
        uint64_t start = ev->vgmticks;
        uint64_t end = b->end_sample;
        long bits, level, bit;
        int any_missing = 0;
        PcmAsset *a;
        if (i + 1 < r->n_dpcm)
            end = end < r->dpcm_events[i + 1].vgmticks
                      ? end
                      : r->dpcm_events[i + 1].vgmticks;
        {
            size_t wi;
            for (wi = 0; wi < t->n_writes; wi++) {
                if (t->w_reg[wi] == 21 && !(t->w_value[wi] & 16) &&
                    t->w_tick[wi] > start && t->w_tick[wi] < end)
                    end = t->w_tick[wi];
            }
        }
        if (!ev->loop) {
            uint64_t natural = start + (uint64_t)py_round(
                                           count * 44100 / rate);
            if (natural < end)
                end = natural;
        }
        {
            long k, missing = 0;
            for (k = 0; k < ev->length_bytes; k++) {
                long addr = 0x8000 +
                            ((ev->address + k - 0x8000) & 0x7FFF);
                if (!mem.covered[addr])
                    missing++;
            }
            if (missing) {
                JVal *d = jv_array();
                jv_push(d, jv_string("nes_pcm_missing_sample_bytes"));
                jv_push(d, jv_int((long long)i));
                jv_push(d, jv_int(missing));
                builder_decide(b, d);
                any_missing = 1;
            }
        }
        if (any_missing)
            continue;
        if (end <= start)
            continue;
        {
            double span = (double)((long long)end -
                                   (long long)start) * rate / 44100;
            bits = (long)ceil(span);
            if (!ev->loop && bits > count)
                bits = count;
        }
        if (b->n_assets == b->cap_assets)
            b->assets = (PcmAsset *)xgrow(b->assets, &b->cap_assets,
                                          sizeof *b->assets);
        a = &b->assets[b->n_assets++];
        memset(a, 0, sizeof *a);
        {
            char id[160];
            snprintf(id, sizeof id, "%s:dpcm:%zu",
                     b->devices[device].device_id, i);
            a->asset_id = nxstrdup(id);
        }
        a->device = device;
        a->start = start;
        a->end = end;
        a->rate_hz = rate;
        a->rate_is_int = 0;
        a->samples = (int32_t *)malloc(
            (bits > 0 ? bits : 1) * sizeof(int32_t));
        level = ev->level;
        for (bit = 0; bit < bits; bit++) {
            long byte_index = (bit / 8) % ev->length_bytes;
            long addr = 0x8000 +
                        ((ev->address + byte_index - 0x8000) &
                         0x7FFF);
            int byte = mem.memory[addr];
            int value = (byte >> (bit & 7)) & 1;
            if (value && level <= 125)
                level += 2;
            else if (!value && level >= 2)
                level -= 2;
            a->samples[bit] = (int32_t)((level - 64) * 512);
        }
        a->n_samples = a->cap_samples = bits > 0 ? (size_t)bits : 0;
        {
            size_t wi;
            for (wi = 0; wi < t->n_writes; wi++) {
                int reg = t->w_reg[wi];
                if (t->w_tick[wi] >= start && t->w_tick[wi] <= end &&
                    (reg == 16 || reg == 17 || reg == 18 ||
                     reg == 19 || reg == 21)) {
                    if (a->n_ids == a->cap_ids)
                        a->source_ids = (long *)xgrow(
                            a->source_ids, &a->cap_ids,
                            sizeof *a->source_ids);
                    a->source_ids[a->n_ids++] = t->w_event[wi];
                }
            }
        }
        {
            Pj pj;
            pj_init(&pj);
            pj_str(&pj, "source_encoding", "nes_dpcm_lsb_first");
            pj_int(&pj, "initial_level", ev->level);
            pj_bool(&pj, "loop", ev->loop);
            pj_int(&pj, "address", ev->address);
            pj_int(&pj, "length_bytes", ev->length_bytes);
            pj_bool(&pj, "analog_filter_applied", 0);
            a->params_json = pj_finish(&pj);
        }
        {
            size_t wi;
            int midplay = 0;
            for (wi = 0; wi < t->n_writes; wi++) {
                int reg = t->w_reg[wi];
                if (t->w_tick[wi] > start && t->w_tick[wi] < end &&
                    (reg == 16 || reg == 17))
                    midplay = 1;
            }
            if (midplay) {
                JVal *d = jv_array();
                jv_push(d, jv_string(
                            "nes_pcm_midplay_rate_or_level_unmodeled"));
                jv_push(d, jv_int((long long)i));
                builder_decide(b, d);
            }
        }
    }
    {
        JVal *d = jv_array();
        jv_push(d, jv_string("nes_pcm_memory_basis"));
        jv_push(d, jv_string("source_data_block_memory_image"));
        builder_decide(b, d);
    }
    free(mem.memory);
    free(mem.covered);
}

void nfm_nesapu_units_build(Builder *b, const NativeEvent *events,
                            size_t n_events)
{
    static const char *sections[5] = {"pulse", "pulse", "triangle",
                                      "noise", "fds"};
    int has = 0;
    size_t i;
    int device, channel;
    NesTrace t;
    for (i = 0; i < n_events; i++)
        if (events[i].command == 0xB4)
            has = 1;
    if (!has)
        return;
    nes_analyze(b, events, n_events, &t);
    device = device_get(b, "nesapu", 0);
    for (channel = 0; channel < 5; channel++) {
        const NesSegment **active = NULL;
        size_t n_active = 0, cap_active = 0;
        long number = 0;
        size_t si;
        for (si = 0; si <= t.n_segments; si++) {
            const NesSegment *seg =
                si < t.n_segments ? &t.segments[si] : NULL;
            int do_finish = 0, append = 0;
            if (seg && seg->channel != channel)
                continue;
            if (!seg) {
                do_finish = 1;
            } else if (!seg->state.audible) {
                do_finish = 1;
            } else {
                if (n_active) {
                    const NesSegment *last = active[n_active - 1];
                    int retrigger = 0;
                    size_t ri;
                    if (channel < 4)
                        for (ri = 0; ri < t.n_retrig[channel];
                             ri++) {
                            uint64_t at = t.retrig[channel][ri];
                            if (last->start < at &&
                                at <= seg->start)
                                retrigger = 1;
                        }
                    if (last->end != seg->start || retrigger)
                        do_finish = 1;
                }
                append = 1;
            }
            if (do_finish && n_active) {
                const NesSegment *first = active[0];
                const NesSegment *last = active[n_active - 1];
                const char *section = sections[channel];
                Unit *u;
                DCurve pitch;
                ICurve volume;
                VCurve voice;
                size_t k;
                memset(&pitch, 0, sizeof pitch);
                memset(&volume, 0, sizeof volume);
                memset(&voice, 0, sizeof voice);
                for (k = 0; k < n_active; k++) {
                    const NesSegment *s = active[k];
                    char *vj;
                    int vi;
                    if (t.clock_hz)
                        dcurve_add(&pitch, s->start, 1,
                                   nes_pitch_hz(&t, &s->state));
                    else
                        dcurve_add(&pitch, s->start, 0, 0);
                    icurve_add(&volume, s->start, 1,
                               s->state.volume);
                    vj = nes_voice_json(&t, &s->state);
                    vi = voice_intern(b, device, section, vj);
                    free(vj);
                    vcurve_add(&voice, s->start, vi);
                }
                if (b->n_units == b->cap_units)
                    b->units = (Unit *)xgrow(b->units,
                                             &b->cap_units,
                                             sizeof *b->units);
                u = &b->units[b->n_units++];
                memset(u, 0, sizeof *u);
                {
                    char id[160];
                    snprintf(id, sizeof id, "%s:%d:gate:%ld",
                             b->devices[device].device_id, channel,
                             number);
                    u->unit_id = nxstrdup(id);
                }
                u->device = device;
                u->section = section;
                u->channel = channel;
                u->start = first->start;
                u->end = last->end;
                u->pitch = pitch;
                u->volume = volume;
                u->voice = voice;
                u->role = channel == 3 ? "unpitched" : "melody";
                control_ids_collect(b, device, section, channel,
                                    u->start, u->end, &u->cids,
                                    &u->n_cids, &u->cap_cids);
                {
                    NStrBuf ib;
                    nsb_init(&ib);
                    nsb_addc(&ib, '[');
                    for (k = 0; k < n_active; k++) {
                        if (k)
                            nsb_adds(&ib, ", ");
                        nsb_addi(&ib, active[k]->index);
                    }
                    nsb_addc(&ib, ']');
                    u->source_indices_json = ib.buf;
                }
                {
                    Pj pj;
                    pj_init(&pj);
                    pj_str(&pj, "boundary_origin",
                           "source_audibility_or_counter_"
                           "transition");
                    pj_str(&pj, "volume_domain",
                           channel == 2
                               ? "triangle_fixed_level_no_volume_"
                                 "register"
                               : "native_apu_level_0_15");
                    pj_bool(&pj, "dpcm_events_retained_in_trace",
                            t.rt.n_dpcm > 0);
                    pj_bool(&pj, "fds_waves_retained_in_trace",
                            t.rt.n_fds_waves > 0);
                    if (b->score_boundaries && channel != 3) {
                        /* _unit_score_boundaries of
                         * py/native_nesapu.py: segment-state
                         * judgments over this unit's segments
                         * (pulse / triangle / fds sections). */
                        ScbList sb;
                        size_t k2;
                        memset(&sb, 0, sizeof sb);
                        for (k2 = 1; k2 < n_active; k2++) {
                            const NesView *view =
                                &active[k2]->state;
                            const NesView *before =
                                &active[k2 - 1]->state;
                            const char *reasons[3];
                            size_t nr = 0;
                            if (view->period != before->period)
                                reasons[nr++] = "pitch_write";
                            if (view->kind == 0) {
                                if (view->duty != before->duty)
                                    reasons[nr++] =
                                        "settings_change";
                                if ((view->control & 16) &&
                                    view->volume > before->volume)
                                    reasons[nr++] = "volume_rise";
                            } else if (view->kind == 3) {
                                if (view->wave_id != before->wave_id)
                                    reasons[nr++] =
                                        "settings_change";
                                if ((view->control & 0x80) &&
                                    view->volume > before->volume)
                                    reasons[nr++] = "volume_rise";
                            }
                            if (nr)
                                scb_add(&sb, active[k2]->start,
                                       reasons, nr);
                        }
                        scb_sort(&sb);
                        if (sb.n)
                            pj_score_boundaries(&pj, &sb);
                        scb_free(&sb);
                    }
                    u->params_json = pj_finish(&pj);
                }
                number++;
                n_active = 0;
            }
            if (append) {
                if (n_active == cap_active)
                    active = (const NesSegment **)xgrow(
                        active, &cap_active, sizeof *active);
                active[n_active++] = seg;
            }
        }
        free(active);
    }
    /* DPCM units, grouped by trigger event index */
    {
        long number = 0;
        size_t si;
        for (si = 0; si < t.rt.n_dpcm; si++) {
            size_t first = (size_t)-1, last = 0, k;
            int found = 0;
            Unit *u;
            ICurve volume;
            for (k = 0; k < t.n_slices; k++) {
                if (t.slice_event[k] == (long)si) {
                    if (!found)
                        first = k;
                    last = k;
                    found = 1;
                }
            }
            if (!found)
                continue;
            memset(&volume, 0, sizeof volume);
            for (k = first; k <= last; k++)
                icurve_add(&volume, t.slice_start[k], 1,
                           t.slice_volume[k]);
            if (b->n_units == b->cap_units)
                b->units = (Unit *)xgrow(b->units, &b->cap_units,
                                         sizeof *b->units);
            u = &b->units[b->n_units++];
            memset(u, 0, sizeof *u);
            {
                char id[160];
                snprintf(id, sizeof id, "%s:4:gate:%ld",
                         b->devices[device].device_id, number);
                u->unit_id = nxstrdup(id);
            }
            u->device = device;
            u->section = "dpcm";
            u->channel = 4;
            u->start = t.slice_start[first];
            u->end = t.slice_end[last];
            dcurve_add(&u->pitch, u->start, 0, 0);
            u->volume = volume;
            {
                char *vj;
                int vi;
                Pj pj;
                pj_init(&pj);
                pj_str(&pj, "source_encoding", "nes_dpcm");
                vj = pj_finish(&pj);
                vi = voice_intern(b, device, "dpcm", vj);
                free(vj);
                vcurve_add(&u->voice, u->start, vi);
            }
            u->role = "unpitched";
            control_ids_collect(b, device, "dpcm", 4, u->start,
                                u->end, &u->cids, &u->n_cids,
                                &u->cap_cids);
            u->source_indices_json = nxstrdup("[]");
            {
                Pj pj;
                char idx[24];
                snprintf(idx, sizeof idx, "%ld", (long)si);
                pj_init(&pj);
                pj_str(&pj, "boundary_origin",
                       "dpcm_trigger_playback_interval");
                pj_str(&pj, "volume_domain",
                       "native_apu_level_0_15");
                pj_str(&pj, "source_event_index", idx);
                u->params_json = pj_finish(&pj);
            }
            number++;
        }
    }
    nes_add_pcm_full(b, &t, device, events, n_events);
    /* native_nesapu.add_units records each analysis issue as a
     * builder decision, after the PCM asset decisions. */
    {
        NesapuTrace nt;
        char *aerr = NULL;
        if (nesapu_analyze(b->raw, b->raw_size, &nt, &aerr) == 0) {
            size_t k;
            for (k = 0; k < nt.n_issues; k++) {
                JVal *d = jv_array();
                jv_push(d, jv_string("nesapu_source_issue"));
                jv_push(d, jv_string(nt.issues[k]));
                builder_decide(b, d);
            }
            nesapu_trace_free(&nt);
        }
        free(aerr);
    }
    free(t.segments);
    free(t.w_reg);
    free(t.w_value);
    free(t.w_tick);
    free(t.w_event);
    free(t.slice_start);
    free(t.slice_end);
    free(t.slice_volume);
    free(t.slice_event);
    free(t.rt.dpcm_events);
    free(t.rt.fds_waves);
    for (channel = 0; channel < 4; channel++)
        free(t.retrig[channel]);
}
