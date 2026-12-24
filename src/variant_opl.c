/*
 * variant_opl.c - Port of py/musical_opl_target.py: the Y8950
 * (MSX-AUDIO) FM and rhythm projection, plus the derived rhythm
 * table shared with the OPL3 rhythm projection.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "variant_internal.h"
#include "variant_tables.h"

static const int OFFSETS[9] = {0, 1, 2, 8, 9, 10, 16, 17, 18};
static const char *RHYTHM_FAMILIES[5] = {"BD", "SD", "TOM", "CYM", "HH"};
static const int RHYTHM_BIT[5] = {16, 8, 4, 2, 1};

static int family_index(const char *family) {
    for (int i = 0; i < 5; i++)
        if (strcmp(family, RHYTHM_FAMILIES[i]) == 0) return i;
    return -1;
}

static int rhythm_tl_reg(const char *family) {
    switch (family_index(family)) {
    case 0: return 0x53; /* BD */
    case 1: return 0x54; /* SD */
    case 2: return 0x52; /* TOM */
    case 3: return 0x55; /* CYM */
    case 4: return 0x51; /* HH */
    }
    return 0;
}

/* ---- derived rhythm table (data/presets/rhythm_opl_derived.json) */

typedef struct {
    int present;
    int channel;
    int has_mod, has_car;
    long mod[4], car[4];
    long fb_cnt;
    long tl_base, tl_att_ref;
    int has_pitch;
    long pitch_fnum, pitch_block;
    int has_partner;
    long partner_fnum, partner_block;
} DerivedVoice;

static DerivedVoice derived[5];
static int derived_loaded;

static void load_derived(void) {
    if (derived_loaded) return;
    derived_loaded = 1;
    JDValue *doc = jd_parse(json_rhythm_opl_derived);
    const JDValue *voices = jd_get(doc, "voices");
    if (!voices) return;
    for (int i = 0; i < 5; i++) {
        const JDValue *v = jd_get(voices, RHYTHM_FAMILIES[i]);
        if (!v) continue;
        DerivedVoice *d = &derived[i];
        d->present = 1;
        d->channel = (int)dom_int(v, "channel", 0);
        const JDValue *arr;
        arr = jd_get(v, "mod");
        if (arr && arr->type == JD_ARRAY && arr->count == 4) {
            d->has_mod = 1;
            for (int k = 0; k < 4; k++) d->mod[k] = jd_int(arr->items[k], 0);
        }
        arr = jd_get(v, "car");
        if (arr && arr->type == JD_ARRAY && arr->count == 4) {
            d->has_car = 1;
            for (int k = 0; k < 4; k++) d->car[k] = jd_int(arr->items[k], 0);
        }
        d->fb_cnt = dom_int(v, "fb_cnt", 0);
        d->tl_base = dom_int(v, "tl_base", 0);
        d->tl_att_ref = dom_int(v, "tl_att_ref", 0);
        arr = jd_get(v, "pitch");
        if (arr && arr->type == JD_ARRAY && arr->count == 2) {
            d->has_pitch = 1;
            d->pitch_fnum = jd_int(arr->items[0], 0);
            d->pitch_block = jd_int(arr->items[1], 0);
        }
        arr = jd_get(v, "partner_pitch");
        if (arr && arr->type == JD_ARRAY && arr->count == 2) {
            d->has_partner = 1;
            d->partner_fnum = jd_int(arr->items[0], 0);
            d->partner_block = jd_int(arr->items[1], 0);
        }
    }
}

long opl_rhythm_level(const char *family, long att) {
    load_derived();
    int i = family_index(family);
    if (i < 0 || !derived[i].present) {
        long v = att << 2;
        return v > 63 ? 63 : v;
    }
    long v = derived[i].tl_base + ((att - derived[i].tl_att_ref) << 2);
    if (v < 0) v = 0;
    if (v > 63) v = 63;
    return v;
}

/* _pitch of musical_opl_target (144 * 2**(19-block) form). */
static void opl_pitch(double hz, double clock, int *block, int *fnum) {
    for (int b = 0; b < 8; b++) {
        long f = py_round(hz * 144 * pow(2.0, 19 - b) / clock);
        if (f <= 1023) {
            *block = b;
            *fnum = (int)(f < 1 ? 1 : f);
            return;
        }
    }
    *block = 7;
    *fnum = 1023;
}

/* ---- shared run_units machinery ---------------------------------- */

typedef struct {
    int present;
    long fb;
    long ops[4][11];   /* up to 4 ops; opl uses 2 */
    int n_ops;
    long connection;
    long trim;
} OplRow;

typedef struct {
    Perf *p;
    VRows *rows;
    Losses *losses;
} OplCtx;

static void opl_emit(OplCtx *ctx, int unit, int device, int64_t sample,
                     double order, int reg, long value) {
    int dev = unit >= 0 ? ctx->p->b->units[unit].device : device;
    rows_push3(ctx->rows, sample, order, 0x5c, reg, (int)(value & 255), dev);
}

/* tl_of modes */
enum { TL_OPLL, TL_NATIVE };

static long opl_tl_of(const OplRow *row, int slot, const long *op,
                      int has_level, long level, int mode) {
    if (mode == TL_OPLL) {
        if (slot == 0) return op[6];
        long lv = has_level ? level : 15;
        if (lv < 0) lv = 0;
        if (lv > 15) lv = 15;
        long v = (lv << 2) + row->trim;
        if (v < 0) v = 0;
        if (v > 63) v = 63;
        return v;
    }
    long base = op[6];
    int carrier = row->connection ? (slot == 0 || slot == 1) : (slot == 1);
    if (carrier) {
        long lv = has_level ? level : 0;
        if (lv < 0) lv = 0;
        if (lv > 63) lv = 63;
        long v = base + lv;
        return v > 63 ? 63 : v;
    }
    return base;
}

static void opl_carrier_tl(OplCtx *ctx, int unit, int64_t sample, int ch,
                           const OplRow *row, int has_level, long level,
                           int mode) {
    if (mode == TL_OPLL) {
        long lv = has_level ? level : 15;
        if (lv < 0) lv = 0;
        if (lv > 15) lv = 15;
        long v = (lv << 2) + row->trim;
        if (v < 0) v = 0;
        if (v > 63) v = 63;
        opl_emit(ctx, unit, -1, sample, -0.5, 0x40 + OFFSETS[ch] + 3,
                 (row->ops[1][5] << 6) | v);
        return;
    }
    int slots[2];
    int n = 0;
    if (row->connection) { slots[n++] = 0; slots[n++] = 1; }
    else slots[n++] = 1;
    for (int k = 0; k < n; k++) {
        int slot = slots[k];
        const long *op = row->ops[slot];
        opl_emit(ctx, unit, -1, sample, -0.5,
                 0x40 + OFFSETS[ch] + 3 * slot,
                 (op[5] << 6) | opl_tl_of(row, slot, op, has_level, level,
                                          mode));
    }
}

static int opl_run_units(OplCtx *ctx, int device, int *units, size_t n_units,
                         OplRow *resolved, int *resolve_done,
                         int mode, const char *missing_loss,
                         Alloc *alloc, int force) {
    Perf *p = ctx->p;
    Builder *b = p->b;
    /* lanes sorted by channel (single device) */
    long *lane_ch = NULL;
    size_t n_lanes = 0, cap_lanes = 0;
    for (size_t i = 0; i < n_units; i++) {
        long ch = b->units[units[i]].channel;
        int seen = 0;
        for (size_t j = 0; j < n_lanes; j++) if (lane_ch[j] == ch) seen = 1;
        if (!seen) {
            if (n_lanes == cap_lanes) {
                cap_lanes = cap_lanes ? cap_lanes * 2 : 16;
                lane_ch = realloc(lane_ch, cap_lanes * sizeof *lane_ch);
            }
            lane_ch[n_lanes++] = ch;
        }
    }
    qsort(lane_ch, n_lanes, sizeof *lane_ch,
          (int (*)(const void *, const void *))cmp_ll);
    Alloc local = {0};
    for (size_t i = 0; i < n_lanes; i++) {
        int used[9] = {0};
        for (size_t j = 0; j < local.n; j++) used[local.v[j].target] = 1;
        for (size_t j = 0; j < alloc->n; j++) used[alloc->v[j].target] = 1;
        int chosen = -1;
        if (lane_ch[i] >= 0 && lane_ch[i] < 9 && !used[lane_ch[i]])
            chosen = (int)lane_ch[i];
        else
            for (int ch = 0; ch < 9; ch++)
                if (!used[ch]) { chosen = ch; break; }
        if (chosen >= 0) alloc_put(&local, device, lane_ch[i], chosen);
    }
    if (local.n < n_lanes && !force) {
        snprintf(p->err, sizeof p->err,
                 "Y8950 FM target capacity exceeded; force permits explicitly reported lane omission");
        alloc_free(&local);
        free(lane_ch);
        return 1;
    }
    for (size_t i = 0; i < local.n; i++)
        alloc_put(alloc, local.v[i].device, local.v[i].channel,
                  local.v[i].target);
    double clock = b->devices[device].clock_hz
        ? (double)b->devices[device].clock_hz : 3579545.0;

    for (size_t ui = 0; ui < n_units; ui++) {
        int unit_idx = units[ui];
        Unit *unit = &b->units[unit_idx];
        int ch = alloc_get(&local, device, unit->channel);
        if (ch < 0) {
            loss_add(ctx->losses, "opl_fm_units_omitted_capacity");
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
            loss_add(ctx->losses, missing_loss);
            continue;
        }
        int off = OFFSETS[ch];
        /* times */
        int64_t *times = NULL;
        size_t n_times = 0, cap_times = 0;
        #define OL_ADD_TIME(v) do { \
            if (n_times == cap_times) { cap_times = cap_times ? cap_times * 2 : 32; \
                times = realloc(times, cap_times * sizeof *times); } \
            times[n_times++] = (int64_t)(v); } while (0)
        OL_ADD_TIME(unit->start);
        for (size_t k = 0; k < unit->pitch.n; k++)
            if (unit->pitch.v[k].sample >= unit->start &&
                unit->pitch.v[k].sample < unit->end)
                OL_ADD_TIME(unit->pitch.v[k].sample);
        for (size_t k = 0; k < unit->volume.n; k++)
            if (unit->volume.v[k].sample >= unit->start &&
                unit->volume.v[k].sample < unit->end)
                OL_ADD_TIME(unit->volume.v[k].sample);
        for (size_t k = 0; k < unit->voice.n; k++)
            if (unit->voice.v[k].sample >= unit->start &&
                unit->voice.v[k].sample < unit->end)
                OL_ADD_TIME(unit->voice.v[k].sample);
        qsort(times, n_times, sizeof *times, cmp_ll);
        {
            size_t w = 0;
            for (size_t k = 0; k < n_times; k++)
                if (k == 0 || times[k] != times[k - 1]) times[w++] = times[k];
            n_times = w;
        }
        #undef OL_ADD_TIME
        int state_block = 0, state_fnum = 0, state_pitch = 0;
        int prev_voice = -2, prev_level_has = -1;
        long prev_level = 0;
        int prev_pitch_has = -1;
        double prev_hz = 0;
        for (size_t ti = 0; ti < n_times; ti++) {
            int64_t sample = times[ti];
            int voice_idx = voice_at(&unit->voice, (uint64_t)sample);
            OplRow *row = NULL;
            if (voice_idx >= 0 && resolve_done[voice_idx] &&
                resolved[voice_idx].present)
                row = &resolved[voice_idx];
            if (!row) {
                loss_add(ctx->losses, "opl_missing_voice");
                continue;
            }
            long level;
            int level_has = volume_at(&unit->volume, (uint64_t)sample,
                                      &level);
            double hz;
            int hz_has = pitch_at(&unit->pitch, (uint64_t)sample, &hz);
            if (voice_idx != prev_voice) {
                /* emit_voice */
                for (int slot = 0; slot < row->n_ops; slot++) {
                    const long *op = row->ops[slot];
                    int o = off + 3 * slot;
                    opl_emit(ctx, unit_idx, -1, sample, -0.5, 0x20 + o,
                             (op[0] << 7) | (op[1] << 6) | (op[2] << 5) |
                                 (op[3] << 4) | op[4]);
                    opl_emit(ctx, unit_idx, -1, sample, -0.5, 0x40 + o,
                             (op[5] << 6) | opl_tl_of(row, slot, op,
                                                      level_has, level,
                                                      mode));
                    opl_emit(ctx, unit_idx, -1, sample, -0.5, 0x60 + o,
                             (op[7] << 4) | op[8]);
                    opl_emit(ctx, unit_idx, -1, sample, -0.5, 0x80 + o,
                             (op[9] << 4) | op[10]);
                }
                opl_emit(ctx, unit_idx, -1, sample, -0.5, 0xc0 + ch,
                         row->fb << 1);
            } else if (!(level_has == prev_level_has &&
                         (!level_has || level == prev_level))) {
                opl_carrier_tl(ctx, unit_idx, sample, ch, row, level_has,
                               level, mode);
            }
            int hz_changed = prev_pitch_has < 0 ||
                !(hz_has == prev_pitch_has && (!hz_has || hz == prev_hz));
            if (hz_changed && hz_has) {
                int block, fnum;
                opl_pitch(hz, clock, &block, &fnum);
                state_block = block;
                state_fnum = fnum;
                state_pitch = 1;
                opl_emit(ctx, unit_idx, -1, sample, -0.5, 0xa0 + ch,
                         fnum & 255);
                opl_emit(ctx, unit_idx, -1, sample, -0.5, 0xb0 + ch,
                         (1 << 5) | (block << 2) | (fnum >> 8));
            }
            prev_voice = voice_idx;
            prev_level_has = level_has;
            prev_level = level;
            prev_pitch_has = hz_has ? 1 : 0;
            prev_hz = hz_has ? hz : 0;
        }
        if (state_pitch) {
            opl_emit(ctx, unit_idx, -1, (int64_t)unit->end,
                     unit->end > unit->start ? -1 : 1, 0xb0 + ch,
                     (state_block << 2) | (state_fnum >> 8));
        }
        free(times);
    }
    alloc_free(&local);
    free(lane_ch);
    return 0;
}

/* ---- rhythm ------------------------------------------------------- */

/* (sample, state[9 channels] of (fnum, block, has)) snapshots. */
typedef struct {
    int64_t sample;
    long fnum[9];
    long block[9];
    int has[9];
} PitchSnap;

static PitchSnap *opll_rhythm_pitches(Perf *p, int device, size_t *n_out) {
    Builder *b = p->b;
    PitchSnap *out = NULL;
    size_t n = 0, cap = 0;
    long fnum[9] = {0}, block[9] = {0};
    int has[9] = {0};
    for (size_t i = 0; i < b->n_controls; i++) {
        const Control *c = &b->controls[i];
        if (c->device != device) continue;
        const JDValue *cp = perf_control_params(p, (int)i);
        if (strcmp(c->kind, "opll_pitch_low") == 0) {
            long ch = c->channel;
            if (ch >= 0 && ch < 9) {
                fnum[ch] = dom_int(cp, "fnum_low", 0) |
                    (has[ch] ? (fnum[ch] & 0x100) : 0);
                has[ch] = 1;
            }
        } else if (strcmp(c->kind, "opll_pitch_high") == 0) {
            long ch = c->channel;
            if (ch >= 0 && ch < 9) {
                fnum[ch] = (has[ch] ? (fnum[ch] & 0xff) : 0) |
                    (dom_int(cp, "fnum_high", 0) << 8);
                block[ch] = dom_int(cp, "block", 0);
                has[ch] = 1;
            }
        }
        if (n == cap) {
            cap = cap ? cap * 2 : 32;
            out = realloc(out, cap * sizeof *out);
        }
        out[n].sample = (int64_t)c->sample;
        memcpy(out[n].fnum, fnum, sizeof fnum);
        memcpy(out[n].block, block, sizeof block);
        memcpy(out[n].has, has, sizeof has);
        n++;
    }
    *n_out = n;
    return out;
}

static void rhythm_template(OplCtx *ctx, int device) {
    load_derived();
    /* composed template: ch -> {fb_cnt, mod quad, car quad} */
    for (int ch = 6; ch <= 8; ch++) {
        long fb_cnt = 0;
        const long *mod = NULL, *car = NULL;
        for (int i = 0; i < 5; i++) {
            if (!derived[i].present || derived[i].channel != ch) continue;
            if (derived[i].has_mod) mod = derived[i].mod;
            if (derived[i].has_car) car = derived[i].car;
            if (derived[i].fb_cnt) fb_cnt = derived[i].fb_cnt;
        }
        int off = OFFSETS[ch];
        const long *quads[2] = {mod, car};
        for (int slot = 0; slot < 2; slot++) {
            const long *q = quads[slot];
            if (!q) continue;
            int o = off + 3 * slot;
            opl_emit(ctx, -1, device, 0, -2, 0x20 + o, q[0]);
            int reg40 = 0x40 + o;
            long tl = (reg40 == 0x53 || reg40 == 0x54 || reg40 == 0x52 ||
                       reg40 == 0x55 || reg40 == 0x51)
                ? 63 : (q[1] & 63);
            opl_emit(ctx, -1, device, 0, -2, 0x40 + o, (q[1] & 0xc0) | tl);
            opl_emit(ctx, -1, device, 0, -2, 0x60 + o, q[2]);
            opl_emit(ctx, -1, device, 0, -2, 0x80 + o, q[3]);
        }
        opl_emit(ctx, -1, device, 0, -2, 0xc0 + ch, fb_cnt);
    }
}

static void opll_hit_setup(OplCtx *ctx, int device, int perc,
                           PitchSnap *snaps, size_t n_snaps) {
    Perf *p = ctx->p;
    Builder *b = p->b;
    const Perc *e = &b->percs[perc];
    const char *family = e->family;
    int fi = family_index(family);
    if (e->volume.n == 0)
        loss_add(ctx->losses, "opll_rhythm_level_unobserved");
    for (size_t k = 0; k < e->volume.n; k++) {
        if (!e->volume.v[k].has) continue;
        opl_emit(ctx, -1, device, (int64_t)e->volume.v[k].sample, -0.5,
                 rhythm_tl_reg(family),
                 opl_rhythm_level(family, e->volume.v[k].v));
    }
    /* fixed pitches */
    struct { long ch, fnum, block; } fixed[2];
    int n_fixed = 0;
    if (fi == 1) { /* SD */
        fixed[n_fixed].ch = 7; fixed[n_fixed].fnum = 0; fixed[n_fixed].block = 0;
        n_fixed++;
    } else if (fi >= 0 && derived[fi].present) {
        if (derived[fi].has_pitch) {
            fixed[n_fixed].ch = derived[fi].channel;
            fixed[n_fixed].fnum = derived[fi].pitch_fnum;
            fixed[n_fixed].block = derived[fi].pitch_block;
            n_fixed++;
        }
        if (derived[fi].has_partner) {
            fixed[n_fixed].ch = 7;
            fixed[n_fixed].fnum = derived[fi].partner_fnum;
            fixed[n_fixed].block = derived[fi].partner_block;
            n_fixed++;
        }
    }
    for (int k = 0; k < n_fixed; k++) {
        opl_emit(ctx, -1, device, (int64_t)e->start, -0.5,
                 0xa0 + (int)fixed[k].ch, fixed[k].fnum & 255);
        opl_emit(ctx, -1, device, (int64_t)e->start, -0.5,
                 0xb0 + (int)fixed[k].ch,
                 (fixed[k].block << 2) | (fixed[k].fnum >> 8));
    }
    long pitch_ch = fi == 0 ? 6 : fi == 2 ? 8 : -1;
    if (pitch_ch >= 0) {
        int covered = 0;
        for (int k = 0; k < n_fixed; k++)
            if (fixed[k].ch == pitch_ch) covered = 1;
        if (!covered) {
            long fnum = 0, block = 0;
            int has = 0;
            for (size_t k = 0; k < n_snaps; k++) {
                if (snaps[k].sample > (int64_t)e->start) break;
                if (snaps[k].has[pitch_ch]) {
                    fnum = snaps[k].fnum[pitch_ch];
                    block = snaps[k].block[pitch_ch];
                    has = 1;
                } else {
                    has = 0;
                }
            }
            if (!has) {
                loss_add(ctx->losses, "opll_rhythm_pitch_unobserved");
            } else {
                double clock = b->devices[device].clock_hz
                    ? (double)b->devices[device].clock_hz : 3579545.0;
                double hz = fnum * clock / 72 * pow(2.0, (double)block) /
                    pow(2.0, 19);
                int b2, f2;
                opl_pitch(hz, 3579545.0, &b2, &f2);
                opl_emit(ctx, -1, device, (int64_t)e->start, -0.5,
                         0xa0 + (int)pitch_ch, f2 & 255);
                opl_emit(ctx, -1, device, (int64_t)e->start, -0.5,
                         0xb0 + (int)pitch_ch, (b2 << 2) | (f2 >> 8));
            }
        }
    }
}

static void native_hit_setup(OplCtx *ctx, int device, int perc,
                             long *emitted, int *emitted_set) {
    Perf *p = ctx->p;
    Builder *b = p->b;
    const Perc *e = &b->percs[perc];
    long start_order = 0;
    int has_start_order = 0;
    if (e->n_cids) {
        start_order = b->controls[e->cids[0]].order;
        has_start_order = 1;
    }
    long registers[256];
    int reg_set[256] = {0};
    for (size_t i = 0; i < b->n_controls; i++) {
        const Control *c = &b->controls[i];
        if (c->device != device) continue;
        if (c->sample > e->start) break;
        if (c->sample == e->start && has_start_order &&
            c->order >= start_order)
            continue;
        uint8_t enc[4];
        size_t len = perf_encode_control(p, (int)i, enc);
        if (len >= 3) {
            registers[enc[1]] = enc[2];
            reg_set[enc[1]] = 1;
        }
    }
    for (int ch = 6; ch <= 8; ch++) {
        int off = OFFSETS[ch];
        int regs[11];
        int n_regs = 0;
        for (int group = 0; group < 4; group++) {
            int base = 0x20 + off + group * 0x20;
            regs[n_regs++] = base;
            regs[n_regs++] = base + 3;
        }
        regs[n_regs++] = 0xc0 + ch;
        regs[n_regs++] = 0xa0 + ch;
        regs[n_regs++] = 0xb0 + ch;
        for (int k = 0; k < n_regs; k++) {
            int reg = regs[k];
            if (!reg_set[reg]) continue;
            long value = registers[reg];
            if (reg == 0xb0 + ch) value &= 0x1f;
            if (!emitted_set[reg] || emitted[reg] != value) {
                opl_emit(ctx, -1, device, (int64_t)e->start, -0.5, reg,
                         value);
                emitted[reg] = value;
                emitted_set[reg] = 1;
            }
        }
    }
    for (size_t k = 0; k < e->volume.n; k++) {
        if (!e->volume.v[k].has) continue;
        int reg = rhythm_tl_reg(e->family);
        long value = e->volume.v[k].v;
        if (value > 63) value = 63;
        opl_emit(ctx, -1, device, (int64_t)e->volume.v[k].sample, -0.5,
                 reg, value);
        emitted[reg] = value;
        emitted_set[reg] = 1;
    }
}

typedef struct { int64_t sample; int is_start; int perc; } RhythmAction;

static RhythmAction *opl_action_ctx;

static int opl_action_idx_cmp(const void *a, const void *b) {
    size_t ia = *(const size_t *)a, ib = *(const size_t *)b;
    const RhythmAction *ra = &opl_action_ctx[ia];
    const RhythmAction *rb = &opl_action_ctx[ib];
    if (ra->sample != rb->sample) return ra->sample < rb->sample ? -1 : 1;
    if (ra->is_start != rb->is_start)
        return ra->is_start < rb->is_start ? -1 : 1;
    return ia < ib ? -1 : ia > ib;
}

static void opl_project_rhythm(OplCtx *ctx, int device) {
    Perf *p = ctx->p;
    Builder *b = p->b;
    int is_opll = strcmp(b->devices[device].chip, "opll") == 0;
    RhythmAction *actions = NULL;
    size_t n_actions = 0, cap_actions = 0;
    int any = 0;
    for (size_t i = 0; i < b->n_percs; i++) {
        const Perc *e = &b->percs[i];
        if (e->device != device) continue;
        any = 1;
        if (family_index(e->family) < 0) {
            loss_add(ctx->losses, "opl_rhythm_family_unmapped");
            continue;
        }
        int64_t stop = e->has_stop ? (int64_t)e->stop
            : ((int64_t)e->start + 735 < (int64_t)b->end_sample
                   ? (int64_t)e->start + 735 : (int64_t)b->end_sample);
        if (n_actions + 2 > cap_actions) {
            cap_actions = cap_actions ? cap_actions * 2 : 32;
            actions = realloc(actions, cap_actions * sizeof *actions);
        }
        actions[n_actions].sample = (int64_t)e->start;
        actions[n_actions].is_start = 1;
        actions[n_actions].perc = (int)i;
        n_actions++;
        actions[n_actions].sample = stop;
        actions[n_actions].is_start = 0;
        actions[n_actions].perc = (int)i;
        n_actions++;
    }
    if (!any) {
        free(actions);
        return;
    }
    /* stable sort by (sample, is_start): qsort is not stable, so
       decorate with the original index */
    {
        size_t *idx = malloc((n_actions ? n_actions : 1) * sizeof *idx);
        for (size_t i = 0; i < n_actions; i++) idx[i] = i;
        /* simple stable sort by insertion on the small action list
           is too slow for rhythm-heavy songs; use a merge sort via
           qsort on a struct copy with sequence */
        RhythmAction *copy = malloc((n_actions ? n_actions : 1) *
                                    sizeof *copy);
        memcpy(copy, actions, n_actions * sizeof *copy);
        opl_action_ctx = copy;
        qsort(idx, n_actions, sizeof *idx, opl_action_idx_cmp);
        for (size_t i = 0; i < n_actions; i++) actions[i] = copy[idx[i]];
        free(idx);
        free(copy);
    }
    PitchSnap *snaps = NULL;
    size_t n_snaps = 0;
    if (is_opll) {
        rhythm_template(ctx, device);
        snaps = opll_rhythm_pitches(p, device, &n_snaps);
    }
    long emitted[256] = {0};
    int emitted_set[256] = {0};
    long mask = 0;
    for (size_t k = 0; k < n_actions; k++) {
        const Perc *e = &b->percs[actions[k].perc];
        int bit = RHYTHM_BIT[family_index(e->family)];
        if (actions[k].is_start) {
            if (is_opll)
                opll_hit_setup(ctx, device, actions[k].perc, snaps, n_snaps);
            else
                native_hit_setup(ctx, device, actions[k].perc, emitted,
                                 emitted_set);
            mask |= bit;
        } else {
            mask &= ~bit;
        }
        opl_emit(ctx, -1, device, actions[k].sample, 0, 0xbd, 0xe0 | mask);
    }
    free(snaps);
    free(actions);
}

/* ---- project_opl_fm ------------------------------------------------ */

int project_opl_fm(Perf *p, int force, VRows *rows, Losses *losses,
                   Alloc *alloc) {
    Builder *b = p->b;
    OplCtx ctx = { p, rows, losses };
    load_derived();
    /* OPLL melody */
    int opll_device = -1, n_opll = 0;
    int y8950_device = -1, n_y8950 = 0;
    for (size_t i = 0; i < b->n_devices; i++) {
        if (strcmp(b->devices[i].chip, "opll") == 0) {
            if (opll_device < 0) opll_device = (int)i;
            n_opll++;
        }
        if (strcmp(b->devices[i].chip, "y8950") == 0) {
            if (y8950_device < 0) y8950_device = (int)i;
            n_y8950++;
        }
    }
    OplRow *resolved = calloc(b->n_voices ? b->n_voices : 1,
                              sizeof *resolved);
    int *resolve_done = calloc(b->n_voices ? b->n_voices : 1,
                               sizeof *resolve_done);
    if (opll_device >= 0) {
        if (n_opll > 1)
            loss_add(losses, "second_opll_device_melody_not_fm_projected");
        /* y8950 preset table */
        static JDValue *tdoc;
        static OplRow trow[256];
        if (!tdoc) {
            tdoc = jd_parse(json_opll_to_y8950);
            static const char *FIELDS[11] =
                {"am", "vib", "egt", "ksr", "mul", "ksl", "tl",
                 "ar", "dr", "sl", "rr"};
            const JDValue *voices = jd_get(tdoc, "voices");
            if (voices && voices->type == JD_ARRAY) {
                for (size_t i = 0; i < voices->count; i++) {
                    const JDValue *v = voices->items[i];
                    long index = dom_int(v, "index", -1);
                    if (index < 0 || index >= 256) continue;
                    OplRow *r = &trow[index];
                    r->present = 1;
                    r->fb = dom_int(v, "fb", 0);
                    r->n_ops = 2;
                    r->trim = dom_int(v, "level_trim_tl", 0);
                    const JDValue *ops = jd_get(v, "ops");
                    for (int o = 0; o < 2; o++) {
                        const JDValue *op = (ops && ops->type == JD_ARRAY &&
                                             o < (int)ops->count)
                            ? ops->items[o] : NULL;
                        for (int f = 0; f < 11; f++)
                            r->ops[o][f] = op ? dom_int(op, FIELDS[f], 0) : 0;
                    }
                }
            }
        }
        for (size_t vi = 0; vi < b->n_voices; vi++) {
            if (b->voices[vi].device != opll_device) continue;
            resolve_done[vi] = 1;
            const JDValue *vp = perf_voice_params(p, (int)vi);
            long long inst;
            OplRow *r = &resolved[vi];
            if (dom_has_int(vp, "instrument", &inst) && inst && inst >= 0 &&
                inst < 256 && trow[inst].present) {
                *r = trow[inst];
            } else if (dom_has_int(vp, "instrument", &inst) && inst == 0) {
                const JDValue *patch = jd_get(vp, "custom_patch");
                long pb[8] = {0};
                int any_none = 0;
                if (patch && patch->type == JD_ARRAY) {
                    for (size_t k = 0; k < patch->count && k < 8; k++) {
                        if (patch->items[k]->type == JD_NULL) any_none = 1;
                        else pb[k] = (long)jd_int(patch->items[k], 0);
                    }
                }
                if (any_none)
                    loss_add(losses, "opll_custom_patch_bytes_unobserved");
                /* _decode_patch + _identity_op */
                static const int KSL_REFRAME[4] = {0, 2, 1, 3};
                struct { long b0, ksl, tl; int tl_none; long ad, sr; } po[2];
                po[0].b0 = pb[0]; po[0].ksl = pb[2] >> 6;
                po[0].tl = pb[2] & 63; po[0].tl_none = 0;
                po[0].ad = pb[4]; po[0].sr = pb[6];
                po[1].b0 = pb[1]; po[1].ksl = pb[3] >> 6;
                po[1].tl = 0; po[1].tl_none = 1;
                po[1].ad = pb[5]; po[1].sr = pb[7];
                r->present = 1;
                r->fb = pb[3] & 7;
                r->n_ops = 2;
                r->trim = 0;
                for (int o = 0; o < 2; o++) {
                    long *op = r->ops[o];
                    op[0] = (po[o].b0 >> 7) & 1;
                    op[1] = (po[o].b0 >> 6) & 1;
                    op[2] = (po[o].b0 >> 5) & 1;
                    op[3] = (po[o].b0 >> 4) & 1;
                    op[4] = po[o].b0 & 15;
                    op[5] = KSL_REFRAME[po[o].ksl & 3];
                    op[6] = po[o].tl_none ? 0 : po[o].tl;
                    op[7] = po[o].ad >> 4;
                    op[8] = po[o].ad & 15;
                    op[9] = po[o].sr >> 4;
                    op[10] = po[o].sr & 15;
                }
            }
        }
        int *units = NULL;
        size_t n_units = 0, cap_units = 0;
        for (size_t i = 0; i < b->n_units; i++) {
            const Unit *u = &b->units[i];
            if (u->device == opll_device &&
                strcmp(unit_section(u), "fm") == 0) {
                if (n_units == cap_units) {
                    cap_units = cap_units ? cap_units * 2 : 32;
                    units = realloc(units, cap_units * sizeof *units);
                }
                units[n_units++] = (int)i;
            }
        }
        int rc = opl_run_units(&ctx, opll_device, units, n_units, resolved,
                               resolve_done, TL_OPLL,
                               "opll_unknown_pitch_units_muted", alloc,
                               force);
        free(units);
        if (rc) {
            free(resolved); free(resolve_done);
            return 1;
        }
        opl_project_rhythm(&ctx, opll_device);
    }
    if (y8950_device >= 0) {
        if (n_y8950 > 1)
            loss_add(losses, "second_y8950_device_omitted");
        memset(resolved, 0, b->n_voices * sizeof *resolved);
        memset(resolve_done, 0, b->n_voices * sizeof *resolve_done);
        for (size_t vi = 0; vi < b->n_voices; vi++) {
            if (b->voices[vi].device != y8950_device) continue;
            resolve_done[vi] = 1;
            const JDValue *vp = perf_voice_params(p, (int)vi);
            const JDValue *ops = jd_get(vp, "operators");
            if (!ops || ops->type != JD_ARRAY) continue;
            OplRow *r = &resolved[vi];
            r->present = 1;
            r->fb = dom_int(vp, "feedback", 0);
            r->connection = dom_int(vp, "connection", 0);
            r->n_ops = (int)ops->count;
            if (r->n_ops > 4) r->n_ops = 4;
            static const char *FIELDS[11] =
                {"am", "vib", "egt", "ksr", "multiple", "key_scale",
                 "total_level", "attack", "decay", "sustain_level",
                 "release"};
            for (int o = 0; o < r->n_ops; o++) {
                const JDValue *op = ops->items[o];
                for (int f = 0; f < 11; f++)
                    r->ops[o][f] = dom_int(op, FIELDS[f], 0);
            }
        }
        int *units = NULL;
        size_t n_units = 0, cap_units = 0;
        for (size_t i = 0; i < b->n_units; i++) {
            const Unit *u = &b->units[i];
            if (u->device == y8950_device &&
                strcmp(unit_section(u), "fm") == 0) {
                if (n_units == cap_units) {
                    cap_units = cap_units ? cap_units * 2 : 32;
                    units = realloc(units, cap_units * sizeof *units);
                }
                units[n_units++] = (int)i;
            }
        }
        int rc = opl_run_units(&ctx, y8950_device, units, n_units, resolved,
                               resolve_done, TL_NATIVE,
                               "y8950_unknown_pitch_units_muted", alloc,
                               force);
        free(units);
        if (rc) {
            free(resolved); free(resolve_done);
            return 1;
        }
        opl_project_rhythm(&ctx, y8950_device);
    }
    free(resolved);
    free(resolve_done);
    return 0;
}
