/*
 * variant_opl3.c - Port of py/musical_opl3_target.py: the YMF262
 * FM projection and the OPL3 rhythm unit projections.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "variant_internal.h"
#include "variant_tables.h"

static const int OFFSETS[9] = {0, 1, 2, 8, 9, 10, 16, 17, 18};
static const char *FAMILIES[5] = {"BD", "SD", "TOM", "CYM", "HH"};
static const int BITS[5] = {16, 8, 4, 2, 1};
static const int TL_REG[5] = {0x53, 0x54, 0x52, 0x55, 0x51};
static const int TL_SHIFT[5] = {-51, -53, -43, -29, -27};
/* No whole-lane correction by default (owner, 2026-12-19): the
   16-step pull of 2026-11-24 came off with the other rhythm
   lanes, while the kit's internal balance above stays, because
   that balance is the kit itself.  The offset lives on Perf
   (--v-offset-opl3-rhythm, default 0); 16 restores the old
   level.  Only OPLL percussion passes through it. */

static int family_index(const char *family) {
    for (int i = 0; i < 5; i++)
        if (strcmp(family, FAMILIES[i]) == 0) return i;
    return -1;
}

/* _pitch of musical_opl3_target (288 * 2**(20-block) form). */
static void opl3_pitch(double hz, double clock, int *block, int *fnum) {
    for (int b = 0; b < 8; b++) {
        long f = py_round(hz * 288 * pow(2.0, 20 - b) / clock);
        if (f <= 1023) {
            *block = b;
            *fnum = (int)(f < 1 ? 1 : f);
            return;
        }
    }
    *block = 7;
    *fnum = 1023;
}

typedef struct {
    Perf *p;
    VRows *rows;
    Losses *losses;
} O3Ctx;

static void o3_emit(O3Ctx *ctx, int unit, int device, int64_t sample,
                    double order, int ch, int reg, long value) {
    int dev = unit >= 0 ? ctx->p->b->units[unit].device : device;
    rows_push3(ctx->rows, sample, order, ch >= 9 ? 0x5f : 0x5e, reg,
               (int)(value & 255), dev);
}

static void o3_emit_setup(O3Ctx *ctx, int reg, long value, int bank) {
    rows_push3(ctx->rows, 0, -2, bank ? 0x5f : 0x5e, reg,
               (int)(value & 255), -1);
}

/* Resolved voice row: (fb, ops[12] x n, connection, left, right). */
typedef struct {
    int present;
    long fb;
    long ops[4][12];
    int n_ops;
    long connection;
    long left, right;
} O3Row;

static int carriers_of(const O3Row *row, int *out) {
    if (row->n_ops == 4) {
        if (row->connection == 3) {
            out[0] = 1; out[1] = 2; out[2] = 3;
            return 3;
        }
        out[0] = 3;
        return 1;
    }
    if (row->connection) {
        out[0] = 0; out[1] = 1;
        return 2;
    }
    out[0] = 1;
    return 1;
}

enum { TL3_NATIVE, TL3_OPLL };

static long o3_tl_of(const O3Row *row, int slot, const long *op,
                     int has_level, long level, int mode, long anchor) {
    if (mode == TL3_OPLL) {
        int carriers[3];
        int n = carriers_of(row, carriers);
        int is_carrier = 0;
        for (int k = 0; k < n; k++) if (carriers[k] == slot) is_carrier = 1;
        if (is_carrier) {
            long att = 0;
            if (has_level) {
                long d = level - anchor;
                att = 4 * (d > 0 ? d : 0);
            }
            long v = op[6] + att;
            return v > 63 ? 63 : v;
        }
        return op[6];
    }
    long base = op[6];
    int carriers[3];
    int n = carriers_of(row, carriers);
    int is_carrier = 0;
    for (int k = 0; k < n; k++) if (carriers[k] == slot) is_carrier = 1;
    if (is_carrier) {
        long lv = has_level ? level : 0;
        if (lv < 0) lv = 0;
        if (lv > 63) lv = 63;
        long v = base + lv;
        return v > 63 ? 63 : v;
    }
    return base;
}

static void o3_carrier_tl(O3Ctx *ctx, int unit, int64_t sample, int ch,
                          const O3Row *row, int has_level, long level,
                          int mode, long anchor) {
    int carriers[3];
    int n = carriers_of(row, carriers);
    for (int k = 0; k < n; k++) {
        int slot = carriers[k];
        const long *op = row->ops[slot];
        int owner, oslot;
        if (row->n_ops == 4) {
            if (slot % 2 == 0) { owner = ch; oslot = slot / 2; }
            else { owner = ch + 3; oslot = slot / 2; }
        } else {
            owner = ch;
            oslot = slot;
        }
        o3_emit(ctx, unit, -1, sample, -0.5, owner,
                0x40 + OFFSETS[owner % 9] + 3 * oslot,
                (op[5] << 6) | o3_tl_of(row, slot, op, has_level, level,
                                        mode, anchor));
    }
}

static int o3_run_units(O3Ctx *ctx, int device, int *units, size_t n_units,
                        O3Row *resolved, int *resolve_done,
                        const int *fixed, int mode,
                        const long *anchors,
                        const char *missing_loss, Alloc *alloc,
                        int *reserved, int force) {
    Perf *p = ctx->p;
    Builder *b = p->b;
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
    for (size_t li = 0; li < n_lanes; li++) {
        long lane = lane_ch[li];
        int fixed_ch = -1;
        if (fixed) {
            for (size_t i = 0; i < n_units; i++)
                if (b->units[units[i]].channel == lane &&
                    fixed[units[i]] >= 0)
                    fixed_ch = fixed[units[i]];
        }
        if (fixed_ch >= 0) {
            alloc_put(&local, device, lane, fixed_ch);
            continue;
        }
        /* width from the first unit's voice at its start */
        int width = 1;
        for (size_t i = 0; i < n_units; i++) {
            const Unit *u = &b->units[units[i]];
            if (u->channel != lane) continue;
            int vi = voice_at(&u->voice, u->start);
            if (vi >= 0) {
                const JDValue *vp = perf_voice_params(p, vi);
                const JDValue *ops = jd_get(vp, "operators");
                if (ops && ops->type == JD_ARRAY && ops->count == 4)
                    width = 2;
            }
            break;
        }
        int chosen = -1;
        for (int ch = 0; ch < 18; ch++) {
            int used = reserved[ch];
            for (size_t j = 0; j < local.n; j++)
                if (local.v[j].target == ch) used = 1;
            if (used) continue;
            if (width == 2) {
                if (!(ch % 9 == 0 || ch % 9 == 1 || ch % 9 == 2)) continue;
                int used3 = reserved[ch + 3];
                for (size_t j = 0; j < local.n; j++)
                    if (local.v[j].target == ch + 3) used3 = 1;
                if (used3) continue;
            }
            chosen = ch;
            break;
        }
        if (chosen >= 0) {
            alloc_put(&local, device, lane, chosen);
            if (width == 2) reserved[chosen + 3] = 1;
        }
    }
    if (local.n < n_lanes && !force) {
        snprintf(p->err, sizeof p->err,
                 "YMF262 FM target capacity exceeded; force permits explicitly reported lane omission");
        alloc_free(&local);
        free(lane_ch);
        return 1;
    }
    for (size_t i = 0; i < local.n; i++)
        alloc_put(alloc, local.v[i].device, local.v[i].channel,
                  local.v[i].target);

    for (size_t ui = 0; ui < n_units; ui++) {
        int unit_idx = units[ui];
        Unit *unit = &b->units[unit_idx];
        int ch = alloc_get(&local, device, unit->channel);
        if (ch < 0) {
            loss_add(ctx->losses, "opl3_fm_units_omitted_capacity");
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
        long anchor = anchors ? anchors[ui] : 0;
        int64_t *times = NULL;
        size_t n_times = 0, cap_times = 0;
        #define O3_ADD_TIME(v) do { \
            if (n_times == cap_times) { cap_times = cap_times ? cap_times * 2 : 32; \
                times = realloc(times, cap_times * sizeof *times); } \
            times[n_times++] = (int64_t)(v); } while (0)
        O3_ADD_TIME(unit->start);
        for (size_t k = 0; k < unit->pitch.n; k++)
            if (unit->pitch.v[k].sample >= unit->start &&
                unit->pitch.v[k].sample < unit->end)
                O3_ADD_TIME(unit->pitch.v[k].sample);
        for (size_t k = 0; k < unit->volume.n; k++)
            if (unit->volume.v[k].sample >= unit->start &&
                unit->volume.v[k].sample < unit->end)
                O3_ADD_TIME(unit->volume.v[k].sample);
        for (size_t k = 0; k < unit->voice.n; k++)
            if (unit->voice.v[k].sample >= unit->start &&
                unit->voice.v[k].sample < unit->end)
                O3_ADD_TIME(unit->voice.v[k].sample);
        qsort(times, n_times, sizeof *times, cmp_ll);
        {
            size_t w = 0;
            for (size_t k = 0; k < n_times; k++)
                if (k == 0 || times[k] != times[k - 1]) times[w++] = times[k];
            n_times = w;
        }
        #undef O3_ADD_TIME
        int state_block = 0, state_fnum = 0, state_pitch = 0;
        int prev_voice = -2, prev_level_has = -1;
        long prev_level = 0;
        int prev_pitch_has = -1;
        double prev_hz = 0;
        for (size_t ti = 0; ti < n_times; ti++) {
            int64_t sample = times[ti];
            int voice_idx = voice_at(&unit->voice, (uint64_t)sample);
            O3Row *row = NULL;
            if (voice_idx >= 0 && resolve_done[voice_idx] &&
                resolved[voice_idx].present)
                row = &resolved[voice_idx];
            if (!row) {
                loss_add(ctx->losses, "opl3_missing_voice");
                continue;
            }
            long level;
            int level_has = volume_at(&unit->volume, (uint64_t)sample,
                                      &level);
            double hz;
            int hz_has = pitch_at(&unit->pitch, (uint64_t)sample, &hz);
            if (voice_idx != prev_voice) {
                int four = row->n_ops == 4;
                for (int slot = 0; slot < row->n_ops; slot++) {
                    const long *op = row->ops[slot];
                    int owner, oslot;
                    if (four) {
                        if (slot % 2 == 0) { owner = ch; oslot = slot / 2; }
                        else { owner = ch + 3; oslot = slot / 2; }
                    } else {
                        owner = ch;
                        oslot = slot;
                    }
                    int off = OFFSETS[owner % 9] + 3 * oslot;
                    o3_emit(ctx, unit_idx, -1, sample, -0.5, owner,
                            0x20 + off,
                            (op[0] << 7) | (op[1] << 6) | (op[2] << 5) |
                                (op[3] << 4) | op[4]);
                    o3_emit(ctx, unit_idx, -1, sample, -0.5, owner,
                            0x40 + off,
                            (op[5] << 6) | o3_tl_of(row, slot, op, level_has,
                                                    level, mode, anchor));
                    o3_emit(ctx, unit_idx, -1, sample, -0.5, owner,
                            0x60 + off, (op[7] << 4) | op[8]);
                    o3_emit(ctx, unit_idx, -1, sample, -0.5, owner,
                            0x80 + off, (op[9] << 4) | op[10]);
                    o3_emit(ctx, unit_idx, -1, sample, -0.5, owner,
                            0xe0 + off, op[11]);
                }
                if (four) {
                    long cnt_p = row->connection & 1;
                    long cnt_s = (row->connection >> 1) & 1;
                    o3_emit(ctx, unit_idx, -1, sample, -0.5, ch,
                            0xc0 + ch % 9,
                            (row->left << 5) | (row->right << 4) |
                                (row->fb << 1) | cnt_p);
                    o3_emit(ctx, unit_idx, -1, sample, -0.5, ch + 3,
                            0xc0 + (ch + 3) % 9,
                            (row->left << 5) | (row->right << 4) | cnt_s);
                } else {
                    o3_emit(ctx, unit_idx, -1, sample, -0.5, ch,
                            0xc0 + ch % 9,
                            (row->left << 5) | (row->right << 4) |
                                (row->fb << 1) | row->connection);
                }
            } else if (!(level_has == prev_level_has &&
                         (!level_has || level == prev_level))) {
                o3_carrier_tl(ctx, unit_idx, sample, ch, row, level_has,
                              level, mode, anchor);
            }
            int hz_changed = prev_pitch_has < 0 ||
                !(hz_has == prev_pitch_has && (!hz_has || hz == prev_hz));
            if (hz_changed && hz_has) {
                int block, fnum;
                opl3_pitch(hz, 14318180.0, &block, &fnum);
                state_block = block;
                state_fnum = fnum;
                state_pitch = 1;
                o3_emit(ctx, unit_idx, -1, sample, -0.5, ch,
                        0xa0 + ch % 9, fnum & 255);
                o3_emit(ctx, unit_idx, -1, sample, -0.5, ch,
                        0xb0 + ch % 9, (1 << 5) | (block << 2) | (fnum >> 8));
            }
            prev_voice = voice_idx;
            prev_level_has = level_has;
            prev_level = level;
            prev_pitch_has = hz_has ? 1 : 0;
            prev_hz = hz_has ? hz : 0;
        }
        if (state_pitch) {
            o3_emit(ctx, unit_idx, -1, (int64_t)unit->end,
                    unit->end > unit->start ? -1 : 1, ch,
                    0xb0 + ch % 9, (state_block << 2) | (state_fnum >> 8));
        }
        free(times);
    }
    alloc_free(&local);
    free(lane_ch);
    return 0;
}

/* ---- rhythm ------------------------------------------------------- */

typedef struct {
    int64_t sample;
    long fnum[9];
    long block[9];
    int has[9];
} O3Snap;

static O3Snap *o3_rhythm_pitches(Perf *p, int device, size_t *n_out) {
    Builder *b = p->b;
    O3Snap *out = NULL;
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

static void kit_quad(const long fields[11], long out[4]) {
    out[0] = (fields[0] << 7) | (fields[1] << 6) | (fields[2] << 5) |
        (fields[3] << 4) | fields[4];
    out[1] = (fields[5] << 6) | fields[6];
    out[2] = (fields[7] << 4) | fields[8];
    out[3] = (fields[9] << 4) | fields[10];
}

/* kit[op fields: am vib egt ksr mul ksl tl ar dr sl rr] per (ch, slot).
   The 2026-12-19 re-match: the November kit sat on fixed channel
   pitches because an earlier measurement swept the wrong channel
   and concluded only TOM depends on pitch.  All five instruments
   move with pitch, so the multipliers below make the source Hz
   land as themselves and the envelopes were re-matched against
   fresh IKAOPLL hits; the levels did not move. */
static const long RHYTHM_KIT[3][2][11] = {
    { {0, 1, 1, 1, 1, 0, 50, 14, 9, 1, 3},
      {0, 0, 0, 0, 1, 0, 0, 13, 8, 6, 14} },
    { {0, 0, 0, 0, 1, 0, 0, 15, 8, 15, 7},
      {0, 0, 0, 0, 7, 0, 0, 15, 8, 15, 7} },
    { {0, 0, 0, 0, 5, 0, 0, 15, 8, 6, 9},
      {0, 0, 0, 1, 1, 0, 24, 15, 9, 5, 5} },
};
static const int RHYTHM_KIT_FB_CNT[3] = {10, 15, 3};

static void o3_rhythm_template(O3Ctx *ctx, int device) {
    for (int ch = 6; ch <= 8; ch++) {
        int off = OFFSETS[ch];
        for (int slot = 0; slot < 2; slot++) {
            long q[4];
            kit_quad(RHYTHM_KIT[ch - 6][slot], q);
            int o = off + 3 * slot;
            o3_emit(ctx, -1, device, 0, -2, ch, 0x20 + o, q[0]);
            int reg40 = 0x40 + o;
            long tl = (reg40 == 0x53 || reg40 == 0x54 || reg40 == 0x52 ||
                       reg40 == 0x55 || reg40 == 0x51)
                ? 63 : (q[1] & 63);
            o3_emit(ctx, -1, device, 0, -2, ch, 0x40 + o, (q[1] & 0xc0) | tl);
            o3_emit(ctx, -1, device, 0, -2, ch, 0x60 + o, q[2]);
            o3_emit(ctx, -1, device, 0, -2, ch, 0x80 + o, q[3]);
        }
        o3_emit(ctx, -1, device, 0, -2, ch, 0xc0 + ch,
                RHYTHM_KIT_FB_CNT[ch - 6] | 0x30);
    }
    /* No-observation defaults; a song with observed rhythm pitches
       overwrites all three channels at its first hit. */
    static const double PITCH_HZ[3] = {109.2, 127.4, 42.5};
    for (int ch = 6; ch <= 8; ch++) {
        int block, fnum;
        opl3_pitch(PITCH_HZ[ch - 6], 14318180.0, &block, &fnum);
        o3_emit(ctx, -1, device, 0, -2, ch, 0xa0 + ch, fnum & 255);
        o3_emit(ctx, -1, device, 0, -2, ch, 0xb0 + ch,
                (block << 2) | (fnum >> 8));
    }
}

typedef struct { int64_t sample; int is_start; int perc; } O3Action;

static O3Action *o3_action_ctx;

static int o3_action_idx_cmp(const void *a, const void *b) {
    size_t ia = *(const size_t *)a, ib = *(const size_t *)b;
    const O3Action *ra = &o3_action_ctx[ia];
    const O3Action *rb = &o3_action_ctx[ib];
    if (ra->sample != rb->sample) return ra->sample < rb->sample ? -1 : 1;
    if (ra->is_start != rb->is_start)
        return ra->is_start < rb->is_start ? -1 : 1;
    return ia < ib ? -1 : ia > ib;
}

static O3Action *build_actions(Perf *p, int device, Losses *losses,
                               size_t *n_out) {
    Builder *b = p->b;
    O3Action *actions = NULL;
    size_t n = 0, cap = 0;
    for (size_t i = 0; i < b->n_percs; i++) {
        const Perc *e = &b->percs[i];
        if (e->device != device) continue;
        if (family_index(e->family) < 0) {
            loss_add(losses, "opl3_rhythm_family_unmapped");
            continue;
        }
        int64_t stop = e->has_stop ? (int64_t)e->stop
            : ((int64_t)e->start + 735 < (int64_t)b->end_sample
                   ? (int64_t)e->start + 735 : (int64_t)b->end_sample);
        if (n + 2 > cap) {
            cap = cap ? cap * 2 : 32;
            actions = realloc(actions, cap * sizeof *actions);
        }
        actions[n].sample = (int64_t)e->start;
        actions[n].is_start = 1;
        actions[n].perc = (int)i;
        n++;
        actions[n].sample = stop;
        actions[n].is_start = 0;
        actions[n].perc = (int)i;
        n++;
    }
    if (n > 1) {
        size_t *idx = malloc(n * sizeof *idx);
        for (size_t i = 0; i < n; i++) idx[i] = i;
        O3Action *copy = malloc(n * sizeof *copy);
        memcpy(copy, actions, n * sizeof *copy);
        o3_action_ctx = copy;
        qsort(idx, n, sizeof *idx, o3_action_idx_cmp);
        for (size_t i = 0; i < n; i++) actions[i] = copy[idx[i]];
        free(idx);
        free(copy);
    }
    *n_out = n;
    return actions;
}

static void o3_project_opll_rhythm(O3Ctx *ctx, int device) {
    Perf *p = ctx->p;
    Builder *b = p->b;
    int any = 0;
    for (size_t i = 0; i < b->n_percs; i++)
        if (b->percs[i].device == device) any = 1;
    if (!any) return;
    o3_rhythm_template(ctx, device);
    size_t n_snaps = 0;
    O3Snap *snaps = o3_rhythm_pitches(p, device, &n_snaps);
    size_t n_actions = 0;
    O3Action *actions = build_actions(p, device, ctx->losses, &n_actions);
    /* Whether the source ever wrote a rhythm channel pitch.
       Hand-made performances carry no controls at all and take the
       default pitches; a real song keeps its unwritten channels
       at fnum 0, which has a sound of its own. */
    int observed = 0;
    for (size_t j = 0; j < n_snaps; j++)
        for (int ch = 6; ch <= 8; ch++)
            if (snaps[j].has[ch]) observed = 1;
    static const int PITCH_CH[5] = {6, 7, 8, 8, 7};
    static const double DEFAULT_HZ[3] = {109.2, 127.4, 42.5};
    /* BD and CYM get one SL/RR write at key-off (RR 7), restored at
       the instrument's next hit: an OPL envelope cannot carry a
       separate post-key-off speed, and no static setting fits a
       short gate and a long one together. */
    static const int KEYOFF_CH[5] = {6, -1, -1, 8, -1};
    static const int KEYOFF_REG[5] = {0x93, 0, 0, 0x95, 0};
    int64_t pitched_at = -1;
    int pitch_has[9] = {0};
    long mask = 0;
    for (size_t k = 0; k < n_actions; k++) {
        const Perc *e = &b->percs[actions[k].perc];
        int fi = family_index(e->family);
        int bit = BITS[fi];
        if (actions[k].is_start) {
            if (e->volume.n == 0)
                loss_add(ctx->losses, "opll_rhythm_level_unobserved");
            for (size_t j = 0; j < e->volume.n; j++) {
                if (!e->volume.v[j].has) continue;
                long v = opl_rhythm_level(e->family, e->volume.v[j].v) +
                    TL_SHIFT[fi] + p->offsets.opl3_rhythm;
                if (v < 0) v = 0;
                if (v > 63) v = 63;
                o3_emit(ctx, -1, device, (int64_t)e->volume.v[j].sample,
                        -0.5, 6, TL_REG[fi], v);
            }
            if (pitched_at != (int64_t)e->start) {
                /* Each hit sample writes the source's whole
                   ch6/ch7/ch8 snapshot, partner channels included,
                   since the noise instruments hear the partner's
                   phase too.  Actions are sorted, so one remembered
                   sample is the whole pitched set. */
                pitched_at = (int64_t)e->start;
                memset(pitch_has, 0, sizeof pitch_has);
                const O3Snap *state = NULL;
                for (size_t j = 0; j < n_snaps; j++) {
                    if (snaps[j].sample > (int64_t)e->start) break;
                    state = &snaps[j];
                }
                if (state) memcpy(pitch_has, state->has, sizeof pitch_has);
                double clock = b->devices[device].clock_hz
                    ? (double)b->devices[device].clock_hz : 3579545.0;
                for (int ch = 6; ch <= 8; ch++) {
                    int block2 = 0, fnum2 = 0;
                    if (!state || !state->has[ch]) {
                        if (!observed)
                            opl3_pitch(DEFAULT_HZ[ch - 6], 14318180.0,
                                       &block2, &fnum2);
                    } else if (state->fnum[ch] != 0) {
                        double hz = state->fnum[ch] * clock / 72 *
                            pow(2.0, (double)state->block[ch]) /
                            pow(2.0, 19);
                        opl3_pitch(hz, 14318180.0, &block2, &fnum2);
                    }
                    o3_emit(ctx, -1, device, (int64_t)e->start, -0.5, ch,
                            0xa0 + ch, fnum2 & 255);
                    o3_emit(ctx, -1, device, (int64_t)e->start, -0.5, ch,
                            0xb0 + ch, (block2 << 2) | (fnum2 >> 8));
                }
            }
            if (!pitch_has[PITCH_CH[fi]])
                loss_add(ctx->losses, "opll_rhythm_pitch_unobserved");
            if (KEYOFF_CH[fi] >= 0) {
                const long *fields = RHYTHM_KIT[KEYOFF_CH[fi] - 6][1];
                o3_emit(ctx, -1, device, (int64_t)e->start, -0.5,
                        KEYOFF_CH[fi], KEYOFF_REG[fi],
                        (fields[9] << 4) | fields[10]);
            }
            mask |= bit;
        } else {
            if (KEYOFF_CH[fi] >= 0) {
                /* Ahead of the hit setup (-0.5) on purpose: when a
                   re-hit lands on the key-off's own sample, the
                   restore has to be the write that stands. */
                const long *fields = RHYTHM_KIT[KEYOFF_CH[fi] - 6][1];
                o3_emit(ctx, -1, device, actions[k].sample, -0.75,
                        KEYOFF_CH[fi], KEYOFF_REG[fi],
                        (fields[9] << 4) | 7);
            }
            mask &= ~bit;
        }
        o3_emit(ctx, -1, device, actions[k].sample, 0, 6, 0xbd, 0xe0 | mask);
    }
    free(snaps);
    free(actions);
}

static void o3_project_native_rhythm(O3Ctx *ctx, int device) {
    Perf *p = ctx->p;
    Builder *b = p->b;
    int any = 0;
    for (size_t i = 0; i < b->n_percs; i++)
        if (b->percs[i].device == device) any = 1;
    if (!any) return;
    size_t n_actions = 0;
    O3Action *actions = build_actions(p, device, ctx->losses, &n_actions);
    long emitted[256] = {0};
    int emitted_set[256] = {0};
    long mask = 0;
    for (size_t k = 0; k < n_actions; k++) {
        const Perc *e = &b->percs[actions[k].perc];
        int fi = family_index(e->family);
        int bit = BITS[fi];
        if (actions[k].is_start) {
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
                if (len >= 3 && (enc[0] == 0x5c || enc[0] == 0x5e)) {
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
                for (int j = 0; j < n_regs; j++) {
                    int reg = regs[j];
                    if (!reg_set[reg]) continue;
                    long value = registers[reg];
                    if (reg == 0xb0 + ch) value &= 0x1f;
                    if (!emitted_set[reg] || emitted[reg] != value) {
                        o3_emit(ctx, -1, device, (int64_t)e->start, -0.5,
                                ch, reg, value);
                        emitted[reg] = value;
                        emitted_set[reg] = 1;
                    }
                }
            }
            for (size_t j = 0; j < e->volume.n; j++) {
                if (!e->volume.v[j].has) continue;
                long value = e->volume.v[j].v;
                if (value > 63) value = 63;
                o3_emit(ctx, -1, device, (int64_t)e->volume.v[j].sample,
                        -0.5, 6, TL_REG[fi], value);
                emitted[TL_REG[fi]] = value;
                emitted_set[TL_REG[fi]] = 1;
            }
            mask |= bit;
        } else {
            mask &= ~bit;
        }
        o3_emit(ctx, -1, device, actions[k].sample, 0, 6, 0xbd, 0xe0 | mask);
    }
    free(actions);
}

/* ---- project_opl3_fm ----------------------------------------------- */

static void fill_native_row(Perf *p, int voice, int stereo, O3Row *r) {
    const JDValue *vp = perf_voice_params(p, voice);
    const JDValue *ops = jd_get(vp, "operators");
    if (!ops || ops->type != JD_ARRAY) return;
    r->present = 1;
    r->fb = dom_int(vp, "feedback", 0);
    r->connection = dom_int(vp, "connection", 0);
    r->n_ops = (int)ops->count;
    if (r->n_ops > 4) r->n_ops = 4;
    static const char *FIELDS[12] =
        {"am", "vib", "egt", "ksr", "multiple", "key_scale",
         "total_level", "attack", "decay", "sustain_level", "release",
         "waveform"};
    for (int o = 0; o < r->n_ops; o++) {
        const JDValue *op = ops->items[o];
        for (int f = 0; f < 12; f++)
            r->ops[o][f] = dom_int(op, FIELDS[f], 0);
    }
    if (stereo) {
        const JDValue *lv = jd_get(vp, "left");
        const JDValue *rv = jd_get(vp, "right");
        r->left = (!lv || lv->type == JD_NULL) ? 1 : jd_int(lv, 1);
        r->right = (!rv || rv->type == JD_NULL) ? 1 : jd_int(rv, 1);
    } else {
        r->left = 1;
        r->right = 1;
    }
}

/* The datasheet-compliant YMF262 initialization, once per file.
   The VGM initializes the chip it uses instead of inheriting a
   playback route's state (owner, 2026-12-17), within what Yamaha
   documents: OPL3 mode first because bank 1 cannot be set at all
   until NEW=1, the four-op pairs disabled while the chip clears,
   then every register the map actually defines reaches a known
   silent state, keys and rhythm off and every TL muted before the
   rest clears.  Addresses the map does not define are not written
   at all, and LSI TEST stays at zero -- there is no waveform-select
   enable on this chip family.  The rows keep musical sample 0; the
   writer paces them into the preparation. */
static void opl3_init_rows(VRows *rows) {
    static const uint8_t head[][3] = {
        {0x5f, 0x05, 1}, {0x5f, 0x04, 0}, {0x5e, 0x01, 0},
        {0x5f, 0x01, 0}, {0x5e, 0x02, 0}, {0x5e, 0x03, 0},
        {0x5e, 0x04, 0x80}, {0x5e, 0x04, 0x60}, {0x5e, 0x08, 0}};
    for (size_t i = 0; i < sizeof head / sizeof head[0]; i++) {
        rows_push(rows, 0, -4, head[i], 3, -1);
        rows->v[rows->n - 1].init = INIT_OPL3;
    }
    static const int slots[18] = {0, 1, 2, 3, 4, 5, 8, 9, 10,
                                  11, 12, 13, 16, 17, 18, 19, 20, 21};
    for (int bank = 0; bank < 2; bank++) {
        int cmd = bank ? 0x5f : 0x5e;
        typedef struct { int base, n, value, slot; } Group;
        Group groups[9];
        size_t ng = 0;
        groups[ng++] = (Group){0xb0, 9, 0, 0};
        if (!bank) groups[ng++] = (Group){0xbd, 1, 0, 0};
        groups[ng++] = (Group){0x40, 18, 63, 1};
        groups[ng++] = (Group){0x20, 18, 0, 1};
        groups[ng++] = (Group){0x60, 18, 0, 1};
        groups[ng++] = (Group){0x80, 18, 0, 1};
        groups[ng++] = (Group){0xa0, 9, 0, 0};
        groups[ng++] = (Group){0xc0, 9, 0, 0};
        groups[ng++] = (Group){0xe0, 18, 0, 1};
        for (size_t g = 0; g < ng; g++)
            for (int i = 0; i < groups[g].n; i++) {
                rows_push3(rows, 0, -4, cmd,
                           groups[g].base +
                               (groups[g].slot ? slots[i] : i),
                           groups[g].value, -1);
                rows->v[rows->n - 1].init = INIT_OPL3;
            }
    }
}


int project_opl3_fm(Perf *p, int force, VRows *rows, Losses *losses,
                    Alloc *alloc) {
    Builder *b = p->b;
    O3Ctx ctx = { p, rows, losses };
    int reserved[18] = {0};
    /* native ymf262 lanes reserve their channels */
    int *native_devices = NULL;
    size_t n_native = 0, cap_native = 0;
    for (size_t i = 0; i < b->n_devices; i++) {
        if (strcmp(b->devices[i].chip, "ymf262") != 0) continue;
        if (n_native == cap_native) {
            cap_native = cap_native ? cap_native * 2 : 4;
            native_devices = realloc(native_devices,
                                     cap_native * sizeof *native_devices);
        }
        native_devices[n_native++] = (int)i;
        for (size_t j = 0; j < b->n_units; j++) {
            const Unit *u = &b->units[j];
            if (u->device != (int)i || strcmp(unit_section(u), "fm") != 0)
                continue;
            int vi = voice_at(&u->voice, u->start);
            int n_ops = 0;
            if (vi >= 0) {
                const JDValue *vp = perf_voice_params(p, vi);
                const JDValue *ops = jd_get(vp, "operators");
                if (ops && ops->type == JD_ARRAY) n_ops = (int)ops->count;
            }
            if (u->channel >= 0 && u->channel < 18)
                reserved[u->channel] = 1;
            if (n_ops == 4 && u->channel + 3 >= 0 && u->channel + 3 < 18)
                reserved[u->channel + 3] = 1;
        }
    }
    int pair_mask = 0;
    for (int ch = 0; ch < 18; ch++) {
        if (!reserved[ch]) continue;
        int bank = ch / 9, local = ch % 9;
        if (local < 3 || local > 5) continue;
        if (ch - 3 < 0 || !reserved[ch - 3]) continue;
        int any = 0;
        for (size_t j = 0; j < b->n_units; j++) {
            const Unit *u = &b->units[j];
            int is_native = 0;
            for (size_t k = 0; k < n_native; k++)
                if (native_devices[k] == u->device) is_native = 1;
            if (is_native && u->channel == ch - 3) any = 1;
        }
        if (any) pair_mask |= 1 << (bank * 3 + (local - 3));
    }
    opl3_init_rows(rows);
    if (pair_mask) o3_emit_setup(&ctx, 0x04, pair_mask, 1);

    O3Row *resolved = calloc(b->n_voices ? b->n_voices : 1,
                             sizeof *resolved);
    int *resolve_done = calloc(b->n_voices ? b->n_voices : 1,
                               sizeof *resolve_done);

    /* OPLL melody */
    int opll_device = -1, n_opll = 0;
    for (size_t i = 0; i < b->n_devices; i++)
        if (strcmp(b->devices[i].chip, "opll") == 0) {
            if (opll_device < 0) opll_device = (int)i;
            n_opll++;
        }
    if (opll_device >= 0) {
        if (n_opll > 1)
            loss_add(losses, "second_opll_device_melody_not_fm_projected");
        static JDValue *tdoc;
        static O3Row trow[256];
        if (!tdoc) {
            tdoc = jd_parse(json_opll_to_opl3);
            static const char *FIELDS[11] =
                {"am", "vib", "egt", "ksr", "mul", "ksl", "tl",
                 "ar", "dr", "sl", "rr"};
            const JDValue *voices = jd_get(tdoc, "voices");
            if (voices && voices->type == JD_ARRAY) {
                for (size_t i = 0; i < voices->count; i++) {
                    const JDValue *v = voices->items[i];
                    long index = dom_int(v, "index", -1);
                    if (index < 0 || index >= 256) continue;
                    O3Row *r = &trow[index];
                    r->present = 1;
                    r->fb = dom_int(v, "fb", 0);
                    r->connection = dom_int(v, "alg", 0);
                    r->left = 1;
                    r->right = 1;
                    r->n_ops = 2;
                    const JDValue *ops = jd_get(v, "ops");
                    for (int o = 0; o < 2; o++) {
                        const JDValue *op = (ops && ops->type == JD_ARRAY &&
                                             o < (int)ops->count)
                            ? ops->items[o] : NULL;
                        for (int f = 0; f < 11; f++)
                            r->ops[o][f] = op ? dom_int(op, FIELDS[f], 0) : 0;
                        r->ops[o][11] = op ? dom_int(op, "ws", 0) : 0;
                    }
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
        /* resolve + lane anchors */
        long *anchors = calloc(n_units ? n_units : 1, sizeof *anchors);
        for (size_t ui = 0; ui < n_units; ui++) {
            const Unit *u = &b->units[units[ui]];
            long anchor = 0;
            int have = 0;
            /* anchor is per lane: min over all units of the lane */
            for (size_t uj = 0; uj < n_units; uj++) {
                const Unit *o = &b->units[units[uj]];
                if (o->channel != u->channel) continue;
                for (size_t k = 0; k < o->volume.n; k++) {
                    if (!o->volume.v[k].has) continue;
                    if (!have || o->volume.v[k].v < anchor) {
                        anchor = o->volume.v[k].v;
                        have = 1;
                    }
                }
            }
            anchors[ui] = have ? anchor : 0;
        }
        for (size_t vi = 0; vi < b->n_voices; vi++) {
            if (b->voices[vi].device != opll_device) continue;
            resolve_done[vi] = 1;
            const JDValue *vp = perf_voice_params(p, (int)vi);
            long long inst;
            O3Row *r = &resolved[vi];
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
                r->connection = 0;
                r->left = 1;
                r->right = 1;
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
                    op[11] = 0;
                }
            }
        }
        int rc = o3_run_units(&ctx, opll_device, units, n_units, resolved,
                              resolve_done, NULL, TL3_OPLL, anchors,
                              "opll_unknown_pitch_units_muted", alloc,
                              reserved, force);
        free(units);
        free(anchors);
        if (rc) {
            free(resolved); free(resolve_done); free(native_devices);
            return 1;
        }
        o3_project_opll_rhythm(&ctx, opll_device);
    }
    /* Y8950 native */
    int y8950_device = -1, n_y8950 = 0;
    for (size_t i = 0; i < b->n_devices; i++)
        if (strcmp(b->devices[i].chip, "y8950") == 0) {
            if (y8950_device < 0) y8950_device = (int)i;
            n_y8950++;
        }
    if (y8950_device >= 0) {
        if (n_y8950 > 1)
            loss_add(losses, "second_y8950_device_omitted");
        memset(resolved, 0, b->n_voices * sizeof *resolved);
        memset(resolve_done, 0, b->n_voices * sizeof *resolve_done);
        for (size_t vi = 0; vi < b->n_voices; vi++) {
            if (b->voices[vi].device != y8950_device) continue;
            resolve_done[vi] = 1;
            fill_native_row(p, (int)vi, 0, &resolved[vi]);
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
        int rc = o3_run_units(&ctx, y8950_device, units, n_units, resolved,
                              resolve_done, NULL, TL3_NATIVE, NULL,
                              "y8950_unknown_pitch_units_muted", alloc,
                              reserved, force);
        free(units);
        if (rc) {
            free(resolved); free(resolve_done); free(native_devices);
            return 1;
        }
        o3_project_native_rhythm(&ctx, y8950_device);
    }
    /* YMF262 native */
    for (size_t nd = 0; nd < n_native; nd++) {
        int device = native_devices[nd];
        memset(resolved, 0, b->n_voices * sizeof *resolved);
        memset(resolve_done, 0, b->n_voices * sizeof *resolve_done);
        for (size_t vi = 0; vi < b->n_voices; vi++) {
            if (b->voices[vi].device != device) continue;
            resolve_done[vi] = 1;
            fill_native_row(p, (int)vi, 1, &resolved[vi]);
        }
        int *units = NULL;
        size_t n_units = 0, cap_units = 0;
        int *fixed = NULL;
        for (size_t i = 0; i < b->n_units; i++) {
            const Unit *u = &b->units[i];
            if (u->device == device && strcmp(unit_section(u), "fm") == 0) {
                if (n_units == cap_units) {
                    cap_units = cap_units ? cap_units * 2 : 32;
                    units = realloc(units, cap_units * sizeof *units);
                    fixed = realloc(fixed, cap_units * sizeof *fixed);
                }
                units[n_units] = (int)i;
                fixed[n_units] = (int)u->channel;
                n_units++;
            }
        }
        /* fixed array is indexed by unit index in o3_run_units'
           fixed lookup (units[i] -> fixed[units[i]]); rebuild as a
           per-unit-index array */
        int *fixed_by_unit = malloc((b->n_units ? b->n_units : 1) *
                                    sizeof *fixed_by_unit);
        for (size_t i = 0; i < b->n_units; i++) fixed_by_unit[i] = -1;
        for (size_t i = 0; i < n_units; i++)
            fixed_by_unit[units[i]] = fixed[i];
        int rc = o3_run_units(&ctx, device, units, n_units, resolved,
                              resolve_done, fixed_by_unit, TL3_NATIVE,
                              NULL, "ymf262_unknown_pitch_units_muted",
                              alloc, reserved, force);
        free(units);
        free(fixed);
        free(fixed_by_unit);
        if (rc) {
            free(resolved); free(resolve_done); free(native_devices);
            return 1;
        }
        o3_project_native_rhythm(&ctx, device);
    }
    free(resolved);
    free(resolve_done);
    free(native_devices);
    return 0;
}

int project_opl3_rhythm(Perf *p, VRows *rows, Losses *losses) {
    /* Python builds a separate row list, inserts the mode-enable
       setup row at its head, and the caller extends its own list. */
    VRows tmp = {0};
    O3Ctx ctx = { p, &tmp, losses };
    Builder *b = p->b;
    for (size_t i = 0; i < b->n_devices; i++)
        if (strcmp(b->devices[i].chip, "opll") == 0)
            o3_project_opll_rhythm(&ctx, (int)i);
    if (tmp.n) {
        /* The head initialization is setup for content this lane
           actually projected; emitting it for an empty lane would
           still make the writer declare the OPL3 clock. */
        VRows head = {0};
        opl3_init_rows(&head);
        rows_extend(&head, &tmp);
        tmp = head;
    }
    rows_extend(rows, &tmp);
    return 0;
}

void opl3_merge_pair_enable(VRows *rows) {
    long mask = 0;
    int target = -1;
    size_t w = 0;
    for (size_t i = 0; i < rows->n; i++) {
        VRow *row = &rows->v[i];
        if (row->order == -2 && row->len == 3 && row->cmd[0] == 0x5f &&
            row->cmd[1] == 0x04) {
            mask |= row->cmd[2];
            if (target < 0) {
                target = (int)w;
                rows->v[w++] = *row;
            } else {
                free(row->cmd);
            }
            continue;
        }
        rows->v[w++] = *row;
    }
    rows->n = w;
    if (target >= 0) {
        rows->v[target].cmd[2] = (uint8_t)mask;
        /* The last initialization write: after the head clear,
           before rhythm/FM owner setup at -2. */
        rows->v[target].order = -3;
        rows->v[target].init = INIT_OPL3;
    }
}
