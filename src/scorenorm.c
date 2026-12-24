/*
 * scorenorm.c - see scorenorm.h.
 */
#include "scorenorm.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "csvw.h"
#include "util.h"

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

#define GROW(arr, n, cap)                                                  \
    do {                                                                   \
        if ((n) >= (cap)) {                                                \
            (cap) = (cap) ? (cap) * 2 : 8;                                 \
            (arr) = xrealloc((arr), (cap) * sizeof *(arr));                \
        }                                                                  \
    } while (0)

/* ---------------------------------------------------------------- */
/* Exact fractions.                                                 */
/* ---------------------------------------------------------------- */

static __int128 i128_gcd(__int128 a, __int128 b)
{
    if (a < 0)
        a = -a;
    if (b < 0)
        b = -b;
    while (b) {
        __int128 t = a % b;
        a = b;
        b = t;
    }
    return a ? a : 1;
}

Frac frac_make(long long num, long long den)
{
    Frac f;
    __int128 n = num, d = den, g;
    if (d < 0) {
        n = -n;
        d = -d;
    }
    g = i128_gcd(n, d);
    f.num = n / g;
    f.den = d / g;
    return f;
}

Frac frac_norm(__int128 n, __int128 d)
{
    Frac f;
    __int128 g;
    if (d < 0) {
        n = -n;
        d = -d;
    }
    g = i128_gcd(n, d);
    f.num = n / g;
    f.den = d / g;
    return f;
}

Frac frac_add(Frac a, Frac b)
{
    return frac_norm(a.num * b.den + b.num * a.den, a.den * b.den);
}

Frac frac_mul_ll(Frac a, long long m)
{
    return frac_norm(a.num * m, a.den);
}

long long frac_floor_div(Frac a, Frac b)
{
    /* floor(a / b) for b > 0. */
    __int128 n = a.num * b.den;
    __int128 d = a.den * b.num;
    __int128 q;
    if (d < 0) {
        n = -n;
        d = -d;
    }
    q = n / d;
    if (n % d != 0 && n < 0)
        q -= 1;
    return (long long)q;
}

long long frac_round(Frac a)
{
    /* Python round(Fraction): round-half-even. */
    __int128 n = a.num, d = a.den;
    __int128 q = n / d, r = n % d;
    __int128 twice;
    if (r < 0) {
        q -= 1;
        r += d;
    }
    twice = 2 * r;
    if (twice > d || (twice == d && (q & 1)))
        q += 1;
    return (long long)q;
}

int frac_cmp_ll(Frac a, long long v)
{
    __int128 diff = a.num - (__int128)v * a.den;
    return diff > 0 ? 1 : diff < 0 ? -1 : 0;
}

static double frac_double(Frac a)
{
    return (double)a.num / (double)a.den;
}

static char *frac_str(Frac a)
{
    char buf[96];
    if (a.den == 1)
        snprintf(buf, sizeof buf, "%lld", (long long)a.num);
    else
        snprintf(buf, sizeof buf, "%lld/%lld", (long long)a.num,
                 (long long)a.den);
    return xstrdup(buf);
}

/* ---------------------------------------------------------------- */
/* DeviceClock.                                                     */
/* ---------------------------------------------------------------- */

void device_clock_init(DeviceClock *clock, Frac quantum,
                       const char *reason, long long end_sample)
{
    memset(clock, 0, sizeof *clock);
    clock->quantum = quantum;
    clock->reason = xstrdup(reason ? reason : "");
    clock->has_end = 1;
    clock->end_sample = end_sample;
    GROW(clock->anchors, clock->n_anchors, clock->cap_anchors);
    clock->anchors[clock->n_anchors].source = 0;
    clock->anchors[clock->n_anchors].target = 0;
    clock->n_anchors++;
}

void device_clock_free(DeviceClock *clock)
{
    free(clock->anchors);
    free(clock->reason);
    memset(clock, 0, sizeof *clock);
}

long long device_clock_position(DeviceClock *clock, long long sample)
{
    size_t lo = 0, hi = clock->n_anchors, index;
    const Anchor *anchor;
    Frac diff, scaled;
    long long count, result;
    if (clock->reason[0])
        return sample;
    if (clock->has_end && sample >= clock->end_sample)
        return clock->end_sample;
    /* bisect_right(anchors, (sample, inf)) - 1 */
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (clock->anchors[mid].source <= sample)
            lo = mid + 1;
        else
            hi = mid;
    }
    index = lo ? lo - 1 : 0;
    anchor = &clock->anchors[index];
    diff = frac_make(sample - anchor->source, 1);
    count = frac_floor_div(diff, clock->quantum);
    scaled = frac_add(frac_make(anchor->target, 1),
                      frac_mul_ll(clock->quantum, count));
    result = frac_round(scaled);
    if (clock->has_end && result > clock->end_sample)
        result = clock->end_sample;
    return result;
}

/* ---------------------------------------------------------------- */
/* _quiet(): merged sounding spans -> quiet windows.               */
/* ---------------------------------------------------------------- */

typedef struct {
    long long start, stop;
} Span;

static int span_cmp(const void *a, const void *b)
{
    const Span *sa = a, *sb = b;
    if (sa->start != sb->start)
        return sa->start < sb->start ? -1 : 1;
    if (sa->stop != sb->stop)
        return sa->stop < sb->stop ? -1 : 1;
    return 0;
}

/* Returns 0, or 1 with *uncertain set when a percussion stop is
 * unknown.  quiet_out receives (start, stop) windows. */
static int quiet_windows(const BPerf *perf, int device, Span **quiet_out,
                         size_t *n_quiet_out, const char **uncertain)
{
    Span *spans = NULL;
    size_t n = 0, cap = 0, i, m = 0;
    Span *merged = NULL;
    Span *quiet = NULL;
    size_t nq = 0, capq = 0;
    long long cursor = 0;
    *uncertain = "";
    for (i = 0; i < perf->n_units; i++) {
        const BUnit *u = &perf->units[i];
        if (u->device == device && u->end > u->start) {
            GROW(spans, n, cap);
            spans[n].start = u->start;
            spans[n].stop = u->end;
            n++;
        }
    }
    for (i = 0; i < perf->n_percs; i++) {
        const BPerc *p = &perf->percs[i];
        if (p->device != device)
            continue;
        if (!p->has_stop) {
            free(spans);
            *uncertain = "unknown_percussion_stop";
            return 1;
        }
        GROW(spans, n, cap);
        spans[n].start = p->start;
        spans[n].stop = p->stop;
        n++;
    }
    if (n)
        qsort(spans, n, sizeof *spans, span_cmp);
    merged = xmalloc((n ? n : 1) * sizeof *merged);
    for (i = 0; i < n; i++) {
        if (m && spans[i].start <= merged[m - 1].stop) {
            if (spans[i].stop > merged[m - 1].stop)
                merged[m - 1].stop = spans[i].stop;
        } else {
            merged[m++] = spans[i];
        }
    }
    free(spans);
    for (i = 0; i < m; i++) {
        if (merged[i].start > cursor) {
            GROW(quiet, nq, capq);
            quiet[nq].start = cursor;
            quiet[nq].stop = merged[i].start;
            nq++;
        }
        if (merged[i].stop > cursor)
            cursor = merged[i].stop;
    }
    if (cursor < perf->end_sample) {
        GROW(quiet, nq, capq);
        quiet[nq].start = cursor;
        quiet[nq].stop = perf->end_sample;
        nq++;
    }
    free(merged);
    *quiet_out = quiet;
    *n_quiet_out = nq;
    return 0;
}

/* ---------------------------------------------------------------- */
/* normalize().                                                     */
/* ---------------------------------------------------------------- */

int scorenorm_normalize(const BPerf *perf, long tempo, NormResult *out)
{
    Frac quantum = frac_make(44100LL * 60, (long long)tempo * 16);
    JVal *anchors = jv_array();
    JVal *intervals = jv_array();
    JVal *mappings = jv_array();
    JVal *device_reports = jv_array();
    DeviceClock *clocks = xmalloc((perf->n_devices ? perf->n_devices : 1) *
                                  sizeof *clocks);
    int global_opaque = 0;
    size_t i, j;
    memset(out, 0, sizeof *out);
    for (i = 0; i < perf->n_packet_chips; i++)
        if (strcmp(perf->packet_chips[i], "pcm") == 0 ||
            strcmp(perf->packet_chips[i], "unknown") == 0)
            global_opaque = 1;
    for (i = 0; i < perf->n_devices; i++) {
        const BDevice *device = &perf->devices[i];
        DeviceClock *clock = &clocks[i];
        Span *quiet = NULL;
        size_t n_quiet = 0;
        const char *uncertain = "";
        const char *reason = "";
        int chip_in_packets = 0;
        int has_units = 0, has_controls = 0, has_perc = 0;
        long long collapsed = 0, short_kept = 0, lengthened = 0;
        long long max_shift = 0;
        int any_shift = 0;
        for (j = 0; j < perf->n_packet_chips; j++)
            if (strcmp(perf->packet_chips[j], device->chip) == 0)
                chip_in_packets = 1;
        for (j = 0; j < perf->n_units; j++) {
            if (perf->units[j].device == (int)i) {
                has_units = 1;
                if (strcmp(perf->units[j].role, "pcm") == 0 && !reason[0])
                    reason = "opaque_pcm_or_stream_dependencies";
            }
        }
        for (j = 0; j < perf->n_controls; j++)
            if (perf->controls[j].device == (int)i)
                has_controls = 1;
        for (j = 0; j < perf->n_percs; j++)
            if (perf->percs[j].device == (int)i)
                has_perc = 1;
        quiet_windows(perf, (int)i, &quiet, &n_quiet, &uncertain);
        if (global_opaque || chip_in_packets)
            reason = "opaque_pcm_or_stream_dependencies";
        if (!reason[0]) {
            for (j = 0; j < perf->n_controls; j++) {
                const BControl *c = &perf->controls[j];
                const JVal *v;
                if (c->device != (int)i)
                    continue;
                if (strcmp(c->kind, "opm_timer_control") == 0) {
                    v = bperf_param(c->parameters, "timer_flags");
                    if (v && v->kind == JV_INT && (v->integer & 128))
                        reason = "unmodeled_csm_timer_generated_gates";
                } else if (strcmp(c->kind, "opna_mode") == 0) {
                    v = bperf_param(c->parameters, "csm");
                    if (v && ((v->kind == JV_INT && v->integer) ||
                             (v->kind == JV_BOOL && v->boolean)))
                        reason = "unmodeled_csm_timer_generated_gates";
                }
                if (reason)
                    break;
            }
        }
        if (!reason[0] && uncertain[0])
            reason = uncertain;
        if (!reason[0] && has_controls && !has_units && !has_perc)
            reason = "no_complete_gate_coverage";
        if (!reason[0] && (strcmp(device->chip, "psg") == 0 ||
                        strcmp(device->chip, "scc") == 0)) {
            for (j = 0; j < perf->n_devices; j++)
                if (strcmp(perf->devices[j].chip, device->chip) == 0 &&
                    perf->devices[j].instance)
                    reason = "dual_instance_gate_coverage_not_proven";
        }
        device_clock_init(clock, quantum, reason, perf->end_sample);
        if (!reason[0]) {
            for (j = 0; j < n_quiet; j++) {
                long long start = quiet[j].start, stop = quiet[j].stop;
                long long before, desired, target, rest_start;
                int eligible;
                JVal *row;
                if (stop == 0 || stop == perf->end_sample)
                    continue;
                before = device_clock_position(clock, stop);
                /* desired = round(round(stop/quantum)*quantum) */
                desired = frac_round(frac_mul_ll(
                    quantum,
                    frac_round(frac_norm((__int128)stop * quantum.den,
                                         quantum.num))));
                target = before > desired ? before : desired;
                rest_start = device_clock_position(clock, start);
                /* eligible = Fraction(stop-start) >= quantum and
                 * target >= rest_start */
                eligible = (stop - start) * quantum.den >= quantum.num &&
                           target >= rest_start;
                row = jv_object();
                jv_set(row, "device_id", jv_string(device->device_id));
                jv_set(row, "source_start", jv_int(start));
                jv_set(row, "source_end", jv_int(stop));
                jv_set(row, "evidence", jv_string("score_gate_quiet"));
                jv_set(row, "acoustic_silence_proven", jv_bool(0));
                jv_set(row, "projected_rest_start", jv_int(rest_start));
                jv_set(row, "projected_anchor", jv_int(target));
                jv_set(row, "desired_absolute_anchor", jv_int(desired));
                jv_set(row, "previous_projection", jv_int(before));
                jv_set(row, "compensation_samples",
                       jv_int(target - before));
                jv_set(row, "applied", jv_bool(eligible));
                jv_set(row, "reason",
                       jv_string(eligible ? "" : "quiet_window_too_short"));
                jv_push(anchors, row);
                if (eligible) {
                    GROW(clock->anchors, clock->n_anchors,
                         clock->cap_anchors);
                    clock->anchors[clock->n_anchors].source = stop;
                    clock->anchors[clock->n_anchors].target = target;
                    clock->n_anchors++;
                }
            }
        }
        free(quiet);
        for (j = 0; j < perf->n_units; j++) {
            const BUnit *u = &perf->units[j];
            long long start, stop, sshift, eshift;
            JVal *row;
            if (u->device != (int)i)
                continue;
            start = device_clock_position(clock, u->start);
            stop = device_clock_position(clock, u->end);
            sshift = start - u->start;
            eshift = stop - u->end;
            if (llabs(sshift) > max_shift)
                max_shift = llabs(sshift);
            if (llabs(eshift) > max_shift)
                max_shift = llabs(eshift);
            any_shift = 1;
            if (stop == start && u->end > u->start)
                collapsed++;
            if (u->end - u->start > 0 &&
                frac_cmp_ll(frac_make(u->end - u->start, 1), 0) >= 0 &&
                (u->end - u->start) * quantum.den < quantum.num &&
                stop > start)
                short_kept++;
            if (stop - start > u->end - u->start)
                lengthened++;
            row = jv_object();
            jv_set(row, "device_id", jv_string(device->device_id));
            jv_set(row, "unit_id", jv_string(u->unit_id));
            jv_set(row, "source_channel", jv_int(u->channel));
            jv_set(row, "source_start", jv_int(u->start));
            jv_set(row, "source_end", jv_int(u->end));
            jv_set(row, "projected_start", jv_int(start));
            jv_set(row, "projected_end", jv_int(stop));
            jv_set(row, "start_shift", jv_int(sshift));
            jv_set(row, "end_shift", jv_int(eshift));
            jv_set(row, "collapsed",
                   jv_bool(stop == start && u->end > u->start));
            jv_set(row, "reason", jv_string(reason));
            jv_push(intervals, row);
        }
        {
            JVal *rep = jv_object();
            jv_set(rep, "device_id", jv_string(device->device_id));
            jv_set(rep, "chip", jv_string(device->chip));
            jv_set(rep, "instance", jv_int(device->instance));
            jv_set(rep, "status",
                   jv_string(reason[0] ? "abstained" : "applied"));
            jv_set(rep, "reason", jv_string(reason));
            jv_set(rep, "anchors", jv_int((long long)clock->n_anchors - 1));
            jv_set(rep, "collapsed_units", jv_int(collapsed));
            jv_set(rep, "sub_quantum_units_retained", jv_int(short_kept));
            jv_set(rep, "lengthened_units", jv_int(lengthened));
            jv_set(rep, "maximum_boundary_shift_samples",
                   jv_int(any_shift ? max_shift : 0));
            jv_push(device_reports, rep);
        }
    }
    /* Control mappings, in performance order, plus collapse count. */
    {
        long long max_control_shift = 0;
        int any_control = 0;
        /* collapsed groups: (device, projected) whose set of
         * distinct source samples has more than one element */
        typedef struct {
            int device;
            long long at;
            long long *samples;
            size_t n_samples, cap_samples;
        } Group;
        Group *groups = NULL;
        size_t n_groups = 0, cap_groups = 0, collapsed_groups = 0;
        for (i = 0; i < perf->n_controls; i++) {
            const BControl *c = &perf->controls[i];
            long long at = device_clock_position(&clocks[c->device],
                                                 c->sample);
            JVal *row = jv_object();
            size_t g;
            int found = 0;
            for (g = 0; g < n_groups; g++)
                if (groups[g].device == c->device && groups[g].at == at) {
                    size_t s;
                    int seen_sample = 0;
                    for (s = 0; s < groups[g].n_samples; s++)
                        if (groups[g].samples[s] == c->sample)
                            seen_sample = 1;
                    if (!seen_sample) {
                        GROW(groups[g].samples, groups[g].n_samples,
                             groups[g].cap_samples);
                        groups[g].samples[groups[g].n_samples++] =
                            c->sample;
                    }
                    found = 1;
                    break;
                }
            if (!found) {
                GROW(groups, n_groups, cap_groups);
                groups[n_groups].device = c->device;
                groups[n_groups].at = at;
                groups[n_groups].samples = NULL;
                groups[n_groups].n_samples = 0;
                groups[n_groups].cap_samples = 0;
                GROW(groups[n_groups].samples,
                     groups[n_groups].n_samples,
                     groups[n_groups].cap_samples);
                groups[n_groups].samples[groups[n_groups].n_samples++] =
                    c->sample;
                n_groups++;
            }
            jv_set(row, "device_id",
                   jv_string(perf->devices[c->device].device_id));
            jv_set(row, "control_id", jv_string(c->control_id));
            jv_set(row, "source_event_id", jv_int(c->source_event_id));
            jv_set(row, "source_sample", jv_int(c->sample));
            jv_set(row, "projected_sample", jv_int(at));
            jv_set(row, "shift_samples", jv_int(at - c->sample));
            jv_set(row, "order", jv_int(c->order));
            jv_push(mappings, row);
            if (!any_control || llabs(at - c->sample) > max_control_shift)
                max_control_shift = llabs(at - c->sample);
            any_control = 1;
        }
        for (i = 0; i < n_groups; i++)
            if (groups[i].n_samples > 1)
                collapsed_groups++;
        for (i = 0; i < n_groups; i++)
            free(groups[i].samples);
        free(groups);
        {
            JVal *report = jv_object();
            JVal *sync_points = jv_array();
            int any_applied = 0;
            char *qstr = frac_str(quantum);
            jv_set(report, "enabled", jv_bool(1));
            jv_set(report, "reference_tempo", jv_int(tempo));
            jv_set(report, "quantum_samples", jv_string(qstr));
            free(qstr);
            jv_set(report, "quantum_ms",
                   jv_double(frac_double(frac_norm(
                       quantum.num * 1000, quantum.den * 44100))));
            jv_set(report, "minimum_note",
                   jv_string("1/64 boundary grid; straddling short gates "
                             "can survive or lengthen"));
            jv_set(report, "quantization_priority",
                   jv_string("shared device timestamps before independent "
                             "duration truncation; floors and lengthening "
                             "coexist"));
            jv_set(report, "synchronization_scope",
                   jv_string("original_device_id; independent chip "
                             "instances"));
            jv_set(report, "evidence",
                   jv_string("score_gate_quiet; not acoustic silence"));
            jv_set(report, "timing_policy",
                   jv_string("floor within device epochs; nearest "
                             "absolute quiet-end anchors"));
            jv_set(report, "anchor_monotonicity",
                   jv_string("never move backwards across muted/shared "
                             "controls"));
            jv_set(report, "interval_mapping",
                   jv_string("planned endpoints; gates are rebuilt from "
                             "projected controls; terminal holds follow "
                             "output EOF"));
            jv_set(report, "eof_policy",
                   jv_string("original container EOF pinned; terminal "
                             "residual may remain"));
            jv_set(report, "source_sha256",
                   jv_string(perf->source_sha256));
            jv_set(report, "source_end_sample", jv_int(perf->end_sample));
            jv_set(report, "end_sample", jv_int(perf->end_sample));
            jv_set(report, "devices", device_reports);
            jv_set(report, "source_segments_unchanged", jv_bool(1));
            jv_set(report, "collapsed_control_groups",
                   jv_int((long long)collapsed_groups));
            jv_set(report, "collapsed_control_order_preserved",
                   jv_bool(1));
            jv_set(report, "percussion_unknown_stop_is_quiet",
                   jv_bool(0));
            for (i = 0; i < device_reports->n; i++) {
                const JVal *status = jv_obj_get2(device_reports->items[i],
                                                 "status");
                if (status && status->kind == JV_STRING &&
                    strcmp(status->text, "applied") == 0)
                    any_applied = 1;
            }
            jv_set(report, "status",
                   jv_string(any_applied ? "applied" : "abstained"));
            for (i = 0; i < anchors->n; i++) {
                const JVal *row = anchors->items[i];
                const JVal *applied = jv_obj_get2(row, "applied");
                JVal *point;
                if (!applied || !applied->boolean)
                    continue;
                point = jv_object();
                jv_set(point, "device_id",
                       jv_clone(jv_obj_get2(row, "device_id")));
                jv_set(point, "source_sample",
                       jv_clone(jv_obj_get2(row, "source_end")));
                jv_set(point, "projected_sample",
                       jv_clone(jv_obj_get2(row, "projected_anchor")));
                jv_push(sync_points, point);
            }
            jv_set(report, "sync_points", sync_points);
            jv_set(report, "maximum_control_shift_samples",
                   jv_int(any_control ? max_control_shift : 0));
            {
                JVal *backend = jv_object();
                jv_set(backend, "source_view",
                       jv_string("original interpreted sample spans"));
                jv_set(backend, "interpretation_timebase",
                       jv_string("integer vgmticks at 44100 Hz"));
                jv_set(backend, "notation_tempo", jv_int(tempo));
                jv_set(backend, "notation_steps_per_whole", jv_int(192));
                jv_set(backend, "minimum_note_steps", jv_int(3));
                jv_set(backend, "frame_clock_used_for_score",
                       jv_bool(0));
                jv_set(backend, "software_envelope_driver_hz",
                       jv_int(60));
                jv_set(backend, "exact_timing_equality_with_reference_vgm",
                       jv_bool(0));
                jv_set(backend, "reference_vgm_policy",
                       jv_string("ordered boundary warp; separate from "
                                 "per-note duration truncation"));
                jv_set(backend, "note",
                       jv_string("Only software-envelope holds use driver "
                                 "frames; musical durations derive directly "
                                 "from sample spans"));
                jv_set(report, "mgs_backend_timing", backend);
            }
            out->report = report;
        }
    }
    out->anchors = anchors;
    out->intervals = intervals;
    out->mappings = mappings;
    for (i = 0; i < perf->n_devices; i++)
        device_clock_free(&clocks[i]);
    free(clocks);
    return 0;
}

void scorenorm_result_free(NormResult *result)
{
    jv_free(result->report);
    jv_free(result->anchors);
    jv_free(result->intervals);
    jv_free(result->mappings);
    memset(result, 0, sizeof *result);
}

/* ---------------------------------------------------------------- */
/* dump().                                                          */
/* ---------------------------------------------------------------- */

static void csv_cell(FILE *fp, const JVal *v, int first)
{
    if (!v) {
        csvw_field(fp, "", first);
        return;
    }
    switch (v->kind) {
    case JV_NULL:
        csvw_field(fp, "", first);
        break;
    case JV_BOOL:
        csvw_field(fp, v->boolean ? "True" : "False", first);
        break;
    case JV_INT:
        csvw_int(fp, v->integer, first);
        break;
    case JV_DOUBLE:
        csvw_double(fp, v->number, first);
        break;
    case JV_STRING:
        csvw_field(fp, v->text, first);
        break;
    default: {
        char *r = py_repr(v);
        csvw_field(fp, r, first);
        free(r);
        break;
    }
    }
}

static int dump_rows(const char *path, const JVal *rows)
{
    FILE *fp = fopen(path, "wb");
    const JVal *first;
    size_t i, k;
    if (!fp)
        return -1;
    first = rows->n ? rows->items[0] : NULL;
    if (first) {
        for (k = 0; k < first->on; k++)
            csvw_field(fp, first->keys[k], k == 0);
    } else {
        csvw_field(fp, "device_id", 1);
    }
    csvw_endl(fp);
    for (i = 0; i < rows->n; i++) {
        const JVal *row = rows->items[i];
        if (first) {
            for (k = 0; k < first->on; k++)
                csv_cell(fp, jv_obj_get2(row, first->keys[k]), k == 0);
        }
        csvw_endl(fp);
    }
    fclose(fp);
    return 0;
}

int scorenorm_dump(const NormResult *result, const char *outdir,
                   const char *stem)
{
    char dir[1400], path[1600], name[1024];
    int rc = 0;
    csvw_join(dir, sizeof dir, outdir, "blueprint_score_timing");
    mkdir(dir, 0777);
    snprintf(name, sizeof name, "%s.score_normalization.json", stem);
    csvw_join(path, sizeof path, dir, name);
    rc |= jv_write_file(path, result->report);
    snprintf(name, sizeof name, "%s.score_normalization.anchors.csv",
             stem);
    csvw_join(path, sizeof path, dir, name);
    rc |= dump_rows(path, result->anchors);
    snprintf(name, sizeof name, "%s.score_normalization.intervals.csv",
             stem);
    csvw_join(path, sizeof path, dir, name);
    rc |= dump_rows(path, result->intervals);
    snprintf(name, sizeof name, "%s.score_normalization.controls.csv",
             stem);
    csvw_join(path, sizeof path, dir, name);
    rc |= dump_rows(path, result->mappings);
    return rc;
}

/* ---------------------------------------------------------------- */
/* comment_header().                                                */
/* ---------------------------------------------------------------- */

char *scorenorm_comment_header(const char *text, const JVal *report)
{
    const JVal *points;
    const JVal *q;
    StrBuf rows, out;
    size_t i;
    long long tempo = 225;
    Frac quantum;
    if (!report || report->kind != JV_OBJECT)
        return xstrdup(text);
    points = jv_obj_get2(report, "sync_points");
    if (!points || points->kind != JV_ARRAY || points->n == 0)
        return xstrdup(text);
    q = jv_obj_get2(report, "quantum_samples");
    quantum = frac_make(735, 1);
    if (q && q->kind == JV_STRING) {
        /* parse "num" or "num/den" */
        long long num = strtoll(q->text, NULL, 10);
        const char *slash = strchr(q->text, '/');
        long long den = slash ? strtoll(slash + 1, NULL, 10) : 1;
        quantum = frac_make(num, den ? den : 1);
    }
    {
        const JVal *t = jv_obj_get2(report, "reference_tempo");
        if (t && t->kind == JV_INT)
            tempo = t->integer;
    }
    sb_init(&rows);
    sb_printf(&rows,
              "; Score sync: original device channels only; score steps "
              "use reference tempo %lld.\n",
              tempo);
    for (i = 0; i < points->n; i++) {
        const JVal *point = points->items[i];
        const JVal *device = jv_obj_get2(point, "device_id");
        const JVal *source = jv_obj_get2(point, "source_sample");
        const JVal *projected = jv_obj_get2(point, "projected_sample");
        long long step = 0;
        if (projected)
            step = frac_round(frac_norm(
                (__int128)projected->integer * 3 * quantum.den,
                quantum.num));
        sb_printf(&rows,
                  "; score-sync %s source_sample=%lld "
                  "projected_sample=%lld score_step=%lld\n",
                  device ? device->text : "",
                  source ? source->integer : 0,
                  projected ? projected->integer : 0, step);
    }
    /* Insert after the first '#tempo ' line (or at the top). */
    sb_init(&out);
    {
        const char *p = text;
        int inserted = 0;
        while (*p) {
            const char *eol = strchr(p, '\n');
            size_t len = eol ? (size_t)(eol - p) : strlen(p);
            sb_putn(&out, p, len);
            sb_putc(&out, '\n');
            if (!inserted && len >= 7 && strncmp(p, "#tempo ", 7) == 0) {
                sb_puts(&out, rows.buf ? rows.buf : "");
                inserted = 1;
            }
            p = eol ? eol + 1 : p + len;
        }
        if (!inserted) {
            /* Python inserts at index 0 when no #tempo line exists:
             * rows go first.  Rebuild in that (rare) case. */
            StrBuf rebuilt;
            sb_init(&rebuilt);
            sb_puts(&rebuilt, rows.buf ? rows.buf : "");
            sb_puts(&rebuilt, out.buf ? out.buf : "");
            sb_free(&out);
            out = rebuilt;
        }
    }
    sb_free(&rows);
    return out.buf ? out.buf : xstrdup("");
}

/* ---------------------------------------------------------------- */
/* ScoreTiming.                                                     */
/* ---------------------------------------------------------------- */

void score_timing_init(ScoreTiming *timing, const JVal *report,
                       const char **device_ids, size_t n_devices,
                       int enabled)
{
    const JVal *q;
    const JVal *points;
    size_t i, j;
    memset(timing, 0, sizeof *timing);
    timing->tempo = 225;
    timing->quantize = enabled;
    timing->quantum = frac_make(735, 1);
    if (!report || report->kind != JV_OBJECT)
        return;
    {
        const JVal *t = jv_obj_get2(report, "reference_tempo");
        if (t && t->kind == JV_INT)
            timing->tempo = (long)t->integer;
        const JVal *end = jv_obj_get2(report, "source_end_sample");
        if (end && end->kind == JV_INT) {
            timing->has_end = 1;
            timing->end_sample = end->integer;
        }
    }
    q = jv_obj_get2(report, "quantum_samples");
    if (q && q->kind == JV_STRING) {
        long long num = strtoll(q->text, NULL, 10);
        const char *slash = strchr(q->text, '/');
        long long den = slash ? strtoll(slash + 1, NULL, 10) : 1;
        timing->quantum = frac_make(num, den ? den : 1);
    }
    GROW(timing->anchors, timing->n_anchors, timing->cap_anchors);
    timing->anchors[timing->n_anchors].source = 0;
    timing->anchors[timing->n_anchors].target = 0;
    timing->n_anchors++;
    points = jv_obj_get2(report, "sync_points");
    if (points && points->kind == JV_ARRAY) {
        for (i = 0; i < points->n; i++) {
            const JVal *point = points->items[i];
            const JVal *device = jv_obj_get2(point, "device_id");
            const JVal *source = jv_obj_get2(point, "source_sample");
            const JVal *projected = jv_obj_get2(point, "projected_sample");
            int member = 0;
            long long steps;
            if (!device || !source || !projected)
                continue;
            for (j = 0; j < n_devices; j++)
                if (strcmp(device->text, device_ids[j]) == 0)
                    member = 1;
            if (!member)
                continue;
            steps = frac_round(frac_norm(
                (__int128)projected->integer * 3 * timing->quantum.den,
                timing->quantum.num));
            /* sorted(set(anchors)): dedup identical pairs */
            {
                int dup = 0;
                size_t k;
                for (k = 0; k < timing->n_anchors; k++)
                    if (timing->anchors[k].source == source->integer &&
                        timing->anchors[k].target == steps)
                        dup = 1;
                if (dup)
                    continue;
                GROW(timing->anchors, timing->n_anchors,
                     timing->cap_anchors);
                timing->anchors[timing->n_anchors].source =
                    source->integer;
                timing->anchors[timing->n_anchors].target = steps;
                timing->n_anchors++;
            }
        }
    }
    /* sorted by (source, steps) */
    {
        size_t a, b;
        for (a = 1; a < timing->n_anchors; a++) {
            Anchor tmp = timing->anchors[a];
            b = a;
            while (b > 0) {
                Anchor *prev = &timing->anchors[b - 1];
                int cmp = prev->source < tmp.source ? -1
                          : prev->source > tmp.source ? 1
                          : prev->target < tmp.target ? -1
                          : prev->target > tmp.target ? 1
                                                       : 0;
                if (cmp <= 0)
                    break;
                timing->anchors[b] = timing->anchors[b - 1];
                b--;
            }
            timing->anchors[b] = tmp;
        }
    }
}

void score_timing_free(ScoreTiming *timing)
{
    free(timing->anchors);
    memset(timing, 0, sizeof *timing);
}

long long score_timing_position(ScoreTiming *timing, long long sample)
{
    size_t lo = 0, hi = timing->n_anchors, index;
    const Anchor *anchor;
    long long count;
    if (!timing->quantize) {
        Frac scaled = frac_norm((__int128)sample * timing->tempo * 48,
                                44100LL * 60);
        return frac_round(scaled);
    }
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (timing->anchors[mid].source <= sample)
            lo = mid + 1;
        else
            hi = mid;
    }
    index = lo ? lo - 1 : 0;
    anchor = &timing->anchors[index];
    count = frac_floor_div(frac_make(sample - anchor->source, 1),
                           timing->quantum);
    return anchor->target + count * 3;
}

void score_timing_span(ScoreTiming *timing, long long start,
                       long long stop, long long *out_start,
                       long long *out_stop)
{
    long long begin;
    if (!timing->quantize) {
        *out_start = score_timing_position(timing, start);
        *out_stop = score_timing_position(timing, stop);
        return;
    }
    begin = score_timing_position(timing, start);
    *out_start = begin;
    *out_stop = begin +
                frac_floor_div(frac_make(stop - start, 1),
                               timing->quantum) *
                    3;
}
