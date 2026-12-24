/*
 * huctrace.c - see huctrace.h.
 */
#include "huctrace.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "csvw.h"
#include "jsonw.h"
#include "natdiag.h"
#include "sha256.h"
#include "util.h"
#include "native_internal.h"

static const int BALANCE_SCALE[16] = {
    0, 3, 5, 7, 9, 11, 13, 15, 16, 19, 21, 23, 25, 27, 29, 31
};

void huc_attenuation_levels(int control, int balance,
                            int global_balance, int out[2])
{
    int i;
    for (i = 0; i < 2; i++) {
        int shift = i == 0 ? 4 : 0;
        int v = 93 - BALANCE_SCALE[(global_balance >> shift) & 15]
              - BALANCE_SCALE[(balance >> shift) & 15]
              - (control & 31);
        out[i] = v < 31 ? v : 31;
    }
}

void huc_volume_table(int table[32])
{
    double level = 65536.0 / 6.0 / 32.0;
    int i;
    for (i = 0; i < 31; i++) {
        table[i] = (int)level;
        level /= pow(10.0, 1.5 / 20.0);
    }
    table[31] = 0;
}

int huc_channel_mode(const HucChanState *state, int channel)
{
    if (!(state->control & 128))
        return 0;
    if (channel >= 4 && (state->noise_control & 128))
        return 1;
    if (state->control & 64)
        return 2;
    return 3;
}

const char *huc_mode_name(int mode)
{
    static const char *const names[4] = {"disabled", "noise", "dda",
                                         "wave"};
    return names[mode & 3];
}

int huc_waveform_complete(const HucChanState *state)
{
    int i;
    for (i = 0; i < 32; i++)
        if (!state->waveform_known[i])
            return 0;
    return 1;
}

int huc_segment_active(const HucSegmentFull *segment)
{
    int att[2];
    if (!(segment->state.control & 128))
        return 0;
    huc_attenuation_levels(segment->state.control,
                           segment->state.balance,
                           segment->global_balance, att);
    return att[0] < 31 || att[1] < 31;
}

/* ---------------------------------------------------------------- */
/* Runtime                                                           */
/* ---------------------------------------------------------------- */

typedef struct {
    long clock_hz, rate_hz;
    int selected_channel, global_balance, lfo_frequency, lfo_control;
    long long native_frame;
    HucChanState channels[8];
    int (*waveforms)[32];
    size_t n_waveforms, cap_waveforms;
} HucRuntime;

static void runtime_init(HucRuntime *rt, long clock_hz)
{
    int ch, i;
    memset(rt, 0, sizeof *rt);
    rt->clock_hz = clock_hz;
    rt->rate_hz = clock_hz / 16;
    for (ch = 0; ch < 8; ch++) {
        HucChanState *st = &rt->channels[ch];
        st->waveform_id = -1;
        for (i = 0; i < 32; i++)
            st->waveform[i] = 0;
        st->index_origin = "reference_reset_assumption";
    }
}

static void runtime_snapshot(const HucRuntime *rt, HucSnapshot *snap)
{
    snap->selected_channel = rt->selected_channel;
    snap->global_balance = rt->global_balance;
    snap->lfo_frequency = rt->lfo_frequency;
    snap->lfo_control = rt->lfo_control;
    snap->native_frame = rt->native_frame;
    memcpy(snap->channels, rt->channels, sizeof snap->channels);
}

static void runtime_advance(HucRuntime *rt, long long frames)
{
    int ch;
    if (!frames)
        return;
    for (ch = 0; ch < 6; ch++) {
        HucChanState *st = &rt->channels[ch];
        long period;
        long long step;
        if (!(st->control & 128))
            continue;
        if (ch >= 4 && (st->noise_control & 128))
            continue;
        if (st->control & 64)
            continue;
        if (ch < 2 && (rt->lfo_control & 3)) {
            st->index = -1;
            st->counter = -1;
            st->index_origin = "unmodeled_lfo_phase";
            continue;
        }
        if (st->counter < 0) {
            st->index = -1;
            st->index_origin = "unresolved_previous_phase";
            continue;
        }
        period = st->frequency ? st->frequency : 4096;
        step = (long long)(((double)rt->clock_hz / (double)rt->rate_hz)
                           * 4096.0 / (double)period);
        st->counter = (int)((st->counter + step * frames) & 0x1FFFF);
        st->index = (st->counter >> 12) & 31;
        st->index_origin = "reference_waveform_counter";
    }
    rt->native_frame += frames;
}

static void runtime_write(HucRuntime *rt, int reg, int value)
{
    HucChanState *st = &rt->channels[rt->selected_channel];
    reg &= 15;
    value &= 255;
    switch (reg) {
    case 0:
        rt->selected_channel = value & 7;
        break;
    case 1:
        rt->global_balance = value;
        break;
    case 2:
        st->frequency = (st->frequency & 0xF00) | value;
        break;
    case 3:
        st->frequency = (st->frequency & 0xFF) | ((value & 15) << 8);
        break;
    case 4:
        if ((st->control & 64) && !(value & 64)) {
            st->index = 0;
            st->index_origin = "observed_dda_falling_edge";
        }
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
            int i, all = 1, found = -1;
            size_t k;
            st->waveform[idx] = value & 31;
            st->waveform_known[idx] = 1;
            for (i = 0; i < 32; i++)
                if (!st->waveform_known[i])
                    all = 0;
            if (all) {
                for (k = 0; k < rt->n_waveforms; k++)
                    if (memcmp(rt->waveforms[k], st->waveform,
                               sizeof st->waveform) == 0)
                        found = (int)k;
                if (found < 0) {
                    if (rt->n_waveforms == rt->cap_waveforms)
                        rt->waveforms = (int (*)[32])xgrow(
                            rt->waveforms, &rt->cap_waveforms,
                            sizeof *rt->waveforms);
                    memcpy(rt->waveforms[rt->n_waveforms], st->waveform,
                           sizeof st->waveform);
                    found = (int)rt->n_waveforms++;
                }
                st->waveform_id = found;
            } else {
                st->waveform_id = -1;
            }
            if (!(st->control & 128)) {
                st->index = (idx + 1) & 31;
                st->index_origin = "observed_disabled_wave_write";
            }
        }
        break;
    case 7:
        st->noise_control = value;
        break;
    case 8:
        rt->lfo_frequency = value;
        break;
    case 9:
        rt->lfo_control = value;
        break;
    default:
        break;
    }
}

/* ---------------------------------------------------------------- */
/* analyze                                                           */
/* ---------------------------------------------------------------- */

static void issue_add(HucTraceFull *trace, const char *issue)
{
    size_t i;
    for (i = 0; i < trace->n_issues; i++)
        if (strcmp(trace->issues[i], issue) == 0)
            return;
    if (trace->n_issues == trace->cap_issues)
        trace->issues = (char **)xgrow(trace->issues,
                                       &trace->cap_issues,
                                       sizeof *trace->issues);
    trace->issues[trace->n_issues++] = xstrdup(issue);
}

typedef struct {
    long long start;
    long start_id;              /* -1 = None */
    HucSnapshot snapshot;
} Pending;

static void close_segment(HucTraceFull *trace, const Pending *pending,
                          int channel, long long tick, long event_id,
                          const HucRuntime *rt)
{
    HucSegmentFull *seg;
    HucSnapshot current;
    if (tick <= pending->start)
        return;
    runtime_snapshot(rt, &current);
    if (trace->n_segments == trace->cap_segments)
        trace->segments = (HucSegmentFull *)xgrow(
            trace->segments, &trace->cap_segments,
            sizeof *trace->segments);
    seg = &trace->segments[trace->n_segments++];
    seg->channel = channel;
    seg->start_vgmticks = pending->start;
    seg->end_vgmticks = tick;
    seg->start_event_id = pending->start_id;
    seg->end_event_id = event_id;
    seg->state = pending->snapshot.channels[channel];
    seg->global_balance = pending->snapshot.global_balance;
    seg->lfo_frequency = pending->snapshot.lfo_frequency;
    seg->lfo_control = pending->snapshot.lfo_control;
    seg->start_native_frame = pending->snapshot.native_frame;
    seg->end_native_frame = current.native_frame;
    seg->end_index = current.channels[channel].index;
    seg->end_counter = current.channels[channel].counter;
}

static int seg_cmp(const void *a, const void *b)
{
    const HucSegmentFull *x = (const HucSegmentFull *)a;
    const HucSegmentFull *y = (const HucSegmentFull *)b;
    if (x->start_vgmticks != y->start_vgmticks)
        return x->start_vgmticks < y->start_vgmticks ? -1 : 1;
    return x->channel - y->channel;
}

static uint32_t rd32_at(const uint8_t *raw, size_t off)
{
    return (uint32_t)raw[off] | ((uint32_t)raw[off + 1] << 8)
        | ((uint32_t)raw[off + 2] << 16) | ((uint32_t)raw[off + 3] << 24);
}

/* read_vgm_header's huc6280_clock_raw: 0xA4, since 1.61, bounded
 * by data_start. */
static uint32_t huc_clock_raw(const uint8_t *raw, size_t size)
{
    uint32_t version, offset;
    size_t start;
    if (size < 0xA8)
        return 0;
    version = rd32_at(raw, 8);
    if (version < 0x161)
        return 0;
    offset = version >= 0x150 ? rd32_at(raw, 0x34) : 0;
    start = offset ? 0x34 + offset : 0x40;
    if (0xA4 + 4 > start)
        return 0;
    return rd32_at(raw, 0xA4);
}

int huc_analyze(const uint8_t *raw, size_t size, HucTraceFull *trace,
                char **err)
{
    HucRuntime rt;
    NatEvent *events = NULL;
    size_t n_events = 0, i;
    Pending pending[6];
    HucSnapshot initial;
    long long end = 0;
    int ch;

    memset(trace, 0, sizeof *trace);
    *err = NULL;
    if (natdiag_events(raw, size, &events, &n_events, err) != 0)
        return -1;
    trace->clock_raw = huc_clock_raw(raw, size);
    trace->clock_hz = (long)(trace->clock_raw & 0x3FFFFFFFu);
    runtime_init(&rt, trace->clock_hz);
    if (trace->clock_raw & 0x40000000u)
        issue_add(trace, "dual_huc6280_header_unsupported");
    if (trace->clock_raw & 0x80000000u)
        issue_add(trace, "unknown_huc6280_clock_flag");
    runtime_snapshot(&rt, &initial);
    for (ch = 0; ch < 6; ch++) {
        pending[ch].start = 0;
        pending[ch].start_id = -1;
        pending[ch].snapshot = initial;
    }
    for (i = 0; i < n_events; i++) {
        const NatEvent *event = &events[i];
        size_t offset;
        int address_byte, value, reg, instance, selected, previous;
        int affected[6], n_affected = 0, k;
        HucWrite *write;
        HucSnapshot snap;
        end = (long long)event->vgmticks + (long long)event->wait;
        if (event->command != 0xB9)
            continue;
        if (rt.rate_hz > 0) {
            long long target = ((long long)event->vgmticks * rt.rate_hz
                                + 44099) / 44100;
            runtime_advance(&rt, target - rt.native_frame);
        }
        offset = event->address;
        address_byte = raw[offset + 1];
        value = raw[offset + 2];
        reg = address_byte & 127;
        instance = address_byte >> 7;
        if (trace->n_writes == trace->cap_writes)
            trace->writes = (HucWrite *)xgrow(trace->writes,
                                              &trace->cap_writes,
                                              sizeof *trace->writes);
        write = &trace->writes[trace->n_writes++];
        write->event_id = (long)i;
        write->source_event_id = (long)i;
        write->address = offset;
        write->vgmticks = (long long)event->vgmticks;
        write->register_ = reg;
        write->value = value;
        write->chip_instance = instance;
        if (instance) {
            issue_add(trace, "second_huc6280_write_unsupported");
            continue;
        }
        if (reg > 9) {
            char text[64];
            snprintf(text, sizeof text, "unsupported_register_%02x",
                     reg);
            issue_add(trace, text);
        }
        selected = rt.selected_channel;
        if (reg == 1) {
            for (ch = 0; ch < 6; ch++)
                affected[n_affected++] = ch;
        } else if (reg == 8 || reg == 9) {
            affected[n_affected++] = 0;
            affected[n_affected++] = 1;
        } else if (reg >= 2 && reg <= 7 && selected < 6) {
            affected[n_affected++] = selected;
        }
        for (k = 0; k < n_affected; k++)
            close_segment(trace, &pending[affected[k]], affected[k],
                          (long long)event->vgmticks, (long)i, &rt);
        previous = rt.channels[selected].control;
        runtime_write(&rt, reg, value);
        runtime_snapshot(&rt, &snap);
        if (trace->n_states == trace->cap_states)
            trace->states = (HucStateEvent *)xgrow(
                trace->states, &trace->cap_states,
                sizeof *trace->states);
        {
            HucStateEvent *se = &trace->states[trace->n_states++];
            se->write = *write;
            se->state = snap;
            se->key_on_edge = reg == 4 && !(previous & 128)
                              && (value & 128);
            se->dda_reset_edge = reg == 4 && (previous & 64)
                                 && !(value & 64);
        }
        for (k = 0; k < n_affected; k++) {
            pending[affected[k]].start = (long long)event->vgmticks;
            pending[affected[k]].start_id = (long)i;
            pending[affected[k]].snapshot = snap;
        }
    }
    if (rt.rate_hz > 0) {
        long long target = (end * rt.rate_hz + 44099) / 44100;
        runtime_advance(&rt, target - rt.native_frame);
    }
    for (ch = 0; ch < 6; ch++)
        close_segment(trace, &pending[ch], ch, end, -1, &rt);
    trace->source_end_vgmticks = end;
    /* Stable sort by (start, channel): qsort is not stable, so use
     * insertion sort (segment counts are modest). */
    {
        size_t a, b;
        for (a = 1; a < trace->n_segments; a++) {
            HucSegmentFull tmp = trace->segments[a];
            b = a;
            while (b > 0 && seg_cmp(&trace->segments[b - 1], &tmp) > 0) {
                trace->segments[b] = trace->segments[b - 1];
                b--;
            }
            trace->segments[b] = tmp;
        }
    }
    trace->waveforms = rt.waveforms;
    trace->n_waveforms = rt.n_waveforms;
    trace->cap_waveforms = rt.cap_waveforms;
    runtime_snapshot(&rt, &trace->final_state);
    if (trace->n_writes && !trace->clock_hz)
        issue_add(trace, "missing_huc6280_clock");
    free(events);
    return 0;
}

void huc_trace_free(HucTraceFull *trace)
{
    size_t i;
    free(trace->writes);
    free(trace->states);
    free(trace->segments);
    free(trace->waveforms);
    for (i = 0; i < trace->n_issues; i++)
        free(trace->issues[i]);
    free(trace->issues);
    memset(trace, 0, sizeof *trace);
}

/* ---------------------------------------------------------------- */
/* Trace.dump                                                        */
/* ---------------------------------------------------------------- */

static void wave_json(StrBuf *sb, const int wave[32])
{
    int i;
    sb_putc(sb, '[');
    for (i = 0; i < 32; i++) {
        if (i)
            sb_putc(sb, ',');
        if (wave[i] < 0)
            sb_puts(sb, "null");
        else
            sb_printf(sb, "%d", wave[i]);
    }
    sb_putc(sb, ']');
}

static void known_str(const HucChanState *st, char out[33])
{
    int i;
    for (i = 0; i < 32; i++)
        out[i] = st->waveform_known[i] ? '1' : '0';
    out[32] = '\0';
}

static void chan_fields(FILE *fp, const HucChanState *st, int first)
{
    StrBuf sb;
    char known[33];
    sb_init(&sb);
    wave_json(&sb, st->waveform);
    known_str(st, known);
    csvw_int(fp, st->frequency, first);
    csvw_int(fp, st->control, 0);
    csvw_int(fp, st->balance, 0);
    csvw_int(fp, st->noise_control, 0);
    csvw_int(fp, st->dda, 0);
    csvw_field(fp, sb.buf, 0);
    csvw_field(fp, known, 0);
    if (st->waveform_id < 0)
        csvw_field(fp, "", 0);
    else
        csvw_int(fp, st->waveform_id, 0);
    if (st->index < 0)
        csvw_field(fp, "", 0);
    else
        csvw_int(fp, st->index, 0);
    if (st->counter < 0)
        csvw_field(fp, "", 0);
    else
        csvw_int(fp, st->counter, 0);
    csvw_field(fp, st->index_origin, 0);
    sb_free(&sb);
}

static FILE *dump_open(const char *outdir, const char *stem,
                       const char *suffix)
{
    char name[1024], path[1200];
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

int huc_trace_dump(const HucTraceFull *trace, const char *outdir,
                   const char *stem)
{
    FILE *fp;
    size_t i;
    int rc = 0;
    /* writes */
    fp = dump_open(outdir, stem, ".huc6280.writes.csv");
    if (!fp)
        return -1;
    {
        static const char *const fields[] = {
            "event_id", "source_event_id", "address", "vgmticks",
            "register", "value", "chip_instance"
        };
        header_line(fp, fields, 7);
        for (i = 0; i < trace->n_writes; i++) {
            const HucWrite *w = &trace->writes[i];
            csvw_int(fp, w->event_id, 1);
            csvw_int(fp, w->source_event_id, 0);
            csvw_int(fp, (long long)w->address, 0);
            csvw_int(fp, w->vgmticks, 0);
            csvw_int(fp, w->register_, 0);
            csvw_int(fp, w->value, 0);
            csvw_int(fp, w->chip_instance, 0);
            csvw_endl(fp);
        }
    }
    fclose(fp);
    /* states: one row per channel (8) per state event */
    fp = dump_open(outdir, stem, ".huc6280.states.csv");
    if (!fp)
        return -1;
    {
        static const char *const fields[] = {
            "event_id", "source_event_id", "vgmticks", "register",
            "value", "selected_channel", "global_balance",
            "lfo_frequency", "lfo_control", "native_frame",
            "key_on_edge", "dda_reset_edge", "channel", "frequency",
            "control", "balance", "noise_control", "dda", "waveform",
            "waveform_known", "waveform_id", "index", "counter",
            "index_origin"
        };
        int ch;
        header_line(fp, fields, 24);
        for (i = 0; i < trace->n_states; i++) {
            const HucStateEvent *se = &trace->states[i];
            for (ch = 0; ch < 8; ch++) {
                csvw_int(fp, se->write.event_id, 1);
                csvw_int(fp, se->write.source_event_id, 0);
                csvw_int(fp, se->write.vgmticks, 0);
                csvw_int(fp, se->write.register_, 0);
                csvw_int(fp, se->write.value, 0);
                csvw_int(fp, se->state.selected_channel, 0);
                csvw_int(fp, se->state.global_balance, 0);
                csvw_int(fp, se->state.lfo_frequency, 0);
                csvw_int(fp, se->state.lfo_control, 0);
                csvw_int(fp, se->state.native_frame, 0);
                csvw_field(fp, se->key_on_edge ? "True" : "False", 0);
                csvw_field(fp, se->dda_reset_edge ? "True" : "False", 0);
                csvw_int(fp, ch, 0);
                chan_fields(fp, &se->state.channels[ch], 0);
                csvw_endl(fp);
            }
        }
    }
    fclose(fp);
    /* segments */
    fp = dump_open(outdir, stem, ".huc6280.segments.csv");
    if (!fp)
        return -1;
    {
        static const char *const fields[] = {
            "channel", "start_vgmticks", "end_vgmticks",
            "start_event_id", "end_event_id", "global_balance",
            "lfo_frequency", "lfo_control", "start_native_frame",
            "end_native_frame", "end_index", "end_counter",
            "frequency", "control", "balance", "noise_control", "dda",
            "waveform", "waveform_known", "waveform_id", "index",
            "counter", "index_origin", "attenuation_left",
            "attenuation_right", "active"
        };
        header_line(fp, fields, 26);
        for (i = 0; i < trace->n_segments; i++) {
            const HucSegmentFull *seg = &trace->segments[i];
            int att[2];
            huc_attenuation_levels(seg->state.control,
                                   seg->state.balance,
                                   seg->global_balance, att);
            csvw_int(fp, seg->channel, 1);
            csvw_int(fp, seg->start_vgmticks, 0);
            csvw_int(fp, seg->end_vgmticks, 0);
            if (seg->start_event_id < 0)
                csvw_field(fp, "", 0);
            else
                csvw_int(fp, seg->start_event_id, 0);
            if (seg->end_event_id < 0)
                csvw_field(fp, "", 0);
            else
                csvw_int(fp, seg->end_event_id, 0);
            csvw_int(fp, seg->global_balance, 0);
            csvw_int(fp, seg->lfo_frequency, 0);
            csvw_int(fp, seg->lfo_control, 0);
            csvw_int(fp, seg->start_native_frame, 0);
            csvw_int(fp, seg->end_native_frame, 0);
            if (seg->end_index < 0)
                csvw_field(fp, "", 0);
            else
                csvw_int(fp, seg->end_index, 0);
            if (seg->end_counter < 0)
                csvw_field(fp, "", 0);
            else
                csvw_int(fp, seg->end_counter, 0);
            chan_fields(fp, &seg->state, 0);
            csvw_int(fp, att[0], 0);
            csvw_int(fp, att[1], 0);
            csvw_field(fp, huc_segment_active(seg) ? "True" : "False",
                       0);
            csvw_endl(fp);
        }
    }
    fclose(fp);
    /* waveforms */
    fp = dump_open(outdir, stem, ".huc6280.waveforms.csv");
    if (!fp)
        return -1;
    {
        static const char *const fields[] = {
            "waveform_id", "waveform_u5", "sha256"
        };
        header_line(fp, fields, 3);
        for (i = 0; i < trace->n_waveforms; i++) {
            StrBuf sb;
            Sha256 ctx;
            uint8_t digest[32];
            uint8_t bytes[32];
            char hex[65];
            int k;
            static const char hexd[] = "0123456789abcdef";
            sb_init(&sb);
            wave_json(&sb, trace->waveforms[i]);
            for (k = 0; k < 32; k++)
                bytes[k] = (uint8_t)trace->waveforms[i][k];
            sha256_init(&ctx);
            sha256_update(&ctx, bytes, 32);
            sha256_final(&ctx, digest);
            for (k = 0; k < 32; k++) {
                hex[2 * k] = hexd[digest[k] >> 4];
                hex[2 * k + 1] = hexd[digest[k] & 15];
            }
            hex[64] = '\0';
            csvw_int(fp, (long long)i, 1);
            csvw_field(fp, sb.buf, 0);
            csvw_field(fp, hex, 0);
            csvw_endl(fp);
            sb_free(&sb);
        }
    }
    fclose(fp);
    /* source.json */
    {
        char name[1024], path[1200];
        JVal *report = jv_object();
        JVal *init = jv_object();
        JVal *limits = jv_array();
        JVal *issues = jv_array();
        snprintf(name, sizeof name, "%s.huc6280.source.json", stem);
        csvw_join(path, sizeof path, outdir, name);
        jv_set(report, "clock_raw", jv_int((long long)trace->clock_raw));
        jv_set(report, "clock_hz", jv_int(trace->clock_hz));
        jv_set(report, "reference_native_rate_hz",
               jv_int(trace->clock_hz / 16));
        jv_set(report, "tick_clock_hz", jv_int(44100));
        jv_set(report, "source_end_vgmticks",
               jv_int(trace->source_end_vgmticks));
        jv_set(report, "write_count", jv_int((long long)trace->n_writes));
        jv_set(report, "segment_count",
               jv_int((long long)trace->n_segments));
        jv_set(report, "waveform_count",
               jv_int((long long)trace->n_waveforms));
        jv_set(report, "reference_revision",
               jv_string("bad50c571db45b872304bdcd0603dd2214f0663e"));
        jv_set(report, "reference_core_sha256",
               jv_string("f342dd818a7b4bf0afe15f12320e62d85ff38f5ebf78"
                         "ba2cc4d49b8e6f02eb4b"));
        jv_set(init, "origin", jv_string("reference_reset_assumption"));
        jv_set(init, "observed", jv_bool(0));
        jv_set(init, "registers", jv_string("all zero"));
        jv_set(init, "waveform_ram",
               jv_string("zero-valued assumption; waveform_known is "
                         "false until written"));
        jv_set(init, "waveform_index", jv_int(0));
        jv_set(init, "counter", jv_int(0));
        jv_set(report, "initialization", init);
        jv_set(report, "semantics",
               jv_string("ordered native writes and control intervals, "
                         "not target notes"));
        jv_push(limits, jv_string("active LFO oscillator phase is "
                                  "unmodeled"));
        jv_push(limits, jv_string("reference waveform/noise/LFO "
                                  "behavior is not a "
                                  "hardware-equivalence claim"));
        jv_set(report, "limitations", limits);
        for (i = 0; i < trace->n_issues; i++)
            jv_push(issues, jv_string(trace->issues[i]));
        jv_set(report, "issues", issues);
        if (jv_write_file(path, report) != 0)
            rc = -1;
        jv_free(report);
    }
    return rc;
}
