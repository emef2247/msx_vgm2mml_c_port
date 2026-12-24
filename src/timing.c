#include "timing.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "loopplan.h"
#include "mmltext.h"

double plan_sps(const TimingPlan *plan)
{
    return plan->samples_per_grid / (double)plan->grid;
}

long plan_origin_step(const TimingPlan *plan)
{
    return py_round(plan->phase_samples / plan_sps(plan));
}

double plan_position(const TimingPlan *plan, double sample)
{
    return (sample - plan->phase_samples) / plan_sps(plan) +
           (double)plan_origin_step(plan);
}

long plan_onset(const TimingPlan *plan, double sample)
{
    double sps = plan_sps(plan);
    long origin = plan_origin_step(plan);
    long nearest = origin +
                   py_round((sample - plan->phase_samples) /
                            plan->samples_per_grid) * plan->grid;
    long fallback;
    if (fabs((double)nearest - plan_position(plan, sample)) * sps <=
        plan->tolerance_samples)
        return nearest > 0 ? nearest : 0;
    fallback = py_round(plan_position(plan, sample));
    return fallback > 0 ? fallback : 0;
}

/* ---- statistics helpers ---- */

static int cmp_double_asc(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static double stats_median(double *values, size_t n)
{
    double *sorted = (double *)xmalloc((n ? n : 1) * sizeof *sorted);
    double result;
    memcpy(sorted, values, n * sizeof *sorted);
    qsort(sorted, n, sizeof *sorted, cmp_double_asc);
    if (n % 2)
        result = sorted[n / 2];
    else
        result = (sorted[n / 2 - 1] + sorted[n / 2]) / 2.0;
    free(sorted);
    return result;
}

/* statistics.mode: the first most-common value. */
static long stats_mode_long(const long *values, size_t n, int *found)
{
    size_t i, j;
    long best_value = 0;
    size_t best_count = 0;
    *found = 0;
    for (i = 0; i < n; i++) {
        size_t count = 0;
        for (j = 0; j < n; j++)
            if (values[j] == values[i])
                count++;
        if (count > best_count) {
            best_count = count;
            best_value = values[i];
            *found = 1;
        }
    }
    return best_value;
}

/* Python float % with a positive modulus. */
static double py_mod(double x, double m)
{
    double r = fmod(x, m);
    if (r < 0)
        r += m;
    return r;
}

/* ---- infer_timing ---- */

typedef struct {
    double *v;
    size_t n, cap;
} DVec;

static void dvec_push(DVec *dv, double x)
{
    if (dv->n == dv->cap) {
        dv->cap = dv->cap ? dv->cap * 2 : 16;
        dv->v = (double *)xrealloc(dv->v, dv->cap * sizeof *dv->v);
    }
    dv->v[dv->n++] = x;
}

/* _cluster(samples, distance): median of each group of the sorted
 * unique samples; a new group starts when a sample exceeds the
 * group's first sample by more than distance. */
static double *cluster_samples(const long long *samples, size_t n,
                               long distance, size_t *out_n)
{
    long long *sorted;
    double *anchors = NULL;
    size_t na = 0, capa = 0, i;
    if (!n) {
        *out_n = 0;
        return NULL;
    }
    sorted = (long long *)xmalloc(n * sizeof *sorted);
    memcpy(sorted, samples, n * sizeof *sorted);
    /* sort + unique */
    {
        size_t a, b;
        for (a = 1; a < n; a++) {
            long long tmp = sorted[a];
            for (b = a; b > 0 && sorted[b - 1] > tmp; b--)
                sorted[b] = sorted[b - 1];
            sorted[b] = tmp;
        }
    }
    {
        size_t unique = 0;
        for (i = 0; i < n; i++)
            if (!unique || sorted[i] != sorted[unique - 1])
                sorted[unique++] = sorted[i];
        n = unique;
    }
    i = 0;
    while (i < n) {
        size_t j = i + 1;
        DVec group;
        double median;
        memset(&group, 0, sizeof group);
        dvec_push(&group, (double)sorted[i]);
        while (j < n && sorted[j] - sorted[i] <= distance) {
            dvec_push(&group, (double)sorted[j]);
            j++;
        }
        median = stats_median(group.v, group.n);
        free(group.v);
        if (na == capa) {
            capa = capa ? capa * 2 : 16;
            anchors = (double *)xrealloc(anchors, capa * sizeof *anchors);
        }
        anchors[na++] = median;
        i = j;
    }
    free(sorted);
    *out_n = na;
    return anchors;
}

TimingPlan *infer_timing(const OSegSet *segs, long bound_samples)
{
    DVec all_attacks, intervals;
    double *anchors;
    size_t nanchors = 0;
    double tolerance;
    TimingPlan *best = NULL;
    double best_key[4] = {0, 0, 0, 0};
    int have_best = 0;
    int ch;
    size_t i;
    long bpm;
    memset(&all_attacks, 0, sizeof all_attacks);
    memset(&intervals, 0, sizeof intervals);
    for (ch = 0; ch < 9; ch++) {
        long long previous = 0;
        int have_previous = 0;
        for (i = 0; i < segs->n[ch]; i++) {
            const OSeg *seg = &segs->rows[ch][i];
            if (!seg->key_on_edge || !seg->has_vgmticks)
                continue;
            dvec_push(&all_attacks, (double)seg->vgmticks);
            if (have_previous && seg->vgmticks - previous > 735)
                dvec_push(&intervals, (double)(seg->vgmticks - previous));
            previous = seg->vgmticks;
            have_previous = 1;
        }
    }
    {
        long long *raw = (long long *)xmalloc(
            (all_attacks.n ? all_attacks.n : 1) * sizeof *raw);
        for (i = 0; i < all_attacks.n; i++)
            raw[i] = (long long)all_attacks.v[i];
        anchors = cluster_samples(raw, all_attacks.n, 500, &nanchors);
        free(raw);
    }
    if (nanchors < 16 || intervals.n < 8) {
        free(all_attacks.v);
        free(intervals.v);
        free(anchors);
        return NULL;
    }
    {
        double min_interval = intervals.v[0];
        for (i = 1; i < intervals.n; i++)
            if (intervals.v[i] < min_interval)
                min_interval = intervals.v[i];
        tolerance = (double)bound_samples;
        if (min_interval / 4.0 < tolerance)
            tolerance = min_interval / 4.0;
    }
    for (bpm = 80; bpm <= 200; bpm++) {
        static const long grids[2] = {12, 6};
        int gi;
        for (gi = 0; gi < 2; gi++) {
            long grid = grids[gi];
            double nominal = 44100.0 * 60.0 / (double)bpm *
                             (double)grid / 48.0;
            double period = nominal, phase;
            int iter;
            /* Python breaks out of the refinement when no pair is
             * valid but keeps the candidate with the period as it
             * stands; it does not reject it. */
            for (iter = 0; iter < 4; iter++) {
                double num = 0.0, den = 0.0;
                int any = 0;
                for (i = 0; i < intervals.n; i++) {
                    double d = intervals.v[i];
                    long k = py_round(d / period);
                    if (k < 1)
                        k = 1;
                    if (fabs(d - (double)k * period) <= tolerance) {
                        num += d * (double)k;
                        den += (double)k * (double)k;
                        any = 1;
                    }
                }
                if (!any)
                    break;
                period = num / den;
            }
            if (fabs(period / nominal - 1.0) > 0.01)
                continue;
            phase = anchors[0];
            for (iter = 0; iter < 3; iter++) {
                DVec deltas;
                double median;
                memset(&deltas, 0, sizeof deltas);
                for (i = 0; i < nanchors; i++)
                    dvec_push(&deltas,
                              py_mod(anchors[i] - phase + period / 2.0,
                                     period) - period / 2.0);
                median = stats_median(deltas.v, deltas.n);
                free(deltas.v);
                phase += median;
            }
            for (iter = 0; iter < 3; iter++) {
                DVec xs, ys;
                double mx = 0.0, my = 0.0, variance = 0.0, covar = 0.0;
                size_t nv = 0;
                memset(&xs, 0, sizeof xs);
                memset(&ys, 0, sizeof ys);
                for (i = 0; i < nanchors; i++) {
                    long x = py_round((anchors[i] - phase) / period);
                    double y = anchors[i];
                    if (fabs(y - phase - period * (double)x) <= tolerance) {
                        dvec_push(&xs, (double)x);
                        dvec_push(&ys, y);
                    }
                }
                nv = xs.n;
                if (nv < 8) {
                    free(xs.v);
                    free(ys.v);
                    break;
                }
                /* statistics.mean is exactly rounded in CPython
                 * (Fraction accumulation); long double summation
                 * reproduces that at these magnitudes. */
                {
                    long double sx = 0.0L, sy = 0.0L;
                    for (i = 0; i < nv; i++) {
                        sx += (long double)xs.v[i];
                        sy += (long double)ys.v[i];
                    }
                    mx = (double)(sx / (long double)nv);
                    my = (double)(sy / (long double)nv);
                }
                /* CPython's sum() over floats uses Neumaier
                 * compensated summation (3.12+); match it so the
                 * regression lands on the same doubles. */
                {
                    double v_sum = 0.0, v_comp = 0.0;
                    double c_sum = 0.0, c_comp = 0.0;
                    for (i = 0; i < nv; i++) {
                        double dx = xs.v[i] - mx;
                        double term = dx * dx;
                        double t = v_sum + term;
                        if (fabs(v_sum) >= fabs(term))
                            v_comp += (v_sum - t) + term;
                        else
                            v_comp += (term - t) + v_sum;
                        v_sum = t;
                        term = dx * (ys.v[i] - my);
                        t = c_sum + term;
                        if (fabs(c_sum) >= fabs(term))
                            c_comp += (c_sum - t) + term;
                        else
                            c_comp += (term - t) + c_sum;
                        c_sum = t;
                    }
                    variance = v_sum + v_comp;
                    covar = c_sum + c_comp;
                }
                free(xs.v);
                free(ys.v);
                if (variance == 0.0)
                    break;
                period = covar / variance;
                phase = my - period * mx;
            }
            if (fabs(period / nominal - 1.0) > 0.01)
                continue;
            {
                DVec errors;
                double coverage, median_error, eff_bpm;
                long tempo;
                size_t within = 0;
                memset(&errors, 0, sizeof errors);
                for (i = 0; i < nanchors; i++) {
                    double error = fabs(
                        py_mod(anchors[i] - phase + period / 2.0, period) -
                        period / 2.0);
                    dvec_push(&errors, error);
                    if (error <= tolerance)
                        within++;
                }
                coverage = (double)within / (double)nanchors;
                median_error = stats_median(errors.v, errors.n);
                free(errors.v);
                if (coverage < 0.95)
                    continue;
                phase = py_mod(phase, period);
                eff_bpm = 44100.0 * 60.0 * (double)grid / (48.0 * period);
                tempo = py_round(eff_bpm);
                {
                    double key[4];
                    int better = 0, t;
                    key[0] = nearbyint(coverage * 1000.0) / 1000.0;
                    key[1] = (double)grid;
                    key[2] = -median_error;
                    key[3] = -fabs(eff_bpm - (double)py_round(eff_bpm));
                    if (!have_best)
                        better = 1;
                    else {
                        for (t = 0; t < 4; t++) {
                            if (key[t] != best_key[t]) {
                                better = key[t] > best_key[t];
                                break;
                            }
                        }
                    }
                    if (better) {
                        TimingPlan *plan = (TimingPlan *)xmalloc(
                            sizeof *plan);
                        plan->tempo = tempo;
                        plan->grid = grid;
                        plan->samples_per_grid = period;
                        plan->phase_samples = phase;
                        plan->coverage = coverage;
                        plan->tolerance_samples = tolerance;
                        free(best);
                        best = plan;
                        memcpy(best_key, key, sizeof key);
                        have_best = 1;
                    }
                }
            }
        }
    }
    free(all_attacks.v);
    free(intervals.v);
    free(anchors);
    return best;
}

/* ---- plan_melody ---- */

typedef struct {
    long long start;
    int has_end;
    long long end;
    size_t *members;            /* segment indices */
    size_t nmembers, capmembers;
} RawNote;

typedef struct {
    long long start, stop;
    long octave, voice, volume, sus;
    const char *note;
    char patch_hex[17];
} RunValue;

typedef struct {
    RunValue *v;
    size_t n, cap;
} RunVec;

static void runvec_push(RunVec *rv, RunValue value)
{
    if (rv->n == rv->cap) {
        rv->cap = rv->cap ? rv->cap * 2 : 8;
        rv->v = (RunValue *)xrealloc(rv->v, rv->cap * sizeof *rv->v);
    }
    rv->v[rv->n++] = value;
}

static int run_value_eq(const RunValue *a, const RunValue *b)
{
    return a->octave == b->octave && a->note == b->note &&
           a->voice == b->voice && a->volume == b->volume &&
           a->sus == b->sus && strcmp(a->patch_hex, b->patch_hex) == 0;
}

void nmelody_free(NMelody *melody)
{
    size_t t, n, s;
    if (!melody)
        return;
    for (t = 0; t < melody->ntracks; t++) {
        for (n = 0; n < melody->tracks[t].nnotes; n++) {
            for (s = 0; s < melody->tracks[t].notes[n].nstates; s++) {
                free(melody->tracks[t].notes[n].states[s].patch_hex);
                free(melody->tracks[t].notes[n].states[s].source_indices);
            }
            free(melody->tracks[t].notes[n].states);
            free(melody->tracks[t].notes[n].source_indices);
        }
        free(melody->tracks[t].notes);
    }
    free(melody->tracks);
    free(melody->patches);
    free(melody);
}

static void nevidence_push(NEvidenceVec *vec, NEvidence *row)
{
    if (!vec)
        return;
    if (vec->n == vec->cap) {
        vec->cap = vec->cap ? vec->cap * 2 : 16;
        vec->v = (NEvidence *)xrealloc(vec->v, vec->cap * sizeof *vec->v);
    }
    vec->v[vec->n++] = *row;
}

static void nstate_evidence_push(NStateEvidenceVec *vec,
                                 NStateEvidence *row)
{
    if (!vec)
        return;
    if (vec->n == vec->cap) {
        vec->cap = vec->cap ? vec->cap * 2 : 16;
        vec->v = (NStateEvidence *)xrealloc(vec->v,
                                            vec->cap * sizeof *vec->v);
    }
    vec->v[vec->n++] = *row;
}

void nevidence_free(NEvidenceVec *vec)
{
    size_t i;
    if (!vec)
        return;
    for (i = 0; i < vec->n; i++) {
        free(vec->v[i].segment_indices);
        free(vec->v[i].dropped);
        free(vec->v[i].kept);
    }
    free(vec->v);
    memset(vec, 0, sizeof *vec);
}

void nstate_evidence_free(NStateEvidenceVec *vec)
{
    size_t i;
    if (!vec)
        return;
    for (i = 0; i < vec->n; i++)
        free(vec->v[i].segment_indices);
    free(vec->v);
    memset(vec, 0, sizeof *vec);
}

/* ';'-joined member indices whose segments overlap [a, b), the
 * source_segment_indices expression of plan_melody's evidence. */
static char *join_member_indices(const RawNote *note, const OSeg *rows,
                                 long long a, long long b)
{
    StrBuf sb;
    size_t m;
    int first = 1;
    sb_init(&sb);
    for (m = 0; m < note->nmembers; m++) {
        const OSeg *seg = &rows[note->members[m]];
        if (seg->has_vgmticks && seg->vgmticks < b &&
            seg->has_vgmticks_end && seg->vgmticks_end > a) {
            if (!first)
                sb_putc(&sb, ';');
            sb_printf(&sb, "%zu", note->members[m]);
            first = 0;
        }
    }
    return sb_steal(&sb);
}

static char *join_all_members(const RawNote *note)
{
    StrBuf sb;
    size_t m;
    sb_init(&sb);
    for (m = 0; m < note->nmembers; m++) {
        if (m)
            sb_putc(&sb, ';');
        sb_printf(&sb, "%zu", note->members[m]);
    }
    return sb_steal(&sb);
}

/* _gate() of py/note_normalization.py. */
static void gate_fit(double observed, long available, long default_gate,
                     const TimingPlan *plan, long *out_length,
                     long *out_gate)
{
    long minimum = plan->tempo / 75 > 1 ? plan->tempo / 75 : 1;
    long lengths[8] = {3, 6, 12, 24, 48, 96, 192, 0};
    size_t nlengths = 7, li;
    int found = 0;
    long best_nominal = 0, best_gate = 8;
    /* best key: (gate != default, nominal < grid, error, -gate,
     * nominal, gate) */
    int best_k0 = 0, best_k1 = 0;
    double best_error = 0.0;
    long best_neg_gate = 0;
    if (available <= 192 && available >= minimum)
        lengths[nlengths++] = available;
    for (li = 0; li < nlengths; li++) {
        long nominal = lengths[li], gate;
        int dup = 0;
        size_t lj;
        for (lj = 0; lj < li; lj++)
            if (lengths[lj] == nominal)
                dup = 1;
        if (dup)
            continue;
        if (nominal > available || nominal < minimum ||
            (available - nominal > 0 && available - nominal < minimum))
            continue;
        for (gate = 1; gate <= 8; gate++) {
            double error = fabs((double)nominal * (double)gate / 8.0 -
                                observed) * plan_sps(plan);
            int k0, k1;
            if (error > plan->tolerance_samples)
                continue;
            k0 = gate != default_gate;
            k1 = nominal < plan->grid;
            if (!found || k0 < best_k0 ||
                (k0 == best_k0 &&
                 (k1 < best_k1 ||
                  (k1 == best_k1 &&
                   (error < best_error ||
                    (error == best_error &&
                     (-gate < best_neg_gate ||
                      (-gate == best_neg_gate &&
                       (nominal < best_nominal ||
                        (nominal == best_nominal && gate < best_gate)))))))))) {
                found = 1;
                best_k0 = k0;
                best_k1 = k1;
                best_error = error;
                best_neg_gate = -gate;
                best_nominal = nominal;
                best_gate = gate;
            }
        }
    }
    if (found) {
        *out_length = best_nominal;
        *out_gate = best_gate;
        return;
    }
    {
        long nominal = py_round(observed);
        if (nominal < minimum)
            nominal = minimum;
        if (nominal > available)
            nominal = available;
        if (available - nominal > 0 && available - nominal < minimum)
            nominal = available;
        *out_length = nominal;
        *out_gate = 8;
    }
}

static char pm_error_buf[512];
static int pm_error_is_value = 1;
static char rt_error_buf[512];

const char *plan_melody_error(void) { return pm_error_buf; }
int plan_melody_error_is_value(void) { return pm_error_is_value; }
const char *retime_rhythm_error(void) { return rt_error_buf; }

static void pm_fail(const char *message)
{
    snprintf(pm_error_buf, sizeof pm_error_buf, "%s", message);
    pm_error_is_value = 1;
}

static void pm_fail_ch(const char *prefix, int channel)
{
    snprintf(pm_error_buf, sizeof pm_error_buf, "%s%d", prefix, channel);
    pm_error_is_value = 1;
}

static NMelody *plan_melody_impl(const OSegSet *segs,
                                 const PatchUpdates *updates_vg,
                                 const TimingPlan *plan, int num_channels,
                                 long threshold_samples,
                                 NEvidenceVec *evidence,
                                 NStateEvidenceVec *state_evidence)
{
    NMelody *melody = (NMelody *)xmalloc(sizeof *melody);
    long minimum = plan->tempo / 75 > 1 ? plan->tempo / 75 : 1;
    double sps = plan_sps(plan);
    int channel;
    memset(melody, 0, sizeof *melody);
    if (num_channels == 6) {
        int ch;
        size_t i;
        for (ch = 6; ch <= 8; ch++)
            for (i = 0; i < segs->n[ch]; i++) {
                const OSeg *seg = &segs->rows[ch][i];
                if (seg->keyon && seg->has_vgmticks_end &&
                    seg->has_vgmticks &&
                    seg->vgmticks_end > seg->vgmticks) {
                    pm_fail("Nine-channel melodic OPLL is outside the "
                            "current target renderer");
                    nmelody_free(melody);
                    return NULL;
                }
            }
    }
    for (channel = 0; channel < num_channels && channel < 9; channel++) {
        const OSeg *rows = segs->rows[channel];
        size_t nrows = segs->n[channel], i;
        RawNote *notes = NULL;
        size_t nnotes = 0, capnotes = 0;
        RawNote *active = NULL;
        size_t *usable_idx = NULL;
        size_t nusable = 0;
        RunVec *runs_by_note = NULL;
        long *gates = NULL;
        size_t ngates = 0, capgates = 0;
        long default_gate;
        RunVec all_states;
        long default_volume = 0;
        int constant_voice = 0, constant_volume = 0;
        NTrack track;
        long cursor = 0;
        int failed = 0;
        size_t ordinal;
        /* _notes() */
        for (i = 0; i < nrows; i++) {
            const OSeg *seg = &rows[i];
            if (!seg->has_vgmticks) {
                /* Python compares None timings: a TypeError, not a
                 * ValueError, so choose_timing would not catch it. */
                snprintf(pm_error_buf, sizeof pm_error_buf,
                         "'>' not supported between instances of "
                         "'NoneType' and 'int'");
                pm_error_is_value = 0;
                failed = 1;
                break;
            }
            if (seg->key_on_edge) {
                if (active) {
                    active->has_end = 1;
                    active->end = seg->vgmticks;
                }
                if (nnotes == capnotes) {
                    capnotes = capnotes ? capnotes * 2 : 8;
                    notes = (RawNote *)xrealloc(notes,
                                                capnotes * sizeof *notes);
                }
                active = &notes[nnotes++];
                memset(active, 0, sizeof *active);
                active->start = seg->vgmticks;
            }
            if (!seg->keyon) {
                if (active) {
                    active->has_end = 1;
                    active->end = seg->vgmticks;
                    active = NULL;
                }
            } else if (active) {
                if (active->nmembers == active->capmembers) {
                    active->capmembers = active->capmembers
                                             ? active->capmembers * 2 : 8;
                    active->members = (size_t *)xrealloc(
                        active->members,
                        active->capmembers * sizeof *active->members);
                }
                active->members[active->nmembers++] = i;
            }
        }
        if (failed) {
            size_t k;
            for (k = 0; k < nnotes; k++)
                free(notes[k].members);
            free(notes);
            nmelody_free(melody);
            return NULL;
        }
        usable_idx = (size_t *)xmalloc((nnotes ? nnotes : 1) *
                                       sizeof *usable_idx);
        for (i = 0; i < nnotes; i++)
            if (notes[i].nmembers &&
                (!notes[i].has_end || notes[i].end > notes[i].start))
                usable_idx[nusable++] = i;
        if (!nusable) {
            size_t k;
            for (k = 0; k < nnotes; k++)
                free(notes[k].members);
            free(notes);
            free(usable_idx);
            continue;
        }
        runs_by_note = (RunVec *)xmalloc(nusable * sizeof *runs_by_note);
        memset(runs_by_note, 0, nusable * sizeof *runs_by_note);
        for (ordinal = 0; ordinal < nusable; ordinal++) {
            RawNote *note = &notes[usable_idx[ordinal]];
            RunVec *runs = &runs_by_note[ordinal];
            size_t m;
            for (m = 0; m < note->nmembers; m++) {
                const OSeg *seg = &rows[note->members[m]];
                RunValue value;
                if (!seg->has_vgmticks_end ||
                    seg->vgmticks_end <= seg->vgmticks)
                    continue;
                ot_target_note(seg->fnum, seg->block, &value.octave,
                               &value.note);
                value.sus = seg->sus;
                value.volume = 15 - seg->vol;
                value.start = seg->vgmticks;
                value.stop = seg->vgmticks_end;
                if (seg->inst) {
                    value.voice = seg->inst - 1;
                    value.patch_hex[0] = '\0';
                } else {
                    uint8_t patch[8];
                    size_t k;
                    long voice = -1;
                    patch_at(updates_vg, seg->vgmticks, patch);
                    for (k = 0; k < melody->npatches; k++)
                        if (memcmp(melody->patches[k].patch, patch, 8) == 0) {
                            voice = melody->patches[k].voice;
                            break;
                        }
                    if (voice < 0) {
                        voice = 16 + (long)melody->npatches;
                        melody->patches = (NPatch *)xrealloc(
                            melody->patches,
                            (melody->npatches + 1) * sizeof *melody->patches);
                        memcpy(melody->patches[melody->npatches].patch,
                               patch, 8);
                        melody->patches[melody->npatches].voice = voice;
                        melody->npatches++;
                    }
                    value.voice = voice;
                    {
                        static const char digits[] = "0123456789abcdef";
                        int b;
                        for (b = 0; b < 8; b++) {
                            value.patch_hex[2 * b] = digits[patch[b] >> 4];
                            value.patch_hex[2 * b + 1] = digits[patch[b] & 15];
                        }
                        value.patch_hex[16] = '\0';
                    }
                }
                if (runs->n && run_value_eq(&runs->v[runs->n - 1], &value) &&
                    runs->v[runs->n - 1].stop == value.start)
                    runs->v[runs->n - 1].stop = value.stop;
                else
                    runvec_push(runs, value);
            }
        }
        for (ordinal = 0; ordinal < nusable; ordinal++) {
            RawNote *note = &notes[usable_idx[ordinal]];
            RunVec *runs = &runs_by_note[ordinal];
            double observed, best_error = 0.0;
            long best_q = 0, best_neg_q = 0;
            int have_option = 0;
            static const long lengths[5] = {12, 24, 48, 96, 192};
            int li;
            long q;
            if (!note->has_end || !runs->n)
                continue;
            observed = (double)(note->end - runs->v[runs->n - 1].start) / sps;
            for (li = 0; li < 5; li++)
                for (q = 1; q <= 8; q++) {
                    double error = fabs((double)lengths[li] * (double)q /
                                        8.0 - observed);
                    if (error * sps > plan->tolerance_samples)
                        continue;
                    if (!have_option || error < best_error ||
                        (error == best_error && -q < best_neg_q)) {
                        have_option = 1;
                        best_error = error;
                        best_neg_q = -q;
                        best_q = q;
                    }
                }
            if (have_option) {
                if (ngates == capgates) {
                    capgates = capgates ? capgates * 2 : 8;
                    gates = (long *)xrealloc(gates,
                                             capgates * sizeof *gates);
                }
                gates[ngates++] = best_q;
            }
        }
        {
            int found = 0;
            default_gate = ngates ? stats_mode_long(gates, ngates, &found)
                                  : 8;
            if (!found)
                default_gate = 8;
        }
        memset(&all_states, 0, sizeof all_states);
        for (ordinal = 0; ordinal < nusable; ordinal++) {
            size_t r;
            for (r = 0; r < runs_by_note[ordinal].n; r++)
                runvec_push(&all_states, runs_by_note[ordinal].v[r]);
        }
        if (!all_states.n) {
            size_t k;
            for (k = 0; k < nusable; k++)
                free(runs_by_note[k].v);
            free(runs_by_note);
            free(gates);
            free(all_states.v);
            for (k = 0; k < nnotes; k++)
                free(notes[k].members);
            free(notes);
            free(usable_idx);
            continue;
        }
        {
            size_t k;
            int same = 1;
            for (k = 1; k < all_states.n; k++)
                if (all_states.v[k].voice != all_states.v[0].voice)
                    same = 0;
            constant_voice = same;
            {
                long *volumes = (long *)xmalloc(all_states.n *
                                                sizeof *volumes);
                int found = 0;
                for (k = 0; k < all_states.n; k++)
                    volumes[k] = all_states.v[k].volume;
                default_volume = stats_mode_long(volumes, all_states.n,
                                                 &found);
                free(volumes);
            }
            {
                RunVec closed;
                const RunVec *source = &all_states;
                memset(&closed, 0, sizeof closed);
                for (ordinal = 0; ordinal < nusable; ordinal++) {
                    if (!notes[usable_idx[ordinal]].has_end)
                        continue;
                    for (k = 0; k < runs_by_note[ordinal].n; k++)
                        runvec_push(&closed, runs_by_note[ordinal].v[k]);
                }
                if (closed.n)
                    source = &closed;
                same = 1;
                for (k = 1; k < source->n; k++)
                    if (source->v[k].volume != source->v[0].volume)
                        same = 0;
                constant_volume = same;
                free(closed.v);
            }
        }
        memset(&track, 0, sizeof track);
        track.channel = channel;
        track.default_gate = default_gate;
        track.default_volume = default_volume;
        track.constant_voice = constant_voice;
        track.constant_volume = constant_volume;
        track.voice = all_states.v[0].voice;
        for (ordinal = 0; ordinal < nusable && !failed; ordinal++) {
            RawNote *note = &notes[usable_idx[ordinal]];
            RunVec *runs = &runs_by_note[ordinal];
            long start, next_start;
            int *protected;
            size_t *retained = NULL, nretained = 0;
            long *positions = NULL;
            long *note_dropped = NULL;
            size_t note_ndropped = 0;
            NKeptRun *note_kept = NULL;
            size_t note_nkept = 0;
            NNote nnote;
            double gate_end;
            long nominal_end;
            long last_gate = 0;
            size_t r;
            if (!runs->n)
                continue;
            start = plan_onset(plan, (double)note->start);
            if (start < cursor) {
                pm_fail_ch("Normalization would overlap an attack on "
                           "channel ", channel);
                failed = 1;
            } else if (start > cursor && start - cursor < minimum) {
                pm_fail("A normalized note must have positive length");
                failed = 1;
            }
            if (failed)
                break;
            if (ordinal + 1 < nusable)
                next_start = plan_onset(
                    plan, (double)notes[usable_idx[ordinal + 1]].start);
            else {
                long rounded = py_round(plan_position(
                    plan, (double)runs->v[runs->n - 1].stop));
                next_start = start + minimum > rounded ? start + minimum
                                                       : rounded;
            }
            if (next_start <= start) {
                pm_fail_ch("Normalization would merge attacks on "
                           "channel ", channel);
                failed = 1;
                break;
            }
            protected = (int *)xmalloc(runs->n * sizeof *protected);
            memset(protected, 0, runs->n * sizeof *protected);
            protected[runs->n - 1] = 1;
            for (r = 1; r < runs->n; r++) {
                const RunValue *prev = &runs->v[r - 1];
                const RunValue *cur = &runs->v[r];
                if (prev->voice != cur->voice || prev->sus != cur->sus ||
                    strcmp(prev->patch_hex, cur->patch_hex) != 0) {
                    protected[r - 1] = 1;
                    protected[r] = 1;
                }
            }
            retained = (size_t *)xmalloc(runs->n * sizeof *retained);
            {
                size_t ndropped = 0;
                int *dropped = (int *)xmalloc(runs->n * sizeof *dropped);
                for (r = 0; r < runs->n; r++) {
                    dropped[r] = (runs->v[r].stop - runs->v[r].start <=
                                  threshold_samples) &&
                                 runs->n > 1 && !protected[r];
                    if (dropped[r])
                        ndropped++;
                }
                if (ndropped == runs->n && ndropped)
                    dropped[runs->n - 1] = 0;
                if (evidence) {
                    size_t k;
                    note_dropped = (long *)xmalloc(
                        (ndropped ? ndropped : 1) * sizeof *note_dropped);
                    note_ndropped = 0;
                    for (k = 0; k < runs->n; k++)
                        if (dropped[k])
                            note_dropped[note_ndropped++] = (long)k;
                }
                if (state_evidence) {
                    size_t k;
                    for (k = 0; k < runs->n; k++) {
                        const RunValue *rv = &runs->v[k];
                        NStateEvidence row;
                        memset(&row, 0, sizeof row);
                        row.channel = channel;
                        row.note_index = (long)ordinal;
                        row.run_index = (long)k;
                        row.start = rv->start;
                        row.stop = rv->stop;
                        row.segment_indices = join_member_indices(
                            note, rows, rv->start, rv->stop);
                        row.octave = rv->octave;
                        row.note = rv->note;
                        row.voice = rv->voice;
                        row.volume = rv->volume;
                        row.sus = rv->sus;
                        memcpy(row.patch_hex, rv->patch_hex,
                               sizeof row.patch_hex);
                        row.omitted = dropped[k];
                        row.protected_ = protected[k];
                        row.threshold = threshold_samples;
                        nstate_evidence_push(state_evidence, &row);
                    }
                }
                for (r = 0; r < runs->n; r++)
                    if (!dropped[r])
                        retained[nretained++] = r;
                free(dropped);
            }
            free(protected);
            if (!nretained) {
                free(retained);
                pm_fail("An attack contains only unrepresentable "
                        "intermediate states");
                failed = 1;
                break;
            }
            positions = (long *)xmalloc(nretained * sizeof *positions);
            positions[0] = start;
            for (r = 1; r < nretained; r++) {
                long rounded = py_round(plan_position(
                    plan, (double)runs->v[retained[r]].start));
                positions[r] = positions[r - 1] + minimum > rounded
                                   ? positions[r - 1] + minimum
                                   : rounded;
            }
            memset(&nnote, 0, sizeof nnote);
            nnote.note_index = (long)ordinal;
            nnote.source_start = note->start;
            nnote.source_end = note->has_end ? note->end : 0;
            if (note->nmembers) {
                size_t m;
                nnote.source_indices = (long *)xmalloc(
                    note->nmembers * sizeof *nnote.source_indices);
                for (m = 0; m < note->nmembers; m++)
                    nnote.source_indices[m] = (long)note->members[m];
                nnote.n_source_indices = note->nmembers;
            }
            nnote.start_step = start;
            gate_end = (double)start;
            nominal_end = start;
            for (r = 0; r < nretained && !failed; r++) {
                const RunValue *run = &runs->v[retained[r]];
                long at = positions[r];
                int has_next = r + 1 < nretained;
                long length, gate;
                NState *state;
                if (has_next && positions[r + 1] <= at) {
                    pm_fail("Distinct state intervals would collapse");
                    failed = 1;
                } else if (at >= next_start) {
                    pm_fail("Distinct state intervals would exceed "
                            "the next attack");
                    failed = 1;
                } else if (has_next) {
                    long end = positions[r + 1];
                    length = (end < next_start ? end : next_start) - at;
                    gate = 0;
                } else {
                    double observed = (double)(run->stop - run->start) /
                                      sps;
                    gate_fit(observed, next_start - at, default_gate,
                             plan, &length, &gate);
                }
                if (failed)
                    break;
                if (length < minimum || nominal_end > at) {
                    pm_fail("Distinct state intervals have no "
                            "MGSC-representable length");
                    failed = 1;
                } else if (fabs((double)at -
                              plan_position(plan, (double)run->start)) *
                             sps > plan->tolerance_samples) {
                    pm_fail("A state boundary would exceed the "
                            "correction tolerance");
                    failed = 1;
                } else if (strcmp(run->note, "r") == 0) {
                    pm_fail("Keyed zero-frequency material requires "
                            "unchanged target projection");
                    failed = 1;
                }
                if (failed)
                    break;
                gate_end = (double)at +
                           (double)length * (gate ? (double)gate / 8.0
                                                   : 1.0);
                last_gate = gate;
                nominal_end = at + length;
                nnote.states = (NState *)xrealloc(
                    nnote.states, (nnote.nstates + 1) * sizeof *nnote.states);
                state = &nnote.states[nnote.nstates++];
                memset(state, 0, sizeof *state);
                state->source_start = run->start;
                state->source_end = run->stop;
                state->start_step = at;
                state->end_step = nominal_end;
                state->gate_end_step = gate_end;
                state->gate = gate;
                state->octave = run->octave;
                state->voice = run->voice;
                state->volume = run->volume;
                state->sus = run->sus;
                state->note = run->note;
                state->patch_hex = xstrdup(run->patch_hex);
                {
                    size_t m, cnt = 0;
                    for (m = 0; m < note->nmembers; m++) {
                        const OSeg *seg = &rows[note->members[m]];
                        if (seg->has_vgmticks && seg->vgmticks < run->stop &&
                            seg->has_vgmticks_end &&
                            seg->vgmticks_end > run->start)
                            cnt++;
                    }
                    if (cnt) {
                        size_t w = 0;
                        state->source_indices = (long *)xmalloc(
                            cnt * sizeof *state->source_indices);
                        for (m = 0; m < note->nmembers; m++) {
                            const OSeg *seg = &rows[note->members[m]];
                            if (seg->has_vgmticks &&
                                seg->vgmticks < run->stop &&
                                seg->has_vgmticks_end &&
                                seg->vgmticks_end > run->start)
                                state->source_indices[w++] =
                                    (long)note->members[m];
                        }
                        state->n_source_indices = cnt;
                    }
                }
                if (evidence) {
                    NKeptRun *kr;
                    note_kept = (NKeptRun *)xrealloc(
                        note_kept, (note_nkept + 1) * sizeof *note_kept);
                    kr = &note_kept[note_nkept++];
                    memset(kr, 0, sizeof *kr);
                    kr->offset = at - start;
                    kr->gate_offset = gate_end - (double)start;
                    kr->gate_offset_is_int = gate == 0;
                    kr->octave = run->octave;
                    kr->note = run->note;
                    kr->voice = run->voice;
                    kr->volume = run->volume;
                    kr->sus = run->sus;
                    memcpy(kr->patch_hex, run->patch_hex,
                           sizeof kr->patch_hex);
                }
            }
            free(positions);
            free(retained);
            if (failed) {
                size_t s;
                for (s = 0; s < nnote.nstates; s++)
                    free(nnote.states[s].patch_hex);
                free(nnote.states);
                break;
            }
            if (!nnote.nstates) {
                free(nnote.states);
                pm_fail("A positive source attack became "
                        "unrepresentable");
                failed = 1;
                break;
            }
            nnote.end_step = nominal_end;
            nnote.gate_end_step = gate_end;
            nnote.has_source_end = note->has_end;
            if (note->has_end &&
                fabs((gate_end - plan_position(plan, (double)note->end)) *
                     sps) > plan->tolerance_samples) {
                size_t s;
                for (s = 0; s < nnote.nstates; s++)
                    free(nnote.states[s].patch_hex);
                free(nnote.states);
                pm_fail("A gate boundary would exceed the correction "
                        "tolerance");
                failed = 1;
                break;
            }
            track.notes = (NNote *)xrealloc(
                track.notes, (track.nnotes + 1) * sizeof *track.notes);
            track.notes[track.nnotes++] = nnote;
            cursor = nominal_end;
            if (evidence) {
                NEvidence row;
                memset(&row, 0, sizeof row);
                row.channel = channel;
                row.note_index = (long)ordinal;
                row.segment_indices = join_all_members(note);
                row.source_start = note->start;
                row.has_source_end = note->has_end;
                row.source_end = note->has_end ? note->end : 0;
                row.target_start_step = start;
                row.target_gate_end_step = gate_end;
                row.gate_end_is_int = last_gate == 0;
                row.target_end_step = nominal_end;
                row.onset_delta = ((double)start -
                    plan_position(plan, (double)note->start)) * sps;
                row.has_gate_delta = note->has_end;
                row.gate_delta = note->has_end
                    ? (gate_end - plan_position(plan, (double)note->end)) * sps
                    : 0;
                row.terminal_unclosed = !note->has_end;
                row.dropped = note_dropped;
                row.ndropped = note_ndropped;
                row.kept = note_kept;
                row.nkept = note_nkept;
                nevidence_push(evidence, &row);
            } else {
                free(note_dropped);
                free(note_kept);
            }
        }
        for (ordinal = 0; ordinal < nusable; ordinal++)
            free(runs_by_note[ordinal].v);
        free(runs_by_note);
        free(gates);
        free(all_states.v);
        {
            size_t k;
            for (k = 0; k < nnotes; k++)
                free(notes[k].members);
        }
        free(notes);
        free(usable_idx);
        if (failed) {
            size_t t, s;
            for (t = 0; t < track.nnotes; t++) {
                for (s = 0; s < track.notes[t].nstates; s++)
                    free(track.notes[t].states[s].patch_hex);
                free(track.notes[t].states);
            }
            free(track.notes);
            nmelody_free(melody);
            return NULL;
        }
        melody->tracks = (NTrack *)xrealloc(
            melody->tracks, (melody->ntracks + 1) * sizeof *melody->tracks);
        melody->tracks[melody->ntracks++] = track;
    }
    return melody;
}

NMelody *plan_melody(const OSegSet *segs, const PatchUpdates *updates_vg,
                     const TimingPlan *plan, int num_channels,
                     long threshold_samples)
{
    return plan_melody_impl(segs, updates_vg, plan, num_channels,
                            threshold_samples, NULL, NULL);
}

NMelody *plan_melody_ex(const OSegSet *segs, const PatchUpdates *updates_vg,
                        const TimingPlan *plan, int num_channels,
                        long threshold_samples,
                        NEvidenceVec *evidence,
                        NStateEvidenceVec *state_evidence)
{
    NMelody *melody = plan_melody_impl(segs, updates_vg, plan, num_channels,
                                       threshold_samples, evidence,
                                       state_evidence);
    if (!melody) {
        /* A Python ValueError discards the evidence with the
         * exception; mirror that. */
        if (evidence)
            nevidence_free(evidence);
        if (state_evidence)
            nstate_evidence_free(state_evidence);
    }
    return melody;
}

/* ---- length_token / control_boundary_step ---- */

char *norm_length_token(const char *note, long steps, long minimum)
{
    StrVec parts;
    StrBuf out;
    size_t i;
    if (steps < minimum)
        return NULL;
    memset(&parts, 0, sizeof parts);
    while (steps) {
        long length = steps > 192 ? 192 : steps;
        char buf[64];
        if (steps - length > 0 && steps - length < minimum)
            length -= minimum - (steps - length);
        if (length == 12)
            snprintf(buf, sizeof buf, "%s", note);
        else if (192 % length == 0 &&
                 (192 / length == 1 || 192 / length == 2 ||
                  192 / length == 4 || 192 / length == 8 ||
                  192 / length == 16 || 192 / length == 32 ||
                  192 / length == 64))
            snprintf(buf, sizeof buf, "%s%ld", note, 192 / length);
        else
            snprintf(buf, sizeof buf, "%s%%%ld", note, length);
        sv_push_copy(&parts, buf);
        steps -= length;
        if (steps && strcmp(note, "r") != 0)
            sv_push_copy(&parts, "&");
    }
    sb_init(&out);
    for (i = 0; i < parts.n; i++) {
        if (i)
            sb_putc(&out, ' ');
        sb_puts(&out, parts.v[i]);
    }
    sv_free(&parts);
    return sb_steal(&out);
}

long control_boundary_step(double tick, const TimingPlan *plan,
                           long previous, int has_sample, double sample)
{
    double value = has_sample ? sample : tick * 735.0;
    long minimum = plan->tempo / 75 > 1 ? plan->tempo / 75 : 1;
    long end = py_round(plan_position(plan, value));
    if (previous + minimum > end)
        end = previous + minimum;
    if (fabs((double)end - plan_position(plan, value)) * plan_sps(plan) >
        plan->tolerance_samples)
        return -1;
    return end;
}

/* ---- render_melody ---- */

static Key *nstate_value_key(const NState *state)
{
    Key **items = (Key **)xmalloc(6 * sizeof *items);
    items[0] = key_int(state->octave);
    items[1] = key_str(state->note);
    items[2] = key_int(state->voice);
    items[3] = key_int(state->volume);
    items[4] = key_int(state->sus);
    items[5] = key_str(state->patch_hex);
    return key_tup(items, 6);
}

static char *join_lines(StrVec *header, StrVec *lines)
{
    StrBuf out;
    size_t i;
    sb_init(&out);
    for (i = 0; i < header->n; i++) {
        sb_puts(&out, header->v[i]);
        sb_putc(&out, '\n');
    }
    for (i = 0; i < lines->n; i++) {
        sb_puts(&out, lines->v[i]);
        sb_putc(&out, '\n');
    }
    return sb_steal(&out);
}

static int render_melody_impl(const NMelody *melody,
                              const TimingPlan *plan,
                              int num_channels, char **out_melody,
                              char **out_expanded, NLoopRows *loops)
{
    long minimum = plan->tempo / 75 > 1 ? plan->tempo / 75 : 1;
    StrVec header, tracks, expanded;
    size_t t, i;
    memset(&header, 0, sizeof header);
    memset(&tracks, 0, sizeof tracks);
    memset(&expanded, 0, sizeof expanded);
    for (i = 0; i < melody->npatches; i++)
        if (melody->patches[i].voice > 255)
            goto fail;
    for (t = 0; t < melody->ntracks; t++)
        if (melody->tracks[t].channel >= num_channels &&
            melody->tracks[t].nnotes)
            goto fail;
    {
        char buf[32];
        snprintf(buf, sizeof buf, "#tempo %ld", plan->tempo);
        sv_push_copy(&header, buf);
    }
    sv_push_copy(&header, "#alloc 9=0");
    for (i = 0; i < melody->npatches; i++)
        ot_patch_header(&header, melody->patches[i].patch,
                        melody->patches[i].voice);
    for (t = 0; t < melody->ntracks; t++) {
        const NTrack *track_plan = &melody->tracks[t];
        int ch = track_plan->channel;
        long default_gate = track_plan->default_gate;
        StrBuf lead;
        StrVec commands;
        Key **unit_keys = NULL;
        size_t nunits = 0, capunits = 0;
        long cursor = 0;
        char *text;
        SourcePlan *structure;
        int failed = 0;
        sb_init(&lead);
        sb_printf(&lead, "l16 q%ld", default_gate);
        if (track_plan->constant_voice)
            sb_printf(&lead, " @%ld", track_plan->voice);
        sb_printf(&lead, " v%ld", track_plan->default_volume);
        memset(&commands, 0, sizeof commands);
        for (i = 0; i < track_plan->nnotes && !failed; i++) {
            const NNote *note = &track_plan->notes[i];
            long start = note->start_step;
            size_t s;
            if (start > cursor) {
                char *rest = norm_length_token("r", start - cursor,
                                               minimum);
                Key **items, **inner;
                if (!rest) {
                    failed = 1;
                    break;
                }
                sv_push(&commands, rest);
                if (nunits == capunits) {
                    capunits = capunits ? capunits * 2 : 8;
                    unit_keys = (Key **)xrealloc(
                        unit_keys, capunits * sizeof *unit_keys);
                }
                items = (Key **)xmalloc(2 * sizeof *items);
                inner = (Key **)xmalloc(2 * sizeof *inner);
                inner[0] = key_int(start - cursor);
                inner[1] = key_str(rest);
                items[0] = key_str("rest");
                items[1] = key_tup(inner, 2);
                unit_keys[nunits++] = key_tup(items, 2);
            }
            {
                StrVec body;
                Key **kept = NULL;
                size_t nkept = 0, capkept = 0;
                long current_gate = default_gate;
                int has_current_volume = track_plan->constant_volume &&
                                         note->has_source_end;
                long current_volume = track_plan->default_volume;
                long previous_voice = 0;
                memset(&body, 0, sizeof body);
                for (s = 0; s < note->nstates; s++) {
                    const NState *item = &note->states[s];
                    char buf[32];
                    char *token;
                    if (nkept)
                        sv_push_copy(&body, "&");
                    if (!track_plan->constant_voice &&
                        (!nkept || previous_voice != item->voice)) {
                        snprintf(buf, sizeof buf, "@%ld", item->voice);
                        sv_push_copy(&body, buf);
                    }
                    if (!has_current_volume ||
                        current_volume != item->volume) {
                        snprintf(buf, sizeof buf, "v%ld", item->volume);
                        sv_push_copy(&body, buf);
                        current_volume = item->volume;
                        has_current_volume = 1;
                    }
                    snprintf(buf, sizeof buf, "o%ld", item->octave);
                    sv_push_copy(&body, buf);
                    if (current_gate != item->gate) {
                        snprintf(buf, sizeof buf, "q%ld", item->gate);
                        sv_push_copy(&body, buf);
                        current_gate = item->gate;
                    }
                    token = norm_length_token(
                        item->note, item->end_step - item->start_step,
                        minimum);
                    if (!token) {
                        failed = 1;
                        break;
                    }
                    sv_push(&body, token);
                    previous_voice = item->voice;
                    if (nkept == capkept) {
                        capkept = capkept ? capkept * 2 : 8;
                        kept = (Key **)xrealloc(kept,
                                                capkept * sizeof *kept);
                    }
                    {
                        Key **entry = (Key **)xmalloc(3 * sizeof *entry);
                        entry[0] = key_int(item->start_step - start);
                        entry[1] = key_dbl(item->gate_end_step -
                                           (double)start);
                        entry[2] = nstate_value_key(item);
                        kept[nkept++] = key_tup(entry, 3);
                    }
                }
                if (failed) {
                    size_t k;
                    for (k = 0; k < nkept; k++)
                        key_free(kept[k]);
                    free(kept);
                    sv_free(&body);
                    break;
                }
                if (current_gate != default_gate) {
                    char buf[32];
                    snprintf(buf, sizeof buf, "q%ld", default_gate);
                    sv_push_copy(&body, buf);
                }
                {
                    StrBuf joined;
                    size_t b;
                    sb_init(&joined);
                    for (b = 0; b < body.n; b++) {
                        if (b)
                            sb_putc(&joined, ' ');
                        sb_puts(&joined, body.v[b]);
                    }
                    sv_push(&commands, sb_steal(&joined));
                }
                sv_free(&body);
                if (nunits == capunits) {
                    capunits = capunits ? capunits * 2 : 8;
                    unit_keys = (Key **)xrealloc(
                        unit_keys, capunits * sizeof *unit_keys);
                }
                {
                    Key **items = (Key **)xmalloc(2 * sizeof *items);
                    Key **inner = (Key **)xmalloc(2 * sizeof *inner);
                    inner[0] = key_int(note->end_step - start);
                    inner[1] = key_tup(kept, nkept);
                    items[0] = key_str("note");
                    items[1] = key_tup(inner, 2);
                    unit_keys[nunits++] = key_tup(items, 2);
                }
            }
            cursor = note->end_step;
        }
        if (failed) {
            size_t k;
            for (k = 0; k < nunits; k++)
                key_free(unit_keys[k]);
            free(unit_keys);
            sv_free(&commands);
            sb_free(&lead);
            goto fail;
        }
        structure = source_plan_build(unit_keys, nunits);
        {
            size_t k;
            for (k = 0; k < nunits; k++)
                key_free(unit_keys[k]);
        }
        free(unit_keys);
        {
            PlanReport scratch;
            memset(&scratch, 0, sizeof scratch);
            text = source_plan_render_r(structure, commands.v,
                                        commands.n,
                                        loops ? &scratch : NULL);
            if (loops && text) {
                size_t r;
                for (r = 0; r < scratch.n; r++) {
                    if (loops->n == loops->cap) {
                        loops->cap = loops->cap ? loops->cap * 2 : 16;
                        loops->v = (NLoopRow *)xrealloc(
                            loops->v, loops->cap * sizeof *loops->v);
                    }
                    loops->v[loops->n].row = scratch.v[r];
                    loops->v[loops->n].ch = ch;
                    loops->n++;
                }
            }
            free(scratch.v);
        }
        source_plan_free(structure);
        if (!text) {
            sv_free(&commands);
            sb_free(&lead);
            goto fail;
        }
        {
            StrBuf line;
            sb_init(&line);
            sb_putc(&line, "9abcdefgh"[ch]);
            sb_putc(&line, ' ');
            sb_puts(&line, lead.buf ? lead.buf : "");
            sb_putc(&line, ' ');
            sb_puts(&line, text);
            sv_push(&tracks, sb_steal(&line));
            free(text);
        }
        {
            StrBuf line;
            size_t b;
            sb_init(&line);
            sb_putc(&line, "9abcdefgh"[ch]);
            sb_putc(&line, ' ');
            sb_puts(&line, lead.buf ? lead.buf : "");
            sb_putc(&line, ' ');
            for (b = 0; b < commands.n; b++) {
                if (b)
                    sb_putc(&line, ' ');
                sb_puts(&line, commands.v[b]);
            }
            sv_push(&expanded, sb_steal(&line));
        }
        sv_free(&commands);
        sb_free(&lead);
    }
    *out_melody = join_lines(&header, &tracks);
    *out_expanded = join_lines(&header, &expanded);
    sv_free(&header);
    sv_free(&tracks);
    sv_free(&expanded);
    return 0;
fail:
    sv_free(&header);
    sv_free(&tracks);
    sv_free(&expanded);
    return -1;
}

int render_melody(const NMelody *melody, const TimingPlan *plan,
                  int num_channels, char **out_melody, char **out_expanded)
{
    return render_melody_impl(melody, plan, num_channels, out_melody,
                              out_expanded, NULL);
}

int render_melody_r(const NMelody *melody, const TimingPlan *plan,
                    int num_channels, char **out_melody,
                    char **out_expanded, NLoopRows *loops)
{
    return render_melody_impl(melody, plan, num_channels, out_melody,
                              out_expanded, loops);
}

void nloop_rows_free(NLoopRows *rows)
{
    free(rows->v);
    rows->v = NULL;
    rows->n = rows->cap = 0;
}

/* ---- shared MML token helpers ---- */

/* _NOTE fullmatch on a lowercased token:
 * [a-gr][+#-]?(%\d+|\d+)?(\.*) — fills the length/dots spans. */
static int note_match_lower(const char *token, const char **length,
                            size_t *length_len, const char **dots)
{
    size_t i = 0, len = strlen(token);
    *length = NULL;
    *length_len = 0;
    if (!len)
        return 0;
    if (!((token[0] >= 'a' && token[0] <= 'g') || token[0] == 'r'))
        return 0;
    i = 1;
    if (i < len && (token[i] == '+' || token[i] == '#' || token[i] == '-'))
        i++;
    {
        size_t start = i;
        int percent = 0;
        size_t d0;
        if (i < len && token[i] == '%') {
            percent = 1;
            i++;
        }
        d0 = i;
        while (i < len && token[i] >= '0' && token[i] <= '9')
            i++;
        if (i > d0) {
            *length = token + start;
            *length_len = i - start;
        } else if (percent) {
            return 0;
        }
    }
    *dots = token + i;
    while (i < len) {
        if (token[i] != '.')
            return 0;
        i++;
    }
    return 1;
}

/* Setter token: ^(prefixes)(\d+)$ where prefixes is a char set
 * string like "@ovql". */
static int setter_match(const char *token, const char *prefixes,
                        char *key, long *value)
{
    size_t i, len = strlen(token);
    if (len < 2 || !strchr(prefixes, token[0]))
        return 0;
    for (i = 1; i < len; i++)
        if (token[i] < '0' || token[i] > '9')
            return 0;
    *key = token[0];
    *value = strtol(token + 1, NULL, 10);
    return 1;
}

/* ---- compact_melody ---- */

typedef struct {
    long value[256];
    int has[256];
} SetterState;

static void free_node_values(PNode *nodes, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++) {
        free(nodes[i].text);
        if (nodes[i].children) {
            free_node_values(nodes[i].children, nodes[i].nchildren);
            free(nodes[i].children);
        }
    }
}

static void final_state(const PNode *nodes, size_t n, SetterState *state)
{
    size_t i;
    for (i = 0; i < n; i++) {
        if (nodes[i].is_loop) {
            final_state(nodes[i].children, nodes[i].nchildren, state);
        } else {
            char key;
            long value;
            if (setter_match(nodes[i].text, "@ovql", &key, &value)) {
                state->value[(unsigned char)key] = value;
                state->has[(unsigned char)key] = 1;
            }
        }
    }
}

typedef struct {
    PNode *v;
    size_t n, cap;
} NodeVec;

static void nodevec_push(NodeVec *nv, PNode node)
{
    if (nv->n == nv->cap) {
        nv->cap = nv->cap ? nv->cap * 2 : 8;
        nv->v = (PNode *)xrealloc(nv->v, nv->cap * sizeof *nv->v);
    }
    nv->v[nv->n++] = node;
}

static PNode *compact_visit(const PNode *nodes, size_t n,
                            SetterState *state, size_t *out_n)
{
    NodeVec out;
    size_t i;
    memset(&out, 0, sizeof out);
    for (i = 0; i < n; i++) {
        if (nodes[i].is_loop) {
            SetterState final = *state, entry, inner_state;
            PNode loop;
            PNode *sub;
            size_t sub_n;
            int k;
            final_state(nodes[i].children, nodes[i].nchildren, &final);
            if (nodes[i].count == 1) {
                entry = *state;
            } else {
                memset(&entry, 0, sizeof entry);
                for (k = 0; k < 256; k++)
                    if (state->has[k] && final.has[k] &&
                        final.value[k] == state->value[k]) {
                        entry.has[k] = 1;
                        entry.value[k] = state->value[k];
                    }
            }
            inner_state = entry;
            sub = compact_visit(nodes[i].children, nodes[i].nchildren,
                                &inner_state, &sub_n);
            memset(&loop, 0, sizeof loop);
            loop.is_loop = 1;
            loop.children = sub;
            loop.nchildren = sub_n;
            loop.capchildren = sub_n;
            loop.count = nodes[i].count;
            nodevec_push(&out, loop);
            *state = final;
        } else {
            char key;
            long value;
            if (setter_match(nodes[i].text, "@ovql", &key, &value)) {
                unsigned char u = (unsigned char)key;
                if (state->has[u] && state->value[u] == value)
                    continue;
                state->has[u] = 1;
                state->value[u] = value;
            }
            {
                PNode copy;
                memset(&copy, 0, sizeof copy);
                copy.text = xstrdup(nodes[i].text);
                nodevec_push(&out, copy);
            }
        }
    }
    *out_n = out.n;
    return out.v;
}

char *compact_melody(const char *text)
{
    AnalyzedMml analyzed;
    /* channel bodies in first-appearance order */
    char order[32];
    StrBuf bodies[32];
    size_t nbodies = 0;
    const char *line;
    StrVec result_lines;
    StrBuf out;
    size_t i;
    if (analyze_mml(text, 0, &analyzed) != 0)
        return NULL;
    memset(bodies, 0, sizeof bodies);
    line = text;
    while (*line) {
        const char *eol = strchr(line, '\n');
        size_t len = eol ? (size_t)(eol - line) : strlen(line);
        if (len >= 2 &&
            ((line[0] >= '9' && line[0] <= '9') ||
             (line[0] >= 'a' && line[0] <= 'h')) &&
            (line[1] == ' ' || line[1] == '\t')) {
            char ch = line[0];
            size_t k;
            const char *body = line + 1;
            size_t body_len = len - 1;
            while (body_len && (*body == ' ' || *body == '\t')) {
                body++;
                body_len--;
            }
            for (k = 0; k < nbodies; k++)
                if (order[k] == ch)
                    break;
            if (k == nbodies && nbodies < 32) {
                order[nbodies] = ch;
                sb_init(&bodies[nbodies]);
                nbodies++;
            }
            if (k < nbodies) {
                if (bodies[k].len)
                    sb_putc(&bodies[k], ' ');
                sb_putn(&bodies[k], body, body_len);
            }
        }
        if (!eol)
            break;
        line = eol + 1;
    }
    memset(&result_lines, 0, sizeof result_lines);
    for (i = 0; i < nbodies; i++) {
        PNode *root = mparse(bodies[i].buf ? bodies[i].buf : "", 0, 0);
        SetterState state;
        PNode *optimized;
        size_t nopt = 0, b;
        StrBuf line_out;
        if (!root) {
            size_t k;
            for (k = 0; k < nbodies; k++)
                sb_free(&bodies[k]);
            sv_free(&result_lines);
            analyzed_free(&analyzed);
            return NULL;
        }
        memset(&state, 0, sizeof state);
        state.has['q'] = 1;
        state.value['q'] = 8;
        optimized = compact_visit(root->children, root->nchildren, &state,
                                  &nopt);
        sb_init(&line_out);
        sb_putc(&line_out, order[i]);
        sb_putc(&line_out, ' ');
        for (b = 0; b < nopt; b++) {
            char *t = pnode_text(&optimized[b]);
            if (b)
                sb_putc(&line_out, ' ');
            sb_puts(&line_out, t);
            free(t);
        }
        sv_push(&result_lines, sb_steal(&line_out));
        free_node_values(optimized, nopt);
        free(optimized);
        pnode_free(root);
    }
    for (i = 0; i < nbodies; i++)
        sb_free(&bodies[i]);
    sb_init(&out);
    for (i = 0; i < analyzed.header.n; i++) {
        sb_puts(&out, analyzed.header.v[i]);
        sb_putc(&out, '\n');
    }
    for (i = 0; i < result_lines.n; i++) {
        sb_puts(&out, result_lines.v[i]);
        sb_putc(&out, '\n');
    }
    sv_free(&result_lines);
    analyzed_free(&analyzed);
    return sb_steal(&out);
}

/* ---- timeline comparisons ---- */

typedef struct {
    char *token;
    long start, end;
    long state[4];              /* '@', 'o', 'q', 'v' */
    int tied;
} MelEvent;

typedef struct {
    MelEvent *v;
    size_t n, cap;
} MelEventVec;

static void mel_events_push(MelEventVec *mv, MelEvent ev)
{
    if (mv->n == mv->cap) {
        mv->cap = mv->cap ? mv->cap * 2 : 16;
        mv->v = (MelEvent *)xrealloc(mv->v, mv->cap * sizeof *mv->v);
    }
    mv->v[mv->n++] = ev;
}

/* Build the melodic timeline of one text; returns per-track event
 * lists parallel to analyzed.tracks. */
static int build_melodic_timeline(const char *text, AnalyzedMml *analyzed,
                                  MelEventVec **out_tracks)
{
    size_t t;
    if (analyze_mml(text, 0, analyzed) != 0)
        return -1;
    *out_tracks = (MelEventVec *)xmalloc(
        (analyzed->ntracks ? analyzed->ntracks : 1) * sizeof **out_tracks);
    memset(*out_tracks, 0,
           (analyzed->ntracks ? analyzed->ntracks : 1) *
               sizeof **out_tracks);
    for (t = 0; t < analyzed->ntracks; t++) {
        AnalyzedTrack *track = &analyzed->tracks[t];
        TNode **leaves = NULL;
        size_t nleaves, i;
        long state[256];
        int tied = 0;
        memset(state, 0, sizeof state);
        state['@'] = 0;
        state['o'] = 4;
        state['v'] = 8;
        state['q'] = 8;
        nleaves = tnode_leaves(track->nodes, track->nnodes, &leaves);
        for (i = 0; i < nleaves; i++) {
            const char *token = leaves[i]->text;
            char key;
            long value;
            if (setter_match(token, "@ovq", &key, &value)) {
                state[(unsigned char)key] = value;
            } else if (strcmp(token, "&") == 0) {
                tied = 1;
            } else {
                /* _NOTE.fullmatch is case-insensitive */
                size_t l = strlen(token), k;
                char *lower = (char *)xmalloc(l + 1);
                const char *length, *dots;
                size_t length_len;
                int matched;
                for (k = 0; k <= l; k++)
                    lower[k] = (char)tolower((unsigned char)token[k]);
                matched = note_match_lower(lower, &length, &length_len,
                                           &dots);
                free(lower);
                if (matched) {
                    MelEvent ev;
                    memset(&ev, 0, sizeof ev);
                    ev.token = xstrdup(token);
                    ev.start = leaves[i]->start;
                    ev.end = leaves[i]->end;
                    ev.state[0] = state['@'];
                    ev.state[1] = state['o'];
                    ev.state[2] = state['q'];
                    ev.state[3] = state['v'];
                    ev.tied = tied;
                    mel_events_push(&(*out_tracks)[t], ev);
                    tied = 0;
                }
            }
        }
        free(leaves);
    }
    return 0;
}

static void free_melodic_tracks(MelEventVec *tracks, size_t n)
{
    size_t t, i;
    for (t = 0; t < n; t++) {
        for (i = 0; i < tracks[t].n; i++)
            free(tracks[t].v[i].token);
        free(tracks[t].v);
    }
    free(tracks);
}

int melodic_timeline_equal(const char *a, const char *b)
{
    AnalyzedMml aa, ab;
    MelEventVec *ta = NULL, *tb = NULL;
    int equal = 0;
    size_t t;
    if (build_melodic_timeline(a, &aa, &ta) != 0)
        return 0;
    if (build_melodic_timeline(b, &ab, &tb) != 0) {
        free_melodic_tracks(ta, aa.ntracks);
        analyzed_free(&aa);
        return 0;
    }
    if (aa.ntracks == ab.ntracks) {
        equal = 1;
        for (t = 0; t < aa.ntracks && equal; t++) {
            /* match tracks by channel */
            size_t u, i;
            MelEventVec *other = NULL;
            for (u = 0; u < ab.ntracks; u++)
                if (ab.tracks[u].channel == aa.tracks[t].channel)
                    other = &tb[u];
            if (!other || other->n != ta[t].n) {
                equal = 0;
                break;
            }
            for (i = 0; i < ta[t].n; i++) {
                MelEvent *x = &ta[t].v[i], *y = &other->v[i];
                if (strcmp(x->token, y->token) != 0 ||
                    x->start != y->start || x->end != y->end ||
                    memcmp(x->state, y->state, sizeof x->state) != 0 ||
                    x->tied != y->tied) {
                    equal = 0;
                    break;
                }
            }
        }
    }
    free_melodic_tracks(ta, aa.ntracks);
    free_melodic_tracks(tb, ab.ntracks);
    analyzed_free(&aa);
    analyzed_free(&ab);
    return equal;
}

int text_timeline_equal(const char *a, const char *b)
{
    AnalyzedMml aa, ab;
    int equal = 0;
    size_t t;
    if (analyze_mml(a, 0, &aa) != 0)
        return 0;
    if (analyze_mml(b, 0, &ab) != 0) {
        analyzed_free(&aa);
        return 0;
    }
    if (aa.ntracks == ab.ntracks) {
        equal = 1;
        for (t = 0; t < aa.ntracks && equal; t++) {
            size_t u, i;
            AnalyzedTrack *other = NULL;
            TNode **la = NULL, **lb = NULL;
            size_t na, nb;
            for (u = 0; u < ab.ntracks; u++)
                if (ab.tracks[u].channel == aa.tracks[t].channel)
                    other = &ab.tracks[u];
            if (!other) {
                equal = 0;
                break;
            }
            na = tnode_leaves(aa.tracks[t].nodes, aa.tracks[t].nnodes, &la);
            nb = tnode_leaves(other->nodes, other->nnodes, &lb);
            if (na != nb) {
                equal = 0;
            } else {
                for (i = 0; i < na; i++)
                    if (strcmp(la[i]->text, lb[i]->text) != 0 ||
                        la[i]->start != lb[i]->start ||
                        la[i]->end != lb[i]->end) {
                        equal = 0;
                        break;
                    }
            }
            free(la);
            free(lb);
        }
    }
    analyzed_free(&aa);
    analyzed_free(&ab);
    return equal;
}

/* ---- retime_controls ---- */

char *retime_controls(const char *text, const TimingPlan *plan,
                      const ChipSegSet *segs)
{
    AnalyzedMml analyzed;
    long minimum = plan->tempo / 75 > 1 ? plan->tempo / 75 : 1;
    StrVec lines;
    StrBuf out;
    size_t t, i;
    if (analyze_mml(text, 0, &analyzed) != 0)
        return NULL;
    memset(&lines, 0, sizeof lines);
    for (t = 0; t < analyzed.ntracks; t++) {
        AnalyzedTrack *track = &analyzed.tracks[t];
        char tc = track->channel;
        int ch_num;
        const ChipSegVec *rows = NULL;
        TNode **leaves = NULL;
        size_t nleaves, k;
        StrVec tokens;
        long previous = 0;
        int failed = 0;
        if (tc >= '1' && tc <= '3')
            ch_num = tc - '1';
        else if (tc >= '0' && tc <= '9')
            ch_num = tc - '4';
        else {
            analyzed_free(&analyzed);
            sv_free(&lines);
            return NULL;
        }
        for (i = 0; i < (size_t)segs->nch; i++)
            if (segs->chs[i] == ch_num)
                rows = &segs->per[i];
        memset(&tokens, 0, sizeof tokens);
        sv_push_copy(&tokens, "l16");
        nleaves = tnode_leaves(track->nodes, track->nnodes, &leaves);
        for (k = 0; k < nleaves && !failed; k++) {
            const char *token = leaves[k]->text;
            size_t l = strlen(token), j;
            char *lower = (char *)xmalloc(l + 1);
            const char *length, *dots;
            size_t length_len;
            int matched;
            for (j = 0; j <= l; j++)
                lower[j] = (char)tolower((unsigned char)token[j]);
            if (lower[0] == 'l') {
                free(lower);
                continue;
            }
            matched = note_match_lower(lower, &length, &length_len, &dots);
            if (matched) {
                size_t prefix_len = l - (length ? length_len : 0) -
                                    strlen(dots);
                char *pitch = xstrndup(token, prefix_len);
                double sample;
                long end;
                if (leaves[k]->end % 3 == 0 && rows) {
                    long tick = leaves[k]->end / 3;
                    size_t r;
                    int found = 0;
                    long long vg = 0;
                    for (r = 0; r < rows->n; r++)
                        if (rows->v[r].ticks == tick &&
                            rows->v[r].has_vgmticks) {
                            vg = rows->v[r].vgmticks;
                            found = 1;
                        }
                    sample = found ? (double)vg
                                   : (double)leaves[k]->end / 3.0 * 735.0;
                } else {
                    sample = (double)leaves[k]->end / 3.0 * 735.0;
                }
                end = control_boundary_step((double)leaves[k]->end / 3.0,
                                            plan, previous, 1, sample);
                if (end < 0) {
                    failed = 1;
                } else {
                    char *token_out = norm_length_token(
                        pitch, end - previous, minimum);
                    if (!token_out)
                        failed = 1;
                    else
                        sv_push(&tokens, token_out);
                    previous = end;
                }
                free(pitch);
            } else {
                sv_push_copy(&tokens, token);
            }
            free(lower);
        }
        free(leaves);
        if (failed) {
            sv_free(&tokens);
            sv_free(&lines);
            analyzed_free(&analyzed);
            return NULL;
        }
        {
            StrBuf line;
            sb_init(&line);
            sb_putc(&line, tc);
            for (k = 0; k < tokens.n; k++) {
                sb_putc(&line, ' ');
                sb_puts(&line, tokens.v[k]);
            }
            sv_push(&lines, sb_steal(&line));
        }
        sv_free(&tokens);
    }
    sb_init(&out);
    for (i = 0; i < analyzed.header.n; i++) {
        if (strncmp(analyzed.header.v[i], "#tempo", 6) == 0)
            sb_printf(&out, "#tempo %ld\n", plan->tempo);
        else {
            sb_puts(&out, analyzed.header.v[i]);
            sb_putc(&out, '\n');
        }
    }
    for (i = 0; i < lines.n; i++) {
        sb_puts(&out, lines.v[i]);
        sb_putc(&out, '\n');
    }
    sv_free(&lines);
    analyzed_free(&analyzed);
    return sb_steal(&out);
}

/* ---- retime_rhythm ---- */

void retime_proxies_free(OSegSet *proxies)
{
    oseg_free(proxies);
}

int retime_rhythm(const OSegSet *segs, const TimingPlan *plan,
                  OSegSet *proxies, double *maximum)
{
    double sps = plan_sps(plan);
    double max_shift = 0.0;
    int ch;
    size_t i, g, h;
    RGroup *groups = NULL;
    size_t ngroups = 0;
    memset(proxies, 0, sizeof *proxies);
    for (ch = 0; ch < OSEG_MAX_CH; ch++) {
        proxies->rows[ch] = (OSeg *)xmalloc(
            (segs->n[ch] ? segs->n[ch] : 1) * sizeof(OSeg));
        memcpy(proxies->rows[ch], segs->rows[ch],
               segs->n[ch] * sizeof(OSeg));
        proxies->n[ch] = segs->n[ch];
    }
    for (ch = 9; ch <= 13; ch++) {
        for (i = 0; i < proxies->n[ch]; i++) {
            OSeg *proxy = &proxies->rows[ch][i];
            const OSeg *original = &segs->rows[ch][i];
            long tick_start, tick_end;
            double shift;
            if (!original->has_vgmticks || !original->has_vgmticks_end)
                goto fail;
            snprintf(rt_error_buf, sizeof rt_error_buf,
                     "A rhythm boundary would exceed the correction "
                     "tolerance");
            tick_start = plan_onset(plan, (double)original->vgmticks);
            tick_end = py_round(plan_position(
                plan, (double)original->vgmticks_end));
            if (tick_end < tick_start)
                tick_end = tick_start;
            proxy->tick_start = tick_start;
            proxy->ticks = tick_start;
            proxy->tick_end = tick_end;
            shift = fabs((double)tick_start -
                         plan_position(plan, (double)original->vgmticks)) *
                    sps;
            if (shift > max_shift)
                max_shift = shift;
            if (shift > plan->tolerance_samples)
                goto fail;
            shift = fabs((double)tick_end -
                         plan_position(plan,
                                       (double)original->vgmticks_end)) *
                    sps;
            if (shift > max_shift)
                max_shift = shift;
            if (shift > plan->tolerance_samples)
                goto fail;
        }
    }
    groups = rhythm_group_segments(proxies, &ngroups);
    for (g = 0; g < ngroups; g++) {
        for (h = 0; h < groups[g].nhits; h++) {
            size_t k;
            for (k = 0; k < h; k++)
                if (groups[g].hits[k].instrument ==
                        groups[g].hits[h].instrument &&
                    groups[g].hits[k].source_time !=
                        groups[g].hits[h].source_time) {
                    snprintf(rt_error_buf, sizeof rt_error_buf,
                             "Normalization would merge distinct "
                             "rhythm attacks");
                    rhythm_groups_free(groups, ngroups);
                    goto fail;
                }
        }
    }
    rhythm_groups_free(groups, ngroups);
    *maximum = max_shift;
    return 0;
fail:
    retime_proxies_free(proxies);
    return -1;
}

/* ---- choose_timing ---- */

TimingMapper choose_timing(const OSegSet *segs,
                           const PatchUpdates *updates_vg,
                           long bound_samples, long threshold_samples)
{
    TimingMapper mapper;
    OSegSet proxies;
    double maximum = 0.0;
    memset(&mapper, 0, sizeof mapper);
    mapper.plan = infer_timing(segs, bound_samples);
    if (!mapper.plan)
        return mapper;
    mapper.melody = plan_melody(segs, updates_vg, mapper.plan, 9,
                                threshold_samples);
    if (!mapper.melody) {
        free(mapper.plan);
        mapper.plan = NULL;
        return mapper;
    }
    if (retime_rhythm(segs, mapper.plan, &proxies, &maximum) != 0) {
        nmelody_free(mapper.melody);
        mapper.melody = NULL;
        free(mapper.plan);
        mapper.plan = NULL;
        return mapper;
    }
    retime_proxies_free(&proxies);
    mapper.applied = 1;
    return mapper;
}

void timing_mapper_free(TimingMapper *mapper)
{
    free(mapper->plan);
    nmelody_free(mapper->melody);
    memset(mapper, 0, sizeof *mapper);
}
