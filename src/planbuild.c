/*
 * planbuild.c - see planbuild.h.
 */
#include "planbuild.h"

#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "csvw.h"
#include "loopplan.h"
#include "mml.h"
#include "opll.h"
#include "oplltarget.h"
#include "sha256.h"
#include "util.h"

#define BOUND_SAMPLES 352       /* sample_threshold(8.0) */
#define FM_STATE_SAMPLES 1058   /* sample_threshold(24.0) */

/* ---------------------------------------------------------------- */
/* PlanMapper                                                        */
/* ---------------------------------------------------------------- */

void plan_mapper_init(PlanMapper *mapper)
{
    memset(mapper, 0, sizeof *mapper);
}

void plan_mapper_free(PlanMapper *mapper)
{
    if (mapper->plan)
        free(mapper->plan);
    if (mapper->melody)
        nmelody_free(mapper->melody);
    nevidence_free(&mapper->evidence);
    nstate_evidence_free(&mapper->state_evidence);
    if (mapper->report)
        jv_free(mapper->report);
    free(mapper->error);
    memset(mapper, 0, sizeof *mapper);
}

static void mapper_fail(PlanMapper *mapper, const char *message)
{
    free(mapper->error);
    mapper->error = xstrdup(message);
}

/* round(Fraction(str(step)) * Fraction(44100*60, tempo*48)) with
 * Python's round-half-even, computed exactly. */
static long long step_sample_calc(long tempo, double step)
{
    char text[64];
    long long num, den = 1;
    if (step == (double)(long long)step) {
        num = (long long)step;
    } else {
        /* Parse the repr decimal into num/den. */
        char *p, *dot, *exp;
        long long mantissa = 0;
        long scale = 0, exponent = 0;
        int negative = 0;
        opll_fmt_double(text, sizeof text, step);
        p = text;
        if (*p == '-') {
            negative = 1;
            p++;
        }
        dot = strchr(p, '.');
        exp = strchr(p, 'e');
        if (!exp)
            exp = strchr(p, 'E');
        {
            char *end = exp ? exp : p + strlen(p);
            char *q;
            for (q = p; q < end; q++) {
                if (*q == '.')
                    continue;
                mantissa = mantissa * 10 + (*q - '0');
                if (dot && q > dot)
                    scale++;
            }
        }
        if (exp)
            exponent = strtol(exp + 1, NULL, 10);
        if (exponent >= 0) {
            num = mantissa;
            while (exponent-- > 0)
                num *= 10;
            den = 1;
            while (scale-- > 0) {
                if (num % 10 == 0)
                    num /= 10;
                else
                    den *= 10;
            }
        } else {
            num = mantissa;
            den = 1;
            scale += -exponent;
            while (scale-- > 0)
                den *= 10;
        }
        if (negative)
            num = -num;
    }
    {
        __int128 n = (__int128)num * 2646000;
        __int128 d = (__int128)den * tempo * 48;
        __int128 q = n / d, r = n % d;
        __int128 ar = r < 0 ? -r : r;
        if (2 * ar > d || (2 * ar == d && (q & 1)))
            q += (n < 0) != (d < 0) ? -1 : 1;
        return (long long)q;
    }
}

long long pm_step_sample(const PlanMapper *mapper, double step)
{
    long tempo = mapper->plan ? mapper->plan->tempo : 225;
    return step_sample_calc(tempo, step);
}

int pm_source_step(PlanMapper *mapper, long long sample, long *out)
{
    if (mapper->plan) {
        double position = plan_position(mapper->plan, (double)sample);
        long step = py_round(position);
        double shift;
        if (step < 0)
            step = 0;
        shift = fabs((double)step - position) * plan_sps(mapper->plan);
        if (shift > mapper->plan->tolerance_samples) {
            mapper_fail(mapper, "A musical boundary would exceed the "
                                "correction tolerance");
            return -1;
        }
        *out = step;
        return 0;
    }
    *out = mml_get_ticks((double)sample / 44100.0) * 3;
    return 0;
}

int pm_source_sample(PlanMapper *mapper, long long sample, long long *out)
{
    long step;
    if (pm_source_step(mapper, sample, &step) != 0)
        return -1;
    *out = step_sample_calc(mapper->plan ? mapper->plan->tempo : 225,
                            (double)step);
    return 0;
}

long long pm_sample(const PlanMapper *mapper, long long tick,
                    int has_source, long long source)
{
    PlanMapper *m = (PlanMapper *)mapper;
    if (!mapper->plan)
        return tick * 735;
    {
        long long original = has_source ? source : tick * 735;
        long long out;
        if (pm_source_sample(m, original, &out) != 0)
            return LLONG_MIN;   /* caller checks mapper->error */
        return out;
    }
}

int pm_boundaries(PlanMapper *mapper, const long long *ticks,
                  const long long *sources, const int *has_source,
                  size_t n, long long *out)
{
    size_t i;
    if (!mapper->plan) {
        for (i = 0; i < n; i++)
            out[i] = ticks[i] * 735;
        return 0;
    }
    {
        long previous = 0;
        for (i = 0; i < n; i++) {
            /* sources/has_source may be NULL: Python's
             * boundaries(ticks) defaults every source sample
             * to None, i.e. tick * 735. */
            long step = control_boundary_step(
                (double)ticks[i], mapper->plan, previous,
                has_source ? has_source[i] : 0,
                sources ? (double)sources[i] : 0.0);
            if (step < 0) {
                mapper_fail(mapper, "A PSG/SCC boundary would exceed "
                                    "the correction tolerance");
                return -1;
            }
            previous = step;
            out[i] = pm_step_sample(mapper, (double)step);
        }
    }
    return 0;
}

int plan_mapper_choose(PlanMapper *mapper, const OSegSet *segs,
                       const PatchUpdates *updates_vg,
                       char **err_type, char **err_msg)
{
    JVal *report = jv_object();
    TimingPlan *plan;
    plan_mapper_init(mapper);
    jv_set(report, "enabled", jv_bool(1));
    jv_set(report, "applied", jv_bool(0));
    jv_set(report, "status", jv_string("unchanged"));
    jv_set(report, "reason", jv_string("no confident shared clock"));
    jv_set(report, "normalization_ms", jv_double(8.0));
    jv_set(report, "fm_state_ms", jv_double(24.0));
    jv_set(report, "source_segments_unchanged", jv_bool(1));
    plan = infer_timing(segs, BOUND_SAMPLES);
    if (!plan) {
        mapper->report = report;
        return 0;
    }
    {
        JVal *timing = jv_object();
        jv_set(timing, "tempo", jv_int(plan->tempo));
        jv_set(timing, "grid", jv_int(plan->grid));
        jv_set(timing, "samples_per_grid", jv_double(plan->samples_per_grid));
        jv_set(timing, "phase_samples", jv_double(plan->phase_samples));
        jv_set(timing, "coverage", jv_double(plan->coverage));
        /* sample_threshold() returns an int in Python. */
        jv_set(timing, "tolerance_samples",
               jv_int((long long)plan->tolerance_samples));
        jv_set(report, "timing", timing);
    }
    {
        NMelody *melody = plan_melody_ex(segs, updates_vg, plan, 9,
                                         FM_STATE_SAMPLES,
                                         &mapper->evidence,
                                         &mapper->state_evidence);
        OSegSet proxies;
        double maximum = 0;
        size_t i, omitted = 0;
        if (!melody) {
            if (!plan_melody_error_is_value()) {
                *err_type = xstrdup("TypeError");
                *err_msg = xstrdup(plan_melody_error());
                jv_free(report);
                free(plan);
                return -1;
            }
            jv_set(report, "reason", jv_string(plan_melody_error()));
            mapper->report = report;
            free(plan);
            return 0;
        }
        if (retime_rhythm(segs, plan, &proxies, &maximum) != 0) {
            jv_set(report, "reason", jv_string(retime_rhythm_error()));
            mapper->report = report;
            nmelody_free(melody);
            nevidence_free(&mapper->evidence);
            nstate_evidence_free(&mapper->state_evidence);
            free(plan);
            return 0;
        }
        retime_proxies_free(&proxies);
        for (i = 0; i < mapper->state_evidence.n; i++)
            if (mapper->state_evidence.v[i].omitted)
                omitted++;
        jv_set(report, "applied", jv_bool(1));
        jv_set(report, "status", jv_string("applied"));
        jv_set(report, "reason", jv_string(""));
        jv_set(report, "target_note_count",
               jv_int((long long)mapper->evidence.n));
        if (maximum > 0)
            jv_set(report, "maximum_rhythm_shift_samples",
                   jv_double(maximum));
        else
            jv_set(report, "maximum_rhythm_shift_samples", jv_int(0));
        jv_set(report, "omitted_states", jv_int((long long)omitted));
        mapper->plan = plan;
        mapper->melody = melody;
        mapper->report = report;
    }
    return 0;
}

/* ---------------------------------------------------------------- */
/* shared helpers                                                    */
/* ---------------------------------------------------------------- */

static char *fmt_id(const char *fmt, const char *chip, long channel,
                    long index)
{
    char buf[256];
    snprintf(buf, sizeof buf, fmt, chip, channel, index);
    return xstrdup(buf);
}

static void add_control(Plan *plan, long long sample, const char *chip,
                        int has_channel, long channel, const char *kind,
                        const long *value, size_t n_value, long long order,
                        const char *unit_id, int has_source,
                        long long source, int has_event, long long event,
                        const long *indices, size_t n_indices,
                        const char *origin)
{
    PlanControl ctl;
    memset(&ctl, 0, sizeof ctl);
    ctl.sample = sample;
    ctl.chip = xstrdup(chip);
    ctl.has_channel = has_channel;
    ctl.channel = channel;
    ctl.kind = xstrdup(kind);
    if (n_value) {
        ctl.value = (long *)xmalloc(n_value * sizeof *ctl.value);
        memcpy(ctl.value, value, n_value * sizeof *ctl.value);
        ctl.n_value = n_value;
    }
    ctl.order = order;
    ctl.unit_id = unit_id ? xstrdup(unit_id) : NULL;
    ctl.has_source_sample = has_source;
    ctl.source_sample = source;
    ctl.has_source_event = has_event;
    ctl.source_event_id = event;
    if (n_indices) {
        ctl.source_indices = (long *)xmalloc(n_indices *
                                             sizeof *ctl.source_indices);
        memcpy(ctl.source_indices, indices,
               n_indices * sizeof *ctl.source_indices);
        ctl.n_indices = n_indices;
    }
    ctl.origin = xstrdup(origin);
    plan_add_control(plan, &ctl);
}

static JVal *params_pair_int(const char *name, long long value)
{
    JVal *pair = jv_array();
    jv_push(pair, jv_string(name));
    jv_push(pair, jv_int(value));
    return pair;
}

static JVal *params_pair_bool(const char *name, int value)
{
    JVal *pair = jv_array();
    jv_push(pair, jv_string(name));
    jv_push(pair, jv_bool(value));
    return pair;
}

static JVal *params_pair_str(const char *name, const char *value)
{
    JVal *pair = jv_array();
    jv_push(pair, jv_string(name));
    jv_push(pair, jv_string(value));
    return pair;
}

/* rendered_period() of py/psg_scc_target.py. */
static long rendered_period(const ChipSeg *seg)
{
    static const long base_periods[12] = {
        3421, 3228, 3047, 2876, 2715, 2562, 2419, 2283, 2155, 2034,
        1920, 1812
    };
    static const char *const scales[12] = {
        "c", "c+", "d", "d+", "e", "f", "f+", "g", "g+", "a", "a+", "b"
    };
    int idx = -1, i;
    long base, detune;
    for (i = 0; i < 12; i++)
        if (seg->scale && strcmp(seg->scale, scales[i]) == 0)
            idx = i;
    if (idx < 0)
        return seg->tone_period;
    base = base_periods[idx] >> ((int)seg->octave - 1);
    detune = base - seg->tone_period;
    if (detune < -127)
        detune = -127;
    if (detune > 127)
        detune = 127;
    return base - detune;
}

/* ---------------------------------------------------------------- */
/* build_psg_scc (py/psg_scc_execution.py)                           */
/* ---------------------------------------------------------------- */

typedef struct {
    long long tick;
    long event_id;
    long mask;
} Articulation;

int build_psg_scc_plan(PlanMapper *mapper, const Perf *perf,
                       const ChipSegSet *segs, const uint8_t *raw,
                       const NatDiag *diag, Plan *out, char **err_msg)
{
    const char *chip = perf->is_scc ? "scc" : "psg";
    int is_scc = perf->is_scc;
    long long end = 0, source_end = 0;
    size_t s, ci, ni, ei;
    long env[2] = {0, 0};
    Articulation *articulation = NULL;
    size_t n_art = 0, cap_art = 0;
    long wave_limit = (diag->scc_clock_raw & 0x80000000u) ? 160 : 128;
    plan_init(out);
    /* end / source_end over every source segment. */
    for (s = 0; s < (size_t)segs->nch; s++) {
        size_t k;
        for (k = 0; k < segs->per[s].n; k++) {
            const ChipSeg *seg = &segs->per[s].v[k];
            long long at = pm_sample(mapper, seg->ticks + seg->l, 0, 0);
            if (mapper->error)
                goto fail;
            if (at > end)
                end = at;
            if (seg->has_vgmticks_end && seg->vgmticks_end > source_end)
                source_end = seg->vgmticks_end;
        }
    }
    for (ci = 0; ci < perf->nchs; ci++) {
        const PerfChannel *channel = &perf->chs[ci];
        const ChipSegVec *vec = NULL;
        long long *ends;
        int si;
        for (si = 0; si < segs->nch; si++)
            if (segs->chs[si] == channel->ch)
                vec = &segs->per[si];
        if (!vec)
            continue;
        ends = (long long *)xmalloc(
            (channel->nnotes ? channel->nnotes : 1) * sizeof *ends);
        {
            long long *ticks = (long long *)xmalloc(
                (channel->nnotes ? channel->nnotes : 1) * sizeof *ticks);
            long long *srcs = (long long *)xmalloc(
                (channel->nnotes ? channel->nnotes : 1) * sizeof *srcs);
            int *has = (int *)xmalloc(
                (channel->nnotes ? channel->nnotes : 1) * sizeof *has);
            for (ni = 0; ni < channel->nnotes; ni++) {
                const PerfNote *note = &channel->notes[ni];
                const ChipSeg *last =
                    &vec->v[note->indices[note->nindices - 1]];
                ticks[ni] = note->start + note->length;
                has[ni] = last->has_vgmticks_end;
                srcs[ni] = last->vgmticks_end;
            }
            if (pm_boundaries(mapper, ticks, srcs, has, channel->nnotes,
                              ends) != 0) {
                free(ticks);
                free(srcs);
                free(has);
                free(ends);
                goto fail;
            }
            free(ticks);
            free(srcs);
            free(has);
        }
        for (ni = 0; ni < channel->nnotes; ni++) {
            const PerfNote *note = &channel->notes[ni];
            const ChipSeg *first = &vec->v[note->indices[0]];
            const ChipSeg *last =
                &vec->v[note->indices[note->nindices - 1]];
            long long start, stop;
            char *uid = fmt_id("%s:%ld:note%zu", chip, channel->ch,
                               (long)ni);
            int has_period = !note->rest;
            long period = has_period ? rendered_period(first) : 0;
            int hardware_envelope = !note->rest && !is_scc &&
                                    first->envelope_enabled;
            int period_exact = !has_period || period == first->tone_period;
            PlanUnit unit;
            if (ni && channel->notes[ni - 1].start +
                          channel->notes[ni - 1].length == note->start)
                start = ends[ni - 1];
            else {
                start = pm_sample(mapper, note->start, 0, 0);
                if (mapper->error) {
                    free(uid);
                    free(ends);
                    goto fail;
                }
            }
            stop = ends[ni];
            if (stop > end)
                end = stop;
            memset(&unit, 0, sizeof unit);
            unit.unit_id = xstrdup(uid);
            unit.chip = xstrdup(chip);
            unit.channel = channel->ch;
            unit.start_sample = start;
            unit.end_sample = stop;
            unit.rest = note->rest;
            unit.articulation = xstrdup("score_partition");
            if (note->nindices) {
                unit.source_indices = (long *)xmalloc(
                    note->nindices * sizeof *unit.source_indices);
                memcpy(unit.source_indices, note->indices,
                       note->nindices * sizeof *unit.source_indices);
                unit.n_indices = note->nindices;
            }
            unit.has_source_start = first->has_vgmticks;
            unit.source_start = first->vgmticks;
            unit.has_source_end = last->has_vgmticks_end;
            unit.source_end = last->vgmticks_end;
            if (note->ngates) {
                size_t g;
                unit.gate_ids = (char **)xmalloc(
                    note->ngates * sizeof *unit.gate_ids);
                for (g = 0; g < note->ngates; g++)
                    unit.gate_ids[g] = fmt_id("%s:%ld:gate%ld", chip,
                                              channel->ch,
                                              note->gate_ids[g]);
                unit.n_gate_ids = note->ngates;
            }
            {
                JVal *params = jv_array();
                JVal *runs = jv_array();
                size_t r;
                for (r = 0; r < note->nruns; r++) {
                    JVal *run = jv_array();
                    jv_push(run, jv_int(note->runs[r].volume));
                    jv_push(run, jv_int(note->runs[r].length));
                    jv_push(runs, run);
                }
                jv_push(params, params_pair_int("native_period",
                                                first->tone_period));
                if (has_period)
                    jv_push(params, params_pair_int("accepted_period",
                                                    period));
                else {
                    JVal *pair = jv_array();
                    jv_push(pair, jv_string("accepted_period"));
                    jv_push(pair, jv_null());
                    jv_push(params, pair);
                }
                {
                    JVal *pair = jv_array();
                    jv_push(pair, jv_string("volume_runs"));
                    jv_push(pair, runs);
                    jv_push(params, pair);
                }
                if (is_scc) {
                    jv_push(params, params_pair_int("waveform_id",
                                                    first->waveform_id));
                    jv_push(params, params_pair_str("waveform_hex",
                                                    first->waveform_hex
                                                        ? first->waveform_hex
                                                        : ""));
                } else {
                    jv_push(params, params_pair_int("mode", first->mode));
                    jv_push(params, params_pair_int("noise_period",
                                                    first->noise_period));
                    jv_push(params, params_pair_bool(
                                        "native_envelope_enabled",
                                        first->envelope_enabled != 0));
                    jv_push(params, params_pair_bool("hardware_envelope",
                                                     hardware_envelope));
                    jv_push(params, params_pair_int("envelope_period",
                                                    first->envelope_period));
                    jv_push(params, params_pair_int("envelope_shape",
                                                    first->envelope_shape));
                }
                unit.parameters = params;
            }
            plan_add_unit(out, &unit);
            if (!period_exact) {
                JVal *decision = jv_array();
                jv_push(decision, jv_string(uid));
                jv_push(decision, jv_string("period_approximated"));
                jv_push(decision, jv_int(first->tone_period));
                jv_push(decision, jv_int(period));
                jv_push(out->decisions, decision);
            }
            /* emit() with the note's default source time. */
#define EMIT(at_, kind_, value_, n_, offset_, has_src_, src_)              \
            add_control(out, (at_), chip, 1, channel->ch, (kind_),        \
                        (value_), (n_),                                    \
                        1000000000LL + (long long)ni * 10 + (offset_),     \
                        uid, (has_src_), (src_), 0, 0, note->indices,      \
                        note->nindices, "accepted_score")
            if (note->rest) {
                long value[1] = {0};
                EMIT(start, "gate", value, 1, 0, first->has_vgmticks,
                     first->vgmticks);
                free(uid);
                continue;
            }
            {
                long value[1];
                value[0] = period;
                EMIT(start, "pitch", value, 1, 0, first->has_vgmticks,
                     first->vgmticks);
                if (!is_scc) {
                    value[0] = first->mode;
                    EMIT(start, "psg_mode", value, 1, 0,
                         first->has_vgmticks, first->vgmticks);
                    value[0] = hardware_envelope ? 1 : 0;
                    EMIT(start, "psg_envelope_enable", value, 1, 0,
                         first->has_vgmticks, first->vgmticks);
                }
                value[0] = 1;
                EMIT(start, "gate", value, 1, 1, first->has_vgmticks,
                     first->vgmticks);
                if (hardware_envelope) {
                    value[0] = 15;
                    EMIT(start, "volume", value, 1, 2,
                         first->has_vgmticks, first->vgmticks);
                } else {
                    long long cursor = note->start;
                    size_t r;
                    for (r = 0; r < note->nruns; r++) {
                        long long at = start + (cursor - note->start) * 735;
                        if (at < stop) {
                            const ChipSeg *native_seg = NULL;
                            size_t k;
                            for (k = 0; k < note->nindices; k++)
                                if (vec->v[note->indices[k]].ticks ==
                                    cursor) {
                                    native_seg = &vec->v[note->indices[k]];
                                    break;
                                }
                            value[0] = note->runs[r].volume;
                            if (native_seg)
                                EMIT(at, "volume", value, 1, 2,
                                     native_seg->has_vgmticks,
                                     native_seg->vgmticks);
                            else
                                EMIT(at, "volume", value, 1, 2, 0, 0);
                        } else {
                            JVal *decision = jv_array();
                            jv_push(decision, jv_string(uid));
                            jv_push(decision,
                                    jv_string("volume_run_clipped_at_accepted_end"));
                            jv_push(decision, jv_int(cursor));
                            jv_push(decision, jv_int(at));
                            jv_push(decision, jv_int(stop));
                            jv_push(out->decisions, decision);
                        }
                        cursor += note->runs[r].length;
                    }
                }
                value[0] = 0;
                EMIT(stop, "gate", value, 1, 0, last->has_vgmticks_end,
                     last->vgmticks_end);
            }
            free(uid);
#undef EMIT
        }
        free(ends);
    }
    /* Ordered source shared controls. */
    for (ei = 0; ei < diag->n_events; ei++) {
        const NatEvent *ev = &diag->events[ei];
        long long at;
        if ((long long)(ev->vgmticks + ev->wait) > source_end)
            source_end = (long long)(ev->vgmticks + ev->wait);
        if (pm_source_sample(mapper, (long long)ev->vgmticks, &at) != 0)
            goto fail;
        if (!is_scc && ev->command == 0xA0) {
            int reg = raw[ev->address + 1];
            int value = raw[ev->address + 2];
            long v[1];
            if (reg == 7) {
                if (n_art == cap_art) {
                    cap_art = cap_art ? cap_art * 2 : 32;
                    articulation = (Articulation *)xrealloc(
                        articulation, cap_art * sizeof *articulation);
                }
                articulation[n_art].tick = (long long)ev->vgmticks;
                articulation[n_art].event_id = (long)ei;
                articulation[n_art].mask = value & 63;
                n_art++;
            }
            if (reg == 6) {
                v[0] = value & 31;
                add_control(out, at, chip, 0, 0, "psg_noise", v, 1,
                            (long long)ei, NULL, 1, (long long)ev->vgmticks,
                            1, (long long)ei, NULL, 0,
                            "ordered_source_shared_control");
            } else if (reg == 11 || reg == 12) {
                env[reg - 11] = value;
                v[0] = env[0] | (env[1] << 8);
                add_control(out, at, chip, 0, 0, "psg_envelope_period", v,
                            1, (long long)ei, NULL, 1,
                            (long long)ev->vgmticks, 1, (long long)ei,
                            NULL, 0, "ordered_source_shared_control");
            } else if (reg == 13) {
                v[0] = value & 15;
                add_control(out, at, chip, 0, 0, "psg_envelope_shape", v,
                            1, (long long)ei, NULL, 1,
                            (long long)ev->vgmticks, 1, (long long)ei,
                            NULL, 0, "ordered_source_shared_control");
            }
        } else if (is_scc && ev->command == 0xD2) {
            int port = raw[ev->address + 1];
            int reg = raw[ev->address + 2];
            int value = raw[ev->address + 3];
            if ((port == 0 || port == 4) && reg < wave_limit) {
                long v[3] = {reg / 32, reg % 32, value};
                add_control(out, at, chip, 0, 0, "wave_write", v, 3,
                            (long long)ei, NULL, 1, (long long)ev->vgmticks,
                            1, (long long)ei, NULL, 0,
                            "ordered_source_shared_control");
            } else if (port == 3) {
                if (n_art == cap_art) {
                    cap_art = cap_art ? cap_art * 2 : 32;
                    articulation = (Articulation *)xrealloc(
                        articulation, cap_art * sizeof *articulation);
                }
                articulation[n_art].tick = (long long)ev->vgmticks;
                articulation[n_art].event_id = (long)ei;
                articulation[n_art].mask = value & 31;
                n_art++;
            }
        }
    }
    {
        long long at;
        if (pm_source_sample(mapper, source_end, &at) != 0)
            goto fail;
        if (at > end)
            end = at;
    }
    /* Zero-width articulation restoration. */
    {
        long incoming = is_scc ? 0 : 63;
        size_t pos = 0;
        int nch = is_scc ? 5 : 3;
        while (pos < n_art) {
            size_t following = pos + 1, bi;
            long stamp = articulation[pos].tick;
            long final_mask;
            int ch;
            while (following < n_art && articulation[following].tick == stamp)
                following++;
            final_mask = articulation[following - 1].mask;
            for (ch = 0; ch < nch; ch++) {
                long previous, final_state;
                int restored;
                if (is_scc) {
                    previous = (incoming >> ch) & 1;
                    final_state = (final_mask >> ch) & 1;
                } else {
                    previous = ((!(incoming >> ch & 1)) |
                                ((!(incoming >> (ch + 3) & 1)) << 1));
                    final_state = ((!(final_mask >> ch & 1)) |
                                   ((!(final_mask >> (ch + 3) & 1)) << 1));
                }
                restored = (following - pos) > 1 && final_state == previous;
                for (bi = pos; bi < following; bi++) {
                    long current;
                    if (is_scc)
                        current = (articulation[bi].mask >> ch) & 1;
                    else
                        current = ((!(articulation[bi].mask >> ch & 1)) |
                                   ((!(articulation[bi].mask >> (ch + 3) & 1))
                                    << 1));
                    if (current != previous) {
                        int terminal = !restored &&
                                       articulation[bi].tick == source_end &&
                                       current == 0 &&
                                       articulation[bi].event_id ==
                                           articulation[following - 1].event_id;
                        if (restored || terminal) {
                            long long at;
                            long v[1] = {current};
                            if (terminal) {
                                at = end;
                            } else if (pm_source_sample(
                                           mapper, articulation[bi].tick,
                                           &at) != 0) {
                                free(articulation);
                                goto fail;
                            }
                            add_control(
                                out, at, chip, 1, ch,
                                is_scc ? "gate" : "psg_mode", v, 1,
                                terminal ? 2000000000LL +
                                               articulation[bi].event_id
                                         : articulation[bi].event_id,
                                NULL, 1, articulation[bi].tick, 1,
                                articulation[bi].event_id, NULL, 0,
                                terminal ? "observed_terminal_off"
                                         : "observed_zero_transition");
                        }
                    }
                    previous = current;
                }
            }
            incoming = final_mask;
            pos = following;
        }
    }
    free(articulation);
    out->end_sample = end;
    out->source_end_sample = source_end;
    plan_add_clock(out, chip, 1789773);
    plan_meta_set(out, "adapter",
                  jv_string("accepted_psg_scc_performance"));
    plan_meta_set(out, "patterns_executable", jv_bool(0));
    plan_meta_set(out, "volume_clock_hz", jv_int(60));
    plan_meta_set(out, "shared_control_source", jv_string("raw_ordered"));
    plan_meta_set(out, "coincident_control_order",
                  jv_string("ordered_source_shared_before_accepted_unit_controls"));
    plan_meta_set(out, "zero_time_native_state",
                  jv_string("restored_same_sample_edges_executable_other_state_retained_by_performance"));
    return 0;
fail:
    free(articulation);
    *err_msg = xstrdup(mapper->error ? mapper->error
                                     : "PSG/SCC boundary error");
    plan_free(out);
    return -1;
}

/* ---------------------------------------------------------------- */
/* build_opll (py/opll_execution.py)                                 */
/* ---------------------------------------------------------------- */

typedef struct {
    long long tick;
    long ordinal;
    const char *kind;           /* "patch_write" / "rhythm_register" */
    long reg, value;
} GlobalWrite;

typedef struct {
    GlobalWrite *v;
    size_t n, cap;
} GlobalVec;

typedef struct {
    long long tick;
    long ordinal;
    long channel;
    long state[6];              /* fnum, block, keyon, inst, vol, sus */
} OrderEntry;

typedef struct {
    OrderEntry *v;
    size_t n, cap;
} OrderVec;

static long long original_of(const OSeg *seg, int end)
{
    if (end)
        return seg->has_vgmticks_end ? seg->vgmticks_end
                                     : seg->tick_end * 735LL;
    return seg->has_vgmticks ? seg->vgmticks : seg->tick_start * 735LL;
}

/* _source_globals(): ordered patch/rhythm writes, per-(tick, ch)
 * register states, and the raw stream end. */
static void source_globals(const uint8_t *raw, const NatDiag *diag,
                           GlobalVec *globals, OrderVec *orders,
                           long long *raw_end)
{
    long registers[64];
    int rhythm = 0;
    size_t ei;
    memset(registers, 0, sizeof registers);
    *raw_end = 0;
    for (ei = 0; ei < diag->n_events; ei++) {
        const NatEvent *ev = &diag->events[ei];
        long reg, value, ch;
        if ((long long)(ev->vgmticks + ev->wait) > *raw_end)
            *raw_end = (long long)(ev->vgmticks + ev->wait);
        if (ev->command != 0x51)
            continue;
        reg = raw[ev->address + 1];
        value = raw[ev->address + 2];
        if (reg < 64)
            registers[reg] = value;
        if (reg <= 7 || reg == 0x0e ||
            (rhythm && ((reg >= 0x16 && reg <= 0x18) ||
                        (reg >= 0x26 && reg <= 0x28) ||
                        (reg >= 0x36 && reg <= 0x38)))) {
            GlobalWrite gw;
            gw.tick = (long long)ev->vgmticks;
            gw.ordinal = (long)ei;
            gw.kind = reg <= 7 ? "patch_write" : "rhythm_register";
            gw.reg = reg;
            gw.value = value;
            if (globals->n == globals->cap) {
                globals->cap = globals->cap ? globals->cap * 2 : 32;
                globals->v = (GlobalWrite *)xrealloc(
                    globals->v, globals->cap * sizeof *globals->v);
            }
            globals->v[globals->n++] = gw;
        }
        if (reg == 0x0e)
            rhythm = (value & 32) != 0;
        if ((reg >= 0x10 && reg <= 0x18) || (reg >= 0x20 && reg <= 0x28) ||
            (reg >= 0x30 && reg <= 0x38)) {
            OrderEntry entry;
            long high, voice;
            ch = reg & 15;
            high = registers[0x20 + ch];
            voice = registers[0x30 + ch];
            entry.tick = (long long)ev->vgmticks;
            entry.ordinal = (long)ei;
            entry.channel = ch;
            entry.state[0] = registers[0x10 + ch] | ((high & 1) << 8);
            entry.state[1] = (high >> 1) & 7;
            entry.state[2] = (high & 16) ? 1 : 0;
            entry.state[3] = voice >> 4;
            entry.state[4] = voice & 15;
            entry.state[5] = (high >> 5) & 1;
            if (orders->n == orders->cap) {
                orders->cap = orders->cap ? orders->cap * 2 : 32;
                orders->v = (OrderEntry *)xrealloc(
                    orders->v, orders->cap * sizeof *orders->v);
            }
            orders->v[orders->n++] = entry;
        }
    }
}

static int state_matches(const OrderEntry *entry, const OSeg *seg)
{
    return entry->state[0] == seg->fnum && entry->state[1] == seg->block &&
           entry->state[2] == (seg->keyon ? 1 : 0) &&
           entry->state[3] == seg->inst && entry->state[4] == seg->vol &&
           entry->state[5] == seg->sus;
}

static int append_globals(PlanMapper *mapper, Plan *plan,
                          const GlobalVec *globals)
{
    size_t i;
    for (i = 0; i < globals->n; i++) {
        const GlobalWrite *gw = &globals->v[i];
        long long at;
        long v[2] = {gw->reg, gw->value};
        if (pm_source_sample(mapper, gw->tick, &at) != 0)
            return -1;
        add_control(plan, at, "opll", 0, 0, gw->kind, v, 2,
                    gw->ordinal * 16, NULL, 1, gw->tick, 1, gw->ordinal,
                    NULL, 0, "observed_global_register");
    }
    return 0;
}

/* _loop_sample(): the source loop point on a command boundary. */
static int loop_sample(PlanMapper *mapper, const uint8_t *raw,
                       size_t raw_size, const NatDiag *diag,
                       int *has_loop, long long *out)
{
    uint32_t offset;
    size_t address, ei;
    *has_loop = 0;
    if (raw_size < 0x20)
        return 0;
    offset = (uint32_t)raw[0x1c] | ((uint32_t)raw[0x1d] << 8) |
             ((uint32_t)raw[0x1e] << 16) | ((uint32_t)raw[0x1f] << 24);
    if (!offset)
        return 0;
    address = 0x1c + offset;
    for (ei = 0; ei < diag->n_events; ei++)
        if (diag->events[ei].address == address) {
            long long at;
            if (pm_source_sample(mapper,
                                 (long long)diag->events[ei].vgmticks,
                                 &at) != 0)
                return -1;
            *has_loop = 1;
            *out = at;
            return 0;
        }
    mapper_fail(mapper, "OPLL source loop does not land on a command "
                        "boundary");
    return -1;
}

static void plan_finish_opll(Plan *plan, long long end, long long source_end)
{
    plan->end_sample = end;
    plan->source_end_sample = source_end;
    plan_add_clock(plan, "opll", 3579545);
}

/* note_pitch() of py/opll_target.py. */
static void note_pitch(long octave, const char *note, long *fnum,
                       long *block)
{
    static const long fnums[12] = {172, 182, 194, 205, 217, 230,
                                   244, 258, 273, 290, 307, 325};
    static const char *const names[12] = {
        "c", "c+", "d", "d+", "e", "f", "f+", "g", "g+", "a", "a+", "b"
    };
    int i;
    if (strcmp(note, "r") == 0) {
        *fnum = 0;
        *block = 0;
        return;
    }
    for (i = 0; i < 12; i++)
        if (strcmp(note, names[i]) == 0)
            break;
    *fnum = fnums[i < 12 ? i : 0];
    *block = octave - 1;
    if (*block < 0)
        *block = 0;
    if (*block > 7)
        *block = 7;
}

/* find_patterns() of py/rhythm_patterns.py over item signatures. */
typedef struct {
    long pattern_id, group_start, repeats;
} PatternUse;

static size_t find_patterns(Key **keys, size_t n, PatternUse **out)
{
    PatternUse *uses = NULL;
    size_t nuses = 0, capuses = 0, start = 0;
    Key ***patterns = NULL;
    size_t *pattern_lens = NULL;
    size_t npatterns = 0, cappatterns = 0;
    *out = NULL;
    while (start < n) {
        size_t width = 1, repeats = 1, saving = 0, size, i;
        long id = -1;
        for (size = 1; size <= (n - start) / 2; size++) {
            size_t count = 1;
            int equal = 1;
            /* py/rhythm_patterns.py skips a size whose first group
             * differs and its slice compares exit at the first
             * mismatch; mirror both so large inputs stay tractable.
             * The width/repeats chosen are unchanged. */
            if (!key_eq(keys[start], keys[start + size]))
                continue;
            for (i = 1; i < size; i++)
                if (!key_eq(keys[start + i], keys[start + size + i])) {
                    equal = 0;
                    break;
                }
            if (!equal)
                continue;
            for (;;) {
                size_t base = start + count * size, k;
                int same = 1;
                if (base + size > n)
                    break;
                for (k = 0; k < size; k++)
                    if (!key_eq(keys[base + k], keys[start + k])) {
                        same = 0;
                        break;
                    }
                if (!same)
                    break;
                count++;
            }
            if (size * (count - 1) > saving) {
                width = size;
                repeats = count;
                saving = size * (count - 1);
            }
        }
        for (i = 0; i < npatterns; i++) {
            size_t k;
            int same = pattern_lens[i] == width;
            for (k = 0; same && k < width; k++)
                if (!key_eq(patterns[i][k], keys[start + k]))
                    same = 0;
            if (same) {
                id = (long)i;
                break;
            }
        }
        if (id < 0) {
            if (npatterns == cappatterns) {
                cappatterns = cappatterns ? cappatterns * 2 : 8;
                patterns = (Key ***)xrealloc(
                    patterns, cappatterns * sizeof *patterns);
                pattern_lens = (size_t *)xrealloc(
                    pattern_lens, cappatterns * sizeof *pattern_lens);
            }
            patterns[npatterns] = (Key **)xmalloc(width * sizeof(Key *));
            for (i = 0; i < width; i++)
                patterns[npatterns][i] = key_clone(keys[start + i]);
            pattern_lens[npatterns] = width;
            id = (long)npatterns;
            npatterns++;
        }
        if (nuses == capuses) {
            capuses = capuses ? capuses * 2 : 8;
            uses = (PatternUse *)xrealloc(uses, capuses * sizeof *uses);
        }
        uses[nuses].pattern_id = id;
        uses[nuses].group_start = (long)start;
        uses[nuses].repeats = (long)repeats;
        nuses++;
        start += width * repeats;
    }
    {
        size_t i, k;
        for (i = 0; i < npatterns; i++) {
            for (k = 0; k < pattern_lens[i]; k++)
                key_free(patterns[i][k]);
            free(patterns[i]);
        }
    }
    free(patterns);
    free(pattern_lens);
    *out = uses;
    return nuses;
}

/* ---- _respect_rhythm_mode ---- */

typedef struct {
    long long tick;
    long ordinal;
    int active;
    long long sample;
} ModeEvent;

typedef struct {
    PlanUnit unit;
    char *orig_id;              /* for the control remap */
    size_t group;               /* split group index or (size_t)-1 */
} SplitUnit;

static int respect_rhythm_mode(PlanMapper *mapper, Plan *plan,
                               const uint8_t *raw, const NatDiag *diag,
                               char **err_msg)
{
    long registers[64];
    ModeEvent *modes = NULL;
    size_t n_modes = 0, cap_modes = 0, ei;
    PlanControl *additions = NULL;
    size_t n_add = 0, cap_add = 0;
    PlanUnit *restored = NULL;
    size_t n_restored = 0, cap_restored = 0;
    int previous = 0;
    memset(registers, 0, sizeof registers);
    for (ei = 0; ei < diag->n_events; ei++) {
        const NatEvent *ev = &diag->events[ei];
        long reg, value;
        if (ev->command != 0x51)
            continue;
        reg = raw[ev->address + 1];
        value = raw[ev->address + 2];
        if (reg < 64)
            registers[reg] = value;
        if (reg != 14)
            continue;
        {
            int active = (value & 32) != 0;
            long long sample;
            ModeEvent mode;
            if (pm_source_sample(mapper, (long long)ev->vgmticks,
                                 &sample) != 0)
                goto fail;
            mode.tick = (long long)ev->vgmticks;
            mode.ordinal = (long)ei;
            mode.active = active;
            mode.sample = sample;
            if (n_modes == cap_modes) {
                cap_modes = cap_modes ? cap_modes * 2 : 8;
                modes = (ModeEvent *)xrealloc(modes,
                                              cap_modes * sizeof *modes);
            }
            modes[n_modes++] = mode;
            if (active && !previous) {
                static const long addresses[9] = {
                    0x16, 0x17, 0x18, 0x26, 0x27, 0x28, 0x36, 0x37, 0x38
                };
                int offset;
                for (offset = 0; offset < 9; offset++) {
                    PlanControl ctl;
                    long v[2] = {addresses[offset],
                                 registers[addresses[offset]]};
                    memset(&ctl, 0, sizeof ctl);
                    ctl.sample = sample;
                    ctl.chip = xstrdup("opll");
                    ctl.kind = xstrdup("rhythm_register");
                    ctl.value = (long *)xmalloc(2 * sizeof *ctl.value);
                    memcpy(ctl.value, v, sizeof v);
                    ctl.n_value = 2;
                    ctl.order = (long long)ei * 16 - 10 + offset;
                    ctl.has_source_sample = 1;
                    ctl.source_sample = (long long)ev->vgmticks;
                    ctl.has_source_event = 1;
                    ctl.source_event_id = (long)ei;
                    ctl.origin = xstrdup("retained_rhythm_bank_at_mode_entry");
                    if (n_add == cap_add) {
                        cap_add = cap_add ? cap_add * 2 : 16;
                        additions = (PlanControl *)xrealloc(
                            additions, cap_add * sizeof *additions);
                    }
                    additions[n_add++] = ctl;
                }
            } else if (previous && !active) {
                int ch;
                for (ch = 6; ch <= 8; ch++) {
                    long high = registers[0x20 + ch];
                    long voice = registers[0x30 + ch];
                    long native_fnum = registers[0x10 + ch] |
                                       ((high & 1) << 8);
                    long native_block = (high >> 1) & 7;
                    long sustain = (high >> 5) & 1;
                    long octave;
                    const char *note_name;
                    long fnum, block;
                    long gate = (high & 16) && native_fnum ? 1 : 0;
                    char identity[128];
                    long long end = plan->end_sample;
                    size_t ui;
                    int has_identity = 0;
                    ot_target_note(native_fnum, native_block, &octave,
                                   &note_name);
                    note_pitch(octave, note_name, &fnum, &block);
                    snprintf(identity, sizeof identity,
                             "opll:%d:mode_exit:%zu", ch, ei);
                    for (ui = 0; ui < plan->n_units; ui++)
                        if (plan->units[ui].channel == ch &&
                            plan->units[ui].start_sample >= sample &&
                            plan->units[ui].start_sample < end)
                            end = plan->units[ui].start_sample;
                    if (end > sample) {
                        PlanUnit unit;
                        JVal *params = jv_array();
                        has_identity = 1;
                        memset(&unit, 0, sizeof unit);
                        unit.unit_id = xstrdup(identity);
                        unit.chip = xstrdup("opll");
                        unit.channel = ch;
                        unit.start_sample = sample;
                        unit.end_sample = end;
                        unit.rest = !gate;
                        unit.articulation =
                            xstrdup("mode_exit_continuation");
                        unit.has_source_start = 1;
                        unit.source_start = (long long)ev->vgmticks;
                        jv_push(params, params_pair_int("native_fnum",
                                                        native_fnum));
                        jv_push(params, params_pair_int("native_block",
                                                        native_block));
                        jv_push(params, params_pair_int("instrument",
                                                        voice >> 4));
                        jv_push(params, params_pair_int("attenuation",
                                                        voice & 15));
                        jv_push(params, params_pair_int(
                                            "source_mode_event", (long)ei));
                        unit.parameters = params;
                        if (n_restored == cap_restored) {
                            cap_restored = cap_restored ? cap_restored * 2
                                                        : 8;
                            restored = (PlanUnit *)xrealloc(
                                restored,
                                cap_restored * sizeof *restored);
                        }
                        restored[n_restored++] = unit;
                    }
                    {
                        static const char *const kinds[4] = {
                            "pitch", "instrument", "volume", "gate"
                        };
                        long values[4][3];
                        size_t nvalues[4] = {3, 1, 1, 1};
                        int offset;
                        values[0][0] = fnum;
                        values[0][1] = block;
                        values[0][2] = sustain;
                        values[1][0] = voice >> 4;
                        values[2][0] = 15 - (voice & 15);
                        values[3][0] = gate;
                        for (offset = 0; offset < 4; offset++) {
                            PlanControl ctl;
                            memset(&ctl, 0, sizeof ctl);
                            ctl.sample = sample;
                            ctl.chip = xstrdup("opll");
                            ctl.has_channel = 1;
                            ctl.channel = ch;
                            ctl.kind = xstrdup(kinds[offset]);
                            ctl.value = (long *)xmalloc(
                                nvalues[offset] * sizeof *ctl.value);
                            memcpy(ctl.value, values[offset],
                                   nvalues[offset] * sizeof *ctl.value);
                            ctl.n_value = nvalues[offset];
                            ctl.order = (long long)ei * 16 +
                                        (ch - 6) * 4 + offset + 1;
                            ctl.unit_id = has_identity
                                              ? xstrdup(identity)
                                              : NULL;
                            ctl.has_source_sample = 1;
                            ctl.source_sample = (long long)ev->vgmticks;
                            ctl.has_source_event = 1;
                            ctl.source_event_id = (long)ei;
                            ctl.origin =
                                xstrdup("accepted_melody_at_rhythm_exit");
                            if (n_add == cap_add) {
                                cap_add = cap_add ? cap_add * 2 : 16;
                                additions = (PlanControl *)xrealloc(
                                    additions,
                                    cap_add * sizeof *additions);
                            }
                            additions[n_add++] = ctl;
                        }
                    }
                }
            }
            previous = active;
        }
    }
    if (!n_modes) {
        free(modes);
        return 0;
    }
    /* Filter channel 6..8 controls sounding during rhythm mode. */
    {
        size_t i, w = 0;
        for (i = 0; i < plan->n_controls; i++) {
            PlanControl *ctl = &plan->controls[i];
            int drop = 0;
            if (ctl->has_channel && ctl->channel >= 6 &&
                ctl->channel <= 8) {
                /* bisect_right over (sample, ordinal*16) keys. */
                size_t lo = 0, hi = n_modes;
                while (lo < hi) {
                    size_t mid = (lo + hi) / 2;
                    long long key_sample = modes[mid].sample;
                    long long key_order = modes[mid].ordinal * 16;
                    if (key_sample < ctl->sample ||
                        (key_sample == ctl->sample &&
                         key_order < ctl->order) ||
                        (key_sample == ctl->sample &&
                         key_order == ctl->order))
                        lo = mid + 1;
                    else
                        hi = mid;
                }
                /* Python: bisect_right(positions, (sample, order))
                 * counts keys <= the control key. */
                {
                    size_t cnt = 0, k;
                    for (k = 0; k < n_modes; k++) {
                        long long ks = modes[k].sample;
                        long long ko = modes[k].ordinal * 16;
                        if (ks < ctl->sample ||
                            (ks == ctl->sample && ko <= ctl->order))
                            cnt++;
                        else
                            break;
                    }
                    drop = cnt && modes[cnt - 1].active;
                }
            }
            if (drop) {
                free(ctl->chip);
                free(ctl->kind);
                free(ctl->value);
                free(ctl->unit_id);
                free(ctl->source_indices);
                free(ctl->origin);
            } else {
                plan->controls[w++] = *ctl;
            }
        }
        plan->n_controls = w;
    }
    /* Split channel 6..8 units at mode boundaries. */
    {
        SplitUnit *split = NULL;
        size_t n_split = 0, cap_split = 0, i, ngroups = 0;
        size_t *group_of = (size_t *)xmalloc(
            (plan->n_units ? plan->n_units : 1) * sizeof *group_of);
        for (i = 0; i < plan->n_units; i++) {
            PlanUnit *unit = &plan->units[i];
            group_of[i] = (size_t)-1;
            if (!(unit->channel >= 6 && unit->channel <= 8) ||
                unit->start_sample == unit->end_sample) {
                if (n_split == cap_split) {
                    cap_split = cap_split ? cap_split * 2 : 16;
                    split = (SplitUnit *)xrealloc(
                        split, cap_split * sizeof *split);
                }
                split[n_split].unit = *unit;
                split[n_split].orig_id = NULL;
                split[n_split].group = (size_t)-1;
                n_split++;
                continue;
            }
            {
                /* Python builds the cut set without a size limit;
                 * a fixed-size buffer here silently merged the
                 * pieces of units with many interior boundaries. */
                long long *cuts = (long long *)xmalloc(
                    (n_modes + 2) * sizeof *cuts);
                size_t n_cuts = 0, mi, piece;
                cuts[n_cuts++] = unit->start_sample;
                cuts[n_cuts++] = unit->end_sample;
                for (mi = 0; mi < n_modes; mi++)
                    if (modes[mi].sample > unit->start_sample &&
                        modes[mi].sample < unit->end_sample) {
                        size_t k;
                        int dup = 0;
                        for (k = 0; k < n_cuts; k++)
                            if (cuts[k] == modes[mi].sample)
                                dup = 1;
                        if (!dup)
                            cuts[n_cuts++] = modes[mi].sample;
                    }
                {
                    size_t a, b;
                    for (a = 0; a < n_cuts; a++)
                        for (b = a + 1; b < n_cuts; b++)
                            if (cuts[b] < cuts[a]) {
                                long long t = cuts[a];
                                cuts[a] = cuts[b];
                                cuts[b] = t;
                            }
                }
                group_of[i] = ngroups++;
                for (piece = 0; piece + 1 < n_cuts; piece++) {
                    PlanUnit copy;
                    int mode = 0;
                    size_t k;
                    for (k = n_modes; k-- > 0;)
                        if (modes[k].sample <= cuts[piece]) {
                            mode = modes[k].active;
                            break;
                        }
                    copy = *unit;
                    copy.start_sample = cuts[piece];
                    copy.end_sample = cuts[piece + 1];
                    if (piece > 0) {
                        char idbuf[1200];
                        snprintf(idbuf, sizeof idbuf, "%s:mode%zu",
                                 unit->unit_id, piece);
                        copy.unit_id = xstrdup(idbuf);
                    } else {
                        copy.unit_id = xstrdup(unit->unit_id);
                    }
                    copy.chip = xstrdup(unit->chip);
                    copy.articulation = xstrdup(
                        mode ? "rhythm_resource" : unit->articulation);
                    copy.rest = unit->rest || mode;
                    if (unit->n_indices) {
                        copy.source_indices = (long *)xmalloc(
                            unit->n_indices * sizeof *copy.source_indices);
                        memcpy(copy.source_indices, unit->source_indices,
                               unit->n_indices *
                                   sizeof *copy.source_indices);
                    }
                    if (unit->n_gate_ids) {
                        size_t g;
                        copy.gate_ids = (char **)xmalloc(
                            unit->n_gate_ids * sizeof *copy.gate_ids);
                        for (g = 0; g < unit->n_gate_ids; g++)
                            copy.gate_ids[g] = xstrdup(unit->gate_ids[g]);
                    }
                    copy.parameters = unit->parameters
                                          ? jv_clone(unit->parameters)
                                          : NULL;
                    if (n_split == cap_split) {
                        cap_split = cap_split ? cap_split * 2 : 16;
                        split = (SplitUnit *)xrealloc(
                            split, cap_split * sizeof *split);
                    }
                    split[n_split].unit = copy;
                    split[n_split].orig_id = unit->unit_id;
                    split[n_split].group = group_of[i];
                    n_split++;
                }
                free(cuts);
            }
        }
        /* Remap control unit_ids onto the split pieces. */
        {
            size_t ci2;
            for (ci2 = 0; ci2 < plan->n_controls; ci2++) {
                PlanControl *ctl = &plan->controls[ci2];
                size_t k, first = (size_t)-1, last = (size_t)-1;
                if (!ctl->unit_id)
                    continue;
                for (k = 0; k < n_split; k++)
                    if (split[k].orig_id &&
                        strcmp(split[k].orig_id, ctl->unit_id) == 0) {
                        if (first == (size_t)-1)
                            first = k;
                        last = k;
                    }
                if (first == (size_t)-1)
                    continue;
                {
                    size_t chosen = last;
                    for (k = first; k <= last; k++)
                        if (split[k].unit.start_sample <= ctl->sample &&
                            ctl->sample < split[k].unit.end_sample) {
                            chosen = k;
                            break;
                        }
                    free(ctl->unit_id);
                    ctl->unit_id = xstrdup(split[chosen].unit.unit_id);
                }
            }
        }
        /* Rhythm resource units for uncovered mode spans. */
        {
            size_t mi;
            for (mi = 0; mi < n_modes; mi++) {
                long long start, end;
                int ch;
                if (!modes[mi].active)
                    continue;
                start = modes[mi].sample;
                end = (mi + 1 < n_modes) ? modes[mi + 1].sample
                                         : plan->end_sample;
                if (end <= start)
                    continue;
                for (ch = 6; ch <= 8; ch++) {
                    int covered = 0;
                    size_t k;
                    for (k = 0; k < n_split; k++)
                        if (split[k].unit.channel == ch &&
                            split[k].unit.start_sample <= start &&
                            split[k].unit.end_sample >= end)
                            covered = 1;
                    if (covered)
                        continue;
                    {
                        PlanUnit unit;
                        JVal *params = jv_array();
                        char idbuf[128];
                        memset(&unit, 0, sizeof unit);
                        snprintf(idbuf, sizeof idbuf,
                                 "opll:%d:rhythm_resource:%ld", ch,
                                 modes[mi].ordinal);
                        unit.unit_id = xstrdup(idbuf);
                        unit.chip = xstrdup("opll");
                        unit.channel = ch;
                        unit.start_sample = start;
                        unit.end_sample = end;
                        unit.rest = 1;
                        unit.articulation = xstrdup("rhythm_resource");
                        unit.has_source_start = 1;
                        unit.source_start = modes[mi].tick;
                        jv_push(params, params_pair_int(
                                            "source_mode_event",
                                            modes[mi].ordinal));
                        unit.parameters = params;
                        if (n_split == cap_split) {
                            cap_split = cap_split ? cap_split * 2 : 16;
                            split = (SplitUnit *)xrealloc(
                                split, cap_split * sizeof *split);
                        }
                        split[n_split].unit = unit;
                        split[n_split].orig_id = NULL;
                        split[n_split].group = (size_t)-1;
                        n_split++;
                    }
                }
            }
        }
        /* Install: split units (originals disposed), then restored.
         * Non-split units were shallow-copied into the split list,
         * which owns their fields now; only split originals are
         * disposed here (their pieces hold deep copies). */
        {
            size_t i2;
            for (i2 = 0; i2 < plan->n_units; i2++) {
                PlanUnit *unit = &plan->units[i2];
                if (group_of[i2] == (size_t)-1)
                    continue;
                free(unit->unit_id);
                free(unit->chip);
                free(unit->articulation);
                free(unit->source_indices);
                {
                    size_t g;
                    for (g = 0; g < unit->n_gate_ids; g++)
                        free(unit->gate_ids[g]);
                }
                free(unit->gate_ids);
                if (unit->parameters)
                    jv_free(unit->parameters);
            }
            free(plan->units);
            plan->units = NULL;
            plan->n_units = plan->cap_units = 0;
            for (i2 = 0; i2 < n_split; i2++)
                plan_add_unit(plan, &split[i2].unit);
            free(split);
            for (i2 = 0; i2 < n_restored; i2++)
                plan_add_unit(plan, &restored[i2]);
            free(restored);
            restored = NULL;
            n_restored = 0;
        }
        free(group_of);
    }
    /* Append the mode additions after the filtered controls. */
    {
        size_t i;
        for (i = 0; i < n_add; i++)
            plan_add_control(plan, &additions[i]);
        free(additions);
    }
    plan_meta_set(plan, "rhythm_shared_bank",
                  jv_string("native during rhythm; accepted melody "
                            "restored at mode exit"));
    free(modes);
    return 0;
fail:
    *err_msg = xstrdup(mapper->error ? mapper->error
                                     : "rhythm mode error");
    {
        size_t i;
        for (i = 0; i < n_add; i++) {
            free(additions[i].chip);
            free(additions[i].kind);
            free(additions[i].value);
            free(additions[i].unit_id);
            free(additions[i].source_indices);
            free(additions[i].origin);
        }
        free(additions);
        for (i = 0; i < n_restored; i++) {
            free(restored[i].unit_id);
            free(restored[i].chip);
            free(restored[i].articulation);
            free(restored[i].source_indices);
            if (restored[i].parameters)
                jv_free(restored[i].parameters);
        }
        free(restored);
    }
    free(modes);
    return -1;
}


/* ---- build_opll direct path ---- */

typedef struct {
    long long tick;
    long channel;
    long ordinal;
} UsedOrder;

static long used_order_get(const UsedOrder *used, size_t n, long long tick,
                           long channel)
{
    size_t i;
    for (i = 0; i < n; i++)
        if (used[i].tick == tick && used[i].channel == channel)
            return used[i].ordinal;
    return -1;
}

static void used_order_set(UsedOrder **used, size_t *n, size_t *cap,
                           long long tick, long channel, long ordinal)
{
    size_t i;
    for (i = 0; i < *n; i++)
        if ((*used)[i].tick == tick && (*used)[i].channel == channel) {
            (*used)[i].ordinal = ordinal;
            return;
        }
    if (*n == *cap) {
        *cap = *cap ? *cap * 2 : 16;
        *used = (UsedOrder *)xrealloc(*used, *cap * sizeof **used);
    }
    (*used)[*n].tick = tick;
    (*used)[*n].channel = channel;
    (*used)[*n].ordinal = ordinal;
    (*n)++;
}

/* Collect the order entries for one (tick, channel), in stream
 * order; returns the count and fills ordinals/states pointers into
 * the shared vector (borrowed). */
static size_t orders_at(const OrderVec *orders, long long tick, long channel,
                        const OrderEntry ***out)
{
    size_t i, n = 0, w = 0;
    const OrderEntry **list;
    for (i = 0; i < orders->n; i++)
        if (orders->v[i].tick == tick && orders->v[i].channel == channel)
            n++;
    list = (const OrderEntry **)xmalloc((n ? n : 1) * sizeof *list);
    for (i = 0; i < orders->n; i++)
        if (orders->v[i].tick == tick && orders->v[i].channel == channel)
            list[w++] = &orders->v[i];
    *out = list;
    return n;
}

static int build_opll_direct(PlanMapper *mapper, const OSegSet *segs,
                             const PatchUpdates *updates_ticks,
                             const GlobalVec *globals,
                             const OrderVec *orders, long long raw_end,
                             const uint8_t *raw, size_t raw_size,
                             const NatDiag *diag, Plan *out,
                             char **err_msg)
{
    PatchUpdates sorted;
    MelAnalysis an;
    UsedOrder *used = NULL;
    size_t n_used = 0, cap_used = 0;
    long long end = 0;
    int ch, rc = -1;
    plan_init(out);
    sorted = *updates_ticks;
    sorted.v = (PatchUpdate *)xmalloc(
        (updates_ticks->n ? updates_ticks->n : 1) * sizeof *sorted.v);
    memcpy(sorted.v, updates_ticks->v,
           updates_ticks->n * sizeof *sorted.v);
    sorted.n = sorted.cap = updates_ticks->n;
    patch_updates_sort(&sorted);
    if (ot_mel_analyze(segs, &sorted, &an) != 0) {
        *err_msg = xstrdup("opll: invalid Segment timing");
        goto out_free_sorted;
    }
    for (ch = 0; ch < 9; ch++) {
        const OSeg *rows = segs->rows[ch];
        size_t n = segs->n[ch], i;
        OtDecision *decisions;
        MemberVec members;
        size_t number;
        if (!n)
            continue;
        decisions = (OtDecision *)xmalloc(n * sizeof *decisions);
        ot_segment_decisions(rows, n, updates_ticks, decisions);
        memset(&members, 0, sizeof members);
        ot_group_notes(segs, &an, ch, &members);
        for (number = 0; number < members.n; number++) {
            const NoteMember *member = &members.v[number];
            char idbuf[128];
            PlanUnit unit;
            const OSeg *first = &rows[member->seg_begin];
            const OSeg *last = &rows[member->seg_end - 1];
            int has_pitch = 0, has_inst = 0, has_vol = 0, has_gate = 0;
            long prev_pitch[3] = {0, 0, 0}, prev_inst = 0, prev_vol = 0,
                 prev_gate = 0;
            snprintf(idbuf, sizeof idbuf, "opll:%d:%zu", ch, number);
            memset(&unit, 0, sizeof unit);
            unit.unit_id = xstrdup(idbuf);
            unit.chip = xstrdup("opll");
            unit.channel = ch;
            unit.start_sample = pm_sample(mapper, first->tick_start, 0, 0);
            unit.end_sample = pm_sample(mapper, last->tick_end, 0, 0);
            unit.rest = !first->keyon;
            unit.articulation = xstrdup("reconstructed_key_gate");
            unit.n_indices = member->seg_end - member->seg_begin;
            unit.source_indices = (long *)xmalloc(
                unit.n_indices * sizeof *unit.source_indices);
            for (i = 0; i < unit.n_indices; i++)
                unit.source_indices[i] = (long)(member->seg_begin + i);
            unit.has_source_start = 1;
            unit.source_start = original_of(first, 0);
            unit.has_source_end = 1;
            unit.source_end = original_of(last, 1);
            {
                JVal *params = jv_array();
                for (i = 0; i < unit.n_indices; i++) {
                    const OSeg *seg = &rows[member->seg_begin + i];
                    JVal *tuple = jv_array();
                    jv_push(tuple,
                            jv_int((long long)(member->seg_begin + i)));
                    jv_push(tuple, jv_int(seg->fnum));
                    jv_push(tuple, jv_int(seg->block));
                    jv_push(tuple, jv_int(seg->inst));
                    jv_push(tuple, jv_int(seg->vol));
                    jv_push(tuple, jv_int(seg->sus));
                    jv_push(params, tuple);
                }
                unit.parameters = params;
            }
            {
                long long unit_end = unit.end_sample;
                size_t unit_count = unit.n_indices;
                plan_add_unit(out, &unit);
                if (unit_end > end)
                    end = unit_end;
                for (i = 0; i < unit_count; i++) {
                size_t index = member->seg_begin + i;
                const OSeg *seg = &rows[index];
                const OtDecision *decision = &decisions[index];
                long long source = original_of(seg, 0);
                long long sample = pm_sample(mapper, seg->tick_start, 0, 0);
                const OrderEntry **entries;
                size_t n_entries = orders_at(orders, source, ch, &entries);
                long minimum = used_order_get(used, n_used, source, ch);
                long event_id = -1;
                int has_event = 0;
                long order;
                size_t oi;
                for (oi = 0; oi < n_entries; oi++)
                    if (state_matches(entries[oi], seg) &&
                        entries[oi]->ordinal >= minimum) {
                        event_id = entries[oi]->ordinal;
                        has_event = 1;
                        break;
                    }
                if (!has_event && n_entries) {
                    event_id = entries[n_entries - 1]->ordinal;
                    has_event = 1;
                }
                free(entries);
                if (has_event)
                    used_order_set(&used, &n_used, &cap_used, source, ch,
                                   event_id);
                order = (has_event ? event_id : (long)index) * 16;
                {
                    long fnum, block;
                    long pitch[3], inst_v[1], vol_v[1];
                    note_pitch(decision->octave, decision->note, &fnum,
                               &block);
                    pitch[0] = fnum;
                    pitch[1] = block;
                    pitch[2] = seg->sus;
                    inst_v[0] = seg->inst;
                    vol_v[0] = 15 - seg->vol;
                    if (!has_pitch || memcmp(pitch, prev_pitch,
                                             sizeof pitch) != 0) {
                        long idx[1] = {(long)index};
                        add_control(out, sample, "opll", 1, ch, "pitch",
                                    pitch, 3, order + 0, idbuf, 1, source,
                                    has_event, event_id, idx, 1,
                                    "interpreted");
                        memcpy(prev_pitch, pitch, sizeof pitch);
                        has_pitch = 1;
                    }
                    if (!has_inst || inst_v[0] != prev_inst) {
                        long idx[1] = {(long)index};
                        add_control(out, sample, "opll", 1, ch,
                                    "instrument", inst_v, 1, order + 1,
                                    idbuf, 1, source, has_event, event_id,
                                    idx, 1, "interpreted");
                        prev_inst = inst_v[0];
                        has_inst = 1;
                    }
                    if (!has_vol || vol_v[0] != prev_vol) {
                        long idx[1] = {(long)index};
                        add_control(out, sample, "opll", 1, ch, "volume",
                                    vol_v, 1, order + 2, idbuf, 1, source,
                                    has_event, event_id, idx, 1,
                                    "interpreted");
                        prev_vol = vol_v[0];
                        has_vol = 1;
                    }
                    {
                        long gate = (seg->keyon && seg->fnum) ? 1 : 0;
                        long gv[1] = {gate};
                        long idx[1] = {(long)index};
                        if (decision->edge && has_gate && prev_gate == 1) {
                            long zero[1] = {0};
                            add_control(out, sample, "opll", 1, ch, "gate",
                                        zero, 1, order + 3, idbuf, 1,
                                        source, has_event, event_id, idx,
                                        1, "interpreted");
                        }
                        if (!has_gate || prev_gate != gate ||
                            decision->edge) {
                            add_control(out, sample, "opll", 1, ch, "gate",
                                        gv, 1, order + 4, idbuf, 1,
                                        source, has_event, event_id, idx,
                                        1, "interpreted");
                        }
                        prev_gate = gate;
                        has_gate = 1;
                    }
                }
                }
            }
            if (strcmp(member->kind, "note") == 0) {
                long zero[1] = {0};
                long idx[1] = {(long)(member->seg_end - 1)};
                add_control(out, pm_sample(mapper, last->tick_end, 0, 0),
                            "opll", 1, ch, "gate", zero, 1, -1, idbuf, 1,
                            original_of(last, 1), 0, 0, idx, 1,
                            "interpreted");
            }
        }
        /* Pattern uses from the melody analysis items. */
        if (an.present[ch]) {
            Key **sigs = (Key **)xmalloc(
                (an.n[ch] ? an.n[ch] : 1) * sizeof *sigs);
            PatternUse *uses = NULL;
            size_t nuses, ui2;
            for (i = 0; i < an.n[ch]; i++)
                sigs[i] = ot_item_signature(&an.items[ch][i]);
            nuses = find_patterns(sigs, an.n[ch], &uses);
            for (ui2 = 0; ui2 < nuses; ui2++) {
                JVal *row = jv_array();
                jv_push(row, jv_string("opll"));
                jv_push(row, jv_int(ch));
                jv_push(row, jv_int(uses[ui2].pattern_id));
                jv_push(row, jv_int(uses[ui2].group_start));
                jv_push(row, jv_int(uses[ui2].repeats));
                jv_push(out->patterns, row);
            }
            free(uses);
            for (i = 0; i < an.n[ch]; i++)
                key_free(sigs[i]);
            free(sigs);
        }
        free(decisions);
        ot_members_free(&members);
    }
    ot_mel_analysis_free(&an);
    if (append_globals(mapper, out, globals) != 0)
        goto out_fail;
    {
        long long src_sample;
        int has_loop = 0;
        long long loop_at = 0;
        size_t ci2;
        if (pm_source_sample(mapper, raw_end, &src_sample) != 0)
            goto out_fail;
        if (src_sample > end)
            end = src_sample;
        for (ci2 = 0; ci2 < out->n_controls; ci2++)
            if (out->controls[ci2].sample > end)
                end = out->controls[ci2].sample;
        if (loop_sample(mapper, raw, raw_size, diag, &has_loop,
                        &loop_at) != 0)
            goto out_fail;
        if (has_loop) {
            out->has_loop = 1;
            out->song_loop_sample = loop_at;
        }
        plan_finish_opll(out, end, raw_end);
        plan_meta_set(out, "opll_pitch_profile",
                      jv_string("MGSDRV measured semitone FNUM table; "
                                "native pitch retained in units"));
    }
    rc = 0;
    goto out_free_sorted;
out_fail:
    *err_msg = xstrdup(mapper->error ? mapper->error : "opll error");
out_free_sorted:
    free(sorted.v);
    free(used);
    if (rc != 0)
        plan_free(out);
    return rc;
}

/* ---- build_opll normalized path ---- */

/* json.dumps() text of one evidence row's state value tuple. */
static JVal *evidence_value_jval(long octave, const char *note, long voice,
                                 long volume, long sus, const char *patch_hex)
{
    JVal *arr = jv_array();
    jv_push(arr, jv_int(octave));
    jv_push(arr, jv_string(note));
    jv_push(arr, jv_int(voice));
    jv_push(arr, jv_int(volume));
    jv_push(arr, jv_int(sus));
    jv_push(arr, jv_string(patch_hex));
    return arr;
}

static JVal *evidence_row_jval(const NEvidence *row)
{
    /* ('normalized_note', tuple(sorted(row.items()))): the pair
     * list in alphabetical key order. */
    JVal *outer = jv_array();
    JVal *pairs = jv_array();
    JVal *pair;
    jv_push(outer, jv_string("normalized_note"));
    pair = jv_array();
    jv_push(pair, jv_string("ch"));
    jv_push(pair, jv_int(row->channel));
    jv_push(pairs, pair);
    pair = jv_array();
    jv_push(pair, jv_string("gate_delta_samples"));
    if (row->has_gate_delta)
        jv_push(pair, jv_double(row->gate_delta));
    else
        jv_push(pair, jv_string(""));
    jv_push(pairs, pair);
    pair = jv_array();
    jv_push(pair, jv_string("note_index"));
    jv_push(pair, jv_int(row->note_index));
    jv_push(pairs, pair);
    pair = jv_array();
    jv_push(pair, jv_string("onset_delta_samples"));
    jv_push(pair, jv_double(row->onset_delta));
    jv_push(pairs, pair);
    {
        JVal *dropped = jv_array();
        size_t i;
        char *text;
        for (i = 0; i < row->ndropped; i++)
            jv_push(dropped, jv_int(row->dropped[i]));
        text = jv_dumps(dropped, 0, 1);
        jv_free(dropped);
        pair = jv_array();
        jv_push(pair, jv_string("quantized_state_runs"));
        jv_push(pair, jv_string_owned(text));
        jv_push(pairs, pair);
    }
    pair = jv_array();
    jv_push(pair, jv_string("segment_indices"));
    jv_push(pair, jv_string(row->segment_indices));
    jv_push(pairs, pair);
    pair = jv_array();
    jv_push(pair, jv_string("source_end_samples"));
    if (row->has_source_end)
        jv_push(pair, jv_int(row->source_end));
    else
        jv_push(pair, jv_null());
    jv_push(pairs, pair);
    pair = jv_array();
    jv_push(pair, jv_string("source_start_samples"));
    jv_push(pair, jv_int(row->source_start));
    jv_push(pairs, pair);
    pair = jv_array();
    jv_push(pair, jv_string("target_end_step"));
    jv_push(pair, jv_int(row->target_end_step));
    jv_push(pairs, pair);
    pair = jv_array();
    jv_push(pair, jv_string("target_gate_end_step"));
    if (row->gate_end_is_int)
        jv_push(pair, jv_int((long long)row->target_gate_end_step));
    else
        jv_push(pair, jv_double(row->target_gate_end_step));
    jv_push(pairs, pair);
    pair = jv_array();
    jv_push(pair, jv_string("target_start_step"));
    jv_push(pair, jv_int(row->target_start_step));
    jv_push(pairs, pair);
    {
        JVal *kept = jv_array();
        size_t i;
        char *text;
        for (i = 0; i < row->nkept; i++) {
            const NKeptRun *kr = &row->kept[i];
            JVal *triple = jv_array();
            jv_push(triple, jv_int(kr->offset));
            if (kr->gate_offset_is_int)
                jv_push(triple, jv_int((long long)kr->gate_offset));
            else
                jv_push(triple, jv_double(kr->gate_offset));
            jv_push(triple, evidence_value_jval(kr->octave, kr->note,
                                                kr->voice, kr->volume,
                                                kr->sus, kr->patch_hex));
            jv_push(kept, triple);
        }
        text = jv_dumps(kept, 0, 1);
        jv_free(kept);
        pair = jv_array();
        jv_push(pair, jv_string("target_state_runs"));
        jv_push(pair, jv_string_owned(text));
        jv_push(pairs, pair);
    }
    pair = jv_array();
    jv_push(pair, jv_string("terminal_unclosed"));
    jv_push(pair, jv_bool(row->terminal_unclosed));
    jv_push(pairs, pair);
    jv_push(outer, pairs);
    return outer;
}

static int build_opll_normalized(PlanMapper *mapper, const OSegSet *segs,
                                 const GlobalVec *globals,
                                 const OrderVec *orders, long long raw_end,
                                 const uint8_t *raw, size_t raw_size,
                                 const NatDiag *diag, Plan *out,
                                 char **err_msg)
{
    const NMelody *melody = mapper->melody;
    long long end = 0;
    size_t ti, ni, si;
    plan_init(out);
    for (ti = 0; ti < melody->ntracks; ti++) {
        const NTrack *track = &melody->tracks[ti];
        const OSeg *rows = segs->rows[track->channel];
        for (ni = 0; ni < track->nnotes; ni++) {
            const NNote *note = &track->notes[ni];
            char idbuf[128];
            PlanUnit unit;
            long long start = pm_step_sample(mapper, (double)note->start_step);
            long long stop = pm_step_sample(mapper, (double)note->end_step);
            int has_prev_gate_end = 0;
            long long prev_gate_end = 0;
            snprintf(idbuf, sizeof idbuf, "opll:%ld:%ld",
                     (long)track->channel, note->note_index);
            memset(&unit, 0, sizeof unit);
            unit.unit_id = xstrdup(idbuf);
            unit.chip = xstrdup("opll");
            unit.channel = track->channel;
            unit.start_sample = start;
            unit.end_sample = stop;
            unit.rest = 0;
            unit.articulation = xstrdup("accepted_normalized_key_gate");
            if (note->n_source_indices) {
                unit.source_indices = (long *)xmalloc(
                    note->n_source_indices * sizeof *unit.source_indices);
                memcpy(unit.source_indices, note->source_indices,
                       note->n_source_indices * sizeof *unit.source_indices);
                unit.n_indices = note->n_source_indices;
            }
            unit.has_source_start = 1;
            unit.source_start = note->source_start;
            unit.has_source_end = note->has_source_end;
            unit.source_end = note->source_end;
            {
                JVal *params = jv_array();
                size_t i;
                for (i = 0; i < note->n_source_indices; i++) {
                    const OSeg *seg = &rows[note->source_indices[i]];
                    JVal *tuple = jv_array();
                    jv_push(tuple, jv_int(note->source_indices[i]));
                    jv_push(tuple, jv_int(seg->fnum));
                    jv_push(tuple, jv_int(seg->block));
                    jv_push(tuple, jv_int(seg->inst));
                    jv_push(tuple, jv_int(seg->vol));
                    jv_push(tuple, jv_int(seg->sus));
                    jv_push(params, tuple);
                }
                unit.parameters = params;
            }
            plan_add_unit(out, &unit);
            if (stop > end)
                end = stop;
            for (si = 0; si < note->nstates; si++) {
                const NState *state = &note->states[si];
                long fnum, block;
                long long at = pm_step_sample(mapper,
                                              (double)state->start_step);
                long long gate_end = pm_step_sample(mapper,
                                                    state->gate_end_step);
                long long nominal_end = pm_step_sample(
                    mapper, (double)state->end_step);
                const OrderEntry **entries;
                size_t n_entries = orders_at(orders, state->source_start,
                                              track->channel, &entries);
                long event_id = n_entries
                                    ? entries[n_entries - 1]->ordinal
                                    : -1;
                int has_event = n_entries > 0;
                long long base_order = has_event ? event_id * 16 : 0;
                long pitch[3], inst_v[1], vol_v[1];
                free(entries);
                note_pitch(state->octave, state->note, &fnum, &block);
                pitch[0] = fnum;
                pitch[1] = block;
                pitch[2] = state->sus;
                inst_v[0] = state->voice < 15 ? state->voice + 1 : 0;
                vol_v[0] = state->volume;
                add_control(out, at, "opll", 1, track->channel, "pitch",
                            pitch, 3, base_order + 0, idbuf, 1,
                            state->source_start, has_event, event_id,
                            state->source_indices, state->n_source_indices,
                            "accepted_normalized_melody");
                add_control(out, at, "opll", 1, track->channel,
                            "instrument", inst_v, 1, base_order + 1, idbuf,
                            1, state->source_start, has_event, event_id,
                            state->source_indices, state->n_source_indices,
                            "accepted_normalized_melody");
                add_control(out, at, "opll", 1, track->channel, "volume",
                            vol_v, 1, base_order + 2, idbuf, 1,
                            state->source_start, has_event, event_id,
                            state->source_indices, state->n_source_indices,
                            "accepted_normalized_melody");
                if (si == 0 || (has_prev_gate_end && prev_gate_end < at)) {
                    long gv[1] = {1};
                    add_control(out, at, "opll", 1, track->channel, "gate",
                                gv, 1, base_order + 4, idbuf, 1,
                                state->source_start, has_event, event_id,
                                state->source_indices,
                                state->n_source_indices,
                                "accepted_normalized_melody");
                }
                if (gate_end < nominal_end || si + 1 == note->nstates) {
                    long gv[1] = {0};
                    add_control(out, gate_end, "opll", 1, track->channel,
                                "gate", gv, 1, base_order - 1, idbuf, 1,
                                state->source_start, has_event, event_id,
                                state->source_indices,
                                state->n_source_indices,
                                "accepted_normalized_melody");
                }
                prev_gate_end = gate_end;
                has_prev_gate_end = 1;
            }
        }
        /* Zero-duration key transitions for the whole channel. */
        {
            size_t n = segs->n[track->channel], i, g;
            for (i = 0; i < n; i++) {
                long long source = original_of(&rows[i], 0);
                int group_start = 1;
                size_t j;
                long used = -1;
                for (j = 0; j < i; j++)
                    if (original_of(&rows[j], 0) == source)
                        group_start = 0;
                if (!group_start)
                    continue;
                /* Does any member close at its own start? */
                {
                    int qualifies = 0;
                    for (j = i; j < n; j++) {
                        if (original_of(&rows[j], 0) != source)
                            break;
                        if (original_of(&rows[j], 0) ==
                            original_of(&rows[j], 1))
                            qualifies = 1;
                    }
                    if (!qualifies)
                        continue;
                }
                for (g = i; g < n; g++) {
                    const OSeg *seg = &rows[g];
                    const OrderEntry **entries;
                    size_t n_entries, oi;
                    long event_id = -1;
                    int has_event = 0;
                    long gv[1];
                    long long at;
                    if (original_of(seg, 0) != source)
                        break;
                    n_entries = orders_at(orders, source, track->channel,
                                           &entries);
                    for (oi = 0; oi < n_entries; oi++)
                        if (state_matches(entries[oi], seg) &&
                            entries[oi]->ordinal > used) {
                            event_id = entries[oi]->ordinal;
                            has_event = 1;
                            break;
                        }
                    free(entries);
                    if (has_event)
                        used = event_id;
                    gv[0] = (seg->keyon && seg->fnum) ? 1 : 0;
                    if (pm_source_sample(mapper, source, &at) != 0) {
                        *err_msg = xstrdup(mapper->error);
                        plan_free(out);
                        return -1;
                    }
                    {
                        long idx[1] = {(long)g};
                        add_control(out, at, "opll", 1, track->channel,
                                    "gate", gv, 1,
                                    (has_event ? event_id : (long)g) * 16 + 4,
                                    NULL, 1, source, has_event, event_id,
                                    idx, 1, "zero_duration_key_transition");
                    }
                }
            }
        }
    }
    if (append_globals(mapper, out, globals) != 0)
        goto fail;
    {
        long long src_sample;
        int has_loop = 0;
        long long loop_at = 0;
        size_t ci2, ei2;
        if (pm_source_sample(mapper, raw_end, &src_sample) != 0)
            goto fail;
        if (src_sample > end)
            end = src_sample;
        for (ci2 = 0; ci2 < out->n_controls; ci2++)
            if (out->controls[ci2].sample > end)
                end = out->controls[ci2].sample;
        if (loop_sample(mapper, raw, raw_size, diag, &has_loop,
                        &loop_at) != 0)
            goto fail;
        if (has_loop) {
            out->has_loop = 1;
            out->song_loop_sample = loop_at;
        }
        plan_finish_opll(out, end, raw_end);
        for (ei2 = 0; ei2 < mapper->evidence.n; ei2++)
            jv_push(out->decisions,
                    evidence_row_jval(&mapper->evidence.v[ei2]));
        plan_meta_set(out, "opll_pitch_profile",
                      jv_string("MGSDRV measured semitone FNUM table; "
                                "native pitch retained in units"));
        plan_meta_set(out, "normalized", jv_bool(1));
    }
    return 0;
fail:
    *err_msg = xstrdup(mapper->error ? mapper->error : "opll error");
    plan_free(out);
    return -1;
}

int build_opll_plan(PlanMapper *mapper, const OSegSet *segs,
                    const PatchUpdates *updates_ticks,
                    const uint8_t *raw, size_t raw_size,
                    const NatDiag *diag, Plan *out, char **err_msg)
{
    GlobalVec globals;
    OrderVec orders;
    long long raw_end = 0;
    int rc;
    memset(&globals, 0, sizeof globals);
    memset(&orders, 0, sizeof orders);
    source_globals(raw, diag, &globals, &orders, &raw_end);
    if (mapper->plan)
        rc = build_opll_normalized(mapper, segs, &globals, &orders,
                                   raw_end, raw, raw_size, diag, out,
                                   err_msg);
    else
        rc = build_opll_direct(mapper, segs, updates_ticks, &globals,
                               &orders, raw_end, raw, raw_size, diag, out,
                               err_msg);
    if (rc == 0)
        rc = respect_rhythm_mode(mapper, out, raw, diag, err_msg);
    if (rc != 0 && out->units)
        plan_free(out);
    free(globals.v);
    free(orders.v);
    return rc;
}

/* ---------------------------------------------------------------- */
/* _source_patterns + plan assembly + execution report               */
/* ---------------------------------------------------------------- */

static void patterns_visit(const LNode *node, const char *chip,
                           long channel, long depth, JVal *patterns)
{
    if (node->nchildren) {
        JVal *row = jv_array();
        jv_push(row, jv_string(chip));
        jv_push(row, jv_int(channel));
        jv_push(row, jv_int(node->start));
        jv_push(row, jv_int(node->end));
        jv_push(row, jv_int(node->repeats));
        jv_push(row, jv_int(depth));
        jv_push(patterns, row);
    }
    {
        size_t i;
        for (i = 0; i < node->nchildren; i++)
            patterns_visit(node->children[i], chip, channel, depth + 1,
                           patterns);
    }
}

void plan_source_patterns(const Perf *perf, JVal *patterns)
{
    const char *chip = perf->is_scc ? "scc" : "psg";
    size_t ci, ni;
    for (ci = 0; ci < perf->nchs; ci++) {
        const PerfChannel *channel = &perf->chs[ci];
        Key **keys = (Key **)xmalloc(
            (channel->nnotes ? channel->nnotes : 1) * sizeof *keys);
        SourcePlan *plan;
        size_t t;
        for (ni = 0; ni < channel->nnotes; ni++) {
            const PerfNote *note = &channel->notes[ni];
            const ChipSeg *seg = NULL;
            int si;
            for (si = 0; si < perf->segs->nch; si++)
                if (perf->segs->chs[si] == channel->ch)
                    seg = &perf->segs->per[si].v[note->indices[0]];
            keys[ni] = perf_note_key(perf, note, seg);
        }
        plan = source_plan_build(keys, channel->nnotes);
        for (t = 0; t < plan->ntree; t++)
            patterns_visit(plan->tree[t], chip, channel->ch, 0, patterns);
        source_plan_free(plan);
        for (ni = 0; ni < channel->nnotes; ni++)
            key_free(keys[ni]);
        free(keys);
    }
}

static const JVal *jv_obj_get2(const JVal *obj, const char *key)
{
    size_t i;
    if (!obj || obj->kind != JV_OBJECT)
        return NULL;
    for (i = 0; i < obj->on; i++)
        if (strcmp(obj->keys[i], key) == 0)
            return obj->vals[i];
    return NULL;
}

static JVal *source_header_jval(const uint8_t *raw, size_t raw_size)
{
    JVal *header = jv_object();
    uint32_t version = (uint32_t)raw[8] | ((uint32_t)raw[9] << 8) |
                       ((uint32_t)raw[10] << 16) | ((uint32_t)raw[11] << 24);
    uint32_t offset = 0;
    long start;
    if (version >= 0x150 && raw_size >= 0x38)
        offset = (uint32_t)raw[0x34] | ((uint32_t)raw[0x35] << 8) |
                 ((uint32_t)raw[0x36] << 16) | ((uint32_t)raw[0x37] << 24);
    start = offset ? 0x34 + (long)offset : 0x40;
#define HEADER_FIELD(name, off, size, since)                                \
    do {                                                                    \
        long long value = 0;                                                \
        if (version >= (since) && (off) + (size) <= start &&                 \
            (size_t)((off) + (size)) <= raw_size) {                         \
            int b;                                                          \
            for (b = 0; b < (size); b++)                                    \
                value |= (long long)raw[(off) + b] << (8 * b);              \
        }                                                                   \
        jv_set(header, (name), jv_int(value));                              \
    } while (0)
    jv_set(header, "version", jv_int((long long)version));
    jv_set(header, "data_start", jv_int(start));
    HEADER_FIELD("ay_clock_raw", 0x74, 4, 0x151);
    HEADER_FIELD("ay_type", 0x78, 1, 0x151);
    HEADER_FIELD("ay_flags", 0x79, 1, 0x151);
    HEADER_FIELD("scc_clock_raw", 0x9C, 4, 0x161);
    HEADER_FIELD("huc6280_clock_raw", 0xA4, 4, 0x161);
    HEADER_FIELD("nes_apu_clock_raw", 0x84, 4, 0x161);
#undef HEADER_FIELD
    {
        long long opll_clock = 0;
        int b;
        for (b = 0; b < 4 && (size_t)(0x10 + b) < raw_size; b++)
            opll_clock |= (long long)raw[0x10 + b] << (8 * b);
        jv_set(header, "opll_clock_raw", jv_int(opll_clock));
    }
    return header;
}

static char *resolve_path(const char *path)
{
    char buf[4096];
    if (realpath(path, buf))
        return xstrdup(buf);
    return xstrdup(path);
}

static JVal *capability_jval(const JVal *performance)
{
    JVal *report = jv_object();
    const JVal *devices = jv_obj_get2(performance, "devices");
    const JVal *units = jv_obj_get2(performance, "units");
    const JVal *controls = jv_obj_get2(performance, "controls");
    const JVal *percussion = jv_obj_get2(performance, "percussion");
    const JVal *packets = jv_obj_get2(performance, "pcm_packets");
    const JVal *decisions = jv_obj_get2(performance, "decisions");
    JVal *chips = jv_array();
    if (devices) {
        size_t i, j;
        /* sorted({device.chip}) */
        for (i = 0; i < devices->n; i++) {
            const JVal *chip = jv_obj_get2(devices->items[i], "chip");
            int dup = 0;
            if (!chip)
                continue;
            for (j = 0; j < chips->n; j++)
                if (strcmp(chips->items[j]->text, chip->text) == 0)
                    dup = 1;
            if (!dup)
                jv_push(chips, jv_string(chip->text));
        }
        {
            size_t a, b;
            for (a = 0; a < chips->n; a++)
                for (b = a + 1; b < chips->n; b++)
                    if (strcmp(chips->items[b]->text,
                               chips->items[a]->text) < 0) {
                        JVal *t = chips->items[a];
                        chips->items[a] = chips->items[b];
                        chips->items[b] = t;
                    }
        }
    }
    jv_set(report, "profile", jv_string("native"));
    jv_set(report, "time_domain",
           jv_string("original_source_samples"));
    jv_set(report, "chips", chips);
    jv_set(report, "devices",
           devices ? jv_clone(devices) : jv_array());
    jv_set(report, "musical_units",
           jv_int(units ? (long long)units->n : 0));
    jv_set(report, "musical_controls",
           jv_int(controls ? (long long)controls->n : 0));
    jv_set(report, "native_percussion_events",
           jv_int(percussion ? (long long)percussion->n : 0));
    jv_set(report, "pcm_preserved_packets",
           jv_int(packets ? (long long)packets->n : 0));
    jv_set(report, "pcm_blueprint", jv_bool(0));
    jv_set(report, "target_mml_constraints_applied", jv_bool(0));
    jv_set(report, "decisions",
           decisions ? jv_clone(decisions) : jv_array());
    jv_set(report, "source_information_retained", jv_bool(1));
    return report;
}

/* The native-profile inventory of _build_accepted_plan carries
 * the scope note; the _build_native_plan failure report's force
 * dict does not. */
static JVal *stub_inventory_jval(int with_scope)
{
    JVal *inventory = jv_object();
    jv_set(inventory, "enabled", jv_bool(0));
    jv_set(inventory, "omission_count", jv_int(0));
    jv_set(inventory, "omissions", jv_array());
    jv_set(inventory, "csv_path", jv_string(""));
    if (with_scope)
        jv_set(inventory, "scope",
               jv_string("source acceptance; MGS projection policy is "
                         "separate"));
    return inventory;
}

static void write_execution(const char *outdir, const char *stem,
                            JVal *report)
{
    char name[1024], path[1200];
    snprintf(name, sizeof name, "%s.execution.json", stem);
    csvw_join(path, sizeof path, outdir, name);
    jv_write_file(path, report);
}

/* Build the three component plans with one abstain retry.
 * Returns 0 with plans filled (and the final mapper in *mapper_out),
 * or -1 with err_type/err_msg set. */
static int build_components(AccPlan *acc, const PlanPhase *ctx,
                            PlanMapper *mapper, Plan *plans,
                            char **err_type, char **err_msg)
{
    int attempt;
    for (attempt = 0; attempt < 2; attempt++) {
        int failed = 0;
        char *message = NULL;
        size_t ci;
        /* Boundary pre-check over every accepted channel. */
        {
            const Perf *perfs[2] = {acc->accepted_psg, acc->accepted_scc};
            int p;
            for (p = 0; p < 2 && !failed; p++) {
                size_t c2;
                if (!perfs[p])
                    continue;
                for (c2 = 0; c2 < perfs[p]->nchs && !failed; c2++) {
                    const PerfChannel *channel = &perfs[p]->chs[c2];
                    long long *ticks = (long long *)xmalloc(
                        (channel->nnotes ? channel->nnotes : 1) *
                        sizeof *ticks);
                    long long *outs = (long long *)xmalloc(
                        (channel->nnotes ? channel->nnotes : 1) *
                        sizeof *outs);
                    size_t k;
                    for (k = 0; k < channel->nnotes; k++)
                        ticks[k] = channel->notes[k].start +
                                   channel->notes[k].length;
                    if (pm_boundaries(mapper, ticks, NULL, NULL,
                                      channel->nnotes, outs) != 0) {
                        failed = 1;
                        message = xstrdup(mapper->error);
                    }
                    free(ticks);
                    free(outs);
                }
            }
        }
        if (!failed) {
            if (build_psg_scc_plan(mapper, acc->accepted_psg,
                                   &acc->psg_segs, ctx->raw, ctx->diag,
                                   &plans[0], &message) != 0)
                failed = 1;
            else if (build_psg_scc_plan(mapper, acc->accepted_scc,
                                        &acc->scc_segs, ctx->raw,
                                        ctx->diag, &plans[1],
                                        &message) != 0)
                failed = 1;
            else if (build_opll_plan(mapper, &acc->opll_osegs,
                                     &acc->opll_updates_ticks, ctx->raw,
                                     ctx->raw_size, ctx->diag, &plans[2],
                                     &message) != 0)
                failed = 1;
        }
        if (!failed) {
            free(message);
            return 0;
        }
        for (ci = 0; ci < 3; ci++)
            if (plans[ci].units || plans[ci].controls)
                plan_free(&plans[ci]);
        if (attempt == 0 && mapper->plan) {
            /* Abstain: keep the report, drop the timing plan. */
            JVal *report = mapper->report;
            mapper->report = NULL;
            plan_mapper_free(mapper);
            plan_mapper_init(mapper);
            jv_set(report, "status", jv_string("abstained"));
            jv_set(report, "applied", jv_bool(0));
            {
                char reason[1200];
                snprintf(reason, sizeof reason,
                         "global_control_or_boundary_timing: %s",
                         message ? message : "");
                jv_set(report, "reason", jv_string(reason));
            }
            mapper->report = report;
            free(message);
            continue;
        }
        *err_type = xstrdup("ValueError");
        *err_msg = message;
        return -1;
    }
    *err_type = xstrdup("ValueError");
    *err_msg = xstrdup("unreachable");
    return -1;
}

int plan_phase_run(AccPlan *acc, const PlanPhase *ctx,
                   char **err_type, char **err_msg)
{
    PlanMapper mapper;
    Plan components[3];
    Plan combined;
    Plan *comp_ptrs[3];
    long long source_end;
    long long end;
    size_t i;
    memset(components, 0, sizeof components);
    if (plan_mapper_choose(&mapper, &acc->opll_osegs,
                           &acc->opll_updates_vg, err_type, err_msg) != 0)
        return -1;
    /* score_guide.mapping.json files, in the accepted loop order. */
    if (ctx->guide) {
        if (acc->accepted_psg)
            scoreguide_write_mapping_ex(ctx->guide, acc->accepted_psg,
                                        &acc->psg_segs, ctx->outdir,
                                        ctx->stem, "psg", ctx->bindings);
        if (acc->accepted_scc)
            scoreguide_write_mapping_ex(ctx->guide, acc->accepted_scc,
                                        &acc->scc_segs, ctx->outdir,
                                        ctx->stem, "scc", ctx->bindings);
    }
    if (build_components(acc, ctx, &mapper, components, err_type,
                         err_msg) != 0) {
        plan_mapper_free(&mapper);
        return -1;
    }
    comp_ptrs[0] = &components[0];
    comp_ptrs[1] = &components[1];
    comp_ptrs[2] = &components[2];
    plan_combine(&combined, comp_ptrs, 3);
    /* replace() in _build_accepted_plan overrides the combined
     * song loop: production keeps song_loop='none', so the plan
     * loop is cleared regardless of the component loops. */
    combined.has_loop = 0;
    if (acc->accepted_psg)
        plan_source_patterns(acc->accepted_psg, combined.patterns);
    if (acc->accepted_scc)
        plan_source_patterns(acc->accepted_scc, combined.patterns);
    source_end = ctx->diag->n_events
                     ? (long long)ctx->diag->events[ctx->diag->n_events - 1]
                           .vgmticks
                     : 0;
    {
        long long mapped;
        if (pm_source_sample(&mapper, source_end, &mapped) != 0) {
            *err_type = xstrdup("ValueError");
            *err_msg = xstrdup(mapper.error);
            plan_free(&combined);
            plan_mapper_free(&mapper);
            return -1;
        }
        end = combined.end_sample > mapped ? combined.end_sample : mapped;
    }
    combined.end_sample = end;
    combined.source_end_sample = source_end;
    /* Metadata tail (replace()). */
    {
        Sha256 sha;
        uint8_t digest[32];
        char hex[65];
        static const char hexd[] = "0123456789abcdef";
        int b;
        const uint8_t *sha_raw = ctx->orig_raw ? ctx->orig_raw
                                               : ctx->raw;
        size_t sha_size = ctx->orig_raw ? ctx->orig_size
                                        : ctx->raw_size;
        sha256_init(&sha);
        sha256_update(&sha, sha_raw, sha_size);
        sha256_final(&sha, digest);
        for (b = 0; b < 32; b++) {
            hex[2 * b] = hexd[digest[b] >> 4];
            hex[2 * b + 1] = hexd[digest[b] & 15];
        }
        hex[64] = 0;
        plan_meta_set(&combined, "source_sha256", jv_string(hex));
    }
    plan_meta_set(&combined, "source_header",
                  source_header_jval(ctx->orig_raw ? ctx->orig_raw
                                                   : ctx->raw,
                                     ctx->orig_raw ? ctx->orig_size
                                                   : ctx->raw_size));
    plan_meta_set(&combined, "target_profile", jv_string("msx_standard"));
    plan_meta_set(&combined, "initial_state",
                  jv_string("explicit chip reset assumptions"));
    plan_meta_set(&combined, "loop_policy", jv_string("none"));
    {
        const JVal *loop = ctx->diag->report
                               ? jv_obj_get2(ctx->diag->report, "loop")
                               : NULL;
        plan_meta_set(&combined, "source_loop",
                      loop ? jv_clone(loop) : jv_object());
    }
    plan_meta_set(&combined, "normalization", jv_clone(mapper.report));
    plan_meta_set(&combined, "source_projection",
                  ctx->projection ? jv_clone(ctx->projection)
                                  : jv_null());
    plan_meta_set(&combined, "backend_note",
                  jv_string("MGS packaging/tick compensation is a later "
                            "lowering operation"));
    if (ctx->performance) {
        char ref[1200];
        combined.has_source_performance = 1;
        snprintf(ref, sizeof ref, "%s.native_music.json", ctx->stem);
        plan_meta_set(&combined, "source_performance_ref",
                      jv_string(ref));
        if (ctx->guide) {
            combined.has_score_guide = 1;
            snprintf(ref, sizeof ref, "%s.score_guide.json", ctx->stem);
            plan_meta_set(&combined, "score_guide_ref", jv_string(ref));
        }
    }
    /* Dumps. */
    if (ctx->native_profile) {
        char mgs_stem[1200];
        Plan stub;
        const JVal *perf_end = jv_obj_get2(ctx->performance, "end_sample");
        long long pend = perf_end ? perf_end->integer : 0;
        snprintf(mgs_stem, sizeof mgs_stem, "%s.mgs_projection", ctx->stem);
        plan_dump(&combined, ctx->outdir, mgs_stem);
        plan_init(&stub);
        stub.end_sample = pend;
        stub.source_end_sample = pend;
        stub.has_source_performance = combined.has_source_performance;
        stub.has_score_guide = combined.has_score_guide;
        {
            const JVal *devices = jv_obj_get2(ctx->performance, "devices");
            if (devices)
                for (i = 0; i < devices->n; i++) {
                    const JVal *device_id =
                        jv_obj_get2(devices->items[i], "device_id");
                    const JVal *clock =
                        jv_obj_get2(devices->items[i], "clock_hz");
                    if (device_id && clock)
                        plan_add_clock(&stub, device_id->text,
                                       (long)clock->integer);
                }
        }
        if (combined.metadata)
            for (i = 0; i < combined.metadata->n; i++) {
                const JVal *pair = combined.metadata->items[i];
                if (pair->kind == JV_ARRAY && pair->n >= 2 &&
                    pair->items[0]->kind == JV_STRING &&
                    strcmp(pair->items[0]->text, "target_profile") == 0)
                    continue;
                jv_push(stub.metadata, jv_clone(pair));
            }
        /* replace() keeps the combined plan's decisions on the
         * native stub (units/controls/patterns are cleared, the
         * decisions list is not). */
        if (combined.decisions)
            for (i = 0; i < combined.decisions->n; i++)
                jv_push(stub.decisions,
                        jv_clone(combined.decisions->items[i]));
        plan_meta_set(&stub, "target_profile", jv_string("native"));
        plan_meta_set(&stub, "native_time_domain",
                      jv_string("original_source_samples"));
        plan_dump(&stub, ctx->outdir, ctx->stem);
        if (ctx->plan_out) {
            *ctx->plan_out = stub;
            plan_init(&stub);
        }
        plan_free(&stub);
    } else {
        plan_dump(&combined, ctx->outdir, ctx->stem);
    }
    /* execution.json */
    {
        JVal *report = jv_object();
        char *resolved = resolve_path(ctx->input_path);
        jv_set(report, "status", jv_string("planned"));
        jv_set(report, "output", jv_string("direct_vgm"));
        jv_set(report, "source", jv_string(resolved));
        free(resolved);
        jv_set(report, "target_profile",
               jv_string(ctx->native_profile ? "native" : "msx_standard"));
        jv_set(report, "source_projection",
               ctx->projection ? jv_clone(ctx->projection)
                               : jv_null());
        jv_set(report, "source_end_sample", jv_int(source_end));
        if (ctx->native_profile) {
            const JVal *perf_end = jv_obj_get2(ctx->performance,
                                               "end_sample");
            jv_set(report, "end_sample",
                   jv_int(perf_end ? perf_end->integer : 0));
            jv_set(report, "units",
                   jv_int((long long)jv_obj_get2(ctx->performance,
                                                  "units")->n));
            jv_set(report, "controls",
                   jv_int((long long)jv_obj_get2(ctx->performance,
                                                  "controls")->n));
            jv_set(report, "patterns",
                   jv_int((long long)jv_obj_get2(ctx->performance,
                                                  "patterns")->n));
            {
                const JVal *devices = jv_obj_get2(ctx->performance,
                                                  "devices");
                JVal *chips = jv_array();
                size_t a, b;
                for (i = 0; devices && i < devices->n; i++) {
                    const JVal *chip = jv_obj_get2(devices->items[i],
                                                   "chip");
                    int dup = 0;
                    size_t j;
                    if (!chip)
                        continue;
                    for (j = 0; j < chips->n; j++)
                        if (strcmp(chips->items[j]->text, chip->text) == 0)
                            dup = 1;
                    if (!dup)
                        jv_push(chips, jv_string(chip->text));
                }
                for (a = 0; a < chips->n; a++)
                    for (b = a + 1; b < chips->n; b++)
                        if (strcmp(chips->items[b]->text,
                                   chips->items[a]->text) < 0) {
                            JVal *t = chips->items[a];
                            chips->items[a] = chips->items[b];
                            chips->items[b] = t;
                        }
                jv_set(report, "chips", chips);
            }
        } else {
            jv_set(report, "end_sample", jv_int(combined.end_sample));
            jv_set(report, "units", jv_int((long long)combined.n_units));
            jv_set(report, "controls",
                   jv_int((long long)combined.n_controls));
            jv_set(report, "patterns",
                   jv_int(combined.patterns
                              ? (long long)combined.patterns->n
                              : 0));
            {
                JVal *chips = jv_array();
                size_t a, b;
                for (i = 0; i < combined.n_controls; i++) {
                    const char *chip = combined.controls[i].chip;
                    int dup = 0;
                    size_t j;
                    for (j = 0; j < chips->n; j++)
                        if (strcmp(chips->items[j]->text, chip) == 0)
                            dup = 1;
                    if (!dup)
                        jv_push(chips, jv_string(chip));
                }
                for (a = 0; a < chips->n; a++)
                    for (b = a + 1; b < chips->n; b++)
                        if (strcmp(chips->items[b]->text,
                                   chips->items[a]->text) < 0) {
                            JVal *t = chips->items[a];
                            chips->items[a] = chips->items[b];
                            chips->items[b] = t;
                        }
                jv_set(report, "chips", chips);
            }
        }
        jv_set(report, "normalization", jv_clone(mapper.report));
        jv_set(report, "force",
               ctx->force_inventory ? jv_clone(ctx->force_inventory)
                                    : stub_inventory_jval(1));
        jv_set(report, "psg_part", jv_string("all"));
        jv_set(report, "software_volume_curves", jv_bool(1));
        jv_set(report, "enhance_drums", jv_bool(0));
        jv_set(report, "curve_approximation", jv_object());
        jv_set(report, "score_guided_loops", jv_bool(0));
        jv_set(report, "loop_policy", jv_string("none"));
        {
            const JVal *loop = ctx->diag->report
                                   ? jv_obj_get2(ctx->diag->report, "loop")
                                   : NULL;
            jv_set(report, "source_loop",
                   loop ? jv_clone(loop) : jv_object());
        }
        jv_set(report, "mml_generated", jv_bool(0));
        jv_set(report, "compiler_invoked", jv_bool(0));
        if (ctx->native_profile)
            jv_set(report, "native_source",
                   capability_jval(ctx->performance));
        if (ctx->source_error) {
            JVal *error = jv_object();
            jv_set(error, "status", jv_string("failed"));
            jv_set(error, "error_type",
                   jv_string(ctx->source_error_type
                                 ? ctx->source_error_type
                                 : "ValueError"));
            jv_set(error, "detail", jv_string(ctx->source_error));
            jv_set(report, "native_source_error", error);
        }
        write_execution(ctx->outdir, ctx->stem, report);
        jv_free(report);
    }
    if (ctx->plan_out && !ctx->native_profile) {
        *ctx->plan_out = combined;
        plan_init(&combined);
    } else if (ctx->legacy_out) {
        *ctx->legacy_out = combined;
        plan_init(&combined);
    }
    plan_free(&combined);
    if (ctx->mapper_out) {
        *ctx->mapper_out = mapper;
        plan_mapper_init(&mapper);
    }
    plan_mapper_free(&mapper);
    return 0;
}

int plan_phase_stub(const PlanPhase *ctx, const char *err_type,
                    const char *err_msg)
{
    Plan stub;
    const JVal *perf_end = jv_obj_get2(ctx->performance, "end_sample");
    const JVal *perf_sha = jv_obj_get2(ctx->performance, "source_sha256");
    const JVal *devices = jv_obj_get2(ctx->performance, "devices");
    long long pend = perf_end ? perf_end->integer : 0;
    size_t i;
    JVal *failure = jv_object();
    JVal *report = jv_object();
    JVal *unavailable = jv_object();
    char *resolved;
    plan_init(&stub);
    stub.end_sample = pend;
    stub.source_end_sample = pend;
    stub.has_source_performance = 1;
    stub.has_score_guide = ctx->guide != NULL;
    if (devices)
        for (i = 0; i < devices->n; i++) {
            const JVal *device_id = jv_obj_get2(devices->items[i],
                                                "device_id");
            const JVal *clock = jv_obj_get2(devices->items[i], "clock_hz");
            if (device_id && clock)
                plan_add_clock(&stub, device_id->text,
                               (long)clock->integer);
        }
    plan_meta_set(&stub, "target_profile", jv_string("native"));
    plan_meta_set(&stub, "native_time_domain",
                  jv_string("original_source_samples"));
    plan_meta_set(&stub, "source_sha256",
                  jv_string(perf_sha ? perf_sha->text : ""));
    {
        char ref[1200];
        snprintf(ref, sizeof ref, "%s.native_music.json", ctx->stem);
        plan_meta_set(&stub, "source_performance_ref", jv_string(ref));
    }
    plan_meta_set(&stub, "source_projection",
                  ctx->projection ? jv_clone(ctx->projection)
                                  : jv_null());
    jv_set(failure, "error_type", jv_string(err_type));
    jv_set(failure, "detail", jv_string(err_msg));
    plan_meta_set(&stub, "mgs_projection_error", jv_clone(failure));
    plan_dump(&stub, ctx->outdir, ctx->stem);
    if (ctx->plan_out) {
        *ctx->plan_out = stub;
        plan_init(&stub);
    }
    plan_free(&stub);
    jv_set(report, "status", jv_string("planned"));
    jv_set(report, "target_profile", jv_string("native"));
    resolved = resolve_path(ctx->input_path);
    jv_set(report, "source", jv_string(resolved));
    free(resolved);
    jv_set(report, "source_projection",
           ctx->projection ? jv_clone(ctx->projection) : jv_null());
    jv_set(report, "source_end_sample", jv_int(pend));
    jv_set(report, "end_sample", jv_int(pend));
    jv_set(report, "force", stub_inventory_jval(0));
    jv_set(unavailable, "status", jv_string("unavailable"));
    jv_set(unavailable, "applied", jv_bool(0));
    jv_set(unavailable, "reason",
           jv_string("MGS execution lowering failed; native source "
                     "retained"));
    jv_set(report, "normalization", unavailable);
    jv_set(report, "native_source", capability_jval(ctx->performance));
    jv_set(report, "mgs_projection_error", failure);
    jv_set(report, "compiler_invoked", jv_bool(0));
    jv_set(report, "mml_generated", jv_bool(0));
    write_execution(ctx->outdir, ctx->stem, report);
    jv_free(report);
    return 0;
}
