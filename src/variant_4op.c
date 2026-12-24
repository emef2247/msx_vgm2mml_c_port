/*
 * variant_4op.c - Port of py/musical_4op_opl3_target.py: the
 * OPM / OPNA four-operator FM projection onto the YMF262 (OPL3),
 * v2.7.0.  One source lane takes one four-op group where the
 * budget allows; operators carry over in logical order M1, C1,
 * M2, C2, WS stays 0, and parameters the YMF262 does not have are
 * omitted.  Algorithms 1-3 take the serial shape by default, with
 * the stronger front chain standing alone when it is clearly the
 * body (12 TL steps); algorithm 5 spends leftover channels on
 * copies of M1 so its three carriers and feedback survive.
 * Decay rates take the KS-aware law, SL is D1L as it stands, D2R
 * rides the RR field as EGT=0 decay while the gate runs, and a
 * key-off that leaves the lane idle hands that field back to the
 * true release first.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "variant_internal.h"

/* ------------------------------------------------------------------ */
/* Source voices, resolved to logical operator order                   */
/* ------------------------------------------------------------------ */

typedef struct {
    int has_tl;
    long tl;
    int has_mul;
    long mul;
    long dt2;
    long ks, ar, d1r, d2r, rr;
    int has_d1l;
    long d1l;
    int has_dt1;
    long dt1;
    int ssg;
} Op4;

typedef struct {
    int present;
    long algorithm, feedback, pms, ams;
    int has_left;
    long left;
    int has_right;
    long right;
    Op4 ops[4];
} V4;

static long opt_val(const JDValue *dom, const char *name, int *has) {
    const JDValue *v = jd_get(dom, name);
    if (!v || v->type == JD_NULL) {
        *has = 0;
        return 0;
    }
    *has = 1;
    return (long)jd_int(v, 0);
}

static int opt_truthy(const JDValue *dom, const char *name) {
    const JDValue *v = jd_get(dom, name);
    if (!v || v->type == JD_NULL) return 0;
    return jd_int(v, 0) != 0;
}

static void resolve_voice(Perf *p, int vi, V4 *out) {
    memset(out, 0, sizeof *out);
    const JDValue *vp = perf_voice_params(p, vi);
    const JDValue *ops = jd_get(vp, "operators");
    if (!ops || ops->type != JD_ARRAY || ops->count != 4) return;
    out->present = 1;
    int h;
    out->algorithm = opt_val(vp, "algorithm", &h);
    out->feedback = opt_val(vp, "feedback", &h);
    out->pms = opt_val(vp, "pms", &h);
    out->ams = opt_val(vp, "ams", &h);
    out->left = opt_val(vp, "left", &out->has_left);
    out->right = opt_val(vp, "right", &out->has_right);
    /* Register banks hold M1, M2, C1, C2; the chain runs
       M1, C1, M2, C2. */
    static const int LOGICAL[4] = {0, 2, 1, 3};
    for (int i = 0; i < 4; i++) {
        const JDValue *raw = ops->items[LOGICAL[i]];
        Op4 *op = &out->ops[i];
        op->tl = opt_val(raw, "tl", &op->has_tl);
        op->mul = opt_val(raw, "mul", &op->has_mul);
        int hh;
        op->dt2 = opt_val(raw, "dt2", &hh);
        op->ks = opt_val(raw, "ks", &hh);
        op->ar = opt_val(raw, "ar", &hh);
        op->d1r = opt_val(raw, "d1r", &hh);
        op->d2r = opt_val(raw, "d2r", &hh);
        op->rr = opt_val(raw, "rr", &hh);
        if (jd_has(raw, "d1l"))
            op->d1l = opt_val(raw, "d1l", &op->has_d1l);
        else
            op->d1l = opt_val(raw, "sl", &op->has_d1l);
        if (jd_has(raw, "dt1"))
            op->dt1 = opt_val(raw, "dt1", &op->has_dt1);
        else
            op->dt1 = opt_val(raw, "dt", &op->has_dt1);
        op->ssg = opt_truthy(raw, "ssg_eg_enabled");
    }
}

static long op_tl(const Op4 *op) { return op->has_tl ? op->tl : 127; }
static long op_mul(const Op4 *op) { return op->has_mul ? op->mul : 1; }

/* ------------------------------------------------------------------ */
/* Laws                                                                */
/* ------------------------------------------------------------------ */

static const int TL_X[11] = {0, 8, 16, 24, 32, 40, 48, 52, 56, 64, 127};
static const int TL_Y[11] = {0, 8, 16, 24, 33, 42, 52, 58, 62, 63, 63};

static long law_tl(long tl) {
    if (tl < 0) tl = 0;
    if (tl > 127) tl = 127;
    for (int i = 0; i < 10; i++) {
        if (tl <= TL_X[i + 1])
            return py_round(TL_Y[i] + (double)(TL_Y[i + 1] - TL_Y[i]) *
                            (double)(tl - TL_X[i]) /
                            (double)(TL_X[i + 1] - TL_X[i]));
    }
    return 63;
}

static long law_ar(long value) {
    if (!value) return 0;
    long r = py_round(value / 2.0);
    if (r < 1) r = 1;
    if (r > 15) r = 15;
    return r;
}

static long law_dr(long value, long ks) {
    if (value <= 0) return 0;
    if (ks < 0) ks = 0;
    if (ks > 3) ks = 3;
    static const int OFF[4] = {-2, -1, -2, 2};
    static const int CAP[4] = {13, 13, 12, 12};
    long num = value + OFF[ks];
    long q = num >= 0 ? num / 2 : -((-num + 1) / 2); /* floor division */
    if (q < 1) q = 1;
    if (q > CAP[ks]) q = CAP[ks];
    return q;
}

static long law_sl(long value) { return value > 15 ? 15 : value; }

static long law_mul(long multiple) {
    if (multiple == 11 || multiple == 13) return 12;
    if (multiple == 14) return 15;
    return multiple;
}

static double pitch_ratio(const Op4 *op) {
    long multiple = op_mul(op);
    double source = multiple == 0 ? 0.5 : (double)multiple;
    long reg = law_mul(multiple);
    double actual;
    switch (reg) {
        case 0: actual = 0.5; break;
        case 11: actual = 10; break;
        case 12: actual = 12; break;
        case 13: actual = 12; break;
        case 14: actual = 15; break;
        case 15: actual = 15; break;
        default: actual = (double)reg; break;
    }
    static const int DT2_CENTS[4] = {0, 600, 781, 950};
    long dt2 = op->dt2;
    if (dt2 < 0 || dt2 > 3) dt2 = 0;
    return source / actual * pow(2.0, DT2_CENTS[dt2] / 1200.0);
}

static void f4_pitch(double hz, int *block, int *fnum) {
    for (int b = 0; b < 8; b++) {
        long f = py_round(hz * 288 * pow(2.0, 20 - b) / 14318180.0);
        if (f <= 1023) {
            *block = b;
            *fnum = (int)(f < 1 ? 1 : f);
            return;
        }
    }
    *block = 7;
    *fnum = 1023;
}

/* ------------------------------------------------------------------ */
/* Algorithms 1-3: front chain and the merged modulator                */
/* ------------------------------------------------------------------ */

/* (front, retained) competing inputs per algorithm 1-3. */
static const int FRONT[4][2] = {{-1, -1}, {0, 1}, {0, 2}, {1, 2}};
#define CHAIN_MARGIN 12

static int front_chain_wins(long algorithm, const Op4 *ops) {
    if (algorithm < 1 || algorithm > 3 || !ops) return 0;
    int front = FRONT[algorithm][0], retained = FRONT[algorithm][1];
    return op_tl(&ops[front]) <= op_tl(&ops[retained]) - CHAIN_MARGIN;
}

static int merged_modulator_tl(long algorithm, const Op4 *ops, int logical,
                               long *out) {
    if (algorithm < 1 || algorithm > 3 || !ops) return 0;
    if (front_chain_wins(algorithm, ops)) return 0;
    int lost = FRONT[algorithm][0], retained = FRONT[algorithm][1];
    if (logical != retained) return 0;
    if (op_mul(&ops[lost]) != op_mul(&ops[retained])) return 0;
    double difference = (double)(op_tl(&ops[retained]) - op_tl(&ops[lost]));
    double restored =
        10 * log10(1 + pow(10.0, 0.75 * difference / 10)) / 0.75;
    long r = py_round(op_tl(&ops[retained]) - restored);
    *out = r < 0 ? 0 : r;
    return 1;
}

/* ------------------------------------------------------------------ */
/* Demotion pricing                                                    */
/* ------------------------------------------------------------------ */

static double opm_decay_db_s(long parameter, long ks) {
    if (!parameter) return 0.0;
    double tick = 3579580.0 / 64 / 3;
    long k = ks;
    if (k < 0) k = 0;
    if (k > 3) k = 3;
    static const long KS_ADD[4] = {1, 3, 7, 15};
    long rate = 2 * parameter + KS_ADD[k];
    if (rate > 63) rate = 63;
    if (rate >= 48) {
        long base;
        switch (rate >> 2) {
            case 12: base = 1; break;
            case 13: base = 2; break;
            case 14: base = 4; break;
            default: base = 8; break;
        }
        double step;
        if ((rate >> 2) == 15) {
            step = 8;
        } else {
            static const double INTENSITY[4] = {0, .25, .5, .75};
            double inten = INTENSITY[rate & 3];
            step = base * (1 - inten) + base * 2 * inten;
        }
        return step * tick * 0.09375;
    }
    double probability = 0.0;
    for (int a = 1; a < 15; a++) {
        long m = (rate + 4 * a) % 64;
        if (m == 48 || m == 49 || m == 50 || m == 51 || m == 54 ||
            m == 55 || m == 57 || m == 59)
            probability += pow(2.0, -a);
    }
    return probability * tick * 0.09375;
}

static double envelope_seconds(const Op4 *op, double gate) {
    if (gate <= 0) return 0.0;
    long d1l = op->has_d1l ? op->d1l : 0;
    double floor_ = d1l >= 15 ? 93.0 : 3.0 * (double)d1l;
    double first = opm_decay_db_s(op->d1r, op->ks);
    double second = opm_decay_db_s(op->d2r, op->ks);
    double k = log(10.0) / 20;
    double switch_;
    if (floor_ == 0) {
        switch_ = 0.0;
    } else if (first == 0) {
        return gate;
    } else {
        switch_ = floor_ / first;
    }
    double total = 0.0;
    double head = gate < switch_ ? gate : switch_;
    if (head)
        total += first ? (1 - exp(-k * first * head)) / (k * first) : head;
    if (gate > switch_) {
        double start = exp(-k * floor_);
        double rest = gate - switch_;
        total += second ? start * (1 - exp(-k * second * rest)) /
                              (k * second)
                        : start * rest;
    }
    return total;
}

static double amp_of(const Op4 *ops, int logical, int carrier,
                     int level_has, long level, double gate) {
    long tl = op_tl(&ops[logical]) + (carrier ? (level_has ? level : 0) : 0);
    if (tl < 0) tl = 0;
    return pow(10.0, -0.75 * (double)tl / 20) *
           envelope_seconds(&ops[logical], gate);
}

static double demotion_loss(long algorithm, const Op4 *ops, int level_has,
                            long level, double gate) {
    #define AMP(logical, carrier) \
        amp_of(ops, logical, carrier, level_has, level, gate)
    switch (algorithm) {
        case 0: return AMP(1, 0);
        case 1: return AMP(0, 0) + AMP(1, 0);
        case 2:
            return front_chain_wins(algorithm, ops)
                       ? AMP(1, 0) + AMP(2, 0)
                       : AMP(0, 0) + AMP(1, 0);
        case 3:
            return front_chain_wins(algorithm, ops) ? AMP(0, 0) + AMP(2, 0)
                                                     : AMP(1, 0);
        case 4: return AMP(1, 1);
        case 5: return AMP(1, 1) + AMP(2, 1);
        case 6: return AMP(1, 1);
        default: return AMP(0, 1) + AMP(1, 1);
    }
    #undef AMP
}

/* ------------------------------------------------------------------ */
/* Layout                                                              */
/* ------------------------------------------------------------------ */

static const int PAIRS[6][2] = {{0, 3}, {1, 4}, {2, 5},
                                {9, 12}, {10, 13}, {11, 14}};
static const int LEFTOVER[6] = {6, 7, 8, 15, 16, 17};
static const int OFFSETS[9] = {0, 1, 2, 8, 9, 10, 16, 17, 18};
static const int CARRIERS[8][4] = {{3, -1, -1, -1}, {3, -1, -1, -1},
                                   {3, -1, -1, -1}, {3, -1, -1, -1},
                                   {1, 3, -1, -1}, {1, 2, 3, -1},
                                   {1, 2, 3, -1}, {0, 1, 2, 3}};

static int is_carrier(long algorithm, int logical) {
    if (algorithm < 0 || algorithm > 7) return 0;
    for (int i = 0; i < 4 && CARRIERS[algorithm][i] >= 0; i++)
        if (CARRIERS[algorithm][i] == logical) return 1;
    return 0;
}

typedef struct {
    int logical, channel, slot, muted;
} F4Entry;

typedef struct {
    int channel, cnt, fb;
} F4Conn;

typedef struct {
    int pitch_channel;
    F4Entry e[4];
    int n_e;
    F4Conn c[2];
    int n_c;
    int ref;
} F4Voice;

/* (shape, muted logical bitmask, logical operators in op1..op4) */
static void group_shape(long algorithm, const Op4 *ops, int *shape,
                        int *muted_mask, int order[4]) {
    static const int IDENT[4] = {0, 1, 2, 3};
    memcpy(order, IDENT, sizeof IDENT);
    *shape = 0;
    *muted_mask = 0;
    if (algorithm >= 1 && algorithm <= 3) {
        if (front_chain_wins(algorithm, ops)) {
            if (algorithm == 1) {
                *shape = 0;
                *muted_mask = 1 << 1;
                order[0] = 1; order[1] = 0; order[2] = 2; order[3] = 3;
            } else if (algorithm == 2) {
                *shape = 1;
                *muted_mask = (1 << 1) | (1 << 2);
                order[0] = 0; order[1] = 3; order[2] = 1; order[3] = 2;
            } else {
                *shape = 0;
                *muted_mask = 1 << 2;
                order[0] = 2; order[1] = 0; order[2] = 1; order[3] = 3;
            }
        }
        return;
    }
    if (algorithm == 0) return;
    if (algorithm == 4) {
        *shape = 1;
        return;
    }
    if (algorithm == 5 || algorithm == 6) {
        *shape = 3;
        order[0] = 2; order[1] = 0; order[2] = 1; order[3] = 3;
        return;
    }
    *shape = 3;
}

enum { FORM_4OP, FORM_2OP_EXACT, FORM_2OP_LAST };

static void alg5_copy(F4Voice *v, int channel, int carrier) {
    memset(v, 0, sizeof *v);
    v->pitch_channel = channel;
    v->e[0] = (F4Entry){0, channel, 0, 0};
    v->e[1] = (F4Entry){carrier, channel, 1, 0};
    v->n_e = 2;
    v->c[0] = (F4Conn){channel, 0, 1};
    v->n_c = 1;
    v->ref = carrier;
}

static int layout_voices(int form, const int *channels, long algorithm,
                         const Op4 *ops, const int *extras, int n_extras,
                         int expand, F4Voice *out) {
    if (algorithm == 5 && expand && form != FORM_2OP_EXACT) {
        if (form == FORM_4OP && n_extras > 0) {
            int primary = channels[0], secondary = channels[1];
            F4Voice *v = &out[0];
            memset(v, 0, sizeof *v);
            v->pitch_channel = primary;
            if (n_extras >= 2) {
                v->e[0] = (F4Entry){0, primary, 0, 0};
                v->e[1] = (F4Entry){3, primary, 1, 0};
                v->e[2] = (F4Entry){1, secondary, 0, 1};
                v->e[3] = (F4Entry){2, secondary, 1, 1};
                v->n_e = 4;
                v->c[0] = (F4Conn){primary, 0, 1};
                v->c[1] = (F4Conn){secondary, 1, 0};
                v->n_c = 2;
                v->ref = 3;
                alg5_copy(&out[1], extras[0], 1);
                alg5_copy(&out[2], extras[1], 2);
                return 3;
            }
            v->e[0] = (F4Entry){0, primary, 0, 0};
            v->e[1] = (F4Entry){3, primary, 1, 0};
            v->e[2] = (F4Entry){0, secondary, 0, 0};
            v->e[3] = (F4Entry){2, secondary, 1, 0};
            v->n_e = 4;
            v->c[0] = (F4Conn){primary, 0, 1};
            v->c[1] = (F4Conn){secondary, 1, 0};
            v->n_c = 2;
            v->ref = 3;
            alg5_copy(&out[1], extras[0], 1);
            return 2;
        }
        if (form != FORM_4OP && n_extras > 0) {
            int n = 0;
            alg5_copy(&out[n++], channels[0], 3);
            static const int CARRIER_SEQ[2] = {1, 2};
            for (int i = 0; i < n_extras && i < 2; i++)
                alg5_copy(&out[n++], extras[i], CARRIER_SEQ[i]);
            return n;
        }
    }
    if (form == FORM_4OP) {
        int primary = channels[0], secondary = channels[1];
        int shape, muted_mask, order[4];
        group_shape(algorithm, ops, &shape, &muted_mask, order);
        static const int SLOT_CH[4] = {0, 0, 1, 1}; /* index by slot pos */
        F4Voice *v = &out[0];
        memset(v, 0, sizeof *v);
        v->pitch_channel = primary;
        for (int i = 0; i < 4; i++) {
            int channel = i < 2 ? primary : secondary;
            int slot = SLOT_CH[i] ? i - 2 : i;
            int logical = order[i];
            v->e[i] = (F4Entry){logical, channel, slot,
                                (muted_mask >> logical) & 1};
        }
        v->n_e = 4;
        int feedback = order[0] == 0 && !(muted_mask & 1);
        v->c[0] = (F4Conn){primary, (shape >> 1) & 1, feedback};
        v->c[1] = (F4Conn){secondary, shape & 1, 0};
        v->n_c = 2;
        v->ref = 3;
        return 1;
    }
    if (form == FORM_2OP_EXACT) {
        int first = channels[0], second = channels[1];
        F4Voice *a = &out[0], *b = &out[1];
        memset(a, 0, sizeof *a);
        memset(b, 0, sizeof *b);
        a->pitch_channel = first;
        a->e[0] = (F4Entry){0, first, 0, 0};
        a->e[1] = (F4Entry){1, first, 1, 0};
        a->n_e = 2;
        a->c[0] = (F4Conn){first, algorithm == 7 ? 1 : 0, 1};
        a->n_c = 1;
        a->ref = 1;
        b->pitch_channel = second;
        b->e[0] = (F4Entry){2, second, 0, 0};
        b->e[1] = (F4Entry){3, second, 1, 0};
        b->n_e = 2;
        b->c[0] = (F4Conn){second, algorithm == 4 ? 0 : 1, 0};
        b->n_c = 1;
        b->ref = 3;
        return 2;
    }
    int channel = channels[0];
    int pair0, pair1, cnt, feedback;
    if (algorithm == 2 && front_chain_wins(algorithm, ops)) {
        pair0 = 0; pair1 = 3; cnt = 0; feedback = 1;
    } else if (algorithm == 3 && front_chain_wins(algorithm, ops)) {
        pair0 = 1; pair1 = 3; cnt = 0; feedback = 0;
    } else if (algorithm == 5) {
        pair0 = 0; pair1 = 3; cnt = 0; feedback = 1;
    } else if (algorithm == 6 || algorithm == 7) {
        pair0 = 2; pair1 = 3; cnt = 1; feedback = 0;
    } else {
        pair0 = 2; pair1 = 3; cnt = 0; feedback = 0;
    }
    F4Voice *v = &out[0];
    memset(v, 0, sizeof *v);
    v->pitch_channel = channel;
    v->e[0] = (F4Entry){pair0, channel, 0, 0};
    v->e[1] = (F4Entry){pair1, channel, 1, 0};
    v->n_e = 2;
    v->c[0] = (F4Conn){channel, cnt, feedback};
    v->n_c = 1;
    v->ref = 3;
    return 1;
}

/* ------------------------------------------------------------------ */
/* Lanes and allocation                                                */
/* ------------------------------------------------------------------ */

typedef struct {
    int device;
    long channel;
    int *units; /* Builder unit indices, performance order */
    size_t n_units;
    unsigned long long alg_mask;
    int alg_nonempty;
    long notes;
    double demotion_loss, alg5_weight;
    int64_t sounding;
    int noise;
} Lane;

typedef struct {
    int form;
    int channels[2];
    int extras[2];
    int n_extras;
} LaneAlloc;

static Perf *lane_sort_perf;

static int lane_cmp(const void *a, const void *b) {
    const Lane *x = a, *y = b;
    int c = strcmp(lane_sort_perf->b->devices[x->device].device_id,
                   lane_sort_perf->b->devices[y->device].device_id);
    if (c) return c;
    if (x->channel != y->channel) return x->channel < y->channel ? -1 : 1;
    return 0;
}

static int allocate_lanes(Perf *p, Lane *lanes, size_t n_lanes,
                          LaneAlloc *allocs) {
    int *forms = malloc((n_lanes ? n_lanes : 1) * sizeof *forms);
    for (size_t i = 0; i < n_lanes; i++) forms[i] = -1;
    long overflow = (long)n_lanes - 6;
    long n_forms = 0;
    if (overflow > 0) {
        /* exact-as-two-2op lanes first, 6/7 users before plain 4 */
        size_t *exact = malloc(n_lanes * sizeof *exact);
        size_t n_exact = 0;
        for (size_t i = 0; i < n_lanes; i++) {
            unsigned long long m = lanes[i].alg_mask;
            if (lanes[i].alg_nonempty &&
                !(m & ~((1ull << 4) | (1ull << 6) | (1ull << 7))))
                exact[n_exact++] = i;
        }
        for (size_t a = 0; a < n_exact; a++)
            for (size_t b = a + 1; b < n_exact; b++) {
                int ha = (lanes[exact[a]].alg_mask &
                          ((1ull << 6) | (1ull << 7)))
                             ? 0
                             : 1;
                int hb = (lanes[exact[b]].alg_mask &
                          ((1ull << 6) | (1ull << 7)))
                             ? 0
                             : 1;
                if (hb < ha || (hb == ha && exact[b] < exact[a])) {
                    size_t t = exact[a];
                    exact[a] = exact[b];
                    exact[b] = t;
                }
            }
        for (size_t i = 0; i < n_exact && n_forms < overflow; i++) {
            forms[exact[i]] = FORM_2OP_EXACT;
            n_forms++;
        }
        free(exact);
        for (size_t i = 0; i < n_lanes && n_forms < overflow; i++) {
            if (forms[i] < 0 && lanes[i].noise) {
                forms[i] = FORM_2OP_LAST;
                n_forms++;
            }
        }
        size_t *rest = malloc(n_lanes * sizeof *rest);
        size_t n_rest = 0;
        for (size_t i = 0; i < n_lanes; i++)
            if (forms[i] < 0) rest[n_rest++] = i;
        for (size_t a = 0; a < n_rest; a++)
            for (size_t b = a + 1; b < n_rest; b++) {
                const Lane *x = &lanes[rest[a]], *y = &lanes[rest[b]];
                int swap = 0;
                if (y->demotion_loss != x->demotion_loss)
                    swap = y->demotion_loss < x->demotion_loss;
                else if (y->notes != x->notes)
                    swap = y->notes < x->notes;
                else if (y->sounding != x->sounding)
                    swap = y->sounding < x->sounding;
                else
                    swap = rest[b] < rest[a];
                if (swap) {
                    size_t t = rest[a];
                    rest[a] = rest[b];
                    rest[b] = t;
                }
            }
        for (size_t i = 0; i < n_rest && n_forms < overflow; i++) {
            forms[rest[i]] = FORM_2OP_LAST;
            n_forms++;
        }
        free(rest);
    }
    int gi = 0, li = 0, rc = 1;
    for (size_t i = 0; i < n_lanes; i++) {
        int form = forms[i] < 0 ? FORM_4OP : forms[i];
        allocs[i].form = form;
        allocs[i].n_extras = 0;
        if (form == FORM_4OP) {
            if (gi >= 6) goto done;
            allocs[i].channels[0] = PAIRS[gi][0];
            allocs[i].channels[1] = PAIRS[gi][1];
            gi++;
        } else if (form == FORM_2OP_EXACT) {
            if (li + 1 >= 6) goto done;
            allocs[i].channels[0] = LEFTOVER[li++];
            allocs[i].channels[1] = LEFTOVER[li++];
        } else {
            if (li >= 6) goto done;
            allocs[i].channels[0] = LEFTOVER[li++];
            allocs[i].channels[1] = -1;
        }
    }
    {
        int spares[6];
        int n_spares = 0;
        while (li < 6) spares[n_spares++] = LEFTOVER[li++];
        size_t *ranked = malloc((n_lanes ? n_lanes : 1) * sizeof *ranked);
        size_t n_ranked = 0;
        for (size_t i = 0; i < n_lanes; i++)
            if (allocs[i].form != FORM_2OP_EXACT &&
                lanes[i].alg5_weight > 0)
                ranked[n_ranked++] = i;
        for (size_t a = 0; a < n_ranked; a++)
            for (size_t b = a + 1; b < n_ranked; b++) {
                const Lane *x = &lanes[ranked[a]], *y = &lanes[ranked[b]];
                if (y->alg5_weight > x->alg5_weight ||
                    (y->alg5_weight == x->alg5_weight &&
                     ranked[b] < ranked[a])) {
                    size_t t = ranked[a];
                    ranked[a] = ranked[b];
                    ranked[b] = t;
                }
            }
        int spare_pos = 0;
        for (int round = 0; round < 2; round++)
            for (size_t i = 0; i < n_ranked; i++) {
                size_t lane = ranked[i];
                if (spare_pos < n_spares &&
                    allocs[lane].n_extras == round)
                    allocs[lane].extras[allocs[lane].n_extras++] =
                        spares[spare_pos++];
            }
        free(ranked);
    }
    rc = 0;
done:
    free(forms);
    if (rc)
        snprintf(p->err, sizeof p->err,
                 "OPM/OPNA lanes exceed what one YMF262 can keep audible");
    return rc;
}

/* ------------------------------------------------------------------ */
/* Emission                                                            */
/* ------------------------------------------------------------------ */

typedef struct {
    Perf *p;
    VRows *rows;
    Losses *losses;
} F4Ctx;

static void f4_emit(F4Ctx *ctx, const Unit *unit, int64_t sample,
                    double order, int channel, int reg, long value) {
    rows_push3(ctx->rows, sample, order, channel >= 9 ? 0x5f : 0x5e, reg,
               (int)(value & 255), unit->device);
}

static long total_level(const V4 *voice, long algorithm, int logical,
                        int muted, int level_has, long level, int form) {
    if (muted) return 63;
    long tl = op_tl(&voice->ops[logical]);
    if (form == FORM_4OP) {
        long merged;
        if (merged_modulator_tl(algorithm, voice->ops, logical, &merged))
            tl = merged;
    }
    if (is_carrier(algorithm, logical)) tl += level_has ? level : 0;
    return law_tl(tl);
}

static void emit_operator(F4Ctx *ctx, const Unit *unit, int64_t sample,
                          const V4 *voice, long algorithm, const F4Entry *e,
                          int level_has, long level, int form) {
    const Op4 *src = &voice->ops[e->logical];
    Op4 op = *src;
    if (e->muted) {
        op.ar = 0;
        op.d1r = 0;
        op.has_d1l = 1;
        op.d1l = 15;
        op.rr = 15;
    }
    int offset = OFFSETS[e->channel % 9] + 3 * e->slot;
    long multiple = law_mul(op_mul(&op));
    long d2r = e->muted ? 0 : op.d2r;
    long egt, release;
    if (d2r) {
        egt = 0;
        release = law_dr(d2r, op.ks);
    } else {
        egt = 1;
        if (e->muted) {
            release = 15;
        } else {
            release = op.rr;
            if (release < 1) release = 1;
            if (release > 15) release = 15;
        }
    }
    f4_emit(ctx, unit, sample, -0.5, e->channel, 0x20 + offset,
            (egt << 5) | ((op.ks >= 2 ? 1 : 0) << 4) | multiple);
    f4_emit(ctx, unit, sample, -0.5, e->channel, 0x40 + offset,
            total_level(voice, algorithm, e->logical, e->muted, level_has,
                        level, form));
    f4_emit(ctx, unit, sample, -0.5, e->channel, 0x60 + offset,
            (law_ar(op.ar) << 4) | law_dr(op.d1r, op.ks));
    f4_emit(ctx, unit, sample, -0.5, e->channel, 0x80 + offset,
            (law_sl(op.has_d1l ? op.d1l : 0) << 4) | release);
    f4_emit(ctx, unit, sample, -0.5, e->channel, 0xe0 + offset, 0);
}

/* ------------------------------------------------------------------ */
/* The projection                                                      */
/* ------------------------------------------------------------------ */

typedef struct {
    Perf *p;
    const int *units;   /* filtered, sorted lane units */
    const int64_t *starts;
    size_t n;
} IdleCtx;

static int leaves_idle(const IdleCtx *c, size_t pos) {
    Perf *p = c->p;
    const Unit *unit = &p->b->units[c->units[pos]];
    if (p->loop_sample >= 0 &&
        (int64_t)unit->end == (int64_t)p->b->end_sample) {
        const char *t = jd_string(
            jd_get(perf_unit_params(p, c->units[pos]), "termination"));
        if (t && strcmp(t, "source_observation_end") == 0) return 0;
    }
    for (size_t j = 0; j < c->n; j++) {
        if (j == pos) continue;
        const Unit *other = &p->b->units[c->units[j]];
        if (other->start <= unit->end && unit->end < other->end) return 0;
    }
    if (unit->end > unit->start) {
        int found = 0;
        int64_t following = 0;
        for (size_t k = 0; k < c->n; k++)
            if (c->starts[k] >= (int64_t)unit->end) {
                following = c->starts[k];
                found = 1;
                break;
            }
        return !found || following - (int64_t)unit->end >= 44;
    }
    if (pos + 1 == c->n) return 1;
    return c->starts[pos + 1] - (int64_t)unit->start >= 44;
}

int project_4op_opl3(Perf *p, VRows *rows, Losses *losses, int *has_plan) {
    *has_plan = 0;
    Builder *b = p->b;
    F4Ctx ctx = {p, rows, losses};
    int rc = 1;

    /* Resolve every voice once. */
    V4 *resolved = calloc(b->n_voices ? b->n_voices : 1, sizeof *resolved);
    for (size_t i = 0; i < b->n_voices; i++)
        resolve_voice(p, (int)i, &resolved[i]);

    /* Group the FM units of OPM/OPNA devices into lanes. */
    Lane *lanes = NULL;
    size_t n_lanes = 0, cap_lanes = 0;
    for (size_t i = 0; i < b->n_units; i++) {
        const Unit *u = &b->units[i];
        if (strcmp(unit_section(u), "fm") != 0) continue;
        const char *chip = b->devices[u->device].chip;
        if (strcmp(chip, "opm") != 0 && strcmp(chip, "opna") != 0)
            continue;
        size_t li;
        for (li = 0; li < n_lanes; li++)
            if (lanes[li].device == u->device &&
                lanes[li].channel == u->channel)
                break;
        if (li == n_lanes) {
            if (n_lanes == cap_lanes) {
                cap_lanes = cap_lanes ? cap_lanes * 2 : 8;
                lanes = realloc(lanes, cap_lanes * sizeof *lanes);
            }
            memset(&lanes[n_lanes], 0, sizeof lanes[n_lanes]);
            lanes[n_lanes].device = u->device;
            lanes[n_lanes].channel = u->channel;
            n_lanes++;
        }
        Lane *lane = &lanes[li];
        lane->units = realloc(lane->units,
                              (lane->n_units + 1) * sizeof *lane->units);
        lane->units[lane->n_units++] = (int)i;
    }
    if (!n_lanes) {
        free(resolved);
        return 0;
    }
    lane_sort_perf = p;
    qsort(lanes, n_lanes, sizeof *lanes, lane_cmp);

    /* Lane facts. */
    for (size_t li = 0; li < n_lanes; li++) {
        Lane *lane = &lanes[li];
        lane->notes = (long)lane->n_units;
        for (size_t ui = 0; ui < lane->n_units; ui++) {
            const Unit *unit = &b->units[lane->units[ui]];
            lane->sounding += (int64_t)(unit->end - unit->start);
            if (opt_truthy(perf_unit_params(p, lane->units[ui]),
                           "noise_enabled_observed"))
                lane->noise = 1;
            int vi = voice_at(&unit->voice, unit->start);
            const V4 *voice =
                (vi >= 0 && resolved[vi].present) ? &resolved[vi] : NULL;
            if (voice) {
                long level;
                int level_has =
                    volume_at(&unit->volume, unit->start, &level);
                double gate =
                    (double)(unit->end - unit->start) / 44100.0;
                lane->demotion_loss += demotion_loss(
                    voice->algorithm, voice->ops, level_has,
                    level_has ? level : 0, gate);
                if (voice->algorithm == 5 &&
                    op_tl(&voice->ops[0]) < 64)
                    lane->alg5_weight +=
                        demotion_loss(5, voice->ops, level_has,
                                      level_has ? level : 0, gate) *
                        pow(10.0, -0.75 * (double)op_tl(&voice->ops[0]) /
                                      20);
            }
            /* algorithms over the unit's voice-change times */
            int64_t *times = NULL;
            size_t n_times = 0, cap_times = 0;
            #define F4_ADD_TIME(v)                                        \
                do {                                                      \
                    if (n_times == cap_times) {                           \
                        cap_times = cap_times ? cap_times * 2 : 16;       \
                        times = realloc(times,                            \
                                        cap_times * sizeof *times);       \
                    }                                                     \
                    times[n_times++] = (int64_t)(v);                      \
                } while (0)
            F4_ADD_TIME(unit->start);
            for (size_t k = 0; k < unit->voice.n; k++)
                if (unit->voice.v[k].sample >= unit->start &&
                    unit->voice.v[k].sample < unit->end)
                    F4_ADD_TIME(unit->voice.v[k].sample);
            qsort(times, n_times, sizeof *times, cmp_ll);
            {
                size_t w = 0;
                for (size_t k = 0; k < n_times; k++)
                    if (k == 0 || times[k] != times[k - 1])
                        times[w++] = times[k];
                n_times = w;
            }
            for (size_t k = 0; k < n_times; k++) {
                int vj = voice_at(&unit->voice, (uint64_t)times[k]);
                if (vj >= 0 && resolved[vj].present) {
                    long alg = resolved[vj].algorithm;
                    if (alg >= 0 && alg < 64) {
                        lane->alg_mask |= 1ull << alg;
                        lane->alg_nonempty = 1;
                    }
                }
            }
            free(times);
            #undef F4_ADD_TIME
        }
    }

    LaneAlloc *allocs = calloc(n_lanes, sizeof *allocs);
    if (allocate_lanes(p, lanes, n_lanes, allocs)) goto done;

    {
        long mask = 0;
        for (size_t i = 0; i < n_lanes; i++)
            if (allocs[i].form == FORM_4OP)
                for (int pi = 0; pi < 6; pi++)
                    if (PAIRS[pi][0] == allocs[i].channels[0] &&
                        PAIRS[pi][1] == allocs[i].channels[1])
                        mask |= 1 << pi;
        if (mask)
            rows_push3(rows, 0, -2, 0x5f, 0x04, (int)mask, -1);
    }
    *has_plan = 1;
    for (size_t i = 0; i < n_lanes; i++) {
        if (allocs[i].form == FORM_2OP_LAST) {
            loss_add(losses, "opl3_4op_lane_demoted_last_stage");
            loss_addn(losses, "opl3_4op_units_demoted_last_stage",
                      lanes[i].notes);
        } else if (allocs[i].form == FORM_2OP_EXACT) {
            loss_add(losses, "opl3_4op_lane_in_two_2op_channels");
        }
    }

    for (size_t li = 0; li < n_lanes; li++) {
        Lane *lane = &lanes[li];
        int form = allocs[li].form;
        int channels[2] = {allocs[li].channels[0], allocs[li].channels[1]};
        const int *extras = allocs[li].extras;
        int n_extras = allocs[li].n_extras;

        /* Lane units sorted by (start, unit_id), bad pitches out. */
        int *order = malloc(lane->n_units * sizeof *order);
        for (size_t i = 0; i < lane->n_units; i++) order[i] = lane->units[i];
        for (size_t a = 0; a < lane->n_units; a++)
            for (size_t bb = a + 1; bb < lane->n_units; bb++) {
                const Unit *x = &b->units[order[a]];
                const Unit *y = &b->units[order[bb]];
                int swap = 0;
                if (y->start != x->start)
                    swap = y->start < x->start;
                else
                    swap = strcmp(y->unit_id, x->unit_id) < 0;
                if (swap) {
                    int t = order[a];
                    order[a] = order[bb];
                    order[bb] = t;
                }
            }
        int *units = NULL;
        size_t n_units = 0;
        for (size_t i = 0; i < lane->n_units; i++) {
            const Unit *unit = &b->units[order[i]];
            int bad = 0;
            double hz;
            if (!pitch_at(&unit->pitch, unit->start, &hz) ||
                !isfinite(hz) || hz <= 0)
                bad = 1;
            for (size_t k = 0; k < unit->pitch.n && !bad; k++)
                if (unit->pitch.v[k].sample >= unit->start &&
                    unit->pitch.v[k].sample < unit->end &&
                    (!unit->pitch.v[k].has ||
                     !isfinite(unit->pitch.v[k].v) ||
                     unit->pitch.v[k].v <= 0))
                    bad = 1;
            if (bad) {
                loss_add(losses, "opl3_4op_unknown_pitch_units_muted");
                continue;
            }
            units = realloc(units, (n_units + 1) * sizeof *units);
            units[n_units++] = order[i];
        }
        free(order);
        int64_t *starts = malloc((n_units ? n_units : 1) * sizeof *starts);
        for (size_t i = 0; i < n_units; i++)
            starts[i] = (int64_t)b->units[units[i]].start;
        IdleCtx idle = {p, units, starts, n_units};
        int lane_rewrites = 0;
        for (size_t i = 0; i < n_units; i++)
            if (leaves_idle(&idle, i)) lane_rewrites = 1;

        for (size_t pos = 0; pos < n_units; pos++) {
            const Unit *unit = &b->units[units[pos]];
            int64_t *times = NULL;
            size_t n_times = 0, cap_times = 0;
            #define F4_ADD_TIME2(v)                                       \
                do {                                                      \
                    if (n_times == cap_times) {                           \
                        cap_times = cap_times ? cap_times * 2 : 32;       \
                        times = realloc(times,                            \
                                        cap_times * sizeof *times);       \
                    }                                                     \
                    times[n_times++] = (int64_t)(v);                      \
                } while (0)
            F4_ADD_TIME2(unit->start);
            for (size_t k = 0; k < unit->pitch.n; k++)
                if (unit->pitch.v[k].sample >= unit->start &&
                    unit->pitch.v[k].sample < unit->end)
                    F4_ADD_TIME2(unit->pitch.v[k].sample);
            for (size_t k = 0; k < unit->volume.n; k++)
                if (unit->volume.v[k].sample >= unit->start &&
                    unit->volume.v[k].sample < unit->end)
                    F4_ADD_TIME2(unit->volume.v[k].sample);
            for (size_t k = 0; k < unit->voice.n; k++)
                if (unit->voice.v[k].sample >= unit->start &&
                    unit->voice.v[k].sample < unit->end)
                    F4_ADD_TIME2(unit->voice.v[k].sample);
            qsort(times, n_times, sizeof *times, cmp_ll);
            {
                size_t w = 0;
                for (size_t k = 0; k < n_times; k++)
                    if (k == 0 || times[k] != times[k - 1])
                        times[w++] = times[k];
                n_times = w;
            }
            #undef F4_ADD_TIME2

            int state_has[18] = {0};
            int state_block[18] = {0}, state_fnum[18] = {0};
            int prev_valid = 0, prev_voice = -1, prev_level_has = 0;
            long prev_level = 0;
            int prev_hz_has = 0;
            double prev_hz = 0;
            int counted = 0;
            int sounding_valid = 0;
            const V4 *sounding_voice = NULL;
            F4Voice sounding_layout[3];
            int sounding_n = 0;

            for (size_t ti = 0; ti < n_times; ti++) {
                int64_t sample = times[ti];
                int vi = voice_at(&unit->voice, (uint64_t)sample);
                const V4 *voice =
                    (vi >= 0 && resolved[vi].present) ? &resolved[vi]
                                                       : NULL;
                if (!voice) {
                    loss_add(losses, "opl3_4op_missing_voice");
                    continue;
                }
                long algorithm = voice->algorithm;
                long level;
                int level_has = volume_at(&unit->volume, (uint64_t)sample,
                                          &level);
                double hz;
                int hz_has = pitch_at(&unit->pitch, (uint64_t)sample, &hz);
                int expand = unit->end > unit->start &&
                             op_tl(&voice->ops[0]) < 64;
                F4Voice layout[3];
                int n_layout = layout_voices(form, channels, algorithm,
                                             voice->ops, extras, n_extras,
                                             expand, layout);
                /* Key off channels the new layout dropped. */
                {
                    int in_layout[18] = {0};
                    for (int v = 0; v < n_layout; v++)
                        in_layout[layout[v].pitch_channel] = 1;
                    for (int ch = 0; ch < 18; ch++) {
                        if (!state_has[ch] || in_layout[ch]) continue;
                        f4_emit(&ctx, unit, sample, -0.5, ch,
                                0xb0 + ch % 9,
                                (state_block[ch] << 2) |
                                    (state_fnum[ch] >> 8));
                        state_has[ch] = 0;
                    }
                }
                sounding_voice = voice;
                memcpy(sounding_layout, layout, sizeof layout);
                sounding_n = n_layout;
                sounding_valid = 1;
                if (!counted) {
                    counted = 1;
                    const Op4 *ops = voice->ops;
                    int any_dt1 = 0, any_d2r = 0, any_ssg = 0;
                    for (int o = 0; o < 4; o++) {
                        if (ops[o].has_dt1 && ops[o].dt1) any_dt1 = 1;
                        if (ops[o].d2r) any_d2r = 1;
                        if (ops[o].ssg) any_ssg = 1;
                    }
                    if (any_dt1)
                        loss_add(losses, "opl3_4op_dt1_omitted_units");
                    if (any_d2r)
                        loss_add(losses,
                                 "opl3_4op_d2r_as_egt0_release_units");
                    if (any_ssg)
                        loss_add(losses, "opl3_4op_ssg_eg_omitted_units");
                    if (voice->pms || voice->ams)
                        loss_add(losses,
                                 "opl3_4op_lfo_sensitivity_omitted_units");
                    int refs[4];
                    int n_refs = 0;
                    for (int v = 0; v < n_layout; v++) {
                        int dup = 0;
                        for (int k = 0; k < n_refs; k++)
                            if (refs[k] == layout[v].ref) dup = 1;
                        if (!dup) refs[n_refs++] = layout[v].ref;
                    }
                    int ref_dt2 = 0, other_dt2 = 0;
                    for (int o = 0; o < 4; o++) {
                        if (!ops[o].dt2) continue;
                        int is_ref = 0;
                        for (int k = 0; k < n_refs; k++)
                            if (refs[k] == o) is_ref = 1;
                        if (is_ref) ref_dt2 = 1;
                        else other_dt2 = 1;
                    }
                    if (ref_dt2)
                        loss_add(losses,
                                 "opl3_4op_dt2_carrier_folded_units");
                    if (other_dt2)
                        loss_add(losses,
                                 "opl3_4op_dt2_other_omitted_units");
                    if (form == FORM_4OP) {
                        int any_merged = 0;
                        for (int o = 0; o < 4; o++) {
                            long m;
                            if (merged_modulator_tl(algorithm, ops, o, &m))
                                any_merged = 1;
                        }
                        if (any_merged)
                            loss_add(
                                losses,
                                "opl3_4op_merged_modulator_restored_units");
                    }
                    if (algorithm >= 1 && algorithm <= 3)
                        loss_add(losses,
                                 front_chain_wins(algorithm, ops)
                                     ? "opl3_4op_front_chain_units"
                                     : "opl3_4op_serial_alg13_units");
                    if (algorithm == 5 && n_layout > 1)
                        loss_add(losses, "opl3_4op_alg5_fanout_units");
                    if (voice->feedback) {
                        int carries = 0;
                        for (int v = 0; v < n_layout; v++)
                            for (int k = 0; k < layout[v].n_c; k++)
                                if (layout[v].c[k].fb) carries = 1;
                        if (!carries)
                            loss_add(losses,
                                     "opl3_4op_feedback_lost_units");
                    }
                    if (opt_truthy(perf_unit_params(p, units[pos]),
                                   "noise_enabled_observed"))
                        loss_add(losses,
                                 "opl3_4op_noise_as_pitched_fm_units");
                    if (opt_truthy(perf_unit_params(p, units[pos]),
                                   "channel3_special_observed"))
                        loss_add(
                            losses,
                            "opl3_4op_ch2_special_pitch_omitted_units");
                }
                int voice_changed = !prev_valid || vi != prev_voice;
                if (voice_changed) {
                    long pan = ((voice->has_left ? voice->left : 1) << 5) |
                               ((voice->has_right ? voice->right : 1) << 4);
                    for (int v = 0; v < n_layout; v++) {
                        for (int e = 0; e < layout[v].n_e; e++)
                            emit_operator(&ctx, unit, sample, voice,
                                          algorithm, &layout[v].e[e],
                                          level_has,
                                          level_has ? level : 0, form);
                        for (int k = 0; k < layout[v].n_c; k++) {
                            long depth =
                                layout[v].c[k].fb ? voice->feedback : 0;
                            f4_emit(&ctx, unit, sample, -0.5,
                                    layout[v].c[k].channel,
                                    0xc0 + layout[v].c[k].channel % 9,
                                    pan | (depth << 1) |
                                        layout[v].c[k].cnt);
                        }
                    }
                } else if (!(level_has == prev_level_has &&
                             (!level_has || level == prev_level))) {
                    for (int v = 0; v < n_layout; v++)
                        for (int e = 0; e < layout[v].n_e; e++) {
                            const F4Entry *en = &layout[v].e[e];
                            if (!is_carrier(algorithm, en->logical) ||
                                en->muted)
                                continue;
                            f4_emit(&ctx, unit, sample, -0.5, en->channel,
                                    0x40 + OFFSETS[en->channel % 9] +
                                        3 * en->slot,
                                    total_level(voice, algorithm,
                                                en->logical, en->muted,
                                                level_has,
                                                level_has ? level : 0,
                                                -1));
                        }
                }
                int hz_changed = !prev_valid ||
                                 !(hz_has == prev_hz_has &&
                                   (!hz_has || hz == prev_hz));
                if ((hz_changed || voice_changed) && hz_has) {
                    for (int v = 0; v < n_layout; v++) {
                        int block, fnum;
                        f4_pitch(hz * pitch_ratio(
                                          &voice->ops[layout[v].ref]),
                                 &block, &fnum);
                        int pc = layout[v].pitch_channel;
                        state_has[pc] = 1;
                        state_block[pc] = block;
                        state_fnum[pc] = fnum;
                        f4_emit(&ctx, unit, sample, -0.5, pc,
                                0xa0 + pc % 9, fnum & 255);
                        f4_emit(&ctx, unit, sample, -0.5, pc,
                                0xb0 + pc % 9,
                                (1 << 5) | (block << 2) | (fnum >> 8));
                    }
                }
                prev_valid = 1;
                prev_voice = vi;
                prev_level_has = level_has;
                prev_level = level_has ? level : 0;
                prev_hz_has = hz_has;
                prev_hz = hz_has ? hz : 0;
            }
            free(times);

            /* Loop-point D2R restore for a note spanning the loop. */
            if (lane_rewrites && p->loop_sample >= 0 &&
                (int64_t)unit->start < p->loop_sample &&
                p->loop_sample < (int64_t)unit->end) {
                int vi = voice_at(&unit->voice,
                                  (uint64_t)p->loop_sample);
                const V4 *voice =
                    (vi >= 0 && resolved[vi].present) ? &resolved[vi]
                                                      : NULL;
                if (voice) {
                    F4Voice layout[3];
                    int n_layout = layout_voices(
                        form, channels, voice->algorithm, voice->ops,
                        extras, n_extras,
                        unit->end > unit->start &&
                            op_tl(&voice->ops[0]) < 64,
                        layout);
                    for (int v = 0; v < n_layout; v++)
                        for (int e = 0; e < layout[v].n_e; e++) {
                            const F4Entry *en = &layout[v].e[e];
                            const Op4 *op = &voice->ops[en->logical];
                            if (en->muted || !op->d2r) continue;
                            f4_emit(&ctx, unit, p->loop_sample, -0.75,
                                    en->channel,
                                    0x80 + OFFSETS[en->channel % 9] +
                                        3 * en->slot,
                                    (law_sl(op->has_d1l ? op->d1l : 0)
                                     << 4) |
                                        law_dr(op->d2r, op->ks));
                        }
                }
            }
            int held_loop = p->loop_sample >= 0 &&
                            (int64_t)unit->end ==
                                (int64_t)b->end_sample &&
                            jd_string(jd_get(perf_unit_params(
                                                 p, units[pos]),
                                             "termination")) &&
                            strcmp(jd_string(jd_get(perf_unit_params(
                                                        p, units[pos]),
                                                    "termination")),
                                   "source_observation_end") == 0;
            int any_state = 0;
            for (int ch = 0; ch < 18; ch++)
                if (state_has[ch]) any_state = 1;
            if (held_loop || !any_state) continue;
            double order = unit->end > unit->start ? -1 : 1;
            if (leaves_idle(&idle, pos) && sounding_valid) {
                int rewritten = 0;
                for (int v = 0; v < sounding_n; v++)
                    for (int e = 0; e < sounding_layout[v].n_e; e++) {
                        const F4Entry *en = &sounding_layout[v].e[e];
                        const Op4 *op = &sounding_voice->ops[en->logical];
                        if (en->muted || !op->d2r) continue;
                        long release = op->rr;
                        if (release < 1) release = 1;
                        if (release > 15) release = 15;
                        if (release == law_dr(op->d2r, op->ks)) continue;
                        f4_emit(&ctx, unit, (int64_t)unit->end, order,
                                en->channel,
                                0x80 + OFFSETS[en->channel % 9] +
                                    3 * en->slot,
                                (law_sl(op->has_d1l ? op->d1l : 0) << 4) |
                                    release);
                        rewritten = 1;
                    }
                if (rewritten)
                    loss_add(losses,
                             "opl3_4op_release_restored_units");
            }
            for (int ch = 0; ch < 18; ch++) {
                if (!state_has[ch]) continue;
                f4_emit(&ctx, unit, (int64_t)unit->end, order, ch,
                        0xb0 + ch % 9,
                        (state_block[ch] << 2) | (state_fnum[ch] >> 8));
            }
        }
        free(units);
        free(starts);
    }
    rc = 0;
done:
    for (size_t i = 0; i < n_lanes; i++) free(lanes[i].units);
    free(lanes);
    free(allocs);
    free(resolved);
    return rc;
}
