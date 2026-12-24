/*
 * natdcsg.c - Port of py/native_imports/dcsg.py.
 *
 * Mirrors read_config / analyze / _segment / dump_analysis.
 * The event list is the diag command_times list (loop_count == 1,
 * so source_event_id == event index and originals equal the
 * event's own ticks).
 */
#include "natdcsg.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "csvw.h"
#include "util.h"

extern void opll_fmt_double(char *out, size_t out_size,
                            double x);

typedef struct { int has; long v; } NI;
#define NI_NONE ((NI){0, 0})
#define NI_SOME(x) ((NI){1, (x)})

static int ni_eq(NI a, NI b)
{
    return a.has == b.has && (!a.has || a.v == b.v);
}

typedef struct {
    uint32_t clock_raw;
    long clock_hz;
    int dual_chip, t6w28;
    long feedback_raw, shift_width_raw, flags_raw;
    long feedback, shift_width, clock_divider;
    int sega_zero_period, negate, stereo, ncr;
} Config;

typedef struct {
    int chip_instance;
    int regs[8];
    int known[8];
    NI latched;
    int stereo_mask;
    int stereo_observed;
    long noise_reset_count;
} DcsgState;

typedef struct {
    long event_id;
    size_t address;
    uint64_t vgmticks;
    int chip_instance;
    int command;
    int data;
    const char *kind;      /* "stereo" / "latch" / "data" */
    NI reg, previous, value;
    int known_mask;
    int noise_reset;
    long state_index;
} DcsgWrite;

typedef struct {
    long segment_id;
    int chip_instance;
    int ch;
    uint64_t start_sample, end_sample;
    NI source_event_id;
    long state_index;
    NI period;
    int period_known_mask;
    NI attenuation;
    int stereo_left, stereo_right;
    NI noise_control;
    int noise_tone2_coupled;
    NI tone2_period;
    long noise_reset_count;
    int freq_has;
    double frequency_hz;
    int shift_has;
    double noise_shift_hz;
    int audible;
} DcsgSegment;

typedef struct {
    DcsgSegment seg;
    uint64_t start;
} ActiveSeg;

typedef struct {
    DcsgState *states;
    size_t n_states, cap_states;
    DcsgWrite *writes;
    size_t n_writes, cap_writes;
    DcsgSegment *segments;
    size_t n_segments, cap_segments;
    long current[2];
    int instance_seen[2];
    ActiveSeg active[2][4];
    int active_seen[2];
    JVal *issue_list;
} Analysis;

/* ------------------------- segment builder ----------------------- */

static NI effective(const Config *cfg, NI value)
{
    if (value.has && value.v)
        return value;
    return cfg->sega_zero_period ? NI_NONE : NI_SOME(1024);
}

static void build_segment(const Config *cfg, const DcsgState *state,
                          int ch, uint64_t start, uint64_t stop,
                          NI source_id, long state_index,
                          DcsgSegment *out)
{
    NI period = NI_NONE, attenuation = NI_NONE, noise = NI_NONE;
    NI tone2 = NI_NONE;
    int period_known = 0;
    int coupled;
    NI divisor;
    int mask, left, right;

    memset(out, 0, sizeof *out);
    out->segment_id = -1;
    out->chip_instance = state->chip_instance;
    out->ch = ch;
    out->start_sample = start;
    out->end_sample = stop;
    out->source_event_id = source_id;
    out->state_index = state_index;
    if (ch < 3) {
        period = NI_SOME(state->regs[ch * 2]);
        period_known = state->known[ch * 2];
    }
    if (state->known[ch * 2 + 1] == 15)
        attenuation = NI_SOME(state->regs[ch * 2 + 1]);
    if ((state->known[6] & 7) == 7)
        noise = NI_SOME(state->regs[6]);
    if (state->known[4] == 1023)
        tone2 = NI_SOME(state->regs[4]);
    coupled = ch == 3 && noise.has && (noise.v & 3) == 3;
    out->period = period;
    out->period_known_mask = period_known;
    out->attenuation = attenuation;
    if (ch < 3 && period_known == 1023) {
        divisor = effective(cfg, period);
        if (divisor.has) {
            out->frequency_hz = (double)cfg->clock_hz
                / (4.0 * cfg->clock_divider * (double)divisor.v);
            out->freq_has = 1;
        }
    } else if (ch == 3 && noise.has) {
        if (coupled && tone2.has) {
            divisor = effective(cfg, tone2);
            if (divisor.has) {
                out->noise_shift_hz = (double)cfg->clock_hz
                    / (4.0 * cfg->clock_divider * (double)divisor.v);
                out->shift_has = 1;
            }
        } else if (!coupled) {
            out->noise_shift_hz = (double)cfg->clock_hz
                / (64.0 * cfg->clock_divider
                   * (double)(1 << (noise.v & 3)));
            out->shift_has = 1;
        }
    }
    mask = cfg->stereo ? state->stereo_mask : 255;
    left = !!(mask & (16 << ch));
    right = !!(mask & (1 << ch));
    out->stereo_left = left;
    out->stereo_right = right;
    out->noise_control = ch == 3 ? noise : NI_NONE;
    out->noise_tone2_coupled = coupled;
    out->tone2_period = ch == 3 ? tone2 : NI_NONE;
    out->noise_reset_count = ch == 3 ? state->noise_reset_count : 0;
    out->audible = attenuation.has && attenuation.v < 15
        && (left || right);
}

static int signature_eq(const DcsgSegment *a, const DcsgSegment *b)
{
    return ni_eq(a->period, b->period)
        && a->period_known_mask == b->period_known_mask
        && ni_eq(a->attenuation, b->attenuation)
        && a->stereo_left == b->stereo_left
        && a->stereo_right == b->stereo_right
        && ni_eq(a->noise_control, b->noise_control)
        && a->noise_tone2_coupled == b->noise_tone2_coupled
        && ni_eq(a->tone2_period, b->tone2_period)
        && a->noise_reset_count == b->noise_reset_count
        && a->freq_has == b->freq_has
        && (!a->freq_has || a->frequency_hz == b->frequency_hz)
        && a->shift_has == b->shift_has
        && (!a->shift_has || a->noise_shift_hz == b->noise_shift_hz);
}

/* ------------------------------ issues --------------------------- */

static JVal *issue_obj(const char *code, int with_event, long event_id,
                       int chip_instance, uint64_t vgmticks)
{
    JVal *obj = jv_object();
    jv_set(obj, "code", jv_string(code));
    if (with_event) {
        jv_set(obj, "event_id", jv_int(event_id));
        jv_set(obj, "chip_instance", jv_int(chip_instance));
        jv_set(obj, "vgmticks", jv_int((long long)vgmticks));
    }
    return obj;
}

/* ------------------------------ analyze -------------------------- */

static void initialize(Analysis *an, const Config *cfg, int instance)
{
    DcsgState *st;
    int ch;
    if (an->n_states == an->cap_states) {
        an->cap_states = an->cap_states ? an->cap_states * 2 : 256;
        an->states = xrealloc(an->states,
                              an->cap_states * sizeof *an->states);
    }
    st = &an->states[an->n_states];
    memset(st, 0, sizeof *st);
    st->chip_instance = instance;
    st->latched = NI_NONE;
    st->stereo_mask = 255;
    an->current[instance] = (long)an->n_states;
    an->instance_seen[instance] = 1;
    for (ch = 0; ch < 4; ch++) {
        build_segment(cfg, st, ch, 0, 0, NI_NONE, (long)an->n_states,
                      &an->active[instance][ch].seg);
        an->active[instance][ch].start = 0;
    }
    an->active_seen[instance] = 1;
    an->n_states++;
}

static void push_segment(Analysis *an, const DcsgSegment *seg)
{
    if (an->n_segments == an->cap_segments) {
        an->cap_segments = an->cap_segments ? an->cap_segments * 2 : 256;
        an->segments = xrealloc(an->segments,
                                an->cap_segments * sizeof *an->segments);
    }
    an->segments[an->n_segments++] = *seg;
}

static int segment_cmp(const void *pa, const void *pb)
{
    const DcsgSegment *a = pa, *b = pb;
    if (a->chip_instance != b->chip_instance)
        return a->chip_instance < b->chip_instance ? -1 : 1;
    if (a->ch != b->ch)
        return a->ch < b->ch ? -1 : 1;
    if (a->start_sample != b->start_sample)
        return a->start_sample < b->start_sample ? -1 : 1;
    return 0;
}

static void analyze(const uint8_t *raw, const NatDiag *diag,
                    const Config *cfg, Analysis *an)
{
    size_t i;
    int inst;
    uint64_t end = diag->source_end_sample;

    memset(an, 0, sizeof *an);
    an->current[0] = an->current[1] = -1;
    an->issue_list = jv_array();
    for (inst = 0; inst < (cfg->dual_chip ? 2 : 1); inst++)
        initialize(an, cfg, inst);
    if (cfg->t6w28)
        jv_push(an->issue_list,
                issue_obj("t6w28_cross_chip_routing_not_interpreted",
                          0, 0, 0, 0));
    for (i = 0; i < diag->n_events; i++) {
        const NatEvent *e = &diag->events[i];
        int instance, ch;
        DcsgState next;
        DcsgWrite *w;
        int data;
        const char *kind;
        NI reg = NI_NONE, previous = NI_NONE, value = NI_NONE;
        int reset = 0;
        long state_index;

        if (e->command != 0x50 && e->command != 0x30
            && e->command != 0x4f && e->command != 0x3f)
            continue;
        instance = (e->command == 0x30 || e->command == 0x3f);
        if (!an->instance_seen[instance])
            initialize(an, cfg, instance);
        if (!cfg->clock_hz || (instance && !cfg->dual_chip))
            jv_push(an->issue_list,
                    issue_obj("undeclared_dcsg_instance", 1, (long)i,
                              instance, e->vgmticks));
        next = an->states[an->current[instance]];
        data = raw[e->address + 1];
        kind = (e->command == 0x4f || e->command == 0x3f) ? "stereo"
            : (data & 128) ? "latch" : "data";
        if (strcmp(kind, "stereo") == 0) {
            previous = NI_SOME(next.stereo_mask);
            value = NI_SOME(data);
            next.stereo_mask = data;
            next.stereo_observed = 1;
            if (!cfg->stereo)
                jv_push(an->issue_list,
                        issue_obj("stereo_write_on_mono_variant", 1,
                                  (long)i, instance, e->vgmticks));
        } else {
            if (data & 128)
                next.latched = NI_SOME((data >> 4) & 7);
            reg = next.latched;
            if (!reg.has) {
                jv_push(an->issue_list,
                        issue_obj("data_before_known_latch", 1,
                                  (long)i, instance, e->vgmticks));
            } else {
                int r = (int)reg.v;
                previous = NI_SOME(next.regs[r]);
                if (r == 0 || r == 2 || r == 4) {
                    if (data & 128) {
                        next.regs[r] = (next.regs[r] & 0x3f0)
                            | (data & 15);
                        next.known[r] |= 15;
                    } else {
                        next.regs[r] = (next.regs[r] & 15)
                            | ((data & 63) << 4);
                        next.known[r] |= 0x3f0;
                    }
                } else {
                    next.regs[r] = data & 15;
                    next.known[r] = 15;
                }
                if (r == 6) {
                    reset = !cfg->ncr
                        || ((previous.v ^ next.regs[6]) & 4);
                    next.noise_reset_count += reset ? 1 : 0;
                }
                value = NI_SOME(next.regs[r]);
            }
        }
        if (an->n_states == an->cap_states) {
            an->cap_states = an->cap_states ? an->cap_states * 2 : 256;
            an->states = xrealloc(an->states,
                                  an->cap_states * sizeof *an->states);
        }
        state_index = (long)an->n_states;
        an->states[an->n_states++] = next;
        an->current[instance] = state_index;
        if (an->n_writes == an->cap_writes) {
            an->cap_writes = an->cap_writes ? an->cap_writes * 2 : 256;
            an->writes = xrealloc(an->writes,
                                  an->cap_writes * sizeof *an->writes);
        }
        w = &an->writes[an->n_writes++];
        w->event_id = (long)i;
        w->address = e->address;
        w->vgmticks = e->vgmticks;
        w->chip_instance = instance;
        w->command = e->command;
        w->data = data;
        w->kind = kind;
        w->reg = reg;
        w->previous = previous;
        w->value = value;
        w->known_mask = reg.has ? next.known[reg.v] : 0;
        w->noise_reset = reset;
        w->state_index = state_index;
        for (ch = 0; ch < 4; ch++) {
            DcsgSegment candidate;
            ActiveSeg *slot = &an->active[instance][ch];
            build_segment(cfg, &next, ch, slot->start, slot->start,
                          NI_SOME((long)i), state_index, &candidate);
            if (!signature_eq(&slot->seg, &candidate)) {
                if (e->vgmticks > slot->start) {
                    DcsgSegment done = slot->seg;
                    done.end_sample = e->vgmticks;
                    push_segment(an, &done);
                }
                candidate.start_sample = e->vgmticks;
                candidate.end_sample = e->vgmticks;
                slot->seg = candidate;
                slot->start = e->vgmticks;
            }
        }
    }
    for (inst = 0; inst < 2; inst++) {
        int ch;
        if (!an->active_seen[inst])
            continue;
        for (ch = 0; ch < 4; ch++) {
            ActiveSeg *slot = &an->active[inst][ch];
            if (end > slot->start) {
                DcsgSegment done = slot->seg;
                done.end_sample = end;
                push_segment(an, &done);
            }
        }
    }
    qsort(an->segments, an->n_segments, sizeof *an->segments,
          segment_cmp);
    for (i = 0; i < an->n_segments; i++)
        an->segments[i].segment_id = (long)i;
}

/* ------------------------------ dumps ---------------------------- */

static void ni_csv(FILE *out, NI x, int first)
{
    if (x.has)
        csvw_int(out, x.v, first);
    else
        csvw_field(out, "", first);
}

static void bool_csv(FILE *out, int b, int first)
{
    csvw_field(out, b ? "True" : "False", first);
}

static void dbl_csv(FILE *out, int has, double v, int first)
{
    char buf[64];
    if (!has) {
        csvw_field(out, "", first);
        return;
    }
    opll_fmt_double(buf, sizeof buf, v);
    csvw_field(out, buf, first);
}

static void regs_json(char *buf, size_t cap, const int vals[8])
{
    snprintf(buf, cap, "[%d,%d,%d,%d,%d,%d,%d,%d]", vals[0], vals[1],
             vals[2], vals[3], vals[4], vals[5], vals[6], vals[7]);
}

int natdcsg_dump(const uint8_t *raw, const NatDiag *diag,
                 const char *outdir, const char *stem,
                 JVal *issues, char **err)
{
    Config cfg;
    Analysis an;
    char name[1024];
    char path_writes[1200], path_states[1200], path_segments[1200],
        path_json[1200];
    FILE *out;
    size_t i;
    int rc = -1;

    *err = NULL;
    cfg.clock_raw = diag->dcsg_clock_raw;
    cfg.clock_hz = (long)(cfg.clock_raw & 0x3fffffffu);
    cfg.dual_chip = !!(cfg.clock_raw & 0x40000000u);
    cfg.t6w28 = !!(cfg.clock_raw & 0x80000000u);
    cfg.feedback_raw = diag->dcsg_feedback_raw;
    cfg.shift_width_raw = diag->dcsg_shift_width_raw;
    cfg.flags_raw = diag->dcsg_flags_raw;
    cfg.feedback = cfg.feedback_raw ? cfg.feedback_raw : 9;
    cfg.shift_width = cfg.shift_width_raw ? cfg.shift_width_raw : 16;
    cfg.clock_divider = (cfg.flags_raw & 8) ? 1 : 8;
    cfg.sega_zero_period = !(cfg.flags_raw & 1);
    cfg.negate = !!(cfg.flags_raw & 2);
    cfg.stereo = !(cfg.flags_raw & 4);
    cfg.ncr = !!(cfg.flags_raw & 16);

    analyze(raw, diag, &cfg, &an);

    snprintf(name, sizeof name, "%s.native.dcsg.writes.csv", stem);
    csvw_join(path_writes, sizeof path_writes, outdir, name);
    snprintf(name, sizeof name, "%s.native.dcsg.states.csv", stem);
    csvw_join(path_states, sizeof path_states, outdir, name);
    snprintf(name, sizeof name, "%s.native.dcsg.segments.csv", stem);
    csvw_join(path_segments, sizeof path_segments, outdir, name);
    snprintf(name, sizeof name, "%s.native.dcsg.analysis.json", stem);
    csvw_join(path_json, sizeof path_json, outdir, name);

    out = fopen(path_writes, "wb");
    if (!out) {
        *err = xstrdup("cannot open DCSG writes output");
        goto done;
    }
    fputs("event_id,source_event_id,address,vgmticks,original_vgmticks,"
          "loop_iteration,chip_instance,command,data,kind,register,"
          "previous_value,value,known_mask,noise_reset,state_index\r\n",
          out);
    for (i = 0; i < an.n_writes; i++) {
        const DcsgWrite *w = &an.writes[i];
        csvw_int(out, w->event_id, 1);
        csvw_int(out, w->event_id, 0);
        csvw_int(out, (long long)w->address, 0);
        csvw_int(out, (long long)w->vgmticks, 0);
        csvw_int(out, (long long)w->vgmticks, 0);
        csvw_int(out, 0, 0);
        csvw_int(out, w->chip_instance, 0);
        csvw_int(out, w->command, 0);
        csvw_int(out, w->data, 0);
        csvw_field(out, w->kind, 0);
        ni_csv(out, w->reg, 0);
        ni_csv(out, w->previous, 0);
        ni_csv(out, w->value, 0);
        csvw_int(out, w->known_mask, 0);
        bool_csv(out, w->noise_reset, 0);
        csvw_int(out, w->state_index, 0);
        csvw_endl(out);
    }
    fclose(out);

    out = fopen(path_states, "wb");
    if (!out) {
        *err = xstrdup("cannot open DCSG states output");
        goto done;
    }
    fputs("state_index,event_id,vgmticks,chip_instance,registers,"
          "known_masks,latched_register,stereo_mask,stereo_observed,"
          "noise_reset_count\r\n", out);
    {
        /* state_index -> write index (or -1 for initial states) */
        long *by_state = xmalloc(an.n_states * sizeof *by_state);
        size_t k;
        for (k = 0; k < an.n_states; k++)
            by_state[k] = -1;
        for (k = 0; k < an.n_writes; k++)
            by_state[an.writes[k].state_index] = (long)k;
        for (i = 0; i < an.n_states; i++) {
            const DcsgState *st = &an.states[i];
            const DcsgWrite *w = by_state[i] >= 0
                ? &an.writes[by_state[i]] : NULL;
            char jbuf[96];
        csvw_int(out, (long)i, 1);
        if (w)
            csvw_int(out, w->event_id, 0);
        else
            csvw_field(out, "", 0);
        csvw_int(out, w ? (long long)w->vgmticks : 0, 0);
        csvw_int(out, st->chip_instance, 0);
        regs_json(jbuf, sizeof jbuf, st->regs);
        csvw_field(out, jbuf, 0);
        regs_json(jbuf, sizeof jbuf, st->known);
        csvw_field(out, jbuf, 0);
        ni_csv(out, st->latched, 0);
        csvw_int(out, st->stereo_mask, 0);
        bool_csv(out, st->stereo_observed, 0);
            csvw_int(out, st->noise_reset_count, 0);
            csvw_endl(out);
        }
        free(by_state);
    }
    fclose(out);

    out = fopen(path_segments, "wb");
    if (!out) {
        *err = xstrdup("cannot open DCSG segments output");
        goto done;
    }
    fputs("segment_id,chip_instance,ch,start_sample,end_sample,"
          "source_event_id,state_index,period,period_known_mask,"
          "attenuation,stereo_left,stereo_right,noise_control,"
          "noise_tone2_coupled,tone2_period,noise_reset_count,"
          "frequency_hz,noise_shift_hz,audible\r\n", out);
    for (i = 0; i < an.n_segments; i++) {
        const DcsgSegment *s = &an.segments[i];
        csvw_int(out, s->segment_id, 1);
        csvw_int(out, s->chip_instance, 0);
        csvw_int(out, s->ch, 0);
        csvw_int(out, (long long)s->start_sample, 0);
        csvw_int(out, (long long)s->end_sample, 0);
        ni_csv(out, s->source_event_id, 0);
        csvw_int(out, s->state_index, 0);
        ni_csv(out, s->period, 0);
        csvw_int(out, s->period_known_mask, 0);
        ni_csv(out, s->attenuation, 0);
        bool_csv(out, s->stereo_left, 0);
        bool_csv(out, s->stereo_right, 0);
        ni_csv(out, s->noise_control, 0);
        bool_csv(out, s->noise_tone2_coupled, 0);
        ni_csv(out, s->tone2_period, 0);
        csvw_int(out, s->noise_reset_count, 0);
        dbl_csv(out, s->freq_has, s->frequency_hz, 0);
        dbl_csv(out, s->shift_has, s->noise_shift_hz, 0);
        bool_csv(out, s->audible, 0);
        csvw_endl(out);
    }
    fclose(out);

    {
        JVal *root = jv_object();
        JVal *config = jv_object();
        JVal *paths = jv_object();
        jv_set(config, "clock_raw", jv_int((long long)cfg.clock_raw));
        jv_set(config, "clock_hz", jv_int(cfg.clock_hz));
        jv_set(config, "dual_chip", jv_bool(cfg.dual_chip));
        jv_set(config, "t6w28", jv_bool(cfg.t6w28));
        jv_set(config, "feedback_raw", jv_int(cfg.feedback_raw));
        jv_set(config, "shift_width_raw", jv_int(cfg.shift_width_raw));
        jv_set(config, "flags_raw", jv_int(cfg.flags_raw));
        jv_set(config, "feedback", jv_int(cfg.feedback));
        jv_set(config, "shift_width", jv_int(cfg.shift_width));
        jv_set(config, "clock_divider", jv_int(cfg.clock_divider));
        jv_set(config, "sega_zero_period",
               jv_bool(cfg.sega_zero_period));
        jv_set(config, "negate", jv_bool(cfg.negate));
        jv_set(config, "stereo", jv_bool(cfg.stereo));
        jv_set(config, "ncr", jv_bool(cfg.ncr));
        jv_set(root, "config", config);
        jv_set(root, "end_sample",
               jv_int((long long)diag->source_end_sample));
        jv_set(root, "writes", jv_int((long long)an.n_writes));
        jv_set(root, "states", jv_int((long long)an.n_states));
        jv_set(root, "segments", jv_int((long long)an.n_segments));
        jv_set(root, "issues", jv_clone(an.issue_list));
        jv_set(root, "reset_policy",
               jv_string("unobserved register values remain unknown"));
        jv_set(root, "source_phase_emulated", jv_bool(0));
        jv_set(paths, "writes", jv_string(path_writes));
        jv_set(paths, "states", jv_string(path_states));
        jv_set(paths, "segments", jv_string(path_segments));
        jv_set(root, "paths", paths);
        if (jv_write_file(path_json, root) != 0) {
            jv_free(root);
            *err = xstrdup("cannot open DCSG analysis output");
            goto done;
        }
        jv_free(root);
    }
    if (an.issue_list->n > 0)
        jv_set(issues, "dcsg", jv_clone(an.issue_list));
    rc = 0;

done:
    jv_free(an.issue_list);
    free(an.states);
    free(an.writes);
    free(an.segments);
    return rc;
}
