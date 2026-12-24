/*
 * variant_fm.c - Ports of py/musical_fm_target.project_fm and
 * py/opll_fm_target.project_opll_fm.
 */
#define _GNU_SOURCE 1
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "variant_internal.h"
#include "variant_tables.h"

static int chip_is_fm(const char *chip) {
    return strcmp(chip, "opm") == 0 || strcmp(chip, "opna") == 0 ||
           strcmp(chip, "opn2") == 0 || strcmp(chip, "opn") == 0;
}

static Builder *fm_control_ctx;

int fm_control_cmp(const void *a, const void *b) {
    int ia = *(const int *)a, ib = *(const int *)b;
    const Control *ca = &fm_control_ctx->controls[ia];
    const Control *cb = &fm_control_ctx->controls[ib];
    if (ca->sample != cb->sample) return ca->sample < cb->sample ? -1 : 1;
    if (ca->order != cb->order) return ca->order < cb->order ? -1 : 1;
    return ia < ib ? -1 : ia > ib;
}

int cmp_ll(const void *a, const void *b) {
    int64_t ia = *(const int64_t *)a, ib = *(const int64_t *)b;
    return ia < ib ? -1 : ia > ib;
}

static long fm_op_get(const JDValue *op, const char *name,
                      const char *alt, long dflt) {
    if (!op) return dflt;
    const JDValue *v = jd_get(op, name);
    if (!v && alt) v = jd_get(op, alt);
    if (!v || v->type == JD_NULL) return dflt;
    return (long)jd_int(v, dflt);
}

int *alloc_values(const Alloc *a, size_t *n_out) {
    int *out = malloc((a->n ? a->n : 1) * sizeof *out);
    size_t n = 0;
    for (size_t i = 0; i < a->n; i++) {
        int seen = 0;
        for (size_t j = 0; j < n; j++) if (out[j] == a->v[i].target) seen = 1;
        if (!seen) out[n++] = a->v[i].target;
    }
    *n_out = n;
    return out;
}

/* Sorted unique lanes of a unit set: (device, channel) ordered by
   (device_id string, channel), as Python's sorted() on tuples. */
typedef struct { int device; long channel; } Lane;

static int lane_cmp(const void *a, const void *b, void *ctx) {
    Builder *bd = ctx;
    const Lane *la = a, *lb = b;
    int c = strcmp(bd->devices[la->device].device_id,
                   bd->devices[lb->device].device_id);
    if (c) return c;
    return la->channel < lb->channel ? -1 : la->channel > lb->channel;
}

/* ------------------------------------------------------------------ */
/* project_fm                                                          */
/* ------------------------------------------------------------------ */

typedef struct {
    Perf *p;
    const char *target_chip;
    VRows *rows;
} FmCtx;

static void fm_emit(FmCtx *ctx, int unit, int control, int64_t sample,
                    double order, int reg, long value, int port) {
    int opcode;
    if (strcmp(ctx->target_chip, "opm") == 0) opcode = 0x54;
    else if (strcmp(ctx->target_chip, "opna") == 0) opcode = 0x56 + port;
    else opcode = 0x52 + port;
    int device = unit >= 0 ? ctx->p->b->units[unit].device
                           : ctx->p->b->controls[control].device;
    rows_push3(ctx->rows, sample, order, opcode, reg, (int)(value & 255),
               device);
}

static void fm_key(FmCtx *ctx, int unit, int64_t sample, double order,
                   long mask) {
    Builder *b = ctx->p->b;
    const Unit *u = &b->units[unit];
    /* allocation is recomputed by the caller into ctx via a global */
    extern int fm_key_channel;
    int channel = fm_key_channel;
    long value;
    int reg;
    if (strcmp(ctx->target_chip, "opm") == 0) {
        value = (mask << 3) | channel;
        reg = 8;
    } else {
        value = (mask << 4) | (channel % 3) | ((channel / 3) << 2);
        reg = 0x28;
    }
    (void)u;
    fm_emit(ctx, unit, -1, sample, order, reg, value, 0);
}

int fm_key_channel;

static long control_key_mask(Perf *p, int control) {
    const JDValue *v = jd_get(perf_control_params(p, control), "key_mask");
    return v ? (long)jd_int(v, 0) : 0;
    /* Python: dict(parameters).get('key_mask', 0); a present-but-None
       value would break the int uses - the decoders always store an
       int, so jd_int's fallback only covers absence. */
}

int project_fm(Perf *p, const char *target_chip, double target_clock,
               int force, VRows *rows, Losses *losses, Alloc *alloc) {
    Builder *b = p->b;
    int target_opm = strcmp(target_chip, "opm") == 0;
    if (!chip_is_fm(target_chip) || target_clock <= 0) {
        snprintf(p->err, sizeof p->err,
                 "FM projection requires an OPM/OPNA/OPN2 target and positive clock");
        return 1;
    }
    int capacity = target_opm ? 8 : 6;

    /* Units: section fm on an FM chip. */
    int *units = NULL;
    size_t n_units = 0, cap_units = 0;
    for (size_t i = 0; i < b->n_units; i++) {
        const Unit *u = &b->units[i];
        if (strcmp(unit_section(u), "fm") == 0 &&
            chip_is_fm(b->devices[u->device].chip)) {
            if (n_units == cap_units) {
                cap_units = cap_units ? cap_units * 2 : 32;
                units = realloc(units, cap_units * sizeof *units);
            }
            units[n_units++] = (int)i;
        }
    }
    /* Lanes, sorted by (device_id, channel). */
    Lane *lanes = NULL;
    size_t n_lanes = 0, cap_lanes = 0;
    for (size_t i = 0; i < n_units; i++) {
        const Unit *u = &b->units[units[i]];
        int seen = 0;
        for (size_t j = 0; j < n_lanes; j++)
            if (lanes[j].device == u->device && lanes[j].channel == u->channel)
                seen = 1;
        if (!seen) {
            if (n_lanes == cap_lanes) {
                cap_lanes = cap_lanes ? cap_lanes * 2 : 16;
                lanes = realloc(lanes, cap_lanes * sizeof *lanes);
            }
            lanes[n_lanes].device = u->device;
            lanes[n_lanes].channel = u->channel;
            n_lanes++;
        }
    }
    qsort_r(lanes, n_lanes, sizeof *lanes, lane_cmp, b);
    for (size_t i = 0; i < n_lanes; i++) {
        int used[8] = {0};
        for (size_t j = 0; j < alloc->n; j++) used[alloc->v[j].target] = 1;
        int chosen = -1;
        if (lanes[i].channel >= 0 && lanes[i].channel < capacity &&
            !used[lanes[i].channel])
            chosen = (int)lanes[i].channel;
        else
            for (int ch = 0; ch < capacity; ch++)
                if (!used[ch]) { chosen = ch; break; }
        if (chosen >= 0)
            alloc_put(alloc, lanes[i].device, lanes[i].channel, chosen);
    }
    if (alloc->n < n_lanes && !force) {
        snprintf(p->err, sizeof p->err,
                 "FM target capacity exceeded; force permits explicitly reported lane omission");
        free(units); free(lanes);
        return 1;
    }
    /* Controls sorted by (sample, order), stable. */
    int *controls = malloc((b->n_controls ? b->n_controls : 1) * sizeof *controls);
    for (size_t i = 0; i < b->n_controls; i++) controls[i] = (int)i;
    fm_control_ctx = b;
    qsort(controls, b->n_controls, sizeof *controls, fm_control_cmp);
    /* Active devices and the shared owner (min device_id string). */
    int shared_owner = -1;
    for (size_t i = 0; i < n_units; i++) {
        const Unit *u = &b->units[units[i]];
        if (alloc_get(alloc, u->device, u->channel) >= 0) {
            if (shared_owner < 0 ||
                strcmp(b->devices[u->device].device_id,
                       b->devices[shared_owner].device_id) < 0)
                shared_owner = u->device;
        }
    }

    FmCtx ctx = { p, target_chip, rows };
    static const int CARRIERS[8] = {8, 8, 8, 8, 12, 14, 14, 15};

    for (size_t ui = 0; ui < n_units; ui++) {
        int unit_idx = units[ui];
        Unit *unit = &b->units[unit_idx];
        int ch = alloc_get(alloc, unit->device, unit->channel);
        if (ch < 0) {
            loss_add(losses, "fm_units_omitted_capacity");
            continue;
        }
        const Device *device = &b->devices[unit->device];
        const JDValue *uparams = perf_unit_params(p, unit_idx);
        const JDValue *onset = jd_get(uparams, "onset_controls_after_key");
        if (onset && onset->type == JD_ARRAY && onset->count)
            loss_addn(losses, "fm_same_sample_onset_control_order_collapsed",
                      (long)onset->count);
        /* Pitch sanity over the whole gate. */
        int bad_pitch = 0;
        {
            double hz;
            if (!pitch_at(&unit->pitch, unit->start, &hz) ||
                !isfinite(hz) || hz <= 0)
                bad_pitch = 1;
            for (size_t k = 0; k < unit->pitch.n && !bad_pitch; k++) {
                if (unit->pitch.v[k].sample >= unit->start &&
                    unit->pitch.v[k].sample < unit->end) {
                    if (!unit->pitch.v[k].has ||
                        !isfinite(unit->pitch.v[k].v) ||
                        unit->pitch.v[k].v <= 0)
                        bad_pitch = 1;
                }
            }
        }
        if (bad_pitch) {
            loss_add(losses, "fm_unknown_pitch_units_muted");
            continue;
        }
        int port = target_opm ? 0 : ch / 3;
        int local = target_opm ? ch : ch % 3;
        /* Unit controls (fm section, same device+channel). */
        int *uc = NULL;
        size_t n_uc = 0, cap_uc = 0;
        int *all_keys = NULL;
        size_t n_keys = 0, cap_keys = 0;
        for (size_t ci = 0; ci < b->n_controls; ci++) {
            int cidx = controls[ci];
            const Control *c = &b->controls[cidx];
            if (c->device != unit->device || c->channel != unit->channel ||
                strcmp(c->section, "fm") != 0)
                continue;
            if (n_uc == cap_uc) {
                cap_uc = cap_uc ? cap_uc * 2 : 16;
                uc = realloc(uc, cap_uc * sizeof *uc);
            }
            uc[n_uc++] = cidx;
            if (strcmp(c->kind, "opm_key") == 0 ||
                strcmp(c->kind, "opna_key") == 0 ||
                strcmp(c->kind, "opn2_key") == 0) {
                if (n_keys == cap_keys) {
                    cap_keys = cap_keys ? cap_keys * 2 : 16;
                    all_keys = realloc(all_keys, cap_keys * sizeof *all_keys);
                }
                all_keys[n_keys++] = cidx;
            }
        }
        long long src_start = 0, src_end = 0;
        int has_src_start = dom_has_int(uparams, "source_gate_start_order",
                                        &src_start);
        int has_src_end = dom_has_int(uparams, "source_gate_end_order",
                                      &src_end);
        /* keys = all_keys within the source gate order window. */
        int *keys = NULL;
        size_t n_k = 0, cap_k = 0;
        for (size_t k = 0; k < n_keys; k++) {
            const Control *c = &b->controls[all_keys[k]];
            if ((c->sample != unit->start || !has_src_start ||
                 c->order >= src_start) &&
                (c->sample != unit->end || !has_src_end ||
                 c->order <= src_end)) {
                if (n_k == cap_k) {
                    cap_k = cap_k ? cap_k * 2 : 16;
                    keys = realloc(keys, cap_k * sizeof *keys);
                }
                keys[n_k++] = all_keys[k];
            }
        }
        /* initial mask. */
        long initial_mask;
        {
            int have_initial = 0;
            long last_mask = 0;
            for (size_t k = 0; k < n_keys; k++) {
                const Control *c = &b->controls[all_keys[k]];
                if (c->sample < unit->start ||
                    (c->sample == unit->start &&
                     (!has_src_start || c->order <= src_start))) {
                    have_initial = 1;
                    last_mask = control_key_mask(p, all_keys[k]);
                }
            }
            initial_mask = have_initial ? last_mask : 0;
            if (!initial_mask) {
                long observed = 0;
                int have_obs = 0;
                for (size_t k = 0; k < n_k && !have_obs; k++) {
                    const Control *c = &b->controls[keys[k]];
                    long m = control_key_mask(p, keys[k]);
                    if (!m) continue;
                    int in_cids = 0;
                    for (size_t j = 0; j < unit->n_cids; j++)
                        if (unit->cids[j] == keys[k]) in_cids = 1;
                    if (in_cids || (unit->start <= c->sample &&
                                    c->sample < unit->end)) {
                        observed = m;
                        have_obs = 1;
                    }
                }
                if (!have_obs) {
                    for (size_t k = 0; k < n_keys && !have_obs; k++) {
                        const Control *c = &b->controls[all_keys[k]];
                        int is_initial = c->sample < unit->start ||
                            (c->sample == unit->start &&
                             (!has_src_start || c->order <= src_start));
                        if (!is_initial) continue;
                        long m = control_key_mask(p, all_keys[k]);
                        if (m) { observed = m; have_obs = 1; }
                    }
                }
                initial_mask = have_obs ? observed : 15;
            }
        }
        /* start_order. */
        long start_order;
        if (has_src_start) {
            start_order = src_start;
        } else {
            int have = 0;
            long best = 0;
            for (size_t k = 0; k < n_uc; k++) {
                const Control *c = &b->controls[uc[k]];
                if (c->sample == unit->start && (!have || c->order < best)) {
                    best = c->order;
                    have = 1;
                }
            }
            start_order = have ? best : 0;
        }
        /* times: start + curve points in [start, end); opm->opna
           adds modulation depth control samples. */
        int64_t *times = NULL;
        size_t n_times = 0;
        {
            /* collect then sort+unique */
            size_t cap_t = 0;
            int64_t *t = NULL;
            size_t n_t = 0;
            #define FM_ADD_TIME(v) do { \
                if (n_t == cap_t) { cap_t = cap_t ? cap_t * 2 : 32; \
                    t = realloc(t, cap_t * sizeof *t); } \
                t[n_t++] = (int64_t)(v); } while (0)
            FM_ADD_TIME(unit->start);
            for (size_t k = 0; k < unit->pitch.n; k++)
                if (unit->pitch.v[k].sample >= unit->start &&
                    unit->pitch.v[k].sample < unit->end)
                    FM_ADD_TIME(unit->pitch.v[k].sample);
            for (size_t k = 0; k < unit->volume.n; k++)
                if (unit->volume.v[k].sample >= unit->start &&
                    unit->volume.v[k].sample < unit->end)
                    FM_ADD_TIME(unit->volume.v[k].sample);
            for (size_t k = 0; k < unit->voice.n; k++)
                if (unit->voice.v[k].sample >= unit->start &&
                    unit->voice.v[k].sample < unit->end)
                    FM_ADD_TIME(unit->voice.v[k].sample);
            if (strcmp(device->chip, "opm") == 0 && !target_opm) {
                for (size_t ci = 0; ci < b->n_controls; ci++) {
                    const Control *c = &b->controls[controls[ci]];
                    if (c->device == unit->device &&
                        strcmp(c->kind, "opm_modulation_depth") == 0 &&
                        c->sample >= unit->start && c->sample < unit->end)
                        FM_ADD_TIME(c->sample);
                }
            }
            times = t;
            n_times = n_t;
            #undef FM_ADD_TIME
        }
        /* sort + unique times */
        {
            qsort(times, n_times, sizeof *times, cmp_ll);
            size_t w = 0;
            for (size_t k = 0; k < n_times; k++)
                if (k == 0 || times[k] != times[k - 1]) times[w++] = times[k];
            n_times = w;
        }
        /* Previous state: voice_state (voice, pms, ams), level
           (has/value), pitch (has/value). */
        int prev_voice = -2, prev_pms = -1, prev_ams = -1;
        int prev_level_has = -1;
        long prev_level = 0;
        int prev_pitch_has = -1;
        double prev_hz = 0;
        for (size_t ti = 0; ti < n_times; ti++) {
            int64_t sample = times[ti];
            long order_base;
            {
                int have = 0;
                long best = 0;
                for (size_t k = 0; k < n_uc; k++) {
                    const Control *c = &b->controls[uc[k]];
                    if ((int64_t)c->sample == sample &&
                        (!have || c->order < best)) {
                        best = c->order;
                        have = 1;
                    }
                }
                order_base = have ? best : start_order;
            }
            double order = order_base - 0.5;
            int voice_idx = voice_at(&unit->voice, (uint64_t)sample);
            const JDValue *vp = voice_idx >= 0
                ? perf_voice_params(p, voice_idx) : NULL;
            long level_raw;
            int level_has = volume_at(&unit->volume, (uint64_t)sample,
                                      &level_raw);
            /* _at default 0 when no point at all */
            int level_kind; /* 0 = None, 1 = int */
            long level_val;
            {
                int any = 0;
                for (size_t k = 0; k < unit->volume.n; k++)
                    if (unit->volume.v[k].sample <= (uint64_t)sample) any = 1;
                if (!any) { level_kind = 1; level_val = 0; }
                else if (!level_has) { level_kind = 0; level_val = 0; }
                else { level_kind = 1; level_val = level_raw; }
            }
            long pms = vp ? dom_int(vp, "pms", 0) : 0;
            long ams = vp ? dom_int(vp, "ams", 0) : 0;
            if (vp && jd_get(vp, "pms") && jd_get(vp, "pms")->type == JD_NULL)
                pms = 0;
            if (vp && jd_get(vp, "ams") && jd_get(vp, "ams")->type == JD_NULL)
                ams = 0;
            if (strcmp(device->chip, "opm") == 0 && !target_opm) {
                long pmd = 0, amd = 0;
                for (size_t ci = 0; ci < b->n_controls; ci++) {
                    const Control *c = &b->controls[controls[ci]];
                    if ((int64_t)c->sample > sample) break;
                    if (c->device == unit->device &&
                        strcmp(c->kind, "opm_modulation_depth") == 0) {
                        const JDValue *cp = perf_control_params(p, controls[ci]);
                        if (dom_int(cp, "phase_modulation", 0))
                            pmd = dom_int(cp, "depth", 0);
                        else
                            amd = dom_int(cp, "depth", 0);
                    }
                }
                static const double PMS_C[8] =
                    {0., 5.1, 10.3, 20.9, 41.6, 82.9, 335.7, 694.8};
                static const double AMS_D[4] = {0., 23.9, 47.8, 95.6};
                pms = opna_pms(PMS_C[pms] * pmd / 127);
                ams = opna_ams(AMS_D[ams] * amd / 127);
            }
            int changed = !(voice_idx == prev_voice && pms == prev_pms &&
                            ams == prev_ams);
            if (voice_idx < 0)
                loss_add(losses, "fm_missing_voice");
            long algorithm = vp ? dom_int(vp, "algorithm", 0) : 0;
            if (vp && jd_get(vp, "algorithm") &&
                jd_get(vp, "algorithm")->type == JD_NULL)
                algorithm = 0;
            if (changed) {
                double source_divisor =
                    strcmp(device->chip, "opm") == 0 ? 64 : 144;
                double target_divisor = target_opm ? 64 : 144;
                if (device->clock_hz &&
                    fabs((double)device->clock_hz / source_divisor /
                             (target_clock / target_divisor) - 1) > 1e-6)
                    loss_add(losses, "fm_envelope_clock_difference");
                long left = 1, right = 1;
                if (vp) {
                    const JDValue *lv = jd_get(vp, "left");
                    const JDValue *rv = jd_get(vp, "right");
                    if (lv && lv->type != JD_NULL) left = (long)jd_int(lv, 1);
                    if (rv && rv->type != JD_NULL) right = (long)jd_int(rv, 1);
                }
                long fb = vp ? dom_int(vp, "feedback", 0) : 0;
                if (vp && jd_get(vp, "feedback") &&
                    jd_get(vp, "feedback")->type == JD_NULL)
                    fb = 0;
                if (target_opm) {
                    fm_emit(&ctx, unit_idx, -1, sample, order, 0x20 + ch,
                            left * 64 + right * 128 + fb * 8 + algorithm, 0);
                    fm_emit(&ctx, unit_idx, -1, sample, order, 0x38 + ch,
                            pms * 16 + ams, 0);
                } else {
                    fm_emit(&ctx, unit_idx, -1, sample, order, 0xb0 + local,
                            fb * 8 + algorithm, port);
                    fm_emit(&ctx, unit_idx, -1, sample, order, 0xb4 + local,
                            left * 128 + right * 64 + ams * 16 + pms, port);
                }
                if (strcmp(device->chip, target_chip) != 0 && (pms || ams))
                    loss_add(losses,
                             "fm_cross_chip_modulation_depth_approximation");
            }
            int level_changed = !(level_kind == prev_level_has &&
                                  (level_kind == 0 ||
                                   level_val == prev_level));
            if (changed || level_changed) {
                const JDValue *ops = vp ? jd_get(vp, "operators") : NULL;
                size_t n_ops = (ops && ops->type == JD_ARRAY) ? ops->count : 0;
                for (size_t bank = 0; bank < n_ops; bank++) {
                    const JDValue *op = ops->items[bank];
                    #define FM_GET(name, alt, dflt) \
                        fm_op_get(op, name, alt, dflt)
                    /* Python: tl = get('tl') + ((level or 0) if the
                       slot is a carrier else 0). */
                    long tl = FM_GET("tl", NULL, 0);
                    if (CARRIERS[algorithm] & (1 << bank))
                        tl += level_kind == 1 ? level_val : 0;
                    if (tl < 0 || tl > 127)
                        loss_add(losses, "fm_total_level_clamped");
                    tl = py_round((double)tl);
                    if (tl < 0) tl = 0;
                    if (tl > 127) tl = 127;
                    if (target_opm) {
                        long offset = (long)bank * 8 + ch;
                        fm_emit(&ctx, unit_idx, -1, sample, order,
                                0x60 + (int)offset, tl, 0);
                        if (changed) {
                            fm_emit(&ctx, unit_idx, -1, sample, order,
                                    0x40 + (int)offset,
                                    FM_GET("dt1", "dt", 0) * 16 +
                                        FM_GET("mul", NULL, 0), 0);
                            fm_emit(&ctx, unit_idx, -1, sample, order,
                                    0x80 + (int)offset,
                                    FM_GET("ks", NULL, 0) * 64 +
                                        FM_GET("ar", NULL, 0), 0);
                            fm_emit(&ctx, unit_idx, -1, sample, order,
                                    0xa0 + (int)offset,
                                    FM_GET("am_enabled", NULL, 0) * 128 +
                                        FM_GET("d1r", NULL, 0), 0);
                            fm_emit(&ctx, unit_idx, -1, sample, order,
                                    0xc0 + (int)offset,
                                    FM_GET("dt2", NULL, 0) * 64 +
                                        FM_GET("d2r", NULL, 0), 0);
                            fm_emit(&ctx, unit_idx, -1, sample, order,
                                    0xe0 + (int)offset,
                                    FM_GET("d1l", "sl", 0) * 16 +
                                        FM_GET("rr", NULL, 0), 0);
                            if (FM_GET("ssg_eg_enabled", NULL, 0))
                                loss_add(losses,
                                         "fm_ssg_eg_unavailable_on_opm");
                        }
                    } else {
                        long offset = (long)bank * 4 + local;
                        fm_emit(&ctx, unit_idx, -1, sample, order,
                                0x40 + (int)offset, tl, port);
                        if (changed) {
                            fm_emit(&ctx, unit_idx, -1, sample, order,
                                    0x30 + (int)offset,
                                    FM_GET("dt", "dt1", 0) * 16 +
                                        FM_GET("mul", NULL, 0), port);
                            fm_emit(&ctx, unit_idx, -1, sample, order,
                                    0x50 + (int)offset,
                                    FM_GET("ks", NULL, 0) * 64 +
                                        FM_GET("ar", NULL, 0), port);
                            fm_emit(&ctx, unit_idx, -1, sample, order,
                                    0x60 + (int)offset,
                                    FM_GET("am_enabled", NULL, 0) * 128 +
                                        FM_GET("d1r", NULL, 0), port);
                            fm_emit(&ctx, unit_idx, -1, sample, order,
                                    0x70 + (int)offset,
                                    FM_GET("d2r", NULL, 0), port);
                            fm_emit(&ctx, unit_idx, -1, sample, order,
                                    0x80 + (int)offset,
                                    FM_GET("sl", "d1l", 0) * 16 +
                                        FM_GET("rr", NULL, 0), port);
                            fm_emit(&ctx, unit_idx, -1, sample, order,
                                    0x90 + (int)offset,
                                    FM_GET("ssg_eg_enabled", NULL, 0) * 8 +
                                        FM_GET("ssg_eg_shape", NULL, 0), port);
                            if (FM_GET("dt2", NULL, 0))
                                loss_add(losses,
                                         "fm_opm_dt2_unavailable_on_opn");
                        }
                    }
                    #undef FM_GET
                }
            }
            double hz;
            int hz_has = pitch_at(&unit->pitch, (uint64_t)sample, &hz);
            int hz_changed = prev_pitch_has < 0 ||
                !(hz_has == prev_pitch_has && (!hz_has || hz == prev_hz));
            if (hz_changed) {
                if (!hz_has || !isfinite(hz) || hz <= 0) {
                    loss_add(losses, "fm_unknown_or_invalid_pitch");
                } else if (target_opm) {
                    int kc, kf;
                    if (opm_pitch(hz, target_clock, 0, &kc, &kf) != 0) {
                        if (!force) {
                            free(uc); free(all_keys); free(keys);
                            free(times); free(units); free(lanes);
                            free(controls);
                            snprintf(p->err, sizeof p->err,
                                     "Frequency outside OPM KC/KF range");
                            return 1;
                        }
                        opm_pitch(hz, target_clock, 1, &kc, &kf);
                        loss_add(losses, "fm_pitch_clamped");
                    }
                    fm_emit(&ctx, unit_idx, -1, sample, order, 0x28 + ch,
                            kc, 0);
                    fm_emit(&ctx, unit_idx, -1, sample, order, 0x30 + ch,
                            kf, 0);
                } else {
                    int block, fnum;
                    opna_pitch(hz, target_clock, &block, &fnum);
                    if (hz > 2047 * target_clock / (144 * pow(2.0, 14))) {
                        if (!force) {
                            free(uc); free(all_keys); free(keys);
                            free(times); free(units); free(lanes);
                            free(controls);
                            snprintf(p->err, sizeof p->err,
                                     "Frequency outside OPN FNUM/BLOCK range");
                            return 1;
                        }
                        loss_add(losses, "fm_pitch_clamped");
                    }
                    fm_emit(&ctx, unit_idx, -1, sample, order,
                            0xa4 + local, block * 8 + (fnum >> 8), port);
                    fm_emit(&ctx, unit_idx, -1, sample, order,
                            0xa0 + local, fnum & 255, port);
                }
            }
            prev_voice = voice_idx;
            prev_pms = (int)pms;
            prev_ams = (int)ams;
            prev_level_has = level_kind;
            prev_level = level_val;
            prev_pitch_has = hz_has ? 1 : 0;
            prev_hz = hz_has ? hz : 0;
        }
        /* Key events. */
        fm_key_channel = ch;
        {
            int have_onset = 0;
            for (size_t k = 0; k < n_k; k++) {
                const Control *c = &b->controls[keys[k]];
                if (c->sample == unit->start &&
                    control_key_mask(p, keys[k])) {
                    fm_key(&ctx, unit_idx, (int64_t)c->sample, c->order,
                           control_key_mask(p, keys[k]));
                    have_onset = 1;
                }
            }
            if (!have_onset)
                fm_key(&ctx, unit_idx, (int64_t)unit->start, start_order,
                       initial_mask);
            for (size_t k = 0; k < n_k; k++) {
                const Control *c = &b->controls[keys[k]];
                if (!(unit->start < c->sample && c->sample < unit->end))
                    continue;
                long mask = control_key_mask(p, keys[k]);
                if (!mask) {
                    int later = 0;
                    for (size_t j = 0; j < n_k; j++) {
                        const Control *o = &b->controls[keys[j]];
                        if (o->sample == c->sample && o->order > c->order &&
                            control_key_mask(p, keys[j]))
                            later = 1;
                    }
                    if (!later) {
                        loss_add(losses,
                                 "fm_observed_key_off_superseded_by_unit_gate");
                        continue;
                    }
                }
                fm_key(&ctx, unit_idx, (int64_t)c->sample, c->order, mask);
            }
            /* Gate end. */
            int held_loop;
            {
                const JDValue *term = jd_get(uparams, "termination");
                const char *term_s = term ? jd_string(term) : NULL;
                held_loop = p->loop_sample >= 0 &&
                    unit->end == b->end_sample &&
                    term_s && strcmp(term_s, "source_observation_end") == 0;
            }
            if (!held_loop) {
                long end_order;
                if (has_src_end) {
                    end_order = src_end;
                } else {
                    int have = 0;
                    long best = 0;
                    for (size_t k = 0; k < n_k; k++) {
                        const Control *c = &b->controls[keys[k]];
                        if (c->sample == unit->end &&
                            !control_key_mask(p, keys[k])) {
                            if (!have || c->order < best) best = c->order;
                            have = 1;
                        }
                    }
                    end_order = have ? best : -1;
                }
                if (unit->end == unit->start) {
                    long max_onset = start_order;
                    int have_onset2 = 0;
                    for (size_t k = 0; k < n_k; k++) {
                        const Control *c = &b->controls[keys[k]];
                        if (c->sample == unit->start &&
                            control_key_mask(p, keys[k])) {
                            if (!have_onset2 || c->order > max_onset)
                                max_onset = c->order;
                            have_onset2 = 1;
                        }
                    }
                    long cand = (have_onset2 ? max_onset : start_order) + 1;
                    if (cand > end_order) end_order = cand;
                }
                fm_key(&ctx, unit_idx, (int64_t)unit->end, end_order, 0);
            }
        }
        {
            static const char *names[3] = {
                "channel3_special_observed", "csm_observed",
                "noise_enabled_observed"};
            for (int k = 0; k < 3; k++) {
                const JDValue *v = jd_get(uparams, names[k]);
                if (v && v->type != JD_NULL &&
                    (v->type == JD_BOOL ? v->integer : jd_int(v, 0))) {
                    if (strcmp(device->chip, target_chip) != 0 ||
                        ch != unit->channel) {
                        char buf[128];
                        snprintf(buf, sizeof buf,
                                 "fm_%s_not_exactly_projected", names[k]);
                        loss_add(losses, buf);
                    }
                }
            }
        }
        free(uc); free(all_keys); free(keys); free(times);
    }

    /* Shared controls replay + special registers. */
    {
        /* special_high keyed by (device, slot). */
        long special_high[64][4];
        int special_set[64][4] = {{0}};
        for (size_t ci = 0; ci < b->n_controls; ci++) {
            int cidx = controls[ci];
            const Control *c = &b->controls[cidx];
            const Device *device = &b->devices[c->device];
            if (!chip_is_fm(device->chip)) continue;
            int active = 0;
            for (size_t k = 0; k < n_units; k++) {
                const Unit *u = &b->units[units[k]];
                if (u->device == c->device &&
                    alloc_get(alloc, u->device, u->channel) >= 0)
                    active = 1;
            }
            if (!active) continue;
            const JDValue *cp = perf_control_params(p, cidx);
            if (strcmp(c->section, "fm") == 0 &&
                strcmp(c->kind, "opm_key") != 0 &&
                strcmp(c->kind, "opna_key") != 0 &&
                strcmp(c->kind, "opn2_key") != 0) {
                long reg = dom_int(cp, "register", -1);
                if (strcmp(c->kind, "opm_noise") == 0) {
                    if (target_opm &&
                        alloc_get(alloc, c->device, 7) == 7) {
                        fm_emit(&ctx, -1, cidx, (int64_t)c->sample, c->order,
                                0x0f, c->value, 0);
                    } else if (alloc_get(alloc, c->device, 7) >= 0) {
                        loss_add(losses,
                                 "fm_native_noise_register_not_projected");
                    }
                    continue;
                }
                if (0xa8 <= reg && reg <= 0xae &&
                    (strcmp(device->chip, "opna") == 0 ||
                     strcmp(device->chip, "opn2") == 0 ||
                     strcmp(device->chip, "opn") == 0)) {
                    int lane_target = alloc_get(alloc, c->device, c->channel);
                    if ((target_opm == 0) &&
                        (strcmp(target_chip, "opna") == 0 ||
                         strcmp(target_chip, "opn2") == 0) &&
                        lane_target == 2) {
                        int slot = (int)(reg & 3);
                        int di = c->device;
                        if (reg & 4) {
                            if (di < 64) {
                                special_high[di][slot] = c->value;
                                special_set[di][slot] = 1;
                            }
                        } else if (di < 64 && special_set[di][slot]) {
                            long high = special_high[di][slot];
                            double hz = ((high & 7) << 8 | c->value) *
                                (double)device->clock_hz /
                                (144 * pow(2.0, 21 - ((high >> 3) & 7)));
                            int block, fnum;
                            opna_pitch(hz, target_clock, &block, &fnum);
                            fm_emit(&ctx, -1, cidx, (int64_t)c->sample,
                                    c->order, 0xac + slot,
                                    block * 8 + (fnum >> 8), 0);
                            fm_emit(&ctx, -1, cidx, (int64_t)c->sample,
                                    c->order, 0xa8 + slot, fnum & 255, 0);
                        } else {
                            loss_add(losses,
                                     "fm_channel3_special_unknown_high");
                        }
                    } else {
                        loss_add(losses,
                                 "fm_channel3_special_frequency_unsupported");
                    }
                    continue;
                }
                int covering = 0;
                for (size_t k = 0; k < n_units; k++) {
                    const Unit *u = &b->units[units[k]];
                    if (u->device == c->device &&
                        u->channel == c->channel &&
                        u->start <= c->sample && c->sample < u->end)
                        covering = 1;
                }
                if (!covering && c->sample > 0)
                    loss_add(losses,
                             "fm_postgate_or_setup_controls_not_projected");
                continue;
            }
            if (strcmp(c->section, "shared") != 0) continue;
            if (c->device != shared_owner) {
                loss_add(losses,
                         "fm_shared_controls_conflicting_device_omitted");
                continue;
            }
            if (!dom_has(cp, "register")) {
                loss_add(losses, "fm_shared_control_missing_register");
                continue;
            }
            long reg = dom_int(cp, "register", 0);
            long port = dom_int(cp, "port", 0);
            int opn_family =
                (strcmp(device->chip, "opna") == 0 ||
                 strcmp(device->chip, "opn2") == 0 ||
                 strcmp(device->chip, "opn") == 0) &&
                (strcmp(target_chip, "opna") == 0 ||
                 strcmp(target_chip, "opn2") == 0);
            if (strcmp(device->chip, target_chip) == 0 || opn_family) {
                if ((strcmp(c->kind, "opna_lfo") == 0 ||
                     strcmp(c->kind, "opm_lfo_rate") == 0) &&
                    device->clock_hz != (uint32_t)target_clock)
                    loss_add(losses, "fm_shared_lfo_clock_difference");
                if (strcmp(c->kind, "opna_prescaler_select") == 0) {
                    loss_add(losses, "fm_native_prescaler_not_replayed");
                    continue;
                }
                if ((reg == 0x24 || reg == 0x25 || reg == 0x26 ||
                     reg == 0x27 || reg == 0x10 || reg == 0x11 ||
                     reg == 0x12 || reg == 0x14) &&
                    device->clock_hz != (uint32_t)target_clock)
                    loss_add(losses, "fm_timer_clock_difference");
                if (strcmp(c->kind, "opna_channel_enable") == 0 &&
                    strcmp(target_chip, "opna") != 0)
                    continue;
                if (strcmp(c->kind, "opn2_dac_enable") == 0) {
                    loss_add(losses,
                             "fm_dac_enable_handled_by_pcm_projection");
                    continue;
                }
                fm_emit(&ctx, -1, cidx, (int64_t)c->sample, c->order,
                        (int)reg, c->value, (int)port);
            } else if (strcmp(c->kind, "opna_lfo") == 0 && target_opm) {
                static const double LFO_HZ[8] =
                    {4.018, 5.636, 6.112, 6.477, 6.999, 9.861, 54.148, 86.535};
                long rate_idx = dom_int(cp, "rate", 0);
                double hz = LFO_HZ[rate_idx & 7] *
                    (double)device->clock_hz / 8000000.0;
                int best = 0;
                double best_err = 0;
                for (int r = 0; r < 256; r++) {
                    double err = fabs(log2(opm_lfo_hz(r, target_clock) / hz));
                    if (r == 0 || err < best_err) { best = r; best_err = err; }
                }
                fm_emit(&ctx, -1, cidx, (int64_t)c->sample, c->order,
                        0x18, best, 0);
                fm_emit(&ctx, -1, cidx, (int64_t)c->sample, c->order,
                        0x1b, 2, 0);
                loss_add(losses, "fm_lfo_cross_chip_approximation");
            } else if (strcmp(c->kind, "opm_lfo_rate") == 0 && !target_opm) {
                double hz = opm_lfo_hz((int)dom_int(cp, "rate", 0),
                                       (double)device->clock_hz);
                int rate = opna_lfo_rate(hz, target_clock);
                fm_emit(&ctx, -1, cidx, (int64_t)c->sample, c->order,
                        0x22, rate | 8, 0);
                loss_add(losses, "fm_lfo_cross_chip_approximation");
            } else if (strcmp(c->kind, "opm_modulation_depth") == 0 &&
                       !target_opm) {
                loss_add(losses, "fm_lfo_cross_chip_approximation");
            } else if (strcmp(c->kind, "opm_lfo_wave") == 0 && !target_opm) {
                if (dom_int(cp, "waveform", 0) != 2)
                    loss_add(losses, "fm_opm_lfo_waveform_approximated");
            } else {
                char buf[160];
                snprintf(buf, sizeof buf, "fm_shared_%s_unsupported_on_%s",
                         c->kind, target_chip);
                loss_add(losses, buf);
            }
        }
    }
    /* LFO bridge: OPNA/OPN2 source on an OPM target. */
    if (target_opm && shared_owner >= 0 &&
        (strcmp(b->devices[shared_owner].chip, "opna") == 0 ||
         strcmp(b->devices[shared_owner].chip, "opn2") == 0)) {
        static const int BRIDGE_PMD[8] = {0, 85, 83, 61, 41, 31, 15, 15};
        static const int BRIDGE_AMD[4] = {0, 8, 16, 16};
        /* event times */
        int64_t *etimes = NULL;
        size_t n_et = 0, cap_et = 0;
        #define FM_ADD_ET(v) do { \
            if (n_et == cap_et) { cap_et = cap_et ? cap_et * 2 : 32; \
                etimes = realloc(etimes, cap_et * sizeof *etimes); } \
            etimes[n_et++] = (int64_t)(v); } while (0)
        int *lfo_controls = NULL;
        size_t n_lfo = 0, cap_lfo = 0;
        for (size_t ci = 0; ci < b->n_controls; ci++) {
            int cidx = controls[ci];
            const Control *c = &b->controls[cidx];
            if (c->device == shared_owner &&
                strcmp(c->kind, "opna_lfo") == 0) {
                FM_ADD_ET(c->sample);
                if (n_lfo == cap_lfo) {
                    cap_lfo = cap_lfo ? cap_lfo * 2 : 16;
                    lfo_controls = realloc(lfo_controls,
                                           cap_lfo * sizeof *lfo_controls);
                }
                lfo_controls[n_lfo++] = cidx;
            }
        }
        for (size_t k = 0; k < n_units; k++) {
            const Unit *u = &b->units[units[k]];
            if (u->device != shared_owner) continue;
            if (alloc_get(alloc, u->device, u->channel) < 0) continue;
            FM_ADD_ET(u->start);
            FM_ADD_ET(u->end);
            for (size_t j = 0; j < u->voice.n; j++)
                FM_ADD_ET(u->voice.v[j].sample);
        }
        {
            qsort(etimes, n_et, sizeof *etimes, cmp_ll);
            size_t w = 0;
            for (size_t k = 0; k < n_et; k++)
                if (k == 0 || etimes[k] != etimes[k - 1]) etimes[w++] = etimes[k];
            n_et = w;
        }
        int prev_depths_set = 0;
        long prev_pmd = 0, prev_amd = 0;
        for (size_t ei = 0; ei < n_et; ei++) {
            int64_t sample = etimes[ei];
            int enabled = 0;
            int source_control = -1;
            for (size_t k = 0; k < n_lfo; k++) {
                const Control *c = &b->controls[lfo_controls[k]];
                if ((int64_t)c->sample > sample) break;
                enabled = dom_int(perf_control_params(p, lfo_controls[k]),
                                  "enabled", 0) != 0;
                source_control = lfo_controls[k];
            }
            if (source_control < 0) continue;
            /* lane owners: units sorted by (start, unit_id); the
               last with start <= sample owns the channel. */
            long max_pms = 0, max_ams = 0;
            {
                /* collect selected units sorted by (start, unit_id) */
                int *sel = NULL;
                size_t n_sel = 0, cap_sel = 0;
                for (size_t k = 0; k < n_units; k++) {
                    const Unit *u = &b->units[units[k]];
                    if (u->device == shared_owner &&
                        alloc_get(alloc, u->device, u->channel) >= 0) {
                        if (n_sel == cap_sel) {
                            cap_sel = cap_sel ? cap_sel * 2 : 16;
                            sel = realloc(sel, cap_sel * sizeof *sel);
                        }
                        sel[n_sel++] = units[k];
                    }
                }
                /* sort by (start, unit_id string) */
                for (size_t x = 1; x < n_sel; x++) {
                    int v = sel[x];
                    size_t y = x;
                    while (y > 0) {
                        const Unit *a = &b->units[sel[y - 1]];
                        const Unit *uu = &b->units[v];
                        int cmp = a->start != uu->start
                            ? (a->start < uu->start ? -1 : 1)
                            : strcmp(a->unit_id, uu->unit_id);
                        if (cmp <= 0) break;
                        sel[y] = sel[y - 1];
                        y--;
                    }
                    sel[y] = v;
                }
                /* owners per channel */
                int owner[64];
                for (int k = 0; k < 64; k++) owner[k] = -1;
                for (size_t k = 0; k < n_sel; k++) {
                    const Unit *u = &b->units[sel[k]];
                    if ((int64_t)u->start <= sample &&
                        u->channel >= 0 && u->channel < 64)
                        owner[u->channel] = sel[k];
                }
                for (int k = 0; k < 64; k++) {
                    if (owner[k] < 0) continue;
                    const Unit *u = &b->units[owner[k]];
                    uint64_t at = (uint64_t)sample;
                    uint64_t hi = u->end > 0 ? u->end - 1 : 0;
                    if (at < u->start) at = u->start;
                    if (at > hi) at = hi;
                    int vi = voice_at(&u->voice, at);
                    if (vi < 0) continue;
                    const JDValue *vp = perf_voice_params(p, vi);
                    long pms = dom_int(vp, "pms", 0);
                    long ams = dom_int(vp, "ams", 0);
                    if (pms > max_pms) max_pms = pms;
                    if (ams > max_ams) max_ams = ams;
                }
                free(sel);
            }
            long d_pmd = enabled ? BRIDGE_PMD[max_pms & 7] : 0;
            long d_amd = enabled ? BRIDGE_AMD[max_ams & 3] : 0;
            if (!prev_depths_set || d_pmd != prev_pmd || d_amd != prev_amd) {
                double order;
                {
                    int have = 0;
                    long best = 0;
                    for (size_t k = 0; k < n_lfo; k++) {
                        const Control *c = &b->controls[lfo_controls[k]];
                        if ((int64_t)c->sample == sample &&
                            (!have || c->order > best)) {
                            best = c->order;
                            have = 1;
                        }
                    }
                    order = have ? best + 0.1 : -0.25;
                }
                fm_emit(&ctx, -1, source_control, sample, order, 0x19,
                        0x80 | d_pmd, 0);
                fm_emit(&ctx, -1, source_control, sample, order, 0x19,
                        d_amd, 0);
                prev_depths_set = 1;
                prev_pmd = d_pmd;
                prev_amd = d_amd;
                loss_add(losses, "fm_lfo_bridge_depth_selections");
            }
        }
        free(etimes);
        free(lfo_controls);
        #undef FM_ADD_ET
    }

    rows_sort(rows);
    free(units);
    free(lanes);
    free(controls);
    return 0;
}

/* ------------------------------------------------------------------ */
/* project_opll_fm                                                     */
/* ------------------------------------------------------------------ */

typedef struct {
    int present;
    long fb, alg, pms, ams;
    long ops[4][10];
    long trim;
} FmVoiceRow;

typedef struct {
    JDValue *doc;
    FmVoiceRow by_index[256];
    double lfo_hz;
    long lfo_pms, lfo_ams, lfo_pmd, lfo_amd, lfo_lfrq;
} OpllTable;

static OpllTable *opll_table(const char *target_chip, int soundcore) {
    static OpllTable tables[4];
    static int loaded[4];
    int slot = (strcmp(target_chip, "opna") == 0 ? 2 : 0) + (soundcore ? 1 : 0);
    if (loaded[slot]) return &tables[slot];
    loaded[slot] = 1;
    OpllTable *t = &tables[slot];
    const char *text;
    if (strcmp(target_chip, "opna") == 0)
        text = soundcore ? json_opll_to_opna_soundcore : json_opll_to_opna;
    else
        text = soundcore ? json_opll_to_opm_soundcore : json_opll_to_opm;
    t->doc = jd_parse(text);
    static const char *FIELDS[10] =
        {"mul", "tl", "ks", "ar", "d1r", "d2r", "sl", "rr", "dt", "am"};
    const JDValue *voices = jd_get(t->doc, "voices");
    if (voices && voices->type == JD_ARRAY) {
        for (size_t i = 0; i < voices->count; i++) {
            const JDValue *v = voices->items[i];
            long index = dom_int(v, "index", -1);
            if (index < 0 || index >= 256) continue;
            FmVoiceRow *row = &t->by_index[index];
            row->present = 1;
            row->fb = dom_int(v, "fb", 0);
            row->alg = dom_int(v, "alg", 0);
            row->pms = dom_int(v, "pms", 0);
            row->ams = dom_int(v, "ams", 0);
            row->trim = dom_int(v, "level_trim_tl", 0);
            const JDValue *ops = jd_get(v, "ops");
            for (int o = 0; o < 4; o++) {
                const JDValue *op = (ops && ops->type == JD_ARRAY &&
                                     o < (int)ops->count)
                    ? ops->items[o] : NULL;
                for (int f = 0; f < 10; f++)
                    row->ops[o][f] = op ? dom_int(op, FIELDS[f], 0) : 0;
            }
            const JDValue *ov = jd_get(v, "mod_eg_override");
            if (ov) {
                row->ops[0][4] = dom_int(ov, "d1r", row->ops[0][4]);
                row->ops[0][5] = dom_int(ov, "d2r", row->ops[0][5]);
                row->ops[0][6] = dom_int(ov, "sl", row->ops[0][6]);
            }
        }
    }
    const JDValue *lfo = jd_get(t->doc, "lfo");
    if (lfo) {
        t->lfo_hz = jd_double(jd_get(lfo, "hz"), 0);
        t->lfo_pms = dom_int(lfo, "pms", 0);
        t->lfo_ams = dom_int(lfo, "ams", 0);
        t->lfo_pmd = dom_int(lfo, "pmd", 0);
        t->lfo_amd = dom_int(lfo, "amd", 0);
        t->lfo_lfrq = dom_int(lfo, "lfrq", 0);
    }
    return t;
}

/* _decode_patch + _four_op for OPLL custom patches. */
typedef struct {
    long am, vib, egt, ksr, multi, ksl, tl, ar, dr, sl, rr;
    int tl_none;
} PatchOp;

static void patch_op(PatchOp *op, long b0, long ksl, long tl, int tl_none,
                     long ad, long sr) {
    op->am = (b0 >> 7) & 1;
    op->vib = (b0 >> 6) & 1;
    op->egt = (b0 >> 5) & 1;
    op->ksr = (b0 >> 4) & 1;
    op->multi = b0 & 15;
    op->ksl = ksl;
    op->tl = tl;
    op->tl_none = tl_none;
    op->ar = ad >> 4;
    op->dr = ad & 15;
    op->sl = sr >> 4;
    op->rr = sr & 15;
}

static void slot4(const PatchOp *op, long tl, int is_mod, long out[10]) {
    static const long MUL_MAP[16] =
        {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 10, 12, 12, 15, 15};
    static const long KSL_COMP[4] = {0, 7, 14, 19};
    long ar = op->ar == 0 ? 0 : (2 * op->ar + 4 > 31 ? 31 : 2 * op->ar + 4);
    long d1r = op->dr == 0 ? 0 : (2 * op->dr + 3 > 31 ? 31 : 2 * op->dr + 3);
    long d2r = (op->egt || op->rr == 0) ? 0
        : (2 * op->rr + 3 > 31 ? 31 : 2 * op->rr + 3);
    long rr = op->rr == 0 ? 0 : (op->rr + 1 > 15 ? 15 : op->rr + 1);
    if (!is_mod && !op->egt) rr = 8;
    if (is_mod) {
        tl += KSL_COMP[op->ksl & 3];
        if (tl > 127) tl = 127;
    }
    out[0] = MUL_MAP[op->multi & 15];
    out[1] = tl;
    out[2] = op->ksr ? 2 : 0;
    out[3] = ar;
    out[4] = d1r;
    out[5] = d2r;
    out[6] = op->sl;
    out[7] = rr;
    out[8] = 0;
    out[9] = op->am;
}

int project_opll_fm(Perf *p, const char *target_chip, double target_clock,
                    const int *reserved, size_t n_reserved, int force,
                    int soundcore_levels, long melody_tl_offset,
                    VRows *rows, Losses *losses, Alloc *alloc) {
    Builder *b = p->b;
    int target_opm = strcmp(target_chip, "opm") == 0;
    if (!target_opm && strcmp(target_chip, "opna") != 0) {
        snprintf(p->err, sizeof p->err,
                 "OPLL FM projection targets OPM or OPNA");
        return 1;
    }
    OpllTable *table = opll_table(target_chip, soundcore_levels);
    int device = -1;
    int n_opll = 0;
    for (size_t i = 0; i < b->n_devices; i++)
        if (strcmp(b->devices[i].chip, "opll") == 0) {
            if (device < 0) device = (int)i;
            n_opll++;
        }
    if (device < 0) return 0;
    if (n_opll > 1)
        loss_add(losses, "second_opll_device_melody_not_fm_projected");
    int capacity = target_opm ? 8 : 6;
    /* Units and lanes. */
    int *units = NULL;
    size_t n_units = 0, cap_units = 0;
    long *lane_ch = NULL;
    size_t n_lanes = 0, cap_lanes = 0;
    for (size_t i = 0; i < b->n_units; i++) {
        const Unit *u = &b->units[i];
        if (u->device != device || strcmp(unit_section(u), "fm") != 0)
            continue;
        if (n_units == cap_units) {
            cap_units = cap_units ? cap_units * 2 : 32;
            units = realloc(units, cap_units * sizeof *units);
        }
        units[n_units++] = (int)i;
        int seen = 0;
        for (size_t j = 0; j < n_lanes; j++)
            if (lane_ch[j] == u->channel) seen = 1;
        if (!seen) {
            if (n_lanes == cap_lanes) {
                cap_lanes = cap_lanes ? cap_lanes * 2 : 16;
                lane_ch = realloc(lane_ch, cap_lanes * sizeof *lane_ch);
            }
            lane_ch[n_lanes++] = u->channel;
        }
    }
    qsort(lane_ch, n_lanes, sizeof *lane_ch,
          (int (*)(const void *, const void *))cmp_ll);
    for (size_t i = 0; i < n_lanes; i++) {
        int used[8] = {0};
        for (size_t j = 0; j < alloc->n; j++) used[alloc->v[j].target] = 1;
        for (size_t j = 0; j < n_reserved; j++)
            if (reserved[j] >= 0 && reserved[j] < 8) used[reserved[j]] = 1;
        int chosen = -1;
        if (lane_ch[i] >= 0 && lane_ch[i] < capacity && !used[lane_ch[i]])
            chosen = (int)lane_ch[i];
        else
            for (int ch = 0; ch < capacity; ch++)
                if (!used[ch]) { chosen = ch; break; }
        if (chosen >= 0) alloc_put(alloc, device, lane_ch[i], chosen);
    }
    if (alloc->n < n_lanes && !force) {
        snprintf(p->err, sizeof p->err,
                 "OPLL FM target capacity exceeded; force permits explicitly reported lane omission");
        free(units); free(lane_ch);
        return 1;
    }
    /* Voice resolution cache. */
    FmVoiceRow *resolved = calloc(b->n_voices ? b->n_voices : 1,
                                  sizeof *resolved);
    int *resolve_done = calloc(b->n_voices ? b->n_voices : 1,
                               sizeof *resolve_done);
    int lfo_needed = 0;
    static const int OPM_SLOTS[4] = {0, 2, 1, 3};
    static const int OPNA_OFFSETS[4] = {0, 8, 4, 12};

    for (size_t ui = 0; ui < n_units; ui++) {
        int unit_idx = units[ui];
        Unit *unit = &b->units[unit_idx];
        int ch = alloc_get(alloc, device, unit->channel);
        if (ch < 0) {
            loss_add(losses, "opll_fm_units_omitted_capacity");
            continue;
        }
        int bad_pitch = 0;
        {
            double hz;
            if (!pitch_at(&unit->pitch, unit->start, &hz) ||
                !isfinite(hz) || hz <= 0)
                bad_pitch = 1;
            for (size_t k = 0; k < unit->pitch.n && !bad_pitch; k++)
                if (unit->pitch.v[k].sample >= unit->start &&
                    unit->pitch.v[k].sample < unit->end &&
                    (!unit->pitch.v[k].has || !isfinite(unit->pitch.v[k].v) ||
                     unit->pitch.v[k].v <= 0))
                    bad_pitch = 1;
        }
        if (bad_pitch) {
            loss_add(losses, "opll_unknown_pitch_units_muted");
            continue;
        }
        int port = target_opm ? 0 : ch / 3;
        int local = target_opm ? ch : ch % 3;
        int opcode = target_opm ? 0x54 : 0x56 + port;
        /* times */
        int64_t *times = NULL;
        size_t n_times = 0, cap_times = 0;
        #define OF_ADD_TIME(v) do { \
            if (n_times == cap_times) { cap_times = cap_times ? cap_times * 2 : 32; \
                times = realloc(times, cap_times * sizeof *times); } \
            times[n_times++] = (int64_t)(v); } while (0)
        OF_ADD_TIME(unit->start);
        for (size_t k = 0; k < unit->pitch.n; k++)
            if (unit->pitch.v[k].sample >= unit->start &&
                unit->pitch.v[k].sample < unit->end)
                OF_ADD_TIME(unit->pitch.v[k].sample);
        for (size_t k = 0; k < unit->volume.n; k++)
            if (unit->volume.v[k].sample >= unit->start &&
                unit->volume.v[k].sample < unit->end)
                OF_ADD_TIME(unit->volume.v[k].sample);
        for (size_t k = 0; k < unit->voice.n; k++)
            if (unit->voice.v[k].sample >= unit->start &&
                unit->voice.v[k].sample < unit->end)
                OF_ADD_TIME(unit->voice.v[k].sample);
        qsort(times, n_times, sizeof *times, cmp_ll);
        {
            size_t w = 0;
            for (size_t k = 0; k < n_times; k++)
                if (k == 0 || times[k] != times[k - 1]) times[w++] = times[k];
            n_times = w;
        }
        #undef OF_ADD_TIME
        int prev_voice = -2;
        long prev_pms = -1, prev_ams = -1, prev_level = -1;
        int prev_pitch_has = -1;
        double prev_hz = 0;
        for (size_t ti = 0; ti < n_times; ti++) {
            int64_t sample = times[ti];
            int voice_idx = voice_at(&unit->voice, (uint64_t)sample);
            /* resolve */
            FmVoiceRow *row = NULL;
            if (voice_idx >= 0) {
                if (!resolve_done[voice_idx]) {
                    resolve_done[voice_idx] = 1;
                    FmVoiceRow *r = &resolved[voice_idx];
                    const JDValue *vp = perf_voice_params(p, voice_idx);
                    long long inst;
                    int has_inst = dom_has_int(vp, "instrument", &inst);
                    if (has_inst && inst && inst >= 0 && inst < 256 &&
                        table->by_index[inst].present) {
                        *r = table->by_index[inst];
                        r->present = 1;
                    } else if (has_inst && inst == 0) {
                        const JDValue *patch = jd_get(vp, "custom_patch");
                        long pb[8] = {0};
                        int any_none = 0;
                        size_t np = 0;
                        if (patch && patch->type == JD_ARRAY) {
                            np = patch->count;
                            for (size_t k = 0; k < np && k < 8; k++) {
                                if (patch->items[k]->type == JD_NULL) {
                                    any_none = 1;
                                    pb[k] = 0;
                                } else {
                                    pb[k] = (long)jd_int(patch->items[k], 0);
                                }
                            }
                        }
                        if (any_none)
                            loss_add(losses,
                                     "opll_custom_patch_bytes_unobserved");
                        PatchOp mod, car;
                        patch_op(&mod, pb[0], pb[2] >> 6, pb[2] & 63, 0,
                                 pb[4], pb[6]);
                        patch_op(&car, pb[1], pb[3] >> 6, 0, 1,
                                 pb[5], pb[7]);
                        r->present = 1;
                        r->fb = pb[3] & 7;
                        r->alg = 4;
                        r->pms = (mod.vib || car.vib) ? table->lfo_pms : 0;
                        r->ams = (mod.am || car.am) ? table->lfo_ams : 0;
                        slot4(&mod, mod.tl, 1, r->ops[0]);
                        slot4(&car, 0, 0, r->ops[1]);
                        static const long SILENT4[10] =
                            {1, 127, 0, 31, 0, 0, 0, 15, 0, 0};
                        memcpy(r->ops[2], SILENT4, sizeof SILENT4);
                        memcpy(r->ops[3], SILENT4, sizeof SILENT4);
                        r->trim = 0;
                    }
                }
                if (resolved[voice_idx].present) row = &resolved[voice_idx];
            }
            if (!row) {
                loss_add(losses, "opll_fm_missing_voice");
                continue;
            }
            long level_raw;
            int level_has = volume_at(&unit->volume, (uint64_t)sample,
                                      &level_raw);
            long level = level_has ? level_raw : 15;
            if (level < 0) level = 0;
            if (level > 15) level = 15;
            int state_changed = !(voice_idx == prev_voice &&
                                  row->pms == prev_pms &&
                                  row->ams == prev_ams);
            if (state_changed) {
                /* emit_voice */
                if (target_opm) {
                    rows_push3(rows, sample, -0.5, 0x54, 0x20 + ch,
                               (int)(0xC0 | (row->fb << 3) | row->alg),
                               device);
                    rows_push3(rows, sample, -0.5, 0x54, 0x38 + ch,
                               (int)((row->pms << 4) | row->ams), device);
                } else {
                    rows_push3(rows, sample, -0.5, opcode, 0xB0 + local,
                               (int)((row->fb << 3) | row->alg), device);
                    rows_push3(rows, sample, -0.5, opcode, 0xB4 + local,
                               (int)(0xC0 | (row->ams << 4) | row->pms),
                               device);
                }
                for (int logical = 0; logical < 4; logical++) {
                    const long *op = row->ops[logical];
                    long mul = op[0], tl = op[1], ks = op[2], ar = op[3];
                    long d1r = op[4], d2r = op[5], sl = op[6], rr = op[7];
                    long dt = op[8], am = op[9];
                    if (logical == 1) {
                        tl = (level << 2) + row->trim + melody_tl_offset;
                        if (tl < 0) tl = 0;
                        if (tl > 127) tl = 127;
                    }
                    if (target_opm) {
                        int off = OPM_SLOTS[logical] * 8 + ch;
                        rows_push3(rows, sample, -0.5, 0x54, 0x40 + off,
                                   (int)((dt << 4) | mul), device);
                        rows_push3(rows, sample, -0.5, 0x54, 0x60 + off,
                                   (int)tl, device);
                        rows_push3(rows, sample, -0.5, 0x54, 0x80 + off,
                                   (int)((ks << 6) | ar), device);
                        rows_push3(rows, sample, -0.5, 0x54, 0xA0 + off,
                                   (int)((am << 7) | d1r), device);
                        rows_push3(rows, sample, -0.5, 0x54, 0xC0 + off,
                                   (int)d2r, device);
                        rows_push3(rows, sample, -0.5, 0x54, 0xE0 + off,
                                   (int)((sl << 4) | rr), device);
                    } else {
                        int off = OPNA_OFFSETS[logical] + local;
                        rows_push3(rows, sample, -0.5, opcode, 0x30 + off,
                                   (int)((dt << 4) | mul), device);
                        rows_push3(rows, sample, -0.5, opcode, 0x40 + off,
                                   (int)tl, device);
                        rows_push3(rows, sample, -0.5, opcode, 0x50 + off,
                                   (int)((ks << 6) | ar), device);
                        rows_push3(rows, sample, -0.5, opcode, 0x60 + off,
                                   (int)((am << 7) | d1r), device);
                        rows_push3(rows, sample, -0.5, opcode, 0x70 + off,
                                   (int)d2r, device);
                        rows_push3(rows, sample, -0.5, opcode, 0x80 + off,
                                   (int)((sl << 4) | rr), device);
                        rows_push3(rows, sample, -0.5, opcode, 0x90 + off,
                                   0, device);
                    }
                }
                if (row->pms || row->ams) lfo_needed = 1;
            } else if (level != prev_level) {
                long tl = (level << 2) + row->trim + melody_tl_offset;
                if (tl < 0) tl = 0;
                if (tl > 127) tl = 127;
                if (target_opm)
                    rows_push3(rows, sample, -0.5, 0x54,
                               0x60 + OPM_SLOTS[1] * 8 + ch, (int)tl, device);
                else
                    rows_push3(rows, sample, -0.5, opcode,
                               0x40 + OPNA_OFFSETS[1] + local, (int)tl,
                               device);
            }
            double hz;
            int hz_has = pitch_at(&unit->pitch, (uint64_t)sample, &hz);
            int hz_changed = prev_pitch_has < 0 ||
                !(hz_has == prev_pitch_has && (!hz_has || hz == prev_hz));
            if (hz_changed && hz_has) {
                if (target_opm) {
                    int kc, kf;
                    opm_pitch(hz, target_clock, 1, &kc, &kf);
                    rows_push3(rows, sample, -0.5, 0x54, 0x28 + ch, kc,
                               device);
                    rows_push3(rows, sample, -0.5, 0x54, 0x30 + ch, kf,
                               device);
                } else {
                    int block, fnum;
                    opna_pitch(hz, target_clock, &block, &fnum);
                    rows_push3(rows, sample, -0.5, opcode, 0xA4 + local,
                               (block << 3) | (fnum >> 8), device);
                    rows_push3(rows, sample, -0.5, opcode, 0xA0 + local,
                               fnum & 255, device);
                }
            }
            prev_voice = voice_idx;
            prev_pms = row->pms;
            prev_ams = row->ams;
            prev_level = level;
            prev_pitch_has = hz_has ? 1 : 0;
            prev_hz = hz_has ? hz : 0;
        }
        /* key on: register 0x28 lives in port 0 for every channel
           (Python's key() emits it without a port). */
        if (target_opm)
            rows_push3(rows, (int64_t)unit->start, 0, 0x54, 8,
                       (15 << 3) | ch, device);
        else
            rows_push3(rows, (int64_t)unit->start, 0,
                       strcmp(target_chip, "opna") == 0 ? 0x56 : 0x52,
                       0x28, (15 << 4) | (ch % 3) | ((ch / 3) << 2),
                       device);
        /* key off */
        {
            const JDValue *uparams = perf_unit_params(p, unit_idx);
            const JDValue *term = jd_get(uparams, "termination");
            const char *term_s = term ? jd_string(term) : NULL;
            int held_loop = p->loop_sample >= 0 &&
                unit->end == b->end_sample && term_s &&
                strcmp(term_s, "source_observation_end") == 0;
            if (!held_loop) {
                double order = unit->end > unit->start ? -1 : 1;
                if (target_opm)
                    rows_push3(rows, (int64_t)unit->end, order, 0x54, 8,
                               ch, device);
                else
                    rows_push3(rows, (int64_t)unit->end, order,
                               strcmp(target_chip, "opna") == 0 ? 0x56 : 0x52,
                               0x28, (ch % 3) | ((ch / 3) << 2), device);
            }
        }
        free(times);
    }
    if (lfo_needed) {
        if (target_opm) {
            /* 19h bit 7 selects the latch: set for PMD, clear for
               AMD.  The bridge had the pair reversed until
               2026-12-18, so the fitted constants absorbed the
               swap; the preset JSON now writes PMD as the 16 the
               fitting really heard (make_presets.py records the
               history), and AMD returns to its intended 16. */
            rows_push3(rows, 0, -3, 0x54, 0x18, (int)table->lfo_lfrq, device);
            rows_push3(rows, 0, -3, 0x54, 0x19,
                       (int)(0x80 | table->lfo_pmd), device);
            rows_push3(rows, 0, -3, 0x54, 0x19, (int)table->lfo_amd, device);
            rows_push3(rows, 0, -3, 0x54, 0x1B, 0x02, device);
        } else {
            loss_add(losses, "opll_opna_lfo_depth_approximation");
            int rate = opna_lfo_rate(table->lfo_hz, target_clock);
            /* Rate only.  The YM2608 has no global LFO depth --
               depth is per-channel PMS/AMS, which the voices
               already carry -- and the 24h/25h writes that used
               to sit here were the OPM bridge's PMD/AMD pair
               copied across: on this chip those registers are
               timer A's value. */
            rows_push3(rows, 0, -3, 0x56, 0x22, 0x08 | rate, device);
        }
    }
    free(units);
    free(lane_ch);
    free(resolved);
    free(resolve_done);
    return 0;
}
