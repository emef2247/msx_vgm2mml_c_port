/*
 * variant_core.c - Variants stage plumbing: parameter DOM access,
 * curve reads, counted losses, projection rows, the
 * encode_control port and the VGM writer (musical_variants._write).
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "variant_internal.h"
#include "vgm.h"

/* ------------------------------------------------------------------ */
/* Parameter DOMs                                                      */
/* ------------------------------------------------------------------ */

static const JDValue *dom_for(char *json, JDValue **slot) {
    if (!*slot) {
        *slot = json ? jd_parse(json) : NULL;
        /* A fresh empty DOM per slot: slots are owned (and freed)
           individually, so a shared singleton would double-free. */
        if (!*slot) *slot = jd_parse("[]");
    }
    return *slot;
}

const JDValue *perf_voice_params(Perf *p, int voice) {
    return dom_for(p->b->voices[voice].params_json, &p->voice_dom[voice]);
}

const JDValue *perf_unit_params(Perf *p, int unit) {
    return dom_for(p->b->units[unit].params_json, &p->unit_dom[unit]);
}

const JDValue *perf_control_params(Perf *p, int control) {
    return dom_for(p->b->controls[control].params_json,
                   &p->control_dom[control]);
}

const JDValue *perf_asset_params(Perf *p, int asset) {
    return dom_for(p->b->assets[asset].params_json, &p->asset_dom[asset]);
}

long long dom_int(const JDValue *dom, const char *name, long long fallback) {
    return jd_int(jd_get(dom, name), fallback);
}

int dom_has(const JDValue *dom, const char *name) {
    return jd_has(dom, name);
}

int dom_has_int(const JDValue *dom, const char *name, long long *out) {
    const JDValue *v = jd_get(dom, name);
    if (!v || v->type == JD_NULL) return 0;
    *out = jd_int(v, 0);
    return 1;
}

const char *unit_section(const Unit *u) {
    return u->section ? u->section : "fm";
}

const char *unit_role(const Unit *u) {
    return u->role ? u->role : "melody";
}

/* ------------------------------------------------------------------ */
/* Curves                                                              */
/* ------------------------------------------------------------------ */

int pitch_at(const DCurve *c, uint64_t sample, double *out) {
    int found = 0;
    for (size_t i = 0; i < c->n; i++) {
        if (c->v[i].sample > sample) break;
        if (c->v[i].has) { *out = c->v[i].v; found = 1; }
        else found = 0;
    }
    return found;
}

int volume_at(const ICurve *c, uint64_t sample, long *out) {
    int found = 0;
    for (size_t i = 0; i < c->n; i++) {
        if (c->v[i].sample > sample) break;
        if (c->v[i].has) { *out = c->v[i].v; found = 1; }
        else found = 0;
    }
    return found;
}

int voice_at(const VCurve *c, uint64_t sample) {
    int found = -1;
    for (size_t i = 0; i < c->n; i++) {
        if (c->v[i].sample > sample) break;
        found = c->v[i].voice;
    }
    return found;
}

/* py_round is shared with the MML stage (oseg.c). */

/* ------------------------------------------------------------------ */
/* Losses                                                              */
/* ------------------------------------------------------------------ */

void loss_addn(Losses *l, const char *name, long n) {
    if (!n) return;
    for (size_t i = 0; i < l->n; i++)
        if (strcmp(l->names[i], name) == 0) { l->counts[i] += n; return; }
    if (l->n == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 16;
        l->names = realloc(l->names, l->cap * sizeof *l->names);
        l->counts = realloc(l->counts, l->cap * sizeof *l->counts);
    }
    l->names[l->n] = strdup(name);
    l->counts[l->n] = n;
    l->n++;
}

void loss_add(Losses *l, const char *name) { loss_addn(l, name, 1); }

long loss_get(const Losses *l, const char *name) {
    for (size_t i = 0; i < l->n; i++)
        if (strcmp(l->names[i], name) == 0) return l->counts[i];
    return 0;
}

void losses_merge(Losses *dst, const Losses *src) {
    for (size_t i = 0; i < src->n; i++)
        loss_addn(dst, src->names[i], src->counts[i]);
}

void losses_free(Losses *l) {
    for (size_t i = 0; i < l->n; i++) free(l->names[i]);
    free(l->names);
    free(l->counts);
    memset(l, 0, sizeof *l);
}

/* ------------------------------------------------------------------ */
/* Rows                                                                */
/* ------------------------------------------------------------------ */

void rows_push(VRows *r, int64_t sample, double order,
               const uint8_t *cmd, size_t len, int device) {
    if (r->n == r->cap) {
        r->cap = r->cap ? r->cap * 2 : 64;
        r->v = realloc(r->v, r->cap * sizeof *r->v);
    }
    VRow *row = &r->v[r->n++];
    row->sample = sample;
    row->order = order;
    row->cmd = malloc(len ? len : 1);
    memcpy(row->cmd, cmd, len);
    row->len = len;
    row->device = device;
    row->init = 0;
    row->has_scc_raw = 0;
    row->scc_raw = 0;
}

void rows_push3(VRows *r, int64_t sample, double order,
                int c0, int c1, int c2, int device) {
    uint8_t cmd[3] = { (uint8_t)c0, (uint8_t)c1, (uint8_t)c2 };
    rows_push(r, sample, order, cmd, 3, device);
}

void rows_free(VRows *r) {
    for (size_t i = 0; i < r->n; i++) free(r->v[i].cmd);
    free(r->v);
    memset(r, 0, sizeof *r);
}

void rows_extend(VRows *dst, VRows *src) {
    for (size_t i = 0; i < src->n; i++) {
        if (dst->n == dst->cap) {
            dst->cap = dst->cap ? dst->cap * 2 : 64;
            dst->v = realloc(dst->v, dst->cap * sizeof *dst->v);
        }
        dst->v[dst->n++] = src->v[i];
    }
    free(src->v);
    memset(src, 0, sizeof *src);
}

static VRow *sort_rows;
static int row_cmp_gnu(const void *a, const void *b) {
    size_t ia = *(const size_t *)a, ib = *(const size_t *)b;
    if (sort_rows[ia].sample != sort_rows[ib].sample)
        return sort_rows[ia].sample < sort_rows[ib].sample ? -1 : 1;
    if (sort_rows[ia].order != sort_rows[ib].order)
        return sort_rows[ia].order < sort_rows[ib].order ? -1 : 1;
    return ia < ib ? -1 : ia > ib;
}

void rows_sort(VRows *r) {
    if (r->n < 2) return;
    size_t *idx = malloc(r->n * sizeof *idx);
    for (size_t i = 0; i < r->n; i++) idx[i] = i;
    sort_rows = r->v;
    qsort(idx, r->n, sizeof *idx, row_cmp_gnu);
    VRow *sorted = malloc(r->n * sizeof *sorted);
    for (size_t i = 0; i < r->n; i++) sorted[i] = r->v[idx[i]];
    free(r->v);
    free(idx);
    r->v = sorted;
    r->cap = r->n;
}

/* ------------------------------------------------------------------ */
/* Allocation                                                          */
/* ------------------------------------------------------------------ */

void alloc_put(Alloc *a, int device, long channel, int target) {
    if (a->n == a->cap) {
        a->cap = a->cap ? a->cap * 2 : 16;
        a->v = realloc(a->v, a->cap * sizeof *a->v);
    }
    a->v[a->n].device = device;
    a->v[a->n].channel = channel;
    a->v[a->n].target = target;
    a->n++;
}

int alloc_get(const Alloc *a, int device, long channel) {
    for (size_t i = 0; i < a->n; i++)
        if (a->v[i].device == device && a->v[i].channel == channel)
            return a->v[i].target;
    return -1;
}

void alloc_free(Alloc *a) {
    free(a->v);
    memset(a, 0, sizeof *a);
}

/* ------------------------------------------------------------------ */
/* encode_control                                                      */
/* ------------------------------------------------------------------ */

size_t perf_encode_control(Perf *p, int control, uint8_t out[4]) {
    const Control *c = &p->b->controls[control];
    const Device *d = &p->b->devices[c->device];
    const JDValue *params = perf_control_params(p, control);
    long reg = jd_int(jd_get(params, "register"), c->reg);
    long port = jd_int(jd_get(params, "port"), c->port);
    int value = c->value & 0xff;
    const char *chip = d->chip;
    if (strcmp(chip, "dcsg") == 0) {
        if (strcmp(c->kind, "dcsg_stereo") == 0) {
            out[0] = (uint8_t)(d->instance ? 0x3f : 0x4f);
            out[1] = (uint8_t)jd_int(jd_get(params, "stereo_mask"), value);
        } else {
            out[0] = (uint8_t)(d->instance ? 0x30 : 0x50);
            out[1] = (uint8_t)value;
        }
        return 2;
    }
    if (strcmp(chip, "opm") == 0) {
        out[0] = (uint8_t)(d->instance ? 0xa4 : 0x54);
    } else if (strcmp(chip, "opn2") == 0) {
        out[0] = (uint8_t)((d->instance ? 0xa2 : 0x52) + port);
    } else if (strcmp(chip, "opna") == 0) {
        out[0] = (uint8_t)((d->instance ? 0xa6 : 0x56) + port);
    } else if (strcmp(chip, "opn") == 0) {
        out[0] = 0x55;
    } else if (strcmp(chip, "opll") == 0) {
        out[0] = (uint8_t)(d->instance ? 0xa1 : 0x51);
    } else if (strcmp(chip, "y8950") == 0) {
        out[0] = 0x5c;
    } else if (strcmp(chip, "ymf262") == 0) {
        out[0] = (uint8_t)(port ? 0x5f : 0x5e);
    } else if (strcmp(chip, "psg") == 0) {
        out[0] = 0xa0;
        out[1] = (uint8_t)(reg | (d->instance << 7));
        out[2] = (uint8_t)value;
        return 3;
    } else if (strcmp(chip, "scc") == 0) {
        out[0] = 0xd2;
        out[1] = (uint8_t)(port | (d->instance << 7));
        out[2] = (uint8_t)reg;
        out[3] = (uint8_t)value;
        return 4;
    } else if (strcmp(chip, "huc6280") == 0) {
        out[0] = 0xb9;
        out[1] = (uint8_t)(reg | (d->instance << 7));
        out[2] = (uint8_t)value;
        return 3;
    } else if (strcmp(chip, "nesapu") == 0) {
        out[0] = 0xb4;
    } else {
        out[0] = 0;
        return 0;
    }
    out[1] = (uint8_t)reg;
    out[2] = (uint8_t)value;
    return 3;
}

/* ------------------------------------------------------------------ */
/* Pitch helpers                                                       */
/* ------------------------------------------------------------------ */

static const int KC_CODES[12] = {0, 1, 2, 4, 5, 6, 8, 9, 10, 12, 13, 14};

int opm_pitch(double hz, double clock_hz, int clamp_mode, int *kc, int *kf) {
    if (!isfinite(hz) || hz <= 0) return 1;
    double reference = 440.0 * clock_hz / 3579545.0;
    long q = (long)floor((56 + 12 * log2(hz / reference)) * 64 + 0.5);
    if (q < 0 || q >= 96 * 64) {
        if (!clamp_mode) return 1;
        q = q < 0 ? 0 : 96 * 64 - 1;
    }
    long note = q / 64, fraction = q % 64;
    *kc = (int)((note / 12) * 16 + KC_CODES[note % 12]);
    *kf = (int)(fraction * 4);
    return 0;
}

void opna_pitch(double hz, double target_clock, int *block, int *fnum) {
    double best_err = 0;
    int have = 0;
    int bb = 0, bf = 0;
    for (int b = 7; b >= 0; b--) {
        double exact = hz * 144 * pow(2.0, 21 - b) / target_clock;
        long cand[2] = { (long)exact, (long)exact + 1 };
        for (int k = 0; k < 2; k++) {
            long f = cand[k];
            if (f < 0) f = 0;
            if (f > 2047) f = 2047;
            double actual = f * target_clock / (144 * pow(2.0, 21 - b));
            double err = fabs(actual - hz);
            if (!have || err < best_err) {
                have = 1;
                best_err = err;
                bb = b;
                bf = (int)f;
            }
        }
    }
    *block = bb;
    *fnum = bf;
}

double opm_lfo_hz(int rate_byte, double clock_hz) {
    return (clock_hz / 64) * (((0x10 | (rate_byte & 0xf)) << (rate_byte >> 4))
                              / pow(2.0, 30));
}

static const double OPNA_LFO_HZ[8] =
    {4.018, 5.636, 6.112, 6.477, 6.999, 9.861, 54.148, 86.535};
static const double OPNA_PMS_MODEL_CENTS[8] =
    {0., 3.4, 6.7, 10.1, 13.5, 20.2, 40.1, 79.3};
static const double OPNA_AMS_MODEL_DB[4] = {0., 1.4, 5.9, 11.8};

int opna_lfo_rate(double hz, double target_clock) {
    int best = 0;
    double best_err = 0;
    for (int i = 0; i < 8; i++) {
        double rate = OPNA_LFO_HZ[i] * target_clock / 8000000.0;
        double err = fabs(log2(rate / hz));
        if (i == 0 || err < best_err) { best = i; best_err = err; }
    }
    return best;
}

int opna_pms(double source_cents) {
    int best = 0;
    double best_err = 0;
    for (int t = 0; t < 8; t++) {
        double err = fabs(log2((OPNA_PMS_MODEL_CENTS[t] + 0.05)
                               / (source_cents + 0.05)));
        if (t == 0 || err < best_err) { best = t; best_err = err; }
    }
    return best;
}

int opna_ams(double source_db) {
    int best = 0;
    double best_err = 0;
    for (int t = 0; t < 4; t++) {
        double err = fabs(OPNA_AMS_MODEL_DB[t] - source_db);
        if (t == 0 || err < best_err) { best = t; best_err = err; }
    }
    return best;
}

double carrier_tl(double amplitude) {
    if (amplitude <= 1e-10) return 127;
    double v = floor(-20 * log10(amplitude) / 0.75 + 0.5);
    if (v < 0) v = 0;
    if (v > 127) v = 127;
    return v;
}

/* ------------------------------------------------------------------ */
/* The writer (musical_variants._write)                                */
/* ------------------------------------------------------------------ */

typedef struct {
    uint8_t *buf;
    size_t len, cap;
} ByteBuf;

static void bb_put(ByteBuf *b, const uint8_t *data, size_t len) {
    if (b->len + len > b->cap) {
        while (b->len + len > b->cap) b->cap = b->cap ? b->cap * 2 : 4096;
        b->buf = realloc(b->buf, b->cap);
    }
    memcpy(b->buf + b->len, data, len);
    b->len += len;
}

static const struct { uint8_t cmd, offset; uint32_t clock; } CLOCKS[] = {
    {0x54, 0x30, 3579545}, {0x56, 0x48, 8000000}, {0x57, 0x48, 8000000},
    {0x51, 0x10, 3579545}, {0xa0, 0x74, 1789773}, {0x5c, 0x58, 3579545},
    {0xac, 0x58, 3579545}, {0x5e, 0x5c, 14318180}, {0x5f, 0x5c, 14318180},
};

static const VRow *emission_rows;
static const int64_t *emission_eff;

static int emission_cmp(const void *a, const void *b) {
    size_t ia = *(const size_t *)a, ib = *(const size_t *)b;
    if (emission_eff[ia] != emission_eff[ib])
        return emission_eff[ia] < emission_eff[ib] ? -1 : 1;
    if (emission_rows[ia].sample != emission_rows[ib].sample)
        return emission_rows[ia].sample < emission_rows[ib].sample ? -1 : 1;
    if (emission_rows[ia].order != emission_rows[ib].order)
        return emission_rows[ia].order < emission_rows[ib].order ? -1 : 1;
    return ia < ib ? -1 : ia > ib;
}

int variant_write(Perf *p, VRows *rows, const uint8_t *prefix,
                  size_t prefix_len, int opl3_keyon_wait,
                  uint8_t **out, size_t *out_len) {
    Builder *b = p->b;
    /* Musical zero sits after the file-head preparation, if any;
       everything below works in file time. */
    int64_t preroll = fm_init_pace(rows);
    int64_t end_sample = (int64_t)b->end_sample + preroll;
    int64_t loop = p->loop_sample;
    rows_sort(rows);
    size_t n = rows->n;
    int rc = 1;
    uint8_t *protected_ = calloc(n ? n : 1, 1);
    int64_t *partner = malloc((n ? n : 1) * sizeof *partner);
    int64_t *eff = malloc((n ? n : 1) * sizeof *eff);
    size_t *emission = malloc((n ? n : 1) * sizeof *emission);
    for (size_t i = 0; i < n; i++) { partner[i] = -1; eff[i] = -1; }

    /* A0/B0 pair protection. */
    {
        int64_t last_ab_idx[2][9], last_ab_sample[2][9];
        int64_t pending_b[2][9];
        for (int k = 0; k < 2; k++)
            for (int ch = 0; ch < 9; ch++) {
                last_ab_idx[k][ch] = -1;
                pending_b[k][ch] = -1;
            }
        for (size_t i = 0; i < n; i++) {
            const uint8_t *cmd = rows->v[i].cmd;
            if (cmd[0] != 0x5e && cmd[0] != 0x5f) continue;
            int bank = cmd[0] == 0x5f;
            int reg = cmd[1];
            if (0xa0 <= reg && reg <= 0xa8) {
                int ch = reg - 0xa0;
                int64_t prev_b = pending_b[bank][ch];
                if (prev_b >= 0 && rows->v[prev_b].sample == rows->v[i].sample)
                    protected_[i] = 1;
                pending_b[bank][ch] = -1;
                last_ab_idx[bank][ch] = (int64_t)i;
                last_ab_sample[bank][ch] = rows->v[i].sample;
            } else if (0xb0 <= reg && reg <= 0xb8) {
                int ch = reg - 0xb0;
                if (last_ab_idx[bank][ch] >= 0 &&
                    last_ab_sample[bank][ch] == rows->v[i].sample) {
                    protected_[last_ab_idx[bank][ch]] = 1;
                    partner[i] = last_ab_idx[bank][ch];
                }
                last_ab_idx[bank][ch] = (int64_t)i;
                last_ab_sample[bank][ch] = rows->v[i].sample;
                pending_b[bank][ch] = (int64_t)i;
            }
        }
    }
    /* Key-on retiming. */
    if (opl3_keyon_wait > 0) {
        int64_t *following = malloc((n ? n : 1) * sizeof *following);
        int64_t next_b0[2][9];
        for (int k = 0; k < 2; k++)
            for (int ch = 0; ch < 9; ch++) next_b0[k][ch] = -1;
        for (size_t ii = n; ii-- > 0;) {
            const uint8_t *cmd = rows->v[ii].cmd;
            following[ii] = -1;
            if ((cmd[0] == 0x5e || cmd[0] == 0x5f) &&
                0xb0 <= cmd[1] && cmd[1] <= 0xb8) {
                int bank = cmd[0] == 0x5f;
                int ch = cmd[1] - 0xb0;
                following[ii] = next_b0[bank][ch];
                next_b0[bank][ch] = rows->v[ii].sample;
            }
        }
        int key_state[2][9] = {{0}};
        int64_t last_off[2][9];
        int has_off[2][9] = {{0}};
        for (size_t i = 0; i < n; i++) {
            const uint8_t *cmd = rows->v[i].cmd;
            if (cmd[0] != 0x5e && cmd[0] != 0x5f) continue;
            int reg = cmd[1];
            if (!(0xb0 <= reg && reg <= 0xb8)) continue;
            int bank = cmd[0] == 0x5f;
            int ch = reg - 0xb0;
            int on = (cmd[2] & 0x20) != 0;
            if (on && !key_state[bank][ch]) {
                int64_t target = rows->v[i].sample + opl3_keyon_wait;
                if (has_off[bank][ch] &&
                    last_off[bank][ch] + opl3_keyon_wait > target)
                    target = last_off[bank][ch] + opl3_keyon_wait;
                if (following[i] >= 0 && following[i] < target)
                    target = following[i];
                if (target > end_sample) target = end_sample;
                if (target > rows->v[i].sample) {
                    eff[i] = target;
                    if (partner[i] >= 0) eff[partner[i]] = target;
                }
            }
            if (on != key_state[bank][ch]) {
                key_state[bank][ch] = on;
                if (!on) { last_off[bank][ch] = rows->v[i].sample; has_off[bank][ch] = 1; }
            }
        }
        free(following);
    }
    for (size_t i = 0; i < n; i++) {
        if (eff[i] < 0) eff[i] = rows->v[i].sample;
        emission[i] = i;
    }
    /* Emission order: (eff, sample, order, index). */
    {
        emission_rows = rows->v;
        emission_eff = eff;
        qsort(emission, n, sizeof *emission, emission_cmp);
    }

    ByteBuf body = {0};
    bb_put(&body, prefix, prefix_len);
    uint8_t header[256];
    memset(header, 0, sizeof header);
    memcpy(header, "Vgm ", 4);
    int64_t cursor = 0;
    int64_t loop_address = -1;
    static uint8_t cache_val[256][256];
    static uint8_t cache_set[256][256];
    memset(cache_set, 0, sizeof cache_set);
    if (loop >= 0 && !(0 <= loop && loop < (int64_t)b->end_sample)) {
        snprintf(p->err, sizeof p->err, "Invalid musical song loop");
        goto done;
    }
    if (loop >= 0) loop += preroll;
    int music_started = 0;
    for (size_t ei = 0; ei < n; ei++) {
        size_t i = emission[ei];
        VRow *row = &rows->v[i];
        int64_t sample = eff[i];
        /* advance(sample) */
        if (sample < cursor || sample > end_sample) {
            snprintf(p->err, sizeof p->err,
                     "Target operation outside musical timeline");
            goto done;
        }
        if (loop >= 0 && loop_address < 0 && cursor <= loop && loop <= sample) {
            int64_t count = loop - cursor;
            while (count > 0) {
                int chunk = count > 65535 ? 65535 : (int)count;
                uint8_t w[3] = {0x61, (uint8_t)chunk, (uint8_t)(chunk >> 8)};
                bb_put(&body, w, 3);
                count -= chunk;
            }
            cursor = loop;
            loop_address = 256 + (int64_t)body.len;
            memset(cache_set, 0, sizeof cache_set);
        }
        {
            int64_t count = sample - cursor;
            while (count > 0) {
                int chunk = count > 65535 ? 65535 : (int)count;
                uint8_t w[3] = {0x61, (uint8_t)chunk, (uint8_t)(chunk >> 8)};
                bb_put(&body, w, 3);
                count -= chunk;
            }
            cursor = sample;
        }
        if (!music_started && !row->init) {
            music_started = 1;
            /* Musical zero forgets the preparation, for the same
               reason the loop point does: the dedup cache must not
               treat the init's values as the music's own state, or
               a first-tick value that repeats the init's would rest
               on a write from before musical zero -- exactly the
               write class hardware has been seen to lose. */
            memset(cache_set, 0, sizeof cache_set);
        }
        const uint8_t *cmd = row->cmd;
        if (cmd[0] == 0x67) {
            bb_put(&body, cmd, row->len);
            continue;
        }
        uint32_t clock;
        int offset;
        if (cmd[0] == 0xd2) {
            offset = 0x9c;
            clock = row->scc_raw;
        } else {
            offset = -1;
            clock = 0;
            for (size_t k = 0; k < sizeof CLOCKS / sizeof CLOCKS[0]; k++)
                if (CLOCKS[k].cmd == cmd[0]) {
                    offset = CLOCKS[k].offset;
                    clock = CLOCKS[k].clock;
                    break;
                }
            if (offset < 0) {
                snprintf(p->err, sizeof p->err,
                         "Unmapped source chip escaped into cartridge output");
                goto done;
            }
        }
        header[offset] = (uint8_t)clock;
        header[offset + 1] = (uint8_t)(clock >> 8);
        header[offset + 2] = (uint8_t)(clock >> 16);
        header[offset + 3] = (uint8_t)(clock >> 24);
        int reg = cmd[1];
        int state_only =
            (cmd[0] == 0x54 && 0x20 <= reg && reg <= 0xff) ||
            ((cmd[0] == 0x56 || cmd[0] == 0x57) &&
             ((0x30 <= reg && reg < 0x90) || (0xb0 <= reg && reg <= 0xb6))) ||
            ((cmd[0] == 0x5c || cmd[0] == 0xac) && 0x20 <= reg && reg <= 0xc8) ||
            ((cmd[0] == 0x5e || cmd[0] == 0x5f) && 0x20 <= reg && reg <= 0xf5);
        int emitted = protected_[i] ||
            !(state_only && cache_set[cmd[0]][reg] && cache_val[cmd[0]][reg] == cmd[2]);
        if (emitted) {
            bb_put(&body, cmd, row->len);
            cache_set[cmd[0]][reg] = 1;
            cache_val[cmd[0]][reg] = cmd[2];
        }
    }
    {
        int any_ac = 0, any_a0 = 0;
        for (size_t i = 0; i < n; i++) {
            if (rows->v[i].cmd[0] == 0xac) any_ac = 1;
            if (rows->v[i].cmd[0] == 0xa0) any_a0 = 1;
        }
        if (any_ac) {
            uint32_t v = 3579545u | 0x40000000u;
            header[0x58] = (uint8_t)v;
            header[0x59] = (uint8_t)(v >> 8);
            header[0x5a] = (uint8_t)(v >> 16);
            header[0x5b] = (uint8_t)(v >> 24);
        }
        /* advance(end_sample): the sample cannot exceed itself */
        if (end_sample < cursor) {
            snprintf(p->err, sizeof p->err,
                     "Target operation outside musical timeline");
            goto done;
        }
        if (loop >= 0 && loop_address < 0 && cursor <= loop && loop <= end_sample) {
            int64_t count = loop - cursor;
            while (count > 0) {
                int chunk = count > 65535 ? 65535 : (int)count;
                uint8_t w[3] = {0x61, (uint8_t)chunk, (uint8_t)(chunk >> 8)};
                bb_put(&body, w, 3);
                count -= chunk;
            }
            cursor = loop;
            loop_address = 256 + (int64_t)body.len;
            memset(cache_set, 0, sizeof cache_set);
        }
        {
            int64_t count = end_sample - cursor;
            while (count > 0) {
                int chunk = count > 65535 ? 65535 : (int)count;
                uint8_t w[3] = {0x61, (uint8_t)chunk, (uint8_t)(chunk >> 8)};
                bb_put(&body, w, 3);
                count -= chunk;
            }
            cursor = end_sample;
        }
        uint8_t end_cmd = 0x66;
        bb_put(&body, &end_cmd, 1);
        if (any_a0) header[0x78] = 0x10;
    }
    {
        header[8] = 0x71; header[9] = 0x01; header[10] = 0; header[11] = 0;
        header[0x18] = (uint8_t)end_sample;
        header[0x19] = (uint8_t)(end_sample >> 8);
        header[0x1a] = (uint8_t)(end_sample >> 16);
        header[0x1b] = (uint8_t)(end_sample >> 24);
        header[0x34] = (uint8_t)(256 - 0x34);
        header[0x35] = (uint8_t)((256 - 0x34) >> 8);
        header[0x36] = (uint8_t)((256 - 0x34) >> 16);
        header[0x37] = (uint8_t)((256 - 0x34) >> 24);
        if (loop_address >= 0) {
            uint32_t lv = (uint32_t)(loop_address - 0x1c);
            header[0x1c] = (uint8_t)lv;
            header[0x1d] = (uint8_t)(lv >> 8);
            header[0x1e] = (uint8_t)(lv >> 16);
            header[0x1f] = (uint8_t)(lv >> 24);
            uint32_t ls = (uint32_t)(end_sample - loop);
            header[0x20] = (uint8_t)ls;
            header[0x21] = (uint8_t)(ls >> 8);
            header[0x22] = (uint8_t)(ls >> 16);
            header[0x23] = (uint8_t)(ls >> 24);
        }
    }
    {
        ByteBuf raw = {0};
        bb_put(&raw, header, 256);
        bb_put(&raw, body.buf, body.len);
        if (p->gd3_len) {
            if (p->gd3_len < 12 || memcmp(p->gd3, "Gd3 ", 4) != 0 ||
                (uint32_t)(p->gd3[8] | (p->gd3[9] << 8) |
                           (p->gd3[10] << 16) | ((uint32_t)p->gd3[11] << 24)) + 12
                    != p->gd3_len) {
                snprintf(p->err, sizeof p->err, "Invalid retained GD3");
                free(raw.buf);
                goto done;
            }
            uint32_t gv = (uint32_t)(raw.len - 0x14);
            raw.buf[0x14] = (uint8_t)gv;
            raw.buf[0x15] = (uint8_t)(gv >> 8);
            raw.buf[0x16] = (uint8_t)(gv >> 16);
            raw.buf[0x17] = (uint8_t)(gv >> 24);
            bb_put(&raw, p->gd3, p->gd3_len);
        }
        uint32_t ev = (uint32_t)(raw.len - 4);
        raw.buf[4] = (uint8_t)ev;
        raw.buf[5] = (uint8_t)(ev >> 8);
        raw.buf[6] = (uint8_t)(ev >> 16);
        raw.buf[7] = (uint8_t)(ev >> 24);
        /* Framing validation (command_times): the walk must end
           with 0x66 at end_sample. */
        VgmHeader vh;
        VgmStats vs;
        if (vgm_parse_header(raw.buf, raw.len, &vh) != 0 ||
            vgm_walk_events(raw.buf, raw.len, &vh, NULL, NULL, &vs) != 0 ||
            !vs.found_end || (int64_t)vs.total_samples != end_sample) {
            snprintf(p->err, sizeof p->err,
                     "Cartridge VGM timing differs from musical performance");
            free(raw.buf);
            goto done;
        }
        *out = raw.buf;
        *out_len = raw.len;
        rc = 0;
    }
done:
    free(body.buf);
    free(protected_);
    free(partner);
    free(eff);
    free(emission);
    return rc;
}
