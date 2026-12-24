/*
 * variant_misc.c - Ports of the remaining projection modules of
 * py/musical_variants.py's orchestration:
 *   musical_rhythm_target.project_rhythm
 *   musical_scc_target.project_scc
 *   opll_rhythm_pcm.build_rhythm_pcm_assets (+ _pitch_at, shared
 *     with opll_rhythm_fm)
 *   opll_rhythm_fm.project_opll_rhythm_fm
 *   musical_pcm_target.project_pcm, with its two delegated routes
 *     (musical_msm6258_target.project and
 *     opn2_target_vgm.project_dac_timeline / _encode_adpcm_b /
 *     pcm_target_budget.fit_bank)
 *
 * Python ValueError maps to a return of 1 with perf->err set, as
 * everywhere in the variants stage.
 */
#define _GNU_SOURCE 1
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "variant_internal.h"
#include "variant_tables.h"
#include "sha256.h"

static void *xmalloc(size_t n) {
    void *p = malloc(n ? n : 1);
    if (!p) { fputs("out of memory\n", stderr); exit(1); }
    return p;
}

static void *xrealloc(void *ptr, size_t n) {
    void *p = realloc(ptr, n ? n : 1);
    if (!p) { fputs("out of memory\n", stderr); exit(1); }
    return p;
}

static int fail(Perf *p, const char *msg) {
    snprintf(p->err, sizeof p->err, "%s", msg);
    return 1;
}

/* Round half to even of num/den (den > 0), with __int128 headroom
 * (the py_round_frac of oseg.c, widened). */
static long round128(__int128 num, long long den) {
    __int128 d = den;
    __int128 q = num / d, r = num % d;
    __int128 ar = r < 0 ? -r : r;
    int neg = (num < 0) != (den < 0);
    if (2 * ar > d) q += neg ? -1 : 1;
    else if (2 * ar == d && (q % 2 != 0)) q += neg ? -1 : 1;
    return (long)q;
}

/* ------------------------------------------------------------------ */
/* YM delta-ADPCM encode (opn2_target_vgm._encode_adpcm_b)            */
/* ------------------------------------------------------------------ */

static const int ADPCM_MULT[8] = {57, 57, 57, 57, 77, 102, 128, 153};

static uint8_t *encode_adpcm_b(const int32_t *wave, size_t n,
                               size_t *out_len) {
    uint8_t *nibbles = xmalloc(n ? n : 1);
    long predictor = 0, step = 127;
    for (size_t i = 0; i < n; i++) {
        long desired = wave[i];
        int best_nibble = 0;
        long best_value = predictor, best_error = -1;
        for (int nibble = 0; nibble < 16; nibble++) {
            long delta = ((2 * (nibble & 7) + 1) * step) / 8;
            long value = (nibble & 8) ? predictor - delta
                                      : predictor + delta;
            if (value < -32768) value = -32768;
            if (value > 32767) value = 32767;
            long error = labs(value - desired);
            if (best_error < 0 || error < best_error) {
                best_nibble = nibble;
                best_value = value;
                best_error = error;
            }
        }
        nibbles[i] = (uint8_t)best_nibble;
        predictor = best_value;
        step = step * ADPCM_MULT[best_nibble & 7] / 64;
        if (step < 127) step = 127;
        if (step > 24576) step = 24576;
    }
    size_t out_n = (n + 1) / 2;
    uint8_t *out = xmalloc(out_n ? out_n : 1);
    for (size_t i = 0; i < n; i += 2) {
        int low = (i + 1 < n) ? nibbles[i + 1] : 0;
        out[i / 2] = (uint8_t)((nibbles[i] << 4) | low);
    }
    free(nibbles);
    *out_len = out_n;
    return out;
}

static void digest_of(const uint8_t *data, size_t len, uint8_t out[32]) {
    Sha256 s;
    sha256_init(&s);
    sha256_update(&s, data, len);
    sha256_final(&s, out);
}

/* curve_value over an ICurve: last point at or before `at`. */
static int icurve_value(const ICurve *c, uint64_t at, long *out) {
    int found = 0;
    for (size_t i = 0; i < c->n; i++) {
        if (c->v[i].sample > at) break;
        if (c->v[i].has) { *out = c->v[i].v; found = 1; }
        else found = 0;
    }
    return found;
}

/* ------------------------------------------------------------------ */
/* project_rhythm (musical_rhythm_target)                              */
/* ------------------------------------------------------------------ */

static const char *OPLL_BIT_NAMES[5] = {"BD", "SD", "TOM", "CYM", "HH"};
static const int OPLL_BIT_VALUES[5] = {16, 8, 4, 2, 1};
/* OPNA_BITS in Python dict order: BD SD CYM HH TOM RIM. */
static const char *OPNA_BIT_NAMES[6] = {"BD", "SD", "CYM", "HH", "TOM", "RIM"};
static const int OPNA_BIT_VALUES[6] = {1, 2, 4, 8, 16, 32};

static int bit_index(const char *family, int opll) {
    if (opll) {
        for (int i = 0; i < 5; i++)
            if (strcmp(family, OPLL_BIT_NAMES[i]) == 0) return i;
        return -1;
    }
    for (int i = 0; i < 6; i++)
        if (strcmp(family, OPNA_BIT_NAMES[i]) == 0) return i;
    return -1;
}

enum { ACT_START, ACT_STOP, ACT_LEVEL, ACT_MODE };

typedef struct {
    uint64_t at;
    double rank;
    int kind;
    int event;    /* Perc index, or -1 */
    int control;  /* Control index for ACT_MODE, else -1 */
    size_t seq;
} RAction;

static int ract_cmp(const void *a, const void *b) {
    const RAction *x = a, *y = b;
    if (x->at != y->at) return x->at < y->at ? -1 : 1;
    if (x->rank != y->rank) return x->rank < y->rank ? -1 : 1;
    int xs = x->kind == ACT_START, ys = y->kind == ACT_START;
    if (xs != ys) return xs < ys ? -1 : 1;  /* False sorts first */
    return x->seq < y->seq ? -1 : x->seq > y->seq;
}

int project_rhythm(Perf *p, int makoto, int opll_pcm, int opll_fm,
                   int opna_rhythm, int opl3_rhythm,
                   long opna_rhythm_tl_offset, VRows *rows,
                   Losses *losses) {
    Builder *b = p->b;
    for (size_t di = 0; di < b->n_devices; di++) {
        const char *chip = b->devices[di].chip;
        /* events on this device */
        size_t n_events = 0;
        for (size_t i = 0; i < b->n_percs; i++)
            if (b->percs[i].device == (int)di) n_events++;
        if (!n_events) continue;
        int is_opll = strcmp(chip, "opll") == 0;
        int is_opna = strcmp(chip, "opna") == 0;
        if (is_opna && !makoto) {
            loss_addn(losses, "opna_rhythm_requires_makoto",
                      (long)n_events);
            continue;
        }
        if (!is_opll && !is_opna) {
            loss_addn(losses, "unsupported_native_percussion_device",
                      (long)n_events);
            continue;
        }
        RAction *actions = NULL;
        size_t n_act = 0, cap_act = 0;
        size_t seq = 0;
#define RACT_PUSH(AT, RANK, KIND, EV, CT) do { \
            if (n_act == cap_act) { \
                cap_act = cap_act ? cap_act * 2 : 32; \
                actions = xrealloc(actions, cap_act * sizeof *actions); \
            } \
            actions[n_act].at = (AT); actions[n_act].rank = (RANK); \
            actions[n_act].kind = (KIND); actions[n_act].event = (EV); \
            actions[n_act].control = (CT); actions[n_act].seq = seq++; \
            n_act++; } while (0)
        for (size_t i = 0; i < b->n_percs; i++) {
            Perc *e = &b->percs[i];
            if (e->device != (int)di) continue;
            if (bit_index(e->family, is_opll) < 0) {
                loss_add(losses, "unsupported_percussion_instrument");
                continue;
            }
            /* order(): min (start) / max (stop) of the orders of
               the event's controls observed at that sample. */
            double start_rank = 0, stop_rank = 1;
            {
                int have = 0;
                long best = 0;
                for (size_t k = 0; k < e->n_cids; k++) {
                    const Control *c = &b->controls[e->cids[k]];
                    if (c->sample == e->start) {
                        if (!have || c->order < best) best = c->order;
                        have = 1;
                    }
                }
                if (have) start_rank = (double)best;
                have = 0;
                if (e->has_stop) {
                    for (size_t k = 0; k < e->n_cids; k++) {
                        const Control *c = &b->controls[e->cids[k]];
                        if (c->sample == e->stop) {
                            if (!have || c->order > best) best = c->order;
                            have = 1;
                        }
                    }
                    if (have) stop_rank = (double)best;
                }
            }
            RACT_PUSH(e->start, start_rank, ACT_START, (int)i, -1);
            if (e->has_stop)
                RACT_PUSH(e->stop, stop_rank, ACT_STOP, (int)i, -1);
            for (size_t k = 0; k < e->volume.n; k++) {
                uint64_t at = e->volume.v[k].sample;
                int have = 0;
                long best = 0;
                for (size_t m = 0; m < e->n_cids; m++) {
                    const Control *c = &b->controls[e->cids[m]];
                    if (c->sample == at) {
                        if (!have || c->order < best) best = c->order;
                        have = 1;
                    }
                }
                double rank = (have ? (double)best : 0.0) - 0.25;
                RACT_PUSH(at, rank, ACT_LEVEL, (int)i, -1);
            }
        }
        if (is_opll && (opll_pcm || opll_fm || opl3_rhythm)) {
            free(actions);
            continue;
        }
        int to_opna = opna_rhythm && is_opll;
        if (is_opll && !to_opna) {
            for (size_t ci = 0; ci < b->n_controls; ci++) {
                const Control *c = &b->controls[ci];
                if (c->device != (int)di) continue;
                if (strcmp(c->kind, "opll_rhythm") == 0)
                    RACT_PUSH(c->sample, (double)c->order, ACT_MODE, -1,
                              (int)ci);
            }
            for (size_t ci = 0; ci < b->n_controls; ci++) {
                const Control *c = &b->controls[ci];
                if (c->device != (int)di) continue;
                /* mode in force at (c.sample, c.order) */
                long mode_at = 0;
                for (size_t qi = b->n_controls; qi-- > 0;) {
                    const Control *q = &b->controls[qi];
                    if (q->device != (int)di) continue;
                    if (strcmp(q->kind, "opll_rhythm") != 0) continue;
                    if (q->sample < c->sample ||
                        (q->sample == c->sample && q->order <= c->order)) {
                        mode_at = dom_int(perf_control_params(p, (int)qi),
                                          "mode", 0);
                        break;
                    }
                }
                if (mode_at && c->channel >= 6 &&
                    (strcmp(c->kind, "opll_pitch_low") == 0 ||
                     strcmp(c->kind, "opll_pitch_high") == 0)) {
                    uint8_t cmd[4];
                    size_t len = perf_encode_control(p, (int)ci, cmd);
                    rows_push(rows, (int64_t)c->sample, (double)c->order,
                              cmd, len, (int)di);
                }
            }
        } else if (is_opna) {
            for (size_t ci = 0; ci < b->n_controls; ci++) {
                const Control *c = &b->controls[ci];
                if (c->device != (int)di) continue;
                if (strcmp(c->kind, "opna_rhythm_total_level") == 0) {
                    uint8_t cmd[4];
                    size_t len = perf_encode_control(p, (int)ci, cmd);
                    rows_push(rows, (int64_t)c->sample, (double)c->order,
                              cmd, len, (int)di);
                } else if (strcmp(c->kind, "opna_rhythm_instrument") == 0) {
                    long reg = dom_int(perf_control_params(p, (int)ci),
                                       "register", -1);
                    for (size_t i = 0; i < b->n_percs; i++) {
                        Perc *e = &b->percs[i];
                        if (e->device != (int)di) continue;
                        int idx = bit_index(e->family, 0);
                        if (idx < 0) continue;
                        if (reg == 0x18 + idx &&
                            e->start <= c->sample &&
                            (!e->has_stop || c->sample < e->stop))
                            RACT_PUSH(c->sample, (double)c->order,
                                      ACT_LEVEL, (int)i, -1);
                    }
                }
            }
        }
        if (to_opna) {
            long total = 0x3F - opna_rhythm_tl_offset;
            if (total < 0) total = 0;
            if (total > 0x3F) total = 0x3F;
            rows_push3(rows, 0, -1, 0x56, 0x11, (int)total, (int)di);
        }
        qsort(actions, n_act, sizeof *actions, ract_cmp);
        long mask = 0;
        int mode = 1;
        long levels[3] = {0, 0, 0};  /* registers 0x36, 0x37, 0x38 */
        static const int LEVEL_REG[5] = {0x36, 0x37, 0x38, 0x38, 0x37};
        static const int LEVEL_SHIFT[5] = {0, 0, 4, 0, 4};
        for (size_t ai = 0; ai < n_act; ai++) {
            RAction *a = &actions[ai];
            if (a->kind == ACT_MODE) {
                mode = dom_int(perf_control_params(p, a->control),
                               "mode", 0) != 0;
                rows_push3(rows, (int64_t)a->at, a->rank, 0x51, 14,
                           (mode ? 32 : 0) | (int)mask, (int)di);
                continue;
            }
            Perc *e = &b->percs[a->event];
            const char *family = e->family;
            long level = 0;
            int have_level = icurve_value(&e->volume, a->at, &level);
            if ((a->kind == ACT_LEVEL || a->kind == ACT_START) &&
                have_level) {
                long cap = is_opll ? 15 : 31;
                if (level < 0) level = 0;
                if (level > cap) level = cap;
                if (to_opna) {
                    int idx = bit_index(family, 0);
                    long v = 31 - 4 * level;
                    if (v < 0) v = 0;
                    rows_push3(rows, (int64_t)a->at, a->rank - 0.1, 0x56,
                               0x18 + idx, 0xC0 | (int)v, (int)di);
                } else if (is_opll) {
                    int idx = bit_index(family, 1);
                    int reg = LEVEL_REG[idx], shift = LEVEL_SHIFT[idx];
                    int slot = reg - 0x36;
                    levels[slot] = (levels[slot] & ~(15 << shift)) |
                                   (level << shift);
                    rows_push3(rows, (int64_t)a->at, a->rank - 0.1, 0x51,
                               reg, (int)levels[slot], (int)di);
                } else {
                    int idx = bit_index(family, 0);
                    int reg = 0x18 + idx;
                    long left = 1, right = 1;
                    for (size_t qi = b->n_controls; qi-- > 0;) {
                        const Control *q = &b->controls[qi];
                        if (q->device != (int)di) continue;
                        if (strcmp(q->kind, "opna_rhythm_instrument") != 0)
                            continue;
                        if (q->sample > a->at) continue;
                        const JDValue *qp =
                            perf_control_params(p, (int)qi);
                        if (dom_int(qp, "register", -1) != reg) continue;
                        left = dom_int(qp, "left", 1);
                        right = dom_int(qp, "right", 1);
                        break;
                    }
                    rows_push3(rows, (int64_t)a->at, a->rank - 0.1, 0x56,
                               reg,
                               (int)((left << 7) | (right << 6) | level),
                               (int)di);
                }
            }
            if (a->kind == ACT_LEVEL) continue;
            int bit = (is_opll && !to_opna)
                ? OPLL_BIT_VALUES[bit_index(family, 1)]
                : OPNA_BIT_VALUES[bit_index(family, 0)];
            if (is_opll && !to_opna) {
                if (a->kind == ACT_START) mask |= bit;
                else mask &= ~bit;
                rows_push3(rows, (int64_t)a->at, a->rank, 0x51, 14,
                           (mode ? 32 : 0) | (int)mask, (int)di);
            } else {
                rows_push3(rows, (int64_t)a->at, a->rank, 0x56, 0x10,
                           bit | (a->kind == ACT_STOP ? 128 : 0),
                           (int)di);
            }
        }
        free(actions);
#undef RACT_PUSH
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* project_scc (musical_scc_target)                                    */
/* ------------------------------------------------------------------ */

typedef struct {
    uint64_t at;
    long rank;
    int unit;
    size_t seq;
} SccAction;

static int scc_action_cmp(const void *a, const void *b, void *ctx) {
    Builder *bd = ctx;
    const SccAction *x = a, *y = b;
    if (x->at != y->at) return x->at < y->at ? -1 : 1;
    if (x->rank != y->rank) return x->rank < y->rank ? -1 : 1;
    int c = strcmp(bd->units[x->unit].unit_id, bd->units[y->unit].unit_id);
    if (c) return c;
    return x->seq < y->seq ? -1 : x->seq > y->seq;
}

static int hex_byte(const char *s) {
    int v = 0;
    for (int i = 0; i < 2; i++) {
        char c = s[i];
        int d;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        else return -1;
        v = v * 16 + d;
    }
    return v;
}

/* The voice's waveform_hex at a sample, or NULL. */
static const char *scc_wave_at(Perf *p, const Unit *u, uint64_t at) {
    int voice = voice_at(&u->voice, at);
    if (voice < 0) return NULL;
    const JDValue *params = perf_voice_params(p, voice);
    const JDValue *w = params ? jd_get(params, "waveform_hex") : NULL;
    return w ? jd_string(w) : NULL;
}

static void scc_emit(Perf *p, VRows *rows, const Unit *u, int device,
                     uint64_t at, long rank, int port, long reg, long value,
                     uint32_t clock_raw) {
    uint8_t cmd[4] = {0xd2, (uint8_t)port, (uint8_t)reg, (uint8_t)value};
    rows_push(rows, (int64_t)at, (double)rank, cmd, 4, device);
    VRow *row = &rows->v[rows->n - 1];
    row->has_scc_raw = 1;
    row->scc_raw = clock_raw;
    (void)p;
    (void)u;
}

int project_scc(Perf *p, VRows *rows, Losses *losses) {
    Builder *b = p->b;
    (void)losses;
    int device = -1;
    size_t n_scc_devices = 0;
    for (size_t i = 0; i < b->n_devices; i++)
        if (strcmp(b->devices[i].chip, "scc") == 0) {
            n_scc_devices++;
            device = (int)i;
        }
    size_t *units = xmalloc((b->n_units ? b->n_units : 1) * sizeof *units);
    size_t n_units = 0;
    if (device >= 0)
        for (size_t i = 0; i < b->n_units; i++)
            if (b->units[i].device == device) units[n_units++] = i;
    if (!n_units) {
        free(units);
        return fail(p, "No sounding SCC units for the real-SCC layered profile");
    }
    if (n_scc_devices != 1) {
        free(units);
        return fail(p, "Real-SCC layered profiles support one SCC cartridge");
    }
    Device *dev = &b->devices[device];
    if (dev->instance) {
        free(units);
        return fail(p, "Real-SCC layered profiles require the primary SCC instance");
    }
    if (!dev->clock_hz) {
        free(units);
        return fail(p, "SCC clock is unknown");
    }
    for (size_t i = 0; i < b->n_controls; i++)
        if (b->controls[i].device == device &&
            strcmp(b->controls[i].kind, "scc_native_parameter") == 0) {
            free(units);
            return fail(p, "SCC extended test/phase controls need an explicit layered projection");
        }
    int plus = (dev->clock_raw & 0x80000000u) != 0;
    uint32_t clock = dev->clock_hz | (plus ? 0x80000000u : 0);
    int64_t loop = p->loop_sample;

    SccAction *actions = NULL;
    size_t n_act = 0, cap_act = 0, seq = 0;
#define SACT_PUSH(AT, RANK, U) do { \
        if (n_act == cap_act) { \
            cap_act = cap_act ? cap_act * 2 : 32; \
            actions = xrealloc(actions, cap_act * sizeof *actions); \
        } \
        actions[n_act].at = (AT); actions[n_act].rank = (RANK); \
        actions[n_act].unit = (U); actions[n_act].seq = seq++; \
        n_act++; } while (0)
    int rc = 1;
    for (size_t ui = 0; ui < n_units; ui++) {
        const Unit *u = &b->units[units[ui]];
        if (u->channel < 0 || u->channel >= 5) {
            snprintf(p->err, sizeof p->err,
                     "SCC musical channel exceeds five voices");
            goto done;
        }
        /* times(u): start + curve points in [start, end), unique */
        uint64_t *pts = NULL;
        size_t n_pts = 0, cap_pts = 0;
#define PT_PUSH(V) do { \
            if (n_pts == cap_pts) { \
                cap_pts = cap_pts ? cap_pts * 2 : 16; \
                pts = xrealloc(pts, cap_pts * sizeof *pts); \
            } \
            pts[n_pts++] = (V); } while (0)
        PT_PUSH(u->start);
        for (size_t k = 0; k < u->pitch.n; k++)
            if (u->start <= u->pitch.v[k].sample &&
                u->pitch.v[k].sample < u->end)
                PT_PUSH(u->pitch.v[k].sample);
        for (size_t k = 0; k < u->volume.n; k++)
            if (u->start <= u->volume.v[k].sample &&
                u->volume.v[k].sample < u->end)
                PT_PUSH(u->volume.v[k].sample);
        for (size_t k = 0; k < u->voice.n; k++)
            if (u->start <= u->voice.v[k].sample &&
                u->voice.v[k].sample < u->end)
                PT_PUSH(u->voice.v[k].sample);
        if (loop >= 0 && u->start < (uint64_t)loop && (uint64_t)loop < u->end)
            PT_PUSH((uint64_t)loop);
        qsort(pts, n_pts, sizeof *pts, cmp_ll);
        size_t w = 0;
        for (size_t k = 0; k < n_pts; k++)
            if (k == 0 || pts[k] != pts[k - 1]) pts[w++] = pts[k];
        n_pts = w;
        for (size_t k = 0; k < n_pts; k++)
            SACT_PUSH(pts[k], 0, (int)units[ui]);
        free(pts);
#undef PT_PUSH
        int held = u->end == b->end_sample && loop >= 0;
        if (held) {
            const JDValue *params = perf_unit_params(p, (int)units[ui]);
            const JDValue *t = params ? jd_get(params, "termination") : NULL;
            const char *term = t ? jd_string(t) : NULL;
            if (!term) term = "source_observation_end";
            held = strcmp(term, "observation_end") == 0 ||
                   strcmp(term, "source_observation_end") == 0;
        }
        if (!held)
            SACT_PUSH(u->end, u->start == u->end ? 1 : -1, (int)units[ui]);
    }
    qsort_r(actions, n_act, sizeof *actions, scc_action_cmp, b);
    if (!plus) {
        /* Preview pass: shared channel 4/5 waveform conflict. */
        const char *preview[5];
        int has_preview[5] = {0, 0, 0, 0, 0};
        size_t i = 0;
        while (i < n_act) {
            size_t j = i;
            while (j < n_act && actions[j].at == actions[i].at) j++;
            for (size_t k = i; k < j; k++) {
                const Unit *u = &b->units[actions[k].unit];
                if (actions[k].rank) {
                    has_preview[u->channel] = 0;
                    preview[u->channel] = NULL;
                } else {
                    preview[u->channel] = scc_wave_at(p, u, actions[k].at);
                    has_preview[u->channel] = 1;
                }
            }
            if (has_preview[3] && has_preview[4] &&
                (preview[3] == NULL || preview[4] == NULL ||
                 strcmp(preview[3], preview[4]) != 0)) {
                /* Python compares the two values (either may be
                   None); unequal values conflict. */
                if (!(preview[3] == NULL && preview[4] == NULL)) {
                    rc = fail(p, "Ordinary SCC shared channel 4/5 waveforms conflict");
                    goto done;
                }
            }
            i = j;
        }
    }
    if (loop >= 0) {
        const Unit *u0 = &b->units[units[0]];
        scc_emit(p, rows, u0, device, (uint64_t)loop, -2, 3, 0, 0, clock);
    }
    {
        long mask = 0;
        const char *waves[4] = {NULL, NULL, NULL, NULL};
        int wave_valid[4] = {0, 0, 0, 0};
        for (size_t ai = 0; ai < n_act; ai++) {
            const Unit *u = &b->units[actions[ai].unit];
            uint64_t at = actions[ai].at;
            long ch = u->channel;
            if (actions[ai].rank) {
                mask &= ~(1 << ch);
                scc_emit(p, rows, u, device, at, actions[ai].rank, 2, ch,
                         0, clock);
                scc_emit(p, rows, u, device, at, actions[ai].rank, 3, 0,
                         mask, clock);
                continue;
            }
            double hz = 0;
            int have_hz = 0;
            for (size_t k = 0; k < u->pitch.n; k++) {
                if (u->pitch.v[k].sample > at) break;
                if (u->pitch.v[k].has) { hz = u->pitch.v[k].v; have_hz = 1; }
                else have_hz = 0;
            }
            long level = 0;
            int have_level = icurve_value(&u->volume, at, &level);
            const char *wave = scc_wave_at(p, u, at);
            uint8_t wave_raw[32];
            int wave_ok = 0;
            if (wave && strlen(wave) == 64) {
                wave_ok = 1;
                for (int k = 0; k < 32; k++) {
                    int v = hex_byte(wave + 2 * k);
                    if (v < 0) { wave_ok = 0; break; }
                    wave_raw[k] = (uint8_t)v;
                }
            }
            if (!wave_ok) {
                rc = fail(p, "SCC musical voice requires a complete 32-byte waveform");
                goto done;
            }
            if (!have_hz || !isfinite(hz) || hz <= 0 || !have_level) {
                rc = fail(p, "SCC musical pitch/volume is unknown");
                goto done;
            }
            long period = py_round((double)dev->clock_hz / (16 * hz) - 1);
            if (period < 0 || period > 4095) {
                rc = fail(p, "SCC musical pitch exceeds native period range");
                goto done;
            }
            if (level < 0 || level > 15) {
                rc = fail(p, "SCC musical level exceeds native range");
                goto done;
            }
            long bank = plus ? ch : (ch < 3 ? ch : 3);
            if (!wave_valid[bank] || strcmp(waves[bank], wave) != 0 ||
                at == u->start || (loop >= 0 && at == (uint64_t)loop)) {
                for (int k = 0; k < 32; k++)
                    scc_emit(p, rows, u, device, at, actions[ai].rank,
                             plus ? 4 : 0, bank * 32 + k, wave_raw[k],
                             clock);
                waves[bank] = wave;
                wave_valid[bank] = 1;
            }
            scc_emit(p, rows, u, device, at, actions[ai].rank, 1, 2 * ch,
                     period & 255, clock);
            scc_emit(p, rows, u, device, at, actions[ai].rank, 1,
                     2 * ch + 1, period >> 8, clock);
            scc_emit(p, rows, u, device, at, actions[ai].rank, 2, ch,
                     level, clock);
            mask |= 1 << ch;
            scc_emit(p, rows, u, device, at, actions[ai].rank, 3, 0,
                     mask, clock);
        }
    }
    rc = 0;
done:
    free(actions);
    free(units);
    return rc;
#undef SACT_PUSH
}

/* ------------------------------------------------------------------ */
/* _pitch_at (opll_rhythm_pcm): rhythm oscillator snapshots            */
/* ------------------------------------------------------------------ */

typedef struct {
    uint64_t sample;
    double hz[3];   /* channels 6, 7, 8 */
    int has[3];
} PitchSnap;

static PitchSnap *pitch_snapshots(Perf *p, int device, size_t *n_out) {
    Builder *b = p->b;
    /* Controls of the device with pitch kinds, in (sample, order). */
    size_t n = 0, cap = 0;
    int *idx = NULL;
    for (size_t i = 0; i < b->n_controls; i++) {
        const Control *c = &b->controls[i];
        if (c->device != device) continue;
        if (strcmp(c->kind, "opll_pitch_low") != 0 &&
            strcmp(c->kind, "opll_pitch_high") != 0) continue;
        if (n == cap) {
            cap = cap ? cap * 2 : 16;
            idx = xrealloc(idx, cap * sizeof *idx);
        }
        idx[n++] = (int)i;
    }
    /* Insertion sort by (sample, order): control counts are small
       and builder order is already near-sorted. */
    for (size_t i = 1; i < n; i++) {
        int v = idx[i];
        size_t j = i;
        while (j > 0) {
            const Control *a = &b->controls[idx[j - 1]];
            const Control *c = &b->controls[v];
            if (a->sample < c->sample ||
                (a->sample == c->sample && a->order <= c->order)) break;
            idx[j] = idx[j - 1];
            j--;
        }
        idx[j] = v;
    }
    long regs[256];
    for (int i = 0; i < 256; i++) regs[i] = -1;
    PitchSnap *snaps = xmalloc((n ? n : 1) * sizeof *snaps);
    Device *dev = &b->devices[device];
    for (size_t i = 0; i < n; i++) {
        const Control *c = &b->controls[idx[i]];
        long reg = dom_int(perf_control_params(p, idx[i]), "register", -1);
        uint8_t cmd[4];
        perf_encode_control(p, idx[i], cmd);
        if (reg >= 0 && reg < 256) regs[reg] = cmd[2];
        PitchSnap *s = &snaps[i];
        s->sample = c->sample;
        for (int ch = 6; ch <= 8; ch++) {
            long lo = regs[0x10 + ch], hi = regs[0x20 + ch];
            if (lo < 0 || hi < 0) { s->has[ch - 6] = 0; s->hz[ch - 6] = 0; continue; }
            long fnum = lo | ((hi & 1) << 8);
            long block = (hi >> 1) & 7;
            s->hz[ch - 6] = (double)dev->clock_hz / 72.0 * (double)fnum *
                            (double)(1 << block) / 524288.0;
            s->has[ch - 6] = 1;
        }
    }
    free(idx);
    *n_out = n;
    return snaps;
}

static int cmp_u64_local(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

/* The tracked Hz for a channel at a sample: last snapshot at or
   before it that carries the channel (Python's state.get chain). */
static int snap_hz_at(const PitchSnap *snaps, size_t n, int channel,
                      uint64_t at, double *out) {
    int found = 0;
    for (size_t i = 0; i < n; i++) {
        if (snaps[i].sample > at) break;
        if (snaps[i].has[channel - 6]) { *out = snaps[i].hz[channel - 6]; found = 1; }
    }
    return found;
}

/* ------------------------------------------------------------------ */
/* build_rhythm_pcm_assets (opll_rhythm_pcm)                           */
/* ------------------------------------------------------------------ */

static const int16_t *hit_samples(const char *family, size_t *len) {
    if (strcmp(family, "BD") == 0) { *len = RHYTHM_PCM_BD_LEN; return rhythm_pcm_bd; }
    if (strcmp(family, "SD") == 0) { *len = RHYTHM_PCM_SD_LEN; return rhythm_pcm_sd; }
    if (strcmp(family, "TOM") == 0) { *len = RHYTHM_PCM_TOM_LEN; return rhythm_pcm_tom; }
    if (strcmp(family, "CYM") == 0) { *len = RHYTHM_PCM_CYM_LEN; return rhythm_pcm_cym; }
    if (strcmp(family, "HH") == 0) { *len = RHYTHM_PCM_HH_LEN; return rhythm_pcm_hh; }
    *len = 0;
    return NULL;
}

static double hit_ref_hz(const char *family) {
    static const char *names[5] = {"BD", "SD", "TOM", "CYM", "HH"};
    for (int i = 0; i < 5; i++)
        if (strcmp(family, names[i]) == 0) return rhythm_pcm_ref_hz[i];
    return 0;
}

static int hit_family_known(const char *family) {
    size_t len;
    return hit_samples(family, &len) != NULL;
}

/* Library hits with the uniform staging gain applied (cached). */
static int32_t *staged_hits(const char *family, size_t *len) {
    static int32_t *cache[5];
    static size_t cache_len[5];
    static int staged = 0;
    static const char *names[5] = {"BD", "SD", "TOM", "CYM", "HH"};
    int slot = -1;
    for (int i = 0; i < 5; i++)
        if (strcmp(family, names[i]) == 0) slot = i;
    if (slot < 0) { *len = 0; return NULL; }
    if (!staged) {
        staged = 1;
        long peak = 0;
        for (int i = 0; i < 5; i++) {
            size_t n;
            const int16_t *raw = hit_samples(names[i], &n);
            for (size_t k = 0; k < n; k++) {
                long v = raw[k] < 0 ? -(long)raw[k] : raw[k];
                if (v > peak) peak = v;
            }
        }
        double gain = peak ? (pow(10.0, -1.0 / 20.0) * 32767.0) / peak : 1.0;
        for (int i = 0; i < 5; i++) {
            size_t n;
            const int16_t *raw = hit_samples(names[i], &n);
            int32_t *out = xmalloc((n ? n : 1) * sizeof *out);
            for (size_t k = 0; k < n; k++) {
                long v = raw[k];
                if (fabs(gain - 1.0) > 0.01) {
                    v = py_round(raw[k] * gain);
                    if (v < -32768) v = -32768;
                    if (v > 32767) v = 32767;
                }
                out[k] = (int32_t)v;
            }
            cache[i] = out;
            cache_len[i] = n;
        }
    }
    *len = cache_len[slot];
    return cache[slot];
}

typedef struct {
    uint64_t start;
    double rate;
    int32_t *samples;
    size_t n;
    char *label;
} RawHit;

void pcm_assets_free(PcmAsset *assets, size_t n) {
    if (!assets) return;
    for (size_t i = 0; i < n; i++) {
        free(assets[i].asset_id);
        free(assets[i].samples);
        free(assets[i].source_ids);
        free(assets[i].params_json);
    }
    free(assets);
}

int build_rhythm_pcm_assets(Perf *p, long rhythm_tl_offset,
                            PcmAsset **out, size_t *n_out,
                            Losses *losses) {
    Builder *b = p->b;
    *out = NULL;
    *n_out = 0;
    int device = -1;
    for (size_t i = 0; i < b->n_devices; i++)
        if (strcmp(b->devices[i].chip, "opll") == 0) { device = (int)i; break; }
    if (device < 0) return 0;
    size_t n_events = 0;
    for (size_t i = 0; i < b->n_percs; i++)
        if (b->percs[i].device == device) n_events++;
    if (!n_events) return 0;
    size_t n_snaps = 0;
    PitchSnap *snaps = pitch_snapshots(p, device, &n_snaps);
    static const int PITCH_CHANNEL[5] = {7, 6, 8, 8, 6}; /* BD SD TOM CYM HH */
    RawHit *raw = NULL;
    size_t n_raw = 0, cap_raw = 0;
    for (size_t ei = 0; ei < b->n_percs; ei++) {
        Perc *e = &b->percs[ei];
        if (e->device != device) continue;
        const char *family = e->family;
        if (!hit_family_known(family) && strcmp(family, "TOM") != 0) {
            loss_add(losses, "opll_rhythm_pcm_unsupported_family");
            continue;
        }
        double ratio = 1.0;
        if (strcmp(family, "TOM") == 0) {
            int ch = PITCH_CHANNEL[2];
            double hz = 0;
            int have = snap_hz_at(snaps, n_snaps, ch, e->start, &hz);
            double ref = hit_ref_hz(family);
            if (!have || hz <= 0) {
                loss_add(losses, "opll_rhythm_pcm_pitch_unknown");
            } else {
                ratio = hz / ref;
                if (ratio < 0.25 || ratio > 4.0) {
                    ratio = ratio < 0.25 ? 0.25 : 4.0;
                    loss_add(losses, "opll_rhythm_pcm_pitch_ratio_clamped");
                }
            }
        }
        long level = 0;
        if (!icurve_value(&e->volume, e->start, &level)) {
            level = 0;
            loss_add(losses, "opll_rhythm_pcm_level_unknown");
        }
        if (level < 0) level = 0;
        if (level > 15) level = 15;
        double gain = pow(10.0, -3.01 * (double)level / 20.0);
        gain *= pow(10.0, -0.75 * (double)rhythm_tl_offset / 20.0);
        size_t hn;
        const int32_t *hits = staged_hits(family, &hn);
        if (!hits) continue;
        if (n_raw == cap_raw) {
            cap_raw = cap_raw ? cap_raw * 2 : 16;
            raw = xrealloc(raw, cap_raw * sizeof *raw);
        }
        RawHit *r = &raw[n_raw++];
        r->start = e->start;
        r->rate = RHYTHM_PCM_RATE_HZ * ratio;
        r->n = hn;
        r->samples = xmalloc((hn ? hn : 1) * sizeof *r->samples);
        for (size_t k = 0; k < hn; k++) {
            long v = py_round(hits[k] * gain);
            if (v < -32768) v = -32768;
            if (v > 32767) v = 32767;
            r->samples[k] = (int32_t)v;
        }
        r->label = nxstrdup(family);
    }
    /* Group simultaneous hits, in ascending start order. */
    RawHit *hits_out = NULL;
    size_t n_hits = 0, cap_hits = 0;
    uint64_t *starts = xmalloc((n_raw ? n_raw : 1) * sizeof *starts);
    size_t n_starts = 0;
    for (size_t k = 0; k < n_raw; k++) starts[n_starts++] = raw[k].start;
    qsort(starts, n_starts, sizeof *starts, cmp_u64_local);
    {
        size_t w = 0;
        for (size_t k = 0; k < n_starts; k++)
            if (k == 0 || starts[k] != starts[k - 1]) starts[w++] = starts[k];
        n_starts = w;
    }
    for (size_t si = 0; si < n_starts; si++) {
        uint64_t start = starts[si];
        double asset_rate = 0;
        size_t count = 0;
        int members = 0;
        for (size_t k = 0; k < n_raw; k++)
            if (raw[k].start == start) members++;
        if (members == 1) {
            for (size_t k = 0; k < n_raw; k++) {
                if (raw[k].start != start) continue;
                if (n_hits == cap_hits) {
                    cap_hits = cap_hits ? cap_hits * 2 : 16;
                    hits_out = xrealloc(hits_out, cap_hits * sizeof *hits_out);
                }
                hits_out[n_hits] = raw[k];
                hits_out[n_hits].samples = raw[k].samples;
                raw[k].samples = NULL;
                hits_out[n_hits].label = raw[k].label;
                raw[k].label = NULL;
                n_hits++;
            }
            continue;
        }
        loss_addn(losses, "opll_rhythm_pcm_simultaneous_mixed", members - 1);
        for (size_t k = 0; k < n_raw; k++) {
            if (raw[k].start != start) continue;
            if (raw[k].rate > asset_rate) asset_rate = raw[k].rate;
            size_t c = (size_t)ceil((double)raw[k].n * asset_rate / raw[k].rate);
            if (c > count) count = c;
        }
        int32_t *mixed = xmalloc((count ? count : 1) * sizeof *mixed);
        for (size_t k = 0; k < count; k++) mixed[k] = 0;
        /* label: sorted family names joined with '+' */
        char label[256];
        label[0] = '\0';
        {
            const char *fams[64];
            int nf = 0;
            for (size_t k = 0; k < n_raw && nf < 64; k++)
                if (raw[k].start == start) fams[nf++] = raw[k].label;
            for (int a = 1; a < nf; a++) {
                const char *v = fams[a];
                int b2 = a;
                while (b2 > 0 && strcmp(fams[b2 - 1], v) > 0) {
                    fams[b2] = fams[b2 - 1];
                    b2--;
                }
                fams[b2] = v;
            }
            for (int a = 0; a < nf; a++) {
                if (a) strncat(label, "+", sizeof label - strlen(label) - 1);
                strncat(label, fams[a], sizeof label - strlen(label) - 1);
            }
        }
        for (size_t k = 0; k < n_raw; k++) {
            if (raw[k].start != start) continue;
            double other = raw[k].rate;
            for (size_t x = 0; x < count; x++) {
                double pos = (double)x * other / asset_rate;
                long left = (long)pos;
                if (left > (long)raw[k].n - 1) left = (long)raw[k].n - 1;
                long right = left + 1;
                if (right > (long)raw[k].n - 1) right = (long)raw[k].n - 1;
                double frac = pos - (double)(long)pos;
                mixed[x] += py_round(raw[k].samples[left] * (1 - frac) +
                                     raw[k].samples[right] * frac);
            }
        }
        long peak = 0;
        for (size_t k = 0; k < count; k++) {
            long v = mixed[k] < 0 ? -(long)mixed[k] : mixed[k];
            if (v > peak) peak = v;
        }
        if (peak > 32767) {
            double scale = 32767.0 / peak;
            for (size_t k = 0; k < count; k++)
                mixed[k] = py_round(mixed[k] * scale);
            loss_add(losses, "opll_rhythm_pcm_mix_normalized");
        }
        if (n_hits == cap_hits) {
            cap_hits = cap_hits ? cap_hits * 2 : 16;
            hits_out = xrealloc(hits_out, cap_hits * sizeof *hits_out);
        }
        hits_out[n_hits].start = start;
        hits_out[n_hits].rate = asset_rate;
        hits_out[n_hits].samples = mixed;
        hits_out[n_hits].n = count;
        hits_out[n_hits].label = nxstrdup(label);
        n_hits++;
    }
    free(starts);
    /* Sequential tail cuts and asset materialisation. */
    PcmAsset *assets = NULL;
    size_t n_assets = 0, cap_assets = 0;
    for (size_t i = 0; i < n_hits; i++) {
        RawHit *h = &hits_out[i];
        uint64_t start = h->start;
        size_t n = h->n;
        int32_t *samples = h->samples;
        uint64_t end = start + (uint64_t)ceil((double)n * 44100.0 / h->rate);
        if (i + 1 < n_hits && hits_out[i + 1].start < end) {
            long keep = (long)floor(((double)hits_out[i + 1].start -
                                     (double)start) * h->rate / 44100.0);
            if (keep < 16) {
                loss_add(losses, "opll_rhythm_pcm_hit_cut");
                continue;
            }
            n = (size_t)keep;
            end = hits_out[i + 1].start;
            loss_add(losses, "opll_rhythm_pcm_tail_cut");
        }
        if (end > b->end_sample) end = b->end_sample;
        if (n_assets == cap_assets) {
            cap_assets = cap_assets ? cap_assets * 2 : 16;
            assets = xrealloc(assets, cap_assets * sizeof *assets);
        }
        PcmAsset *a = &assets[n_assets++];
        memset(a, 0, sizeof *a);
        char idbuf[512];
        snprintf(idbuf, sizeof idbuf, "opll-rhythm:%d:%s:%zu",
                 b->devices[device].instance, h->label, i);
        a->asset_id = nxstrdup(idbuf);
        a->device = device;
        a->start = start;
        a->end = end;
        a->rate_hz = h->rate;
        a->rate_is_int = 0;
        a->samples = xmalloc((n ? n : 1) * sizeof *a->samples);
        memcpy(a->samples, samples, n * sizeof *a->samples);
        a->n_samples = n;
        a->cap_samples = n;
    }
    for (size_t i = 0; i < n_raw; i++) {
        free(raw[i].samples);
        free(raw[i].label);
    }
    free(raw);
    for (size_t i = 0; i < n_hits; i++) {
        free(hits_out[i].samples);
        free(hits_out[i].label);
    }
    free(hits_out);
    free(snaps);
    *out = assets;
    *n_out = n_assets;
    return 0;
}

/* ------------------------------------------------------------------ */
/* project_opll_rhythm_fm (opll_rhythm_fm)                             */
/* ------------------------------------------------------------------ */

typedef struct {
    const char *name;
    int has_noise;
    long noise;
    double gate_s;
    long fb, alg;
    long ops[4][10];
    double nominal_hz;
    long kc, kf;
} RhythmVoice;

static const int CARRIERS_REG[8][4] = {
    {3, -1, -1, -1}, {3, -1, -1, -1}, {3, -1, -1, -1}, {3, -1, -1, -1},
    {2, 3, -1, -1}, {1, 2, 3, -1}, {1, 2, 3, -1}, {0, 1, 2, 3}
};
static const int OPM_SLOTS_FM[4] = {0, 2, 1, 3};
#define NOISE_PULSE_SAMPLES 2293  /* int(0.052 * 44100) */

static int carrier_has(long alg, int slot) {
    if (alg < 0 || alg > 7) return 0;
    for (int i = 0; i < 4; i++)
        if (CARRIERS_REG[alg][i] == slot) return 1;
    return 0;
}

static long rhythm_level_of(const Perc *e) {
    long level = 0;
    if (!icurve_value(&e->volume, e->start, &level)) level = 0;
    if (level < 0) level = 0;
    if (level > 15) level = 15;
    return level;
}

int project_opll_rhythm_fm(Perf *p, const int *reserved,
                           size_t n_reserved, int force, long tl_offset,
                           VRows *rows, Losses *losses) {
    Builder *b = p->b;
    static JDValue *doc = NULL;
    if (!doc) doc = jd_parse(json_rhythm_fm_opll);
    const JDValue *voices_arr = doc ? jd_get(doc, "voices") : NULL;
    RhythmVoice voices[32];
    size_t n_voices = 0;
    static const char *OP_FIELDS[10] =
        {"mul", "tl", "ks", "ar", "d1r", "d2r", "sl", "rr", "dt", "am"};
    if (voices_arr && voices_arr->type == JD_ARRAY) {
        for (size_t i = 0; i < voices_arr->count && n_voices < 32; i++) {
            const JDValue *v = voices_arr->items[i];
            RhythmVoice *rv = &voices[n_voices++];
            memset(rv, 0, sizeof *rv);
            rv->name = jd_string(jd_get(v, "name"));
            const JDValue *noise = jd_get(v, "noise");
            rv->has_noise = noise && noise->type != JD_NULL;
            rv->noise = jd_int(noise, 0);
            rv->gate_s = jd_double(jd_get(v, "gate_s"), 0);
            rv->fb = dom_int(v, "fb", 0);
            rv->alg = dom_int(v, "alg", 0);
            const JDValue *ops = jd_get(v, "ops");
            for (int o = 0; o < 4; o++) {
                const JDValue *op = (ops && ops->type == JD_ARRAY &&
                                     o < (int)ops->count)
                    ? ops->items[o] : NULL;
                for (int f = 0; f < 10; f++)
                    rv->ops[o][f] = op ? dom_int(op, OP_FIELDS[f], 0) : 0;
            }
            rv->nominal_hz = jd_double(jd_get(v, "nominal_hz"), 0);
            rv->kc = dom_int(v, "kc", 0);
            rv->kf = dom_int(v, "kf", 0);
        }
    }
    int device = -1;
    size_t n_opll_devices = 0;
    for (size_t i = 0; i < b->n_devices; i++)
        if (strcmp(b->devices[i].chip, "opll") == 0) {
            if (device < 0) device = (int)i;
            n_opll_devices++;
        }
    if (device < 0) return 0;
    if (n_opll_devices > 1) {
        for (size_t i = 0; i < b->n_percs; i++)
            if (b->percs[i].device != device) {
                loss_add(losses, "opll_rhythm_fm_second_device_omitted");
                break;
            }
    }
    size_t n_events = 0;
    for (size_t i = 0; i < b->n_percs; i++)
        if (b->percs[i].device == device) n_events++;
    if (!n_events) return 0;
    int free_ch[8];
    size_t n_free = 0;
    for (int ch = 0; ch < 8; ch++) {
        int r = 0;
        for (size_t k = 0; k < n_reserved; k++)
            if (reserved[k] == ch) r = 1;
        if (!r) free_ch[n_free++] = ch;
    }
    int needs_noise = 0;
    for (size_t i = 0; i < n_voices; i++)
        if (voices[i].has_noise) needs_noise = 1;
    int channels[2];
    size_t n_channels = 0;
    for (size_t i = 0; i < n_free && n_channels < 2; i++)
        channels[n_channels++] = free_ch[i];
    if (needs_noise) {
        int has7 = 0, in_channels = 0;
        for (size_t i = 0; i < n_free; i++) if (free_ch[i] == 7) has7 = 1;
        for (size_t i = 0; i < n_channels; i++)
            if (channels[i] == 7) in_channels = 1;
        if (has7 && !in_channels) {
            if (n_channels > 1) n_channels = 1;
            /* channels = [7] + channels[:1] */
            int first = n_channels ? channels[0] : -1;
            channels[0] = 7;
            n_channels = first >= 0 ? 2 : 1;
            if (n_channels == 2) channels[1] = first;
        }
    }
    if (!n_channels) {
        if (!force)
            return fail(p, "No OPM channel available for FM rhythm; force permits explicitly reported omission");
        loss_addn(losses, "opll_rhythm_fm_no_channel", (long)n_events);
        return 0;
    }
    size_t n_snaps = 0;
    PitchSnap *snaps = pitch_snapshots(p, device, &n_snaps);
    double osc_ref = 42.5;
    {
        const JDValue *v = doc ? jd_get(doc, "tom_osc_ref_hz") : NULL;
        double d = jd_double(v, 0);
        if (d) osc_ref = d;
        else {
            v = doc ? jd_get(doc, "opll_tom_osc_hz") : NULL;
            d = jd_double(v, 0);
            if (d) osc_ref = d;
        }
    }
    /* Group events by start; per group keep the loudest
       len(channels) hits (stable by level). */
    int *hits = xmalloc(n_events * sizeof *hits);
    size_t n_hits = 0;
    {
        uint64_t *starts = xmalloc(n_events * sizeof *starts);
        size_t ns = 0;
        for (size_t i = 0; i < b->n_percs; i++)
            if (b->percs[i].device == device) starts[ns++] = b->percs[i].start;
        qsort(starts, ns, sizeof *starts, cmp_u64_local);
        size_t w = 0;
        for (size_t k = 0; k < ns; k++)
            if (k == 0 || starts[k] != starts[k - 1]) starts[w++] = starts[k];
        ns = w;
        int *group = xmalloc(n_events * sizeof *group);
        for (size_t si = 0; si < ns; si++) {
            size_t ng = 0;
            for (size_t i = 0; i < b->n_percs; i++)
                if (b->percs[i].device == device &&
                    b->percs[i].start == starts[si])
                    group[ng++] = (int)i;
            /* stable sort by level ascending */
            for (size_t a = 1; a < ng; a++) {
                int v = group[a];
                long lv = rhythm_level_of(&b->percs[v]);
                size_t bidx = a;
                while (bidx > 0 &&
                       rhythm_level_of(&b->percs[group[bidx - 1]]) > lv) {
                    group[bidx] = group[bidx - 1];
                    bidx--;
                }
                group[bidx] = v;
            }
            for (size_t k = n_channels; k < ng; k++)
                loss_add(losses, "opll_rhythm_fm_simultaneous_omitted");
            for (size_t k = 0; k < ng && k < n_channels; k++)
                hits[n_hits++] = group[k];
        }
        free(group);
        free(starts);
    }
    long busy_start_ch[8];
    long busy_end_ch[8];
    int busy_event_ch[8];
    for (int i = 0; i < 8; i++) {
        busy_start_ch[i] = 0;
        busy_end_ch[i] = -1;
        busy_event_ch[i] = -1;
    }
    long noise_state = -1;
    int64_t noise_due = -1;
    int noise_event = -1;
    for (size_t hi = 0; hi < n_hits; hi++) {
        Perc *e = &b->percs[hits[hi]];
        uint64_t start = e->start;
        /* flush_noise(start) */
        if (noise_state > 0 && noise_due >= 0 && noise_due <= (int64_t)start) {
            rows_push3(rows, noise_due, -0.7, 0x54, 0x0F, 0, e->device);
            /* The Python emit uses the hit that started the pulse;
               its device is this device either way. */
            noise_state = 0;
            noise_due = -1;
        }
        /* resolve() for table 'opll' */
        const RhythmVoice *voice = NULL;
        for (size_t vi = 0; vi < n_voices; vi++)
            if (voices[vi].name &&
                strcmp(voices[vi].name, e->family) == 0) {
                voice = &voices[vi];
                break;
            }
        if (!voice) {
            loss_add(losses, "opll_rhythm_fm_unsupported_family");
            continue;
        }
        long gate = (long)(voice->gate_s * 44100.0);
        uint64_t end = start + (uint64_t)gate;
        if (end > b->end_sample) end = b->end_sample;
        if (e->has_stop && e->stop < end) end = e->stop;
        long level = rhythm_level_of(e);
        int use_noise = voice->has_noise && n_channels &&
                        (channels[0] == 7 ||
                         (n_channels > 1 && channels[1] == 7));
        if (voice->has_noise && !use_noise)
            loss_add(losses, "opll_rhythm_fm_noise_channel_unavailable");
        int cand_ch[2];
        size_t n_cand = 0;
        for (size_t ci = 0; ci < n_channels; ci++)
            if (busy_end_ch[channels[ci]] <= (long)start)
                cand_ch[n_cand++] = channels[ci];
        int ch;
        if (!n_cand) {
            ch = channels[0];
            for (size_t ci = 1; ci < n_channels; ci++)
                if (busy_start_ch[channels[ci]] < busy_start_ch[ch])
                    ch = channels[ci];
            rows_push3(rows, (int64_t)start, -0.6, 0x54, 8, ch,
                       e->device);
            loss_add(losses, "opll_rhythm_fm_tail_cut");
        } else if (use_noise && (cand_ch[0] == 7 ||
                                 (n_cand == 2 && cand_ch[1] == 7))) {
            ch = 7;
        } else if (use_noise &&
                   (channels[0] == 7 ||
                    (n_channels > 1 && channels[1] == 7)) &&
                   busy_end_ch[7] > (long)start) {
            ch = cand_ch[0];
            use_noise = 0;
            loss_add(losses, "opll_rhythm_fm_noise_channel_unavailable");
        } else {
            ch = cand_ch[0];
        }
        if (ch == 7) {
            if (use_noise) {
                long value = 0x80 | voice->noise;
                if (noise_state != value) {
                    noise_state = value;
                    rows_push3(rows, (int64_t)start, -0.7, 0x54, 0x0F,
                               (int)value, e->device);
                }
                noise_due = (int64_t)start + NOISE_PULSE_SAMPLES;
                noise_event = hits[hi];
            } else {
                if (noise_state != 0) {
                    noise_state = 0;
                    rows_push3(rows, (int64_t)start, -0.7, 0x54, 0x0F, 0,
                               e->device);
                }
                noise_due = -1;
            }
        }
        rows_push3(rows, (int64_t)start, -0.5, 0x54, 0x20 + ch,
                   0xC0 | (int)(voice->fb << 3) | (int)voice->alg,
                   e->device);
        rows_push3(rows, (int64_t)start, -0.5, 0x54, 0x38 + ch, 0,
                   e->device);
        for (int logical = 0; logical < 4; logical++) {
            int is_carrier = carrier_has(voice->alg, OPM_SLOTS_FM[logical]);
            long tl = voice->ops[logical][1];
            if (is_carrier) {
                tl += (level << 2) + tl_offset;
                if (tl < 0) tl = 0;
                if (tl > 127) tl = 127;
            }
            int off = OPM_SLOTS_FM[logical] * 8 + ch;
            const long *op = voice->ops[logical];
            rows_push3(rows, (int64_t)start, -0.5, 0x54, 0x40 + off,
                       (int)((op[8] << 4) | op[0]), e->device);
            rows_push3(rows, (int64_t)start, -0.5, 0x54, 0x60 + off,
                       (int)tl, e->device);
            rows_push3(rows, (int64_t)start, -0.5, 0x54, 0x80 + off,
                       (int)((op[2] << 6) | op[3]), e->device);
            rows_push3(rows, (int64_t)start, -0.5, 0x54, 0xA0 + off,
                       (int)((op[9] << 7) | op[4]), e->device);
            rows_push3(rows, (int64_t)start, -0.5, 0x54, 0xC0 + off,
                       (int)op[5], e->device);
            rows_push3(rows, (int64_t)start, -0.5, 0x54, 0xE0 + off,
                       (int)((op[6] << 4) | op[7]), e->device);
        }
        long kc, kf;
        if (strcmp(e->family, "TOM") == 0) {
            double hz = 0;
            double ratio;
            if (!snap_hz_at(snaps, n_snaps, 8, start, &hz) || hz <= 0) {
                loss_add(losses, "opll_rhythm_fm_tom_pitch_unknown");
                ratio = 1.0;
            } else {
                ratio = hz / osc_ref;
            }
            hz = voice->nominal_hz * ratio;
            opm_pitch(hz, 3579545.0, 1, (int *)&kc, (int *)&kf);
        } else {
            kc = voice->kc;
            kf = voice->kf;
        }
        rows_push3(rows, (int64_t)start, -0.5, 0x54, 0x28 + ch, (int)kc,
                   e->device);
        rows_push3(rows, (int64_t)start, -0.5, 0x54, 0x30 + ch, (int)kf,
                   e->device);
        rows_push3(rows, (int64_t)start, 0, 0x54, 8, 0x78 | ch, e->device);
        for (size_t k = 0; k < e->volume.n; k++) {
            uint64_t at = e->volume.v[k].sample;
            if (!e->volume.v[k].has) continue;
            if (!(start < at && at < end)) continue;
            long vol = e->volume.v[k].v;
            if (vol < 0) vol = 0;
            if (vol > 15) vol = 15;
            if (vol == level) continue;
            for (int logical = 0; logical < 4; logical++) {
                if (!carrier_has(voice->alg, OPM_SLOTS_FM[logical]))
                    continue;
                int off = OPM_SLOTS_FM[logical] * 8 + ch;
                long tl = voice->ops[logical][1] + (vol << 2) + tl_offset;
                if (tl < 0) tl = 0;
                if (tl > 127) tl = 127;
                rows_push3(rows, (int64_t)at, -0.1, 0x54, 0x60 + off,
                           (int)tl, e->device);
            }
        }
        rows_push3(rows, (int64_t)end, 0.5, 0x54, 8, ch, e->device);
        busy_start_ch[ch] = (long)start;
        busy_end_ch[ch] = (long)end;
        busy_event_ch[ch] = hits[hi];
        (void)busy_event_ch;
        (void)noise_event;
    }
    if (noise_state > 0 && noise_due >= 0) {
        int64_t at = noise_due;
        if (at > (int64_t)b->end_sample) at = (int64_t)b->end_sample;
        rows_push3(rows, at, -0.7, 0x54, 0x0F, 0, device);
    }
    free(hits);
    free(snaps);
    return 0;
}

/* ------------------------------------------------------------------ */
/* fit_bank (pcm_target_budget)                                        */
/* ------------------------------------------------------------------ */

typedef struct {
    uint8_t *encoded;
    size_t enc_len;
    const int32_t *amplitudes;  /* borrowed */
    size_t n_amp;
    double rate_hz;
} BankCand;

static void bank_features(const BankCand *c, double out[22]) {
    const int32_t *audio = c->amplitudes;
    size_t size = c->n_amp;
    double envelope[20];
    for (int index = 0; index < 20; index++) {
        size_t low = (size_t)index * size / 20;
        size_t high = (size_t)(index + 1) * size / 20;
        size_t count = high - low;
        if (count > 64) count = 64;
        double sum = 0;
        for (size_t j = 0; j < count; j++) {
            size_t pos = low + j * (high - low) / count;
            double v = (double)audio[pos];
            sum += v * v;
        }
        envelope[index] = sqrt(sum / (count ? (double)count : 1.0));
    }
    double norm = 0;
    for (int i = 0; i < 20; i++) norm += envelope[i] * envelope[i];
    norm = sqrt(norm);
    if (norm == 0) norm = 1;
    for (int i = 0; i < 20; i++) out[i] = envelope[i] / norm;
    size_t count = size < 2048 ? size : 2048;
    long crossings = 0;
    if (count) {
        int prev_neg = audio[0] < 0;
        for (size_t j = 1; j < count; j++) {
            size_t pos = j * size / count;
            int neg = audio[pos] < 0;
            if (neg != prev_neg) crossings++;
            prev_neg = neg;
        }
    }
    double seconds = (double)size / c->rate_hz;
    double crossing_hz = crossings / (seconds > 1e-12 ? seconds : 1e-12);
    out[20] = log2(seconds > 1e-9 ? seconds : 1e-9) * 0.25;
    out[21] = log2(1 + crossing_hz) * 0.15;
}

/* Returns 0 on success (mapping/selected filled), 1 on ValueError.
   Candidates are indexed by sample_id (array position). */
static int fit_bank(const BankCand *cands, size_t n, const long *usage,
                    long budget, long **mapping_out,
                    long **selected_out, size_t *n_selected_out) {
    long *mapping = xmalloc((n ? n : 1) * sizeof *mapping);
    long total = 0;
    for (size_t i = 0; i < n; i++) total += (long)cands[i].enc_len;
    if (total <= budget) {
        for (size_t i = 0; i < n; i++) mapping[i] = (long)i;
        long *sel = xmalloc((n ? n : 1) * sizeof *sel);
        for (size_t i = 0; i < n; i++) sel[i] = (long)i;
        *mapping_out = mapping;
        *selected_out = sel;
        *n_selected_out = n;
        return 0;
    }
    /* candidate representatives within budget */
    long *cand = xmalloc((n ? n : 1) * sizeof *cand);
    size_t n_cand = 0;
    for (size_t i = 0; i < n; i++)
        if ((long)cands[i].enc_len <= budget) cand[n_cand++] = (long)i;
    if (!n_cand) { free(cand); free(mapping); return 1; }
    int *active = xmalloc((n ? n : 1) * sizeof *active);
    int *onset = xmalloc((n ? n : 1) * sizeof *onset);
    int any_active = 0, any_onset = 0;
    for (size_t i = 0; i < n; i++) {
        const BankCand *c = &cands[i];
        int act = 0, ons = 0;
        if (c->n_amp) {
            int32_t mn = c->amplitudes[0], mx = c->amplitudes[0];
            for (size_t k = 1; k < c->n_amp; k++) {
                if (c->amplitudes[k] < mn) mn = c->amplitudes[k];
                if (c->amplitudes[k] > mx) mx = c->amplitudes[k];
            }
            act = mx > mn;
            size_t n64 = c->n_amp < 64 ? c->n_amp : 64;
            mn = mx = c->amplitudes[0];
            for (size_t k = 1; k < n64; k++) {
                if (c->amplitudes[k] < mn) mn = c->amplitudes[k];
                if (c->amplitudes[k] > mx) mx = c->amplitudes[k];
            }
            ons = mx > mn;
        }
        active[i] = act;
        onset[i] = ons;
        any_active |= act;
        any_onset |= ons;
    }
    long *first_c = xmalloc(n_cand * sizeof *first_c);
    size_t n_first = 0;
    for (size_t i = 0; i < n_cand; i++) {
        long sid = cand[i];
        if (any_onset && !onset[sid]) continue;
        if (!any_onset && any_active && !active[sid]) continue;
        first_c[n_first++] = sid;
    }
    if (!n_first) {
        free(first_c); free(active); free(onset); free(cand); free(mapping);
        return 1;
    }
    double *features = xmalloc((n ? n : 1) * 22 * sizeof *features);
    for (size_t i = 0; i < n; i++) bank_features(&cands[i], features + i * 22);
    double *dist = xmalloc((n ? n : 1) * (n_cand ? n_cand : 1) * sizeof *dist);
    for (size_t i = 0; i < n; i++)
        for (size_t j = 0; j < n_cand; j++) {
            double s = 0;
            for (int f = 0; f < 22; f++) {
                double d = features[i * 22 + f] - features[cand[j] * 22 + f];
                s += d * d;
            }
            dist[i * n_cand + j] = sqrt(s);
        }
#define BANK_ELIGIBLE(sid, rep) \
    ((!active[sid] || active[rep]) && (!onset[sid] || onset[rep]))
#define BANK_SCORE(sid, repj) \
    (BANK_ELIGIBLE(sid, cand[repj]) ? dist[(sid) * n_cand + (repj)] \
                                    : INFINITY)
    long *weights = xmalloc((n ? n : 1) * sizeof *weights);
    for (size_t i = 0; i < n; i++)
        weights[i] = usage[i] > 1 ? usage[i] : 1;
    /* first representative */
    long first = -1;
    double first_cost = 0;
    for (size_t fi = 0; fi < n_first; fi++) {
        long rep = first_c[fi];
        size_t repj = 0;
        for (size_t j = 0; j < n_cand; j++) if (cand[j] == rep) repj = j;
        double sum = 0;
        for (size_t sid = 0; sid < n; sid++)
            sum += (double)weights[sid] * BANK_SCORE(sid, repj);
        if (first < 0 || sum < first_cost) { first = rep; first_cost = sum; }
    }
    long *selected = xmalloc((n ? n : 1) * sizeof *selected);
    size_t n_sel = 0;
    selected[n_sel++] = first;
    long remaining = budget - (long)cands[first].enc_len;
    double *nearest = xmalloc((n ? n : 1) * sizeof *nearest);
    {
        size_t fj = 0;
        for (size_t j = 0; j < n_cand; j++) if (cand[j] == first) fj = j;
        for (size_t sid = 0; sid < n; sid++) nearest[sid] = BANK_SCORE(sid, fj);
    }
    for (;;) {
        long choice = -1;
        double choice_gain = 0;
        for (size_t j = 0; j < n_cand; j++) {
            long rep = cand[j];
            int in_sel = 0;
            for (size_t s = 0; s < n_sel; s++) if (selected[s] == rep) in_sel = 1;
            if (in_sel) continue;
            if ((long)cands[rep].enc_len > remaining) continue;
            double gain = 0;
            for (size_t sid = 0; sid < n; sid++) {
                if (!BANK_ELIGIBLE(sid, rep)) continue;
                double sc = BANK_SCORE(sid, j);
                double d = nearest[sid] - sc;
                if (d > 0) gain += (double)weights[sid] * d;
            }
            if (choice < 0 || gain > choice_gain) {
                choice = rep;
                choice_gain = gain;
            }
        }
        if (choice < 0 || choice_gain <= 0) break;
        selected[n_sel++] = choice;
        remaining -= (long)cands[choice].enc_len;
        size_t cj = 0;
        for (size_t j = 0; j < n_cand; j++) if (cand[j] == choice) cj = j;
        for (size_t sid = 0; sid < n; sid++) {
            double sc = BANK_SCORE(sid, cj);
            if (sc < nearest[sid]) nearest[sid] = sc;
        }
    }
    /* selected sorted ascending */
    for (size_t i = 1; i < n_sel; i++) {
        long v = selected[i];
        size_t j = i;
        while (j > 0 && selected[j - 1] > v) { selected[j] = selected[j - 1]; j--; }
        selected[j] = v;
    }
    for (size_t sid = 0; sid < n; sid++) {
        int self = 0;
        for (size_t s = 0; s < n_sel; s++) if (selected[s] == (long)sid) self = 1;
        if (self && BANK_ELIGIBLE(sid, sid)) { mapping[sid] = (long)sid; continue; }
        long best = -1;
        double best_d = 0;
        for (size_t s = 0; s < n_sel; s++) {
            long rep = selected[s];
            if (!BANK_ELIGIBLE(sid, rep)) continue;
            size_t rj = 0;
            for (size_t j = 0; j < n_cand; j++) if (cand[j] == rep) rj = j;
            double d = dist[sid * n_cand + rj];
            if (best < 0 || d < best_d) { best = rep; best_d = d; }
        }
        if (best < 0) {
            free(features); free(dist); free(weights); free(nearest);
            free(first_c); free(active); free(onset); free(cand);
            free(mapping); free(selected);
            return 1;
        }
        mapping[sid] = best;
    }
    free(features); free(dist); free(weights); free(nearest);
    free(first_c); free(active); free(onset); free(cand);
    *mapping_out = mapping;
    *selected_out = selected;
    *n_selected_out = n_sel;
    return 0;
#undef BANK_ELIGIBLE
#undef BANK_SCORE
}

/* ------------------------------------------------------------------ */
/* Shared byte-buffer helper for PCM image / prefix assembly           */
/* ------------------------------------------------------------------ */

typedef struct {
    uint8_t *buf;
    size_t len, cap;
} BBuf;

static void bb_add(BBuf *b, const void *data, size_t n) {
    if (b->len + n > b->cap) {
        size_t cap = b->cap ? b->cap : 256;
        while (cap < b->len + n) cap *= 2;
        b->buf = xrealloc(b->buf, cap);
        b->cap = cap;
    }
    memcpy(b->buf + b->len, data, n);
    b->len += n;
}

static void bb_u32le(BBuf *b, uint32_t v) {
    uint8_t bytes[4] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16),
                        (uint8_t)(v >> 24)};
    bb_add(b, bytes, 4);
}

static void bb_block(BBuf *out, int type, const uint8_t *image,
                     size_t image_len, int instance_flag) {
    uint8_t head[3] = {0x67, 0x66, (uint8_t)type};
    bb_add(out, head, 3);
    bb_u32le(out, (uint32_t)(8 + image_len) |
                      (instance_flag ? 0x80000000u : 0u));
    bb_u32le(out, (uint32_t)image_len);
    bb_u32le(out, 0);
    bb_add(out, image, image_len);
}

/* ------------------------------------------------------------------ */
/* project_dac_timeline (opn2_target_vgm, budget policy 'replace')     */
/* ------------------------------------------------------------------ */

typedef struct {
    int64_t at;
    int byte;
    long identity;
    int has_identity;
    long offset;
    int has_offset;
    long step;
    int has_step;
} TlPoint;

typedef struct {
    uint8_t *encoded;
    size_t enc_len;
    int32_t *amplitudes;
    size_t n_amp;
    long delta_n;
    double rate_hz;
    long samples;
    long address;
} DacSample;

typedef struct {
    int present;
    int sample;
    int64_t start, stop;
    long playback_delta;
    int has_playback_delta;
} DacPrepared;

typedef struct {
    int run;
    long long num, den; /* natural rate num/den */
    int64_t stop;
    int32_t *amp;
    size_t n_amp;
    uint8_t *key;
    size_t key_len;
} DacDesc;

static int cmp_i64(const void *a, const void *b) {
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return x < y ? -1 : x > y;
}

static int dac_add_sample(DacSample **list, size_t *n, size_t *cap,
                          uint8_t *encoded, size_t enc_len, long delta,
                          double rate, long count, int32_t *amp,
                          size_t n_amp, long *img_len) {
    if (*n == *cap) {
        *cap = *cap ? *cap * 2 : 16;
        *list = xrealloc(*list, *cap * sizeof **list);
    }
    DacSample *s = &(*list)[(*n)++];
    s->encoded = encoded;
    s->enc_len = enc_len;
    s->amplitudes = amp;
    s->n_amp = n_amp;
    s->delta_n = delta;
    s->rate_hz = rate;
    s->samples = count;
    s->address = *img_len;
    *img_len += (long)enc_len;
    return (int)(*n - 1);
}

static int project_dac_timeline(Perf *p, const TlPoint *timeline_in,
                                size_t n_tl, const int64_t *splits,
                                size_t n_splits, const char *target,
                                int device, VRows *rows,
                                uint8_t **prefix, size_t *prefix_len,
                                Losses *losses) {
    *prefix = NULL;
    *prefix_len = 0;
    int is_y8950 = strcmp(target, "y8950") == 0;
    long clock = is_y8950 ? 3579545L : 8000000L;
    long divisor = is_y8950 ? 72L * 65536L : 144L * 65536L;
    long budget = 262144L;
    int64_t source_end = (int64_t)p->b->end_sample;
    if (!n_tl) return 0;
    /* cuts: loop splits plus capacity partitions */
    int64_t *cuts = NULL;
    size_t n_cuts = 0, cap_cuts = 0;
    for (size_t i = 0; i < n_splits; i++) {
        int64_t cut = splits[i];
        if (cut > 0 && cut < source_end) {
            if (n_cuts == cap_cuts) {
                cap_cuts = cap_cuts ? cap_cuts * 2 : 16;
                cuts = xrealloc(cuts, cap_cuts * sizeof *cuts);
            }
            cuts[n_cuts++] = cut;
        }
    }
    {
        long window = (budget / 32 - 1) * 64;
        if (window < 2) window = 2;
        for (int64_t pt = timeline_in[0].at + window; pt < source_end;
             pt += window) {
            if (n_cuts == cap_cuts) {
                cap_cuts = cap_cuts ? cap_cuts * 2 : 16;
                cuts = xrealloc(cuts, cap_cuts * sizeof *cuts);
            }
            cuts[n_cuts++] = pt;
        }
    }
    qsort(cuts, n_cuts, sizeof *cuts, cmp_i64);
    {
        size_t w = 0;
        for (size_t i = 0; i < n_cuts; i++)
            if (!i || cuts[i] != cuts[i - 1]) cuts[w++] = cuts[i];
        n_cuts = w;
    }
    /* mutable timeline with cut insertions */
    TlPoint *tl = xmalloc((n_tl + n_cuts + 1) * sizeof *tl);
    size_t n_t = 0;
    for (size_t i = 0; i < n_tl; i++) tl[n_t++] = timeline_in[i];
    for (size_t ci = 0; ci < n_cuts; ci++) {
        int64_t cut = cuts[ci];
        for (size_t i = 0; i + 1 < n_t; i++) {
            if (tl[i].at < cut && cut < tl[i + 1].at &&
                tl[i + 1].at - tl[i].at <= 441) {
                memmove(&tl[i + 2], &tl[i + 1], (n_t - i - 1) * sizeof *tl);
                tl[i + 1] = tl[i];
                tl[i + 1].at = cut;
                tl[i + 1].has_offset = 0;
                n_t++;
                loss_add(losses, "dac_loop_boundary_held_sample_inserted");
                break;
            }
        }
    }
    /* runs */
    size_t *run_first = xmalloc(n_t * sizeof *run_first);
    size_t *run_count = xmalloc(n_t * sizeof *run_count);
    size_t n_runs = 0;
    {
        size_t start = 0;
        for (size_t i = 1; i <= n_t; i++) {
            int split = 0;
            if (i < n_t) {
                const TlPoint *prev = &tl[i - 1], *row = &tl[i];
                long pstep = (prev->has_step && prev->step != 0)
                                 ? prev->step : 1;
                int offset_break = row->has_offset && prev->has_offset &&
                                   row->offset != prev->offset + pstep;
                int loop_break = 0;
                for (size_t ci = 0; ci < n_cuts; ci++)
                    if (prev->at < cuts[ci] && cuts[ci] <= row->at)
                        loop_break = 1;
                split = row->at - prev->at > 441 || offset_break || loop_break;
            }
            if (i == n_t || split) {
                run_first[n_runs] = start;
                run_count[n_runs] = i - start;
                n_runs++;
                start = i;
            }
        }
    }
    DacPrepared *prepared = xmalloc((n_runs ? n_runs : 1) * sizeof *prepared);
    memset(prepared, 0, (n_runs ? n_runs : 1) * sizeof *prepared);
    int64_t *run_start = xmalloc((n_runs ? n_runs : 1) * sizeof *run_start);
    int64_t *run_stop = xmalloc((n_runs ? n_runs : 1) * sizeof *run_stop);
    DacSample *samples = NULL;
    size_t n_samples = 0, cap_samples = 0;
    long img_len = 0;
    /* waveform dedup inventory */
    uint8_t (*digests)[32] = NULL;
    int *digest_sample = NULL;
    size_t n_digests = 0, cap_digests = 0;
    DacDesc *descs = NULL;
    size_t n_descs = 0, cap_descs = 0;
    for (size_t ri = 0; ri < n_runs; ri++) {
        const TlPoint *run = &tl[run_first[ri]];
        size_t rn = run_count[ri];
        /* median positive gap */
        int64_t *gaps = xmalloc((rn ? rn : 1) * sizeof *gaps);
        size_t n_gaps = 0;
        for (size_t i = 0; i + 1 < rn; i++)
            if (run[i + 1].at > run[i].at) gaps[n_gaps++] = run[i + 1].at - run[i].at;
        qsort(gaps, n_gaps, sizeof *gaps, cmp_i64);
        int64_t hold = n_gaps ? gaps[n_gaps / 2] : 1;
        free(gaps);
        int64_t start = run[0].at;
        int64_t stop = run[rn - 1].at + hold;
        if (stop > source_end) stop = source_end;
        if (ri + 1 < n_runs && tl[run_first[ri + 1]].at < stop)
            stop = tl[run_first[ri + 1]].at;
        run_start[ri] = start;
        run_stop[ri] = stop;
        if (stop - start < 2) {
            loss_add(losses, "dac_subsample_runs_dropped");
            continue;
        }
        int stream_based = 0;
        for (size_t i = 0; i < rn; i++)
            if (run[i].has_offset) stream_based = 1;
        if (stream_based) {
            if (n_descs == cap_descs) {
                cap_descs = cap_descs ? cap_descs * 2 : 16;
                descs = xrealloc(descs, cap_descs * sizeof *descs);
            }
            DacDesc *d = &descs[n_descs++];
            d->run = (int)ri;
            d->num = (long long)rn * 44100;
            d->den = stop - start;
            d->stop = stop;
            d->n_amp = rn;
            d->amp = xmalloc((rn ? rn : 1) * sizeof *d->amp);
            d->key = xmalloc(rn ? rn : 1);
            d->key_len = rn;
            for (size_t i = 0; i < rn; i++) {
                d->amp[i] = (run[i].byte - 128) * 256;
                d->key[i] = (uint8_t)run[i].byte;
            }
            continue;
        }
        size_t wlen = (size_t)(stop - start);
        int32_t *wave = xmalloc((wlen ? wlen : 1) * sizeof *wave);
        for (size_t i = 0; i < rn; i++) {
            int64_t from = run[i].at - start;
            int64_t to = (i + 1 < rn ? run[i + 1].at : stop) - start;
            for (int64_t k = from; k < to; k++)
                wave[k] = (run[i].byte - 128) * 256;
        }
        long delta = round128((__int128)44100 * divisor,
                              (long long)(hold * clock));
        if (delta < 1) delta = 1;
        if (delta > 65535) delta = 65535;
        long count = 2 * round128((__int128)(stop - start) * clock * delta,
                                  (long long)(divisor * 88200LL));
        if (count < 2) count = 2;
        if (count % 64) count += 64 - count % 64;
        int32_t *resampled = xmalloc((size_t)count * sizeof *resampled);
        {
            long long rnum = 44100LL * divisor;
            long long rden = (long long)clock * delta;
            for (long i = 0; i < count; i++) {
                __int128 pnum = (__int128)(2 * i + 1) * rnum - rden;
                long long pden = 2 * rden;
                if (pnum < 0) pnum = 0;
                long long flr = (long long)(pnum / pden);
                long long low = flr;
                if (low > (long long)wlen - 1) low = (long long)wlen - 1;
                long long high = low + 1;
                if (high > (long long)wlen - 1) high = (long long)wlen - 1;
                __int128 fnum = pnum - (__int128)flr * pden;
                __int128 vnum = (__int128)wave[low] * pden +
                                (__int128)(wave[high] - wave[low]) * fnum;
                resampled[i] = (int32_t)round128(vnum, pden);
            }
        }
        free(wave);
        uint8_t digest[32];
        {
            Sha256 s;
            sha256_init(&s);
            for (long i = 0; i < count; i++) {
                uint16_t v = (uint16_t)(int16_t)resampled[i];
                uint8_t bytes[2] = {(uint8_t)v, (uint8_t)(v >> 8)};
                sha256_update(&s, bytes, 2);
            }
            sha256_final(&s, digest);
        }
        int sample_idx = -1;
        for (size_t i = 0; i < n_digests; i++)
            if (memcmp(digests[i], digest, 32) == 0) {
                sample_idx = digest_sample[i];
                break;
            }
        if (sample_idx < 0) {
            size_t enc_len;
            uint8_t *encoded = encode_adpcm_b(resampled, (size_t)count,
                                              &enc_len);
            double rate = (double)(clock * delta) / (double)divisor;
            sample_idx = dac_add_sample(&samples, &n_samples, &cap_samples,
                                        encoded, enc_len, delta, rate, count,
                                        resampled, (size_t)count, &img_len);
            if (n_digests == cap_digests) {
                cap_digests = cap_digests ? cap_digests * 2 : 16;
                digests = xrealloc(digests, cap_digests * sizeof *digests);
                digest_sample = xrealloc(digest_sample,
                                         cap_digests * sizeof *digest_sample);
            }
            memcpy(digests[n_digests], digest, 32);
            digest_sample[n_digests] = sample_idx;
            n_digests++;
        } else {
            free(resampled);
        }
        prepared[ri].present = 1;
        prepared[ri].sample = sample_idx;
        prepared[ri].start = start;
        prepared[ri].stop = stop;
    }
    /* stream groups: identical byte sequences, first-appearance order */
    for (size_t gi = 0; gi < n_descs; gi++) {
        int grouped = 0;
        for (size_t gj = 0; gj < gi; gj++)
            if (descs[gj].key_len == descs[gi].key_len &&
                memcmp(descs[gj].key, descs[gi].key, descs[gi].key_len) == 0)
                grouped = 1;
        if (grouped) continue;
        /* group members in descriptor order */
        size_t *members = xmalloc((n_descs ? n_descs : 1) * sizeof *members);
        size_t n_members = 0;
        for (size_t gj = gi; gj < n_descs; gj++)
            if (descs[gj].key_len == descs[gi].key_len &&
                memcmp(descs[gj].key, descs[gi].key, descs[gi].key_len) == 0)
                members[n_members++] = gj;
        /* stable sort by natural rate */
        for (size_t a = 1; a < n_members; a++) {
            size_t v = members[a];
            size_t bidx = a;
            while (bidx > 0) {
                const DacDesc *x = &descs[members[bidx - 1]];
                const DacDesc *y = &descs[v];
                __int128 lhs = (__int128)x->num * y->den;
                __int128 rhs = (__int128)y->num * x->den;
                if (lhs <= rhs) break;
                members[bidx] = members[bidx - 1];
                bidx--;
            }
            members[bidx] = v;
        }
        /* clusters */
        size_t ci = 0;
        while (ci < n_members) {
            size_t cj = ci + 1;
            while (cj < n_members) {
                const DacDesc *first = &descs[members[ci]];
                const DacDesc *d = &descs[members[cj]];
                __int128 lhs = (__int128)d->num * 100 * first->den;
                __int128 rhs = (__int128)first->num * 103 * d->den;
                if (lhs <= rhs) cj++;
                else break;
            }
            const DacDesc *median = &descs[members[ci + (cj - ci) / 2]];
            long delta = round128((__int128)median->num * divisor,
                                  (long long)(median->den * clock));
            if (delta < 1) delta = 1;
            if (delta > 65535) delta = 65535;
            const DacDesc *first = &descs[members[ci]];
            size_t count = first->n_amp;
            size_t padded = count;
            if (padded % 64) padded += 64 - padded % 64;
            int32_t *amp = xmalloc(padded * sizeof *amp);
            for (size_t k = 0; k < padded; k++)
                amp[k] = first->amp[k < count ? k : count - 1];
            size_t enc_len;
            uint8_t *encoded = encode_adpcm_b(amp, padded, &enc_len);
            double rate = (double)(clock * delta) / (double)divisor;
            int sample_idx = dac_add_sample(&samples, &n_samples,
                                            &cap_samples, encoded, enc_len,
                                            delta, rate, (long)padded, amp,
                                            padded, &img_len);
            for (size_t k = ci; k < cj; k++) {
                const DacDesc *d = &descs[members[k]];
                prepared[d->run].present = 1;
                prepared[d->run].sample = sample_idx;
                prepared[d->run].start = run_start[d->run];
                prepared[d->run].stop = d->stop;
            }
            ci = cj;
        }
        free(members);
    }
    int rc = 0;
    long *mapping = NULL, *selected = NULL;
    size_t n_selected = 0;
    int banked = 0;
    if (img_len > budget && n_samples) {
        long *usage = xmalloc(n_samples * sizeof *usage);
        for (size_t i = 0; i < n_samples; i++) usage[i] = 0;
        for (size_t ri = 0; ri < n_runs; ri++)
            if (prepared[ri].present) usage[prepared[ri].sample]++;
        BankCand *cands = xmalloc(n_samples * sizeof *cands);
        for (size_t i = 0; i < n_samples; i++) {
            cands[i].encoded = samples[i].encoded;
            cands[i].enc_len = samples[i].enc_len;
            cands[i].amplitudes = samples[i].amplitudes;
            cands[i].n_amp = samples[i].n_amp;
            cands[i].rate_hz = samples[i].rate_hz;
        }
        int ferr = fit_bank(cands, n_samples, usage, budget, &mapping,
                            &selected, &n_selected);
        free(cands);
        free(usage);
        if (ferr) {
            rc = fail(p, "PCM DRAM bank cannot fit its representatives");
            goto dac_done;
        }
        banked = 1;
        long addr = 0;
        for (size_t i = 0; i < n_selected; i++) {
            samples[selected[i]].address = addr;
            addr += (long)samples[selected[i]].enc_len;
        }
        img_len = addr;
        long reused = 0;
        for (size_t ri = 0; ri < n_runs; ri++) {
            if (!prepared[ri].present) continue;
            int orig = prepared[ri].sample;
            int rep = (int)mapping[orig];
            if (rep != orig) {
                double req = (double)samples[orig].delta_n *
                             (double)samples[rep].samples /
                             (double)samples[orig].samples;
                long pd = py_round(req);
                if (pd < 1) pd = 1;
                if (pd > 65535) pd = 65535;
                prepared[ri].playback_delta = pd;
                prepared[ri].has_playback_delta = 1;
                prepared[ri].sample = rep;
                reused++;
            }
        }
        loss_addn(losses, "dac_budget_reused_playbacks", reused);
        long replaced_count = 0;
        for (size_t i = 0; i < n_samples; i++)
            if (mapping[i] != (long)i) replaced_count++;
        loss_addn(losses, "dac_budget_replaced_samples", replaced_count);
    }
    if (n_samples) {
        /* assemble the final image */
        BBuf image = {0};
        if (banked) {
            for (size_t i = 0; i < n_selected; i++)
                bb_add(&image, samples[selected[i]].encoded,
                       samples[selected[i]].enc_len);
        } else {
            for (size_t i = 0; i < n_samples; i++)
                bb_add(&image, samples[i].encoded, samples[i].enc_len);
        }
        int cmd = is_y8950 ? 0x5C : 0x57;
        int reset_reg = is_y8950 ? 7 : 0;
        rows_push3(rows, 0, 0, cmd, reset_reg, 1, device);
        rows_push3(rows, 0, 0, cmd, reset_reg, 0, device);
        for (size_t ri = 0; ri < n_runs; ri++) {
            if (!prepared[ri].present) continue;
            const DacSample *s = &samples[prepared[ri].sample];
            long delta = prepared[ri].has_playback_delta
                             ? prepared[ri].playback_delta
                             : s->delta_n;
            int64_t start = prepared[ri].start, stop = prepared[ri].stop;
            rows_push3(rows, start, 0, cmd, reset_reg, 1, device);
            rows_push3(rows, start, 0, cmd, reset_reg, 0, device);
            if (is_y8950) {
                long su = s->address >> 2;
                long tu = (s->address + (long)s->enc_len - 1) >> 2;
                static const int regs[9] = {8, 9, 10, 11, 12, 16, 17, 18, 7};
                long vals[9] = {0, su & 255, su >> 8, tu & 255, tu >> 8,
                                delta & 255, delta >> 8, 0xFF, 0x80};
                for (int k = 0; k < 9; k++)
                    rows_push3(rows, start, 1, cmd, regs[k], (int)vals[k],
                               device);
            } else {
                long su = s->address >> 5;
                long eu = (s->address + (long)s->enc_len) >> 5;
                static const int regs[11] = {1, 2, 3, 4, 5, 9, 10, 11, 12, 13, 0};
                long vals[11] = {0xC2, su & 255, su >> 8, (eu - 1) & 255,
                                 (eu - 1) >> 8, delta & 255, delta >> 8, 0xFF,
                                 0xFF, 0xFF, 0xA0};
                for (int k = 0; k < 11; k++)
                    rows_push3(rows, start, 1, cmd, regs[k], (int)vals[k],
                               device);
            }
            rows_push3(rows, stop, 0, cmd, reset_reg, 1, device);
        }
        BBuf block = {0};
        bb_block(&block, is_y8950 ? 0x88 : 0x81, image.buf, image.len, 0);
        *prefix = block.buf;
        *prefix_len = block.len;
        free(image.buf);
    }
dac_done:
    free(mapping);
    free(selected);
    for (size_t i = 0; i < n_samples; i++) {
        free(samples[i].encoded);
        free(samples[i].amplitudes);
    }
    free(samples);
    for (size_t i = 0; i < n_descs; i++) {
        free(descs[i].amp);
        free(descs[i].key);
    }
    free(descs);
    free(digests);
    free(digest_sample);
    free(prepared);
    free(run_start);
    free(run_stop);
    free(run_first);
    free(run_count);
    free(tl);
    free(cuts);
    return rc;
}

/* ------------------------------------------------------------------ */
/* project_msm6258 (musical_msm6258_target)                            */
/* ------------------------------------------------------------------ */

typedef struct {
    uint8_t *encoded;
    size_t enc_len;
    int32_t *amplitudes; /* unpadded */
    size_t n_amp;
    double rate_hz;
    long valid_samples;
    long encoded_samples;
    int origin; /* index in the pre-stream candidate list */
} MsmCand;

typedef struct {
    const PcmAsset *asset;
    int64_t start, stop;
    int orig_sid, sid;
    long delta_n;
    long valid_samples;
    int pan_bits;
    double origin_pos;
    int block_sid; /* -1 when unset */
    int block_index;
} MsmPlay;

typedef struct {
    BBuf image;
    int64_t first_sample; /* -1 = None */
} MsmBlock;

static int asset_ptr_cmp(const void *a, const void *b, void *ctx) {
    const PcmAsset *x = *(const PcmAsset *const *)a;
    const PcmAsset *y = *(const PcmAsset *const *)b;
    (void)ctx;
    if (x->start != y->start) return x->start < y->start ? -1 : 1;
    return strcmp(x->asset_id, y->asset_id);
}

static const JDValue *asset_params(const PcmAsset *a, JDValue **cache) {
    if (!*cache && a->params_json) *cache = jd_parse(a->params_json);
    return *cache;
}

static int project_msm6258(Perf *p, PcmAsset *assets, size_t n_assets,
                           const char *target, int force, VRows *rows,
                           uint8_t **prefix, size_t *prefix_len,
                           Losses *losses) {
    *prefix = NULL;
    *prefix_len = 0;
    int is_y8950 = strcmp(target, "y8950") == 0;
    long clock = is_y8950 ? 3579545L : 8000000L;
    long divisor = is_y8950 ? 72L * 65536L : 144L * 65536L;
    long budget = 262144L;
    int cmd = is_y8950 ? 0x5C : 0x57;
    /* sorted msm6258 assets */
    const PcmAsset **sorted = xmalloc((n_assets ? n_assets : 1) *
                                      sizeof *sorted);
    size_t n_sorted = 0;
    for (size_t i = 0; i < n_assets; i++)
        if (strcmp(p->b->devices[assets[i].device].chip, "msm6258") == 0)
            sorted[n_sorted++] = &assets[i];
    qsort_r(sorted, n_sorted, sizeof *sorted, asset_ptr_cmp, NULL);
    MsmCand *cands = NULL;
    size_t n_cands = 0, cap_cands = 0;
    uint8_t (*digests)[32] = NULL;
    int *digest_sid = NULL;
    size_t n_digests = 0, cap_digests = 0;
    MsmPlay *plays = NULL;
    size_t n_plays = 0, cap_plays = 0;
    JDValue **doms = xmalloc((n_sorted ? n_sorted : 1) * sizeof *doms);
    for (size_t i = 0; i < n_sorted; i++) doms[i] = NULL;
    int rc = 0;
    uint64_t previous = 0;
    long frames = 0;
    int64_t loop = p->loop_sample;
    MsmBlock *blocks = NULL;
    size_t n_blocks = 0, cap_blocks = 0;
    int stream_mode = 0;
    long *mapping = NULL, *selected = NULL;
    size_t n_selected = 0;
    long *addresses = NULL;
    MsmCand *final_cands = NULL;
    size_t n_final = 0;
    BBuf bank_image = {0};
    for (size_t ai = 0; ai < n_sorted; ai++) {
        const PcmAsset *asset = sorted[ai];
        if (asset->start < previous) {
            rc = fail(p, "Overlapping MSM6258 assets need an explicit source mix model");
            goto msm_done;
        }
        previous = asset->end;
        if (asset->end <= asset->start) continue;
        if (!asset->n_samples) {
            rc = fail(p, "MSM6258 musical PCM has no decoded samples");
            goto msm_done;
        }
        if ((double)(asset->end - asset->start) * asset->rate_hz / 44100.0 >
            (double)asset->n_samples + 1) {
            rc = fail(p, "MSM6258 decoded samples do not cover their declared interval");
            goto msm_done;
        }
        const JDValue *dom = asset_params(asset, &doms[ai]);
        long pan = dom ? jd_int(jd_get(dom, "pan"), -1) : -1;
        if (pan < 0 || pan > 3) {
            rc = fail(p, "MSM6258 PCM pan is unknown");
            goto msm_done;
        }
        if (pan == 3) {
            loss_add(losses, "msm6258_muted_source_assets_not_encoded");
            continue;
        }
        int pan_bits = 3 ^ (int)pan;
        if (is_y8950 && pan_bits != 3)
            loss_add(losses, "msm6258_stereo_folded_to_mono");
        double natural = asset->rate_hz < 44100.0 ? asset->rate_hz : 44100.0;
        long delta = py_round(natural * (double)divisor / (double)clock);
        if (delta < 1) delta = 1;
        if (delta > 65535) delta = 65535;
        double rate = (double)clock * (double)delta / (double)divisor;
        long maximum = 65536L < budget ? 65536L : budget;
        maximum = (maximum / 32) * 64;
        if (maximum < 64) maximum = 64;
        int64_t span = (int64_t)floor((double)maximum * 44100.0 / rate);
        if (span < 1) span = 1;
        /* cuts */
        int64_t *cuts = NULL;
        size_t n_cuts = 0, cap_cuts = 0;
        {
            int64_t vals[3];
            vals[0] = (int64_t)asset->start;
            vals[1] = (int64_t)asset->end;
            int nv = 2;
            if (loop >= 0 && (int64_t)asset->start < loop &&
                loop < (int64_t)asset->end)
                vals[nv++] = loop;
            for (int k = 0; k < nv; k++) {
                if (n_cuts == cap_cuts) {
                    cap_cuts = cap_cuts ? cap_cuts * 2 : 16;
                    cuts = xrealloc(cuts, cap_cuts * sizeof *cuts);
                }
                cuts[n_cuts++] = vals[k];
            }
            for (int64_t c = (int64_t)asset->start + span;
                 c < (int64_t)asset->end; c += span) {
                if (n_cuts == cap_cuts) {
                    cap_cuts = cap_cuts ? cap_cuts * 2 : 16;
                    cuts = xrealloc(cuts, cap_cuts * sizeof *cuts);
                }
                cuts[n_cuts++] = c;
            }
            qsort(cuts, n_cuts, sizeof *cuts, cmp_i64);
            size_t w = 0;
            for (size_t k = 0; k < n_cuts; k++)
                if (!k || cuts[k] != cuts[k - 1]) cuts[w++] = cuts[k];
            n_cuts = w;
        }
        for (size_t ci = 0; ci + 1 < n_cuts; ci++) {
            int64_t start = cuts[ci], stop = cuts[ci + 1];
            long count = (long)ceil((double)(stop - start) * rate / 44100.0 -
                                    1e-9);
            if (count < 1) count = 1;
            frames += count;
            if (frames > 10000000L) {
                free(cuts);
                rc = fail(p, "MSM6258 target PCM exceeds explicit 10-million-frame budget");
                goto msm_done;
            }
            double origin = (double)(start - (int64_t)asset->start) *
                            asset->rate_hz / 44100.0;
            int32_t *wave = xmalloc((size_t)count * sizeof *wave);
            for (long index = 0; index < count; index++) {
                double pos = origin + (double)index * asset->rate_hz / rate;
                long left = (long)pos;
                double frac = pos - (double)left;
                long a = (left >= 0 && (size_t)left < asset->n_samples)
                             ? asset->samples[left] : 0;
                long b = (left + 1 >= 0 &&
                          (size_t)(left + 1) < asset->n_samples)
                             ? asset->samples[left + 1] : 0;
                long v = py_round((double)a * (1 - frac) + (double)b * frac);
                if (v < -32768) v = -32768;
                if (v > 32767) v = 32767;
                wave[index] = (int32_t)v;
            }
            size_t padded = (size_t)count;
            if (padded % 64) padded += 64 - padded % 64;
            int32_t *padded_wave = xmalloc(padded * sizeof *padded_wave);
            for (size_t k = 0; k < padded; k++)
                padded_wave[k] = k < (size_t)count ? wave[k] : 0;
            size_t enc_len;
            uint8_t *encoded = encode_adpcm_b(padded_wave, padded, &enc_len);
            free(padded_wave);
            if ((long)enc_len > budget) {
                free(wave);
                free(encoded);
                free(cuts);
                rc = fail(p, "Aligned MSM6258 candidate exceeds cartridge DRAM");
                goto msm_done;
            }
            uint8_t digest[32];
            digest_of(encoded, enc_len, digest);
            int sid = -1;
            for (size_t di = 0; di < n_digests; di++)
                if (memcmp(digests[di], digest, 32) == 0) {
                    sid = digest_sid[di];
                    break;
                }
            if (sid < 0) {
                if (n_cands == cap_cands) {
                    cap_cands = cap_cands ? cap_cands * 2 : 16;
                    cands = xrealloc(cands, cap_cands * sizeof *cands);
                }
                sid = (int)n_cands;
                MsmCand *c = &cands[n_cands++];
                c->encoded = encoded;
                c->enc_len = enc_len;
                c->amplitudes = wave;
                c->n_amp = (size_t)count;
                c->rate_hz = rate;
                c->valid_samples = count;
                c->encoded_samples = (long)padded;
                c->origin = sid;
                if (n_digests == cap_digests) {
                    cap_digests = cap_digests ? cap_digests * 2 : 16;
                    digests = xrealloc(digests, cap_digests * sizeof *digests);
                    digest_sid = xrealloc(digest_sid,
                                          cap_digests * sizeof *digest_sid);
                }
                memcpy(digests[n_digests], digest, 32);
                digest_sid[n_digests] = sid;
                n_digests++;
                wave = NULL;
            }
            free(wave);
            if (n_plays == cap_plays) {
                cap_plays = cap_plays ? cap_plays * 2 : 16;
                plays = xrealloc(plays, cap_plays * sizeof *plays);
            }
            MsmPlay *pl = &plays[n_plays++];
            pl->asset = asset;
            pl->start = start;
            pl->stop = stop;
            pl->orig_sid = sid;
            pl->sid = sid;
            pl->delta_n = delta;
            pl->valid_samples = count;
            pl->pan_bits = pan_bits;
            pl->origin_pos = origin;
            pl->block_sid = -1;
            pl->block_index = 0;
        }
        free(cuts);
    }
    /* policy reason losses / stream delivery detection */
    int stream_delivery = 0;
    for (size_t ai = 0; ai < n_sorted; ai++) {
        const JDValue *dom = asset_params(sorted[ai], &doms[ai]);
        const JDValue *reasons = dom ? jd_get(dom, "policy_reasons") : NULL;
        if (reasons && reasons->type == JD_ARRAY && reasons->count) {
            stream_delivery = 1;
            for (size_t k = 0; k < reasons->count; k++) {
                const char *reason = jd_string(reasons->items[k]);
                if (!reason) continue;
                char name[256];
                snprintf(name, sizeof name, "msm6258_stream_%s", reason);
                loss_add(losses, name);
            }
        }
    }
    long total = 0;
    for (size_t i = 0; i < n_cands; i++) total += (long)cands[i].enc_len;
    addresses = xmalloc((n_cands ? n_cands : 1) * sizeof *addresses);
    if (total > budget && stream_delivery) {
        stream_mode = 1;
        MsmCand *bcands = NULL;
        size_t n_bc = 0, cap_bc = 0;
        long *bc_addr = NULL;
        size_t cap_ba = 0;
        int *placement_sid = xmalloc((n_cands ? n_cands : 1) * sizeof *placement_sid);
        int *placement_block = xmalloc((n_cands ? n_cands : 1) * sizeof *placement_block);
        for (size_t i = 0; i < n_cands; i++) placement_sid[i] = -1;
        BBuf image = {0};
        int64_t first_sample = -1;
        int bidx = 0;
        for (size_t pi = 0; pi < n_plays; pi++) {
            MsmPlay *pl = &plays[pi];
            int sid = pl->sid;
            if (loop >= 0 && image.len && first_sample >= 0 &&
                first_sample < loop && loop <= pl->start) {
                if (n_blocks == cap_blocks) {
                    cap_blocks = cap_blocks ? cap_blocks * 2 : 4;
                    blocks = xrealloc(blocks, cap_blocks * sizeof *blocks);
                }
                blocks[n_blocks].image = image;
                blocks[n_blocks].first_sample = first_sample;
                n_blocks++;
                image.buf = NULL; image.len = image.cap = 0;
                for (size_t i = 0; i < n_cands; i++) placement_sid[i] = -1;
                first_sample = -1;
                bidx++;
            }
            if (placement_sid[sid] >= 0) {
                pl->block_sid = placement_sid[sid];
                pl->block_index = placement_block[sid];
                continue;
            }
            if (image.len && image.len + cands[sid].enc_len > (size_t)budget) {
                if (n_blocks == cap_blocks) {
                    cap_blocks = cap_blocks ? cap_blocks * 2 : 4;
                    blocks = xrealloc(blocks, cap_blocks * sizeof *blocks);
                }
                blocks[n_blocks].image = image;
                blocks[n_blocks].first_sample = first_sample;
                n_blocks++;
                image.buf = NULL; image.len = image.cap = 0;
                for (size_t i = 0; i < n_cands; i++) placement_sid[i] = -1;
                first_sample = -1;
                bidx++;
            }
            if (n_bc == cap_bc) {
                cap_bc = cap_bc ? cap_bc * 2 : 16;
                bcands = xrealloc(bcands, cap_bc * sizeof *bcands);
            }
            if (n_bc == cap_ba) {
                cap_ba = cap_ba ? cap_ba * 2 : 16;
                bc_addr = xrealloc(bc_addr, cap_ba * sizeof *bc_addr);
            }
            int new_sid = (int)n_bc;
            bcands[n_bc] = cands[sid];
            bcands[n_bc].origin = sid;
            n_bc++;
            placement_sid[sid] = new_sid;
            placement_block[sid] = bidx;
            bc_addr[new_sid] = (long)image.len;
            bb_add(&image, cands[sid].encoded, cands[sid].enc_len);
            pl->block_sid = new_sid;
            pl->block_index = bidx;
            if (first_sample < 0) first_sample = pl->start;
        }
        if (image.len) {
            if (n_blocks == cap_blocks) {
                cap_blocks = cap_blocks ? cap_blocks * 2 : 4;
                blocks = xrealloc(blocks, cap_blocks * sizeof *blocks);
            }
            blocks[n_blocks].image = image;
            blocks[n_blocks].first_sample = first_sample;
            n_blocks++;
        } else {
            free(image.buf);
        }
        free(placement_sid);
        free(placement_block);
        free(addresses);
        addresses = bc_addr;
        final_cands = bcands;
        n_final = n_bc;
        loss_addn(losses, "msm6258_stream_block_uploads",
                  n_blocks ? (long)n_blocks - 1 : 0);
        /* candidates ownership moves to bcands (shallow copies);
           free the original array shell only. */
        free(cands);
        cands = NULL;
    } else {
        final_cands = cands;
        n_final = n_cands;
        if (total > budget && !force) {
            rc = fail(p, "MSM6258 PCM exceeds cartridge DRAM; use --force for explicit representative reuse");
            goto msm_done;
        }
        long *usage = xmalloc((n_cands ? n_cands : 1) * sizeof *usage);
        for (size_t i = 0; i < n_cands; i++) usage[i] = 0;
        for (size_t i = 0; i < n_plays; i++) usage[plays[i].sid]++;
        BankCand *bc = xmalloc((n_cands ? n_cands : 1) * sizeof *bc);
        for (size_t i = 0; i < n_cands; i++) {
            bc[i].encoded = cands[i].encoded;
            bc[i].enc_len = cands[i].enc_len;
            bc[i].amplitudes = cands[i].amplitudes;
            bc[i].n_amp = cands[i].n_amp;
            bc[i].rate_hz = cands[i].rate_hz;
        }
        int ferr = fit_bank(bc, n_cands, usage, budget, &mapping, &selected,
                            &n_selected);
        free(bc);
        free(usage);
        if (ferr) {
            rc = fail(p, "PCM DRAM bank cannot fit its representatives");
            goto msm_done;
        }
        long addr = 0;
        for (size_t i = 0; i < n_selected; i++) {
            addresses[selected[i]] = addr;
            bb_add(&bank_image, cands[selected[i]].encoded,
                   cands[selected[i]].enc_len);
            addr += (long)cands[selected[i]].enc_len;
        }
    }
    /* emit playbacks */
    for (size_t pi = 0; pi < n_plays; pi++) {
        MsmPlay *pl = &plays[pi];
        int sid = stream_mode ? pl->block_sid : (int)mapping[pl->sid];
        const MsmCand *sample = &final_cands[sid];
        int replaced = sample->origin != pl->orig_sid;
        double required = replaced
            ? (double)pl->delta_n * (double)sample->valid_samples /
                  (double)pl->valid_samples
            : (double)pl->delta_n;
        long rreq = py_round(required);
        if (rreq < 1 || rreq > 65535)
            loss_add(losses, "msm6258_replacement_rate_clamped_playbacks");
        long delta = rreq;
        if (delta < 1) delta = 1;
        if (delta > 65535) delta = 65535;
        if (replaced) loss_add(losses, "msm6258_budget_reused_playbacks");
        long address = addresses[sid];
        long length = (long)sample->enc_len;
        int device = pl->asset->device;
        if (is_y8950) {
            long begin = address >> 2, end = (address + length - 1) >> 2;
            static const int regs[11] = {7, 7, 8, 9, 10, 11, 12, 16, 17, 18, 7};
            long vals[11] = {1, 0, 0, begin & 255, begin >> 8, end & 255,
                             end >> 8, delta & 255, delta >> 8, 0xFF, 0x80};
            for (int k = 0; k < 11; k++)
                rows_push3(rows, pl->start, 0, cmd, regs[k], (int)vals[k],
                           device);
            rows_push3(rows, pl->stop, -1, cmd, 7, 1, device);
        } else {
            long begin = address >> 5, end = (address + length - 1) >> 5;
            static const int regs[13] = {0, 0, 1, 2, 3, 4, 5, 9, 10, 11, 12, 13, 0};
            long vals[13] = {1, 0, (pl->pan_bits << 6) | 2, begin & 255,
                             begin >> 8, end & 255, end >> 8, delta & 255,
                             delta >> 8, 0xFF, 255, 255, 0xA0};
            for (int k = 0; k < 13; k++)
                rows_push3(rows, pl->start, 0, cmd, regs[k], (int)vals[k],
                           device);
            rows_push3(rows, pl->stop, -1, cmd, 0, 1, device);
        }
    }
    {
        const BBuf *main_image = stream_mode
            ? (n_blocks ? &blocks[0].image : NULL) : &bank_image;
        if (main_image && main_image->len) {
            BBuf block = {0};
            bb_block(&block, is_y8950 ? 0x88 : 0x81, main_image->buf,
                     main_image->len, 0);
            *prefix = block.buf;
            *prefix_len = block.len;
        }
        if (stream_mode) {
            int device0 = n_sorted ? sorted[0]->device : -1;
            for (size_t bi = 1; bi < n_blocks; bi++) {
                BBuf block = {0};
                bb_block(&block, is_y8950 ? 0x88 : 0x81,
                         blocks[bi].image.buf, blocks[bi].image.len, 0);
                rows_push(rows, blocks[bi].first_sample, -2, block.buf,
                          block.len, device0);
                free(block.buf);
            }
        }
    }
msm_done:
    free(mapping);
    free(selected);
    free(addresses);
    for (size_t i = 0; i < n_final; i++) {
        free(final_cands[i].encoded);
        free(final_cands[i].amplitudes);
    }
    free(final_cands);
    if (!stream_mode) {
        /* cands == final_cands already freed above; nothing extra */
    }
    for (size_t i = 0; i < n_blocks; i++) free(blocks[i].image.buf);
    free(blocks);
    free(bank_image.buf);
    free(plays);
    free(digests);
    free(digest_sid);
    for (size_t i = 0; i < n_sorted; i++) jd_free(doms[i]);
    free(doms);
    free(sorted);
    return rc;
}

/* ------------------------------------------------------------------ */
/* project_pcm (musical_pcm_target)                                    */
/* ------------------------------------------------------------------ */

int project_pcm_generic(Perf *p, PcmAsset *assets, size_t n_assets,
                        const char *target, int force, int instance,
                        VRows *rows, uint8_t **prefix, size_t *prefix_len,
                        Losses *losses) {
    (void)force;
    *prefix = NULL;
    *prefix_len = 0;
    int is_y8950 = strcmp(target, "y8950") == 0;
    int is_opna = strcmp(target, "opna") == 0;
    if (!is_y8950 && !is_opna) return fail(p, "Unknown PCM cartridge");
    if (instance != 0 && instance != 1)
        return fail(p, "Unknown PCM cartridge instance");
    if (instance && !is_y8950)
        return fail(p, "A second PCM instance is only defined for the Y8950 Delta-T");
    long clock = is_opna ? 8000000L : 3579545L;
    long divisor = is_opna ? 144L * 65536L : 72L * 65536L;
    long budget = 262144L;
    /* sorted view by (start, asset_id) */
    const PcmAsset **sorted = xmalloc((n_assets ? n_assets : 1) *
                                      sizeof *sorted);
    size_t n_sorted = n_assets;
    for (size_t i = 0; i < n_assets; i++) sorted[i] = &assets[i];
    qsort_r(sorted, n_sorted, sizeof *sorted, asset_ptr_cmp, NULL);
    int rc = 0;
    if (instance && n_sorted) {
        int all_msm = 1, all_dac = 1;
        for (size_t i = 0; i < n_sorted; i++) {
            const char *chip = p->b->devices[sorted[i]->device].chip;
            JDValue *cache = NULL;
            const JDValue *dom = asset_params(sorted[i], &cache);
            int has_dac = dom && jd_has(dom, "dac_timeline");
            if (strcmp(chip, "msm6258") != 0) all_msm = 0;
            if (strcmp(chip, "opn2") != 0 || !has_dac) all_dac = 0;
            jd_free(cache);
        }
        if (all_msm) {
            free(sorted);
            return fail(p, "MSM6258 stream projection has no second-instance form");
        }
        if (all_dac) {
            free(sorted);
            return fail(p, "OPN2 DAC timeline projection has no second-instance form");
        }
    }
    size_t n_msm = 0, n_opn2 = 0;
    for (size_t i = 0; i < n_sorted; i++) {
        const char *chip = p->b->devices[sorted[i]->device].chip;
        if (strcmp(chip, "msm6258") == 0) n_msm++;
        if (strcmp(chip, "opn2") == 0) n_opn2++;
    }
    if (n_msm && n_msm != n_sorted) {
        free(sorted);
        return fail(p, "Mixed MSM6258 and other decoded PCM needs an explicit target mix policy");
    }
    if (n_msm && n_msm == n_sorted) {
        rc = project_msm6258(p, assets, n_assets, target, force, rows,
                             prefix, prefix_len, losses);
        free(sorted);
        return rc;
    }
    if (n_opn2 && n_opn2 == n_sorted) {
        int single_device = 1;
        int device0 = sorted[0]->device;
        for (size_t i = 1; i < n_sorted; i++)
            if (sorted[i]->device != device0) single_device = 0;
        /* all must carry dac_timeline evidence */
        TlPoint *points = NULL;
        size_t n_points = 0, cap_points = 0;
        int all_dac = single_device;
        JDValue **doms = xmalloc((n_sorted ? n_sorted : 1) * sizeof *doms);
        for (size_t i = 0; i < n_sorted; i++) doms[i] = NULL;
        for (size_t ai = 0; ai < n_sorted && all_dac; ai++) {
            const PcmAsset *asset = sorted[ai];
            const JDValue *dom = asset_params(asset, &doms[ai]);
            const JDValue *evidence = dom ? jd_get(dom, "dac_timeline")
                                          : NULL;
            if (!evidence || evidence->type != JD_ARRAY) {
                all_dac = 0;
                break;
            }
            for (size_t ei = 0; ei < evidence->count; ei++) {
                const JDValue *entry = evidence->items[ei];
                if (!entry || entry->type != JD_ARRAY || entry->count < 4) {
                    all_dac = 0;
                    break;
                }
                int64_t at = jd_int(entry->items[0], 0);
                if (!asset->n_samples) { all_dac = 0; break; }
                long index = py_round((double)(at - (int64_t)asset->start) *
                                      asset->rate_hz / 44100.0);
                if (index < 0) index = 0;
                if (index > (long)asset->n_samples - 1)
                    index = (long)asset->n_samples - 1;
                long byte = py_round((double)asset->samples[index] / 256.0) +
                            128;
                if (byte < 0) byte = 0;
                if (byte > 255) byte = 255;
                if (n_points == cap_points) {
                    cap_points = cap_points ? cap_points * 2 : 64;
                    points = xrealloc(points, cap_points * sizeof *points);
                }
                TlPoint *pt = &points[n_points++];
                pt->at = at;
                pt->byte = (int)byte;
                pt->has_identity = entry->items[1]->type != JD_NULL;
                pt->identity = pt->has_identity
                                   ? (long)jd_int(entry->items[1], 0) : 0;
                pt->has_offset = entry->items[2]->type != JD_NULL;
                pt->offset = pt->has_offset
                                 ? (long)jd_int(entry->items[2], 0) : 0;
                pt->has_step = entry->items[3]->type != JD_NULL;
                pt->step = pt->has_step
                               ? (long)jd_int(entry->items[3], 0) : 0;
            }
        }
        if (all_dac) {
            /* sort by (at, identity or -1), stable */
            for (size_t a = 1; a < n_points; a++) {
                TlPoint v = points[a];
                long vid = v.has_identity ? v.identity : -1;
                size_t bidx = a;
                while (bidx > 0) {
                    const TlPoint *x = &points[bidx - 1];
                    long xid = x->has_identity ? x->identity : -1;
                    if (x->at < v.at || (x->at == v.at && xid <= vid)) break;
                    points[bidx] = points[bidx - 1];
                    bidx--;
                }
                points[bidx] = v;
            }
            /* collapse equal timestamps, keeping the last */
            size_t w = 0;
            for (size_t i = 0; i < n_points; i++) {
                if (w && points[w - 1].at == points[i].at)
                    points[w - 1] = points[i];
                else
                    points[w++] = points[i];
            }
            n_points = w;
            int64_t splits[1];
            size_t n_splits = 0;
            if (p->loop_sample >= 0) {
                splits[0] = p->loop_sample;
                n_splits = 1;
            }
            rc = project_dac_timeline(p, points, n_points, splits, n_splits,
                                      target, device0, rows, prefix,
                                      prefix_len, losses);
            free(points);
            for (size_t i = 0; i < n_sorted; i++) jd_free(doms[i]);
            free(doms);
            free(sorted);
            return rc;
        }
        for (size_t i = 0; i < n_sorted; i++) jd_free(doms[i]);
        free(doms);
        free(points);
    }
    /* generic decoded-asset mixing path */
    {
        int cmd = is_opna ? 0x57 : (instance ? 0xAC : 0x5C);
        BBuf image = {0};
        uint8_t (*inv_digest)[32] = NULL;
        long *inv_address = NULL;
        long *inv_length = NULL;
        size_t n_inv = 0, cap_inv = 0;
        /* groups of overlapping assets */
        size_t gi = 0;
        while (gi < n_sorted) {
            const PcmAsset *first = sorted[gi];
            if (!first->n_samples || first->end <= first->start) {
                gi++;
                continue;
            }
            const PcmAsset **group = NULL;
            size_t n_group = 0, cap_group = 0;
            uint64_t group_end = 0;
            size_t gj = gi;
            for (; gj < n_sorted; gj++) {
                const PcmAsset *a = sorted[gj];
                if (!a->n_samples || a->end <= a->start) continue;
                if (n_group && a->start < group_end) {
                    if (n_group == cap_group) {
                        cap_group = cap_group ? cap_group * 2 : 8;
                        group = xrealloc(group, cap_group * sizeof *group);
                    }
                    group[n_group++] = a;
                    if (a->end > group_end) group_end = a->end;
                } else if (!n_group) {
                    if (n_group == cap_group) {
                        cap_group = cap_group ? cap_group * 2 : 8;
                        group = xrealloc(group, cap_group * sizeof *group);
                    }
                    group[n_group++] = a;
                    group_end = a->end;
                } else {
                    break;
                }
            }
            gi = gj;
            /* windows over the group's gate edges */
            int64_t *edges = xmalloc((2 * n_group + 1) * sizeof *edges);
            size_t n_edges = 0;
            for (size_t k = 0; k < n_group; k++) {
                edges[n_edges++] = (int64_t)group[k]->start;
                edges[n_edges++] = (int64_t)group[k]->end;
            }
            if (p->loop_sample >= 0 && n_group) {
                int64_t mn = edges[0], mx = edges[0];
                for (size_t k = 0; k < n_edges; k++) {
                    if (edges[k] < mn) mn = edges[k];
                    if (edges[k] > mx) mx = edges[k];
                }
                if (mn < p->loop_sample && p->loop_sample < mx)
                    edges[n_edges++] = p->loop_sample;
            }
            qsort(edges, n_edges, sizeof *edges, cmp_i64);
            {
                size_t w = 0;
                for (size_t k = 0; k < n_edges; k++)
                    if (!k || edges[k] != edges[k - 1]) edges[w++] = edges[k];
                n_edges = w;
            }
            const PcmAsset **active = xmalloc((n_group ? n_group : 1) *
                                             sizeof *active);
            size_t n_active = 0, pending = 0;
            for (size_t ei = 0; ei + 1 < n_edges; ei++) {
                int64_t left = edges[ei], right = edges[ei + 1];
                while (pending < n_group &&
                       (int64_t)group[pending]->start <= left) {
                    active[n_active++] = group[pending++];
                }
                size_t w = 0;
                for (size_t k = 0; k < n_active; k++)
                    if ((int64_t)active[k]->end > left) active[w++] = active[k];
                n_active = w;
                if (!n_active) continue;
                int64_t start = left, end = right;
                double natural = 0;
                for (size_t k = 0; k < n_active; k++)
                    if (active[k]->rate_hz > natural)
                        natural = active[k]->rate_hz;
                if (natural > 44100.0) natural = 44100.0;
                long delta = py_round(natural * (double)divisor /
                                      (double)clock);
                if (delta < 1) delta = 1;
                if (delta > 65535) delta = 65535;
                double rate = (double)clock * (double)delta / (double)divisor;
                long count = (long)ceil((double)(end - start) * rate /
                                        44100.0);
                if (count < 2) count = 2;
                if (count > 10000000L) {
                    free(active);
                    free(edges);
                    free(group);
                    free(image.buf);
                    free(inv_digest);
                    free(inv_address);
                    free(inv_length);
                    free(sorted);
                    return fail(p, "PCM target run exceeds 10 million output samples");
                }
                int32_t *mixed = xmalloc((size_t)count * sizeof *mixed);
                for (long i = 0; i < count; i++) mixed[i] = 0;
                for (size_t k = 0; k < n_active; k++) {
                    const PcmAsset *a = active[k];
                    long lo = (long)ceil((double)((int64_t)a->start - start) *
                                         rate / 44100.0);
                    if (lo < 0) lo = 0;
                    long hi = (long)ceil((double)((int64_t)a->end - start) *
                                         rate / 44100.0);
                    if (hi > count) hi = count;
                    for (long index = lo; index < hi; index++) {
                        double pos = ((double)start +
                                      (double)index * 44100.0 / rate -
                                      (double)a->start) *
                                     a->rate_hz / 44100.0;
                        if (pos < 0) pos = 0;
                        long li = (long)pos;
                        long left_i = li;
                        if (left_i > (long)a->n_samples - 1)
                            left_i = (long)a->n_samples - 1;
                        long right_i = left_i + 1;
                        if (right_i > (long)a->n_samples - 1)
                            right_i = (long)a->n_samples - 1;
                        double frac = pos - (double)li;
                        mixed[index] += py_round(
                            (double)a->samples[left_i] * (1 - frac) +
                            (double)a->samples[right_i] * frac);
                    }
                }
                if (n_active > 1)
                    loss_addn(losses,
                              "pcm_overlapping_assets_mixed_to_one_delta_t_voice",
                              (long)n_active - 1);
                long clipped = 0;
                for (long i = 0; i < count; i++)
                    if (mixed[i] > 32767 || mixed[i] < -32767) clipped++;
                if (clipped)
                    loss_addn(losses, "pcm_mixed_samples_clipped", clipped);
                size_t padded = (size_t)count;
                if (padded % 64) padded += 64 - padded % 64;
                int32_t *wave = xmalloc(padded * sizeof *wave);
                for (size_t k = 0; k < padded; k++) {
                    long v = mixed[k < (size_t)count ? k : (size_t)count - 1];
                    if (v < -32768) v = -32768;
                    if (v > 32767) v = 32767;
                    wave[k] = (int32_t)v;
                }
                free(mixed);
                size_t enc_len;
                uint8_t *encoded = encode_adpcm_b(wave, padded, &enc_len);
                free(wave);
                uint8_t digest[32];
                digest_of(encoded, enc_len, digest);
                int inv = -1;
                for (size_t k = 0; k < n_inv; k++)
                    if (memcmp(inv_digest[k], digest, 32) == 0) {
                        inv = (int)k;
                        break;
                    }
                if (inv < 0) {
                    if ((long)image.len + (long)enc_len > budget) {
                        loss_add(losses, "pcm_dram_budget_playbacks_omitted");
                        free(encoded);
                        continue;
                    }
                    if (n_inv == cap_inv) {
                        cap_inv = cap_inv ? cap_inv * 2 : 16;
                        inv_digest = xrealloc(inv_digest,
                                              cap_inv * sizeof *inv_digest);
                        inv_address = xrealloc(inv_address,
                                               cap_inv * sizeof *inv_address);
                        inv_length = xrealloc(inv_length,
                                              cap_inv * sizeof *inv_length);
                    }
                    inv = (int)n_inv++;
                    memcpy(inv_digest[inv], digest, 32);
                    inv_address[inv] = (long)image.len;
                    inv_length[inv] = (long)enc_len;
                    bb_add(&image, encoded, enc_len);
                }
                free(encoded);
                long address = inv_address[inv];
                long length = inv_length[inv];
                int device = active[0]->device;
                if (is_opna) {
                    long begin = address >> 5;
                    long stopu = (address + length - 1) >> 5;
                    static const int regs[13] = {0, 0, 1, 2, 3, 4, 5, 9, 10, 11, 12, 13, 0};
                    long vals[13] = {1, 0, 0xC2, begin & 255, begin >> 8,
                                     stopu & 255, stopu >> 8, delta & 255,
                                     delta >> 8, 0xFF, 255, 255, 0xA0};
                    for (int k = 0; k < 13; k++)
                        rows_push3(rows, start, 0, cmd, regs[k], (int)vals[k],
                                   device);
                    rows_push3(rows, end, -1, cmd, 0, 1, device);
                } else {
                    long begin = address >> 2;
                    long stopu = (address + length - 1) >> 2;
                    static const int regs[11] = {7, 7, 8, 9, 10, 11, 12, 16, 17, 18, 7};
                    long vals[11] = {1, 0, 0, begin & 255, begin >> 8,
                                     stopu & 255, stopu >> 8, delta & 255,
                                     delta >> 8, 0xFF, 0x80};
                    for (int k = 0; k < 11; k++)
                        rows_push3(rows, start, 0, cmd, regs[k], (int)vals[k],
                                   device);
                    rows_push3(rows, end, -1, cmd, 7, 1, device);
                }
            }
            free(active);
            free(edges);
            free(group);
        }
        if (image.len) {
            BBuf block = {0};
            bb_block(&block, is_opna ? 0x81 : 0x88, image.buf, image.len,
                     instance);
            *prefix = block.buf;
            *prefix_len = block.len;
        }
        free(image.buf);
        free(inv_digest);
        free(inv_address);
        free(inv_length);
    }
    free(sorted);
    return rc;
}
