/*
 * variant_wave.c - Port of py/musical_wave_target.py: the
 * four-harmonic additive wave projection (project_waves) and the
 * native PSG/SSG/OPLL auxiliary projection (project_psg_opll).
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "variant_internal.h"

#define AY_CLOCK 1789773.0

static const int OFFSETS[9] = {0, 1, 2, 8, 9, 10, 16, 17, 18};
static const double OPL_MULT_ACTUAL[16] =
    {0.5, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 10, 12, 12, 15, 15};

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */
/* ------------------------------------------------------------------ */

static int jd_truthy(const JDValue *v) {
    if (!v) return 0;
    switch (v->type) {
    case JD_NULL: return 0;
    case JD_BOOL:
    case JD_INT: return v->integer != 0;
    case JD_DOUBLE: return v->number != 0;
    case JD_STRING: return v->string && v->string[0] != 0;
    case JD_ARRAY: return v->count > 0;
    }
    return 0;
}

static double clampd(double v, double lo, double hi) {
    return v < lo ? lo : v > hi ? hi : v;
}

static long clampl(long v, long lo, long hi) {
    return v < lo ? lo : v > hi ? hi : v;
}

/* Loss snapshot: the ValueError messages name only the losses a
   projection added itself, so callers may share one Counter. */
typedef struct {
    char **names;
    long *counts;
    size_t n;
} LossSnap;

static void loss_snap_take(const Losses *l, LossSnap *s) {
    s->n = l->n;
    s->names = malloc((l->n ? l->n : 1) * sizeof *s->names);
    s->counts = malloc((l->n ? l->n : 1) * sizeof *s->counts);
    for (size_t i = 0; i < l->n; i++) {
        s->names[i] = l->names[i];
        s->counts[i] = l->counts[i];
    }
}

static int cmp_strp(const void *a, const void *b) {
    return strcmp(*(char *const *)a, *(char *const *)b);
}

/* Names whose count grew since the snapshot, sorted.  Returns the
   count; *out is a malloc'd array of borrowed name pointers. */
static size_t loss_delta_names(const Losses *l, const LossSnap *s,
                               char ***out) {
    char **names = malloc((l->n ? l->n : 1) * sizeof *names);
    size_t n = 0;
    for (size_t i = 0; i < l->n; i++) {
        long before = 0;
        for (size_t k = 0; k < s->n; k++)
            if (strcmp(s->names[k], l->names[i]) == 0) {
                before = s->counts[k];
                break;
            }
        if (l->counts[i] > before) names[n++] = l->names[i];
    }
    qsort(names, n, sizeof *names, cmp_strp);
    *out = names;
    return n;
}

static int loss_error(Perf *p, const Losses *l, const LossSnap *s,
                      const char *prefix) {
    char **names = NULL;
    size_t n = loss_delta_names(l, s, &names);
    if (!n) {
        free(names);
        return 0;
    }
    size_t off = 0;
    off += (size_t)snprintf(p->err + off, sizeof p->err - off, "%s", prefix);
    for (size_t i = 0; i < n && off < sizeof p->err; i++)
        off += (size_t)snprintf(p->err + off, sizeof p->err - off, "%s%s",
                                i ? ", " : "", names[i]);
    free(names);
    return 1;
}

static void loss_snap_free(LossSnap *s) {
    free(s->names);
    free(s->counts);
    memset(s, 0, sizeof *s);
}

/* ------------------------------------------------------------------ */
/* HuC6280 tuple volume curves (Unit.volume_json)                      */
/* ------------------------------------------------------------------ */

typedef struct {
    uint64_t sample;
    int has;        /* the point's value is not None */
    int is_tuple;
    double t[3];
    double scalar;
} HucVolPt;

static size_t huc_volume_parse(const Unit *u, HucVolPt **out) {
    *out = NULL;
    if (!u->volume_json) return 0;
    JDValue *root = jd_parse(u->volume_json);
    if (!root || root->type != JD_ARRAY) {
        jd_free(root);
        return 0;
    }
    HucVolPt *pts = malloc((root->count ? root->count : 1) * sizeof *pts);
    size_t n = 0;
    for (size_t i = 0; i < root->count; i++) {
        const JDValue *item = root->items[i];
        if (!item || item->type != JD_ARRAY || item->count < 2) continue;
        HucVolPt *pt = &pts[n];
        memset(pt, 0, sizeof *pt);
        pt->sample = (uint64_t)jd_int(item->items[0], 0);
        const JDValue *v = item->items[1];
        if (v->type == JD_ARRAY) {
            if (v->count >= 3) {
                pt->has = 1;
                pt->is_tuple = 1;
                for (int k = 0; k < 3; k++)
                    pt->t[k] = jd_double(v->items[k], 0);
            }
        } else if (v->type != JD_NULL) {
            pt->has = 1;
            pt->scalar = jd_double(v, 0);
        }
        n++;
    }
    jd_free(root);
    *out = pts;
    return n;
}

typedef struct {
    int found;
    int is_tuple;
    double t[3];
    double scalar;
} VolVal;

static VolVal huc_volume_at(const HucVolPt *pts, size_t n, uint64_t at) {
    VolVal v;
    memset(&v, 0, sizeof v);
    for (size_t i = 0; i < n; i++) {
        if (pts[i].sample > at) break;
        v.found = pts[i].has;
        v.is_tuple = pts[i].is_tuple;
        memcpy(v.t, pts[i].t, sizeof v.t);
        v.scalar = pts[i].scalar;
    }
    return v;
}

static VolVal icurve_volume_at(const ICurve *c, uint64_t at) {
    VolVal v;
    long value;
    memset(&v, 0, sizeof v);
    if (volume_at(c, at, &value)) {
        v.found = 1;
        v.scalar = (double)value;
    }
    return v;
}

/* musical_wave_target._amplitude */
static double amplitude_of(const char *chip, const VolVal *v) {
    if (!v->found) return 0;
    if (strcmp(chip, "huc6280") == 0) {
        if (v->is_tuple)
            return (pow(10, -1.5 * v->t[1] / 20) +
                    pow(10, -1.5 * v->t[2] / 20)) / 2;
        return pow(10, -1.5 * (31 - v->scalar) / 20);
    }
    if (strcmp(chip, "dcsg") == 0)
        return v->scalar >= 15 ? 0 : pow(10, -2 * v->scalar / 20);
    if (strcmp(chip, "scc") == 0 || strcmp(chip, "nesapu") == 0 || strcmp(chip, "gbdmg") == 0)
        return clampd(v->scalar / 15, 0, 1);
    if (v->scalar <= 0) return 0;
    return pow(10, -3.19 * (15 - ((long)v->scalar & 15)) / 20);
}

/* ------------------------------------------------------------------ */
/* times(unit)                                                         */
/* ------------------------------------------------------------------ */

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

static size_t collect_times(const Unit *u, const HucVolPt *hv, size_t nhv,
                            const uint64_t *extra, size_t n_extra,
                            uint64_t **out) {
    size_t cap = 16, n = 0;
    uint64_t *v = malloc(cap * sizeof *v);
    v[n++] = u->start;
    const struct {
        const void *curve;
        int kind; /* 0 pitch, 1 volume, 2 voice */
    } curves[3] = { { &u->pitch, 0 }, { &u->volume, 1 }, { &u->voice, 2 } };
    for (int c = 0; c < 3; c++) {
        size_t count;
        if (curves[c].kind == 0) count = u->pitch.n;
        else if (curves[c].kind == 1) count = u->volume.n;
        else count = u->voice.n;
        for (size_t i = 0; i < count; i++) {
            uint64_t at;
            if (curves[c].kind == 0) at = u->pitch.v[i].sample;
            else if (curves[c].kind == 1) at = u->volume.v[i].sample;
            else at = u->voice.v[i].sample;
            if (at < u->start || at >= u->end) continue;
            if (n == cap) {
                cap *= 2;
                v = realloc(v, cap * sizeof *v);
            }
            v[n++] = at;
        }
    }
    for (size_t i = 0; i < nhv; i++) {
        uint64_t at = hv[i].sample;
        if (at < u->start || at >= u->end) continue;
        if (n == cap) {
            cap *= 2;
            v = realloc(v, cap * sizeof *v);
        }
        v[n++] = at;
    }
    /* Score-layer articulation boundaries carried on the unit
       (already filtered to the unit's strict interior by the
       caller) join the iteration set. */
    for (size_t i = 0; i < n_extra; i++) {
        if (n == cap) {
            cap *= 2;
            v = realloc(v, cap * sizeof *v);
        }
        v[n++] = extra[i];
    }
    qsort(v, n, sizeof *v, cmp_u64);
    size_t w = 0;
    for (size_t i = 0; i < n; i++)
        if (w == 0 || v[i] != v[w - 1]) v[w++] = v[i];
    *out = v;
    return w;
}

/* ------------------------------------------------------------------ */
/* Spectra (psg_scc_opm.square_voice / waveform_voice)                 */
/* ------------------------------------------------------------------ */

typedef struct {
    int harmonics[4];
    double amplitudes[4];
} Spectrum;

static void spectrum_square(Spectrum *out) {
    static const int h[4] = {1, 3, 5, 7};
    for (int i = 0; i < 4; i++) {
        out->harmonics[i] = h[i];
        out->amplitudes[i] = 4 / (3.14159265358979323846 * h[i]);
    }
}

static const double *sort_energy;
static int cmp_partial(const void *a, const void *b) {
    int x = *(const int *)a, y = *(const int *)b;
    if (sort_energy[x] != sort_energy[y])
        return sort_energy[x] > sort_energy[y] ? -1 : 1;
    return x < y ? -1 : x > y;
}

static void spectrum_from_bytes(const uint8_t raw[32], Spectrum *out) {
    double x[32], dc = 0;
    for (int j = 0; j < 32; j++) {
        int s = raw[j] < 128 ? raw[j] : (int)raw[j] - 256;
        x[j] = s / 128.0;
        dc += x[j];
    }
    dc /= 32;
    double mag[17], energy[17];
    for (int k = 0; k < 17; k++) {
        double re = 0, im = 0;
        for (int j = 0; j < 32; j++) {
            double ang = -2 * 3.14159265358979323846 * k * j / 32;
            re += (x[j] - dc) * cos(ang);
            im += (x[j] - dc) * sin(ang);
        }
        re /= 32;
        im /= 32;
        mag[k] = hypot(re, im);
        energy[k] = mag[k] * mag[k] * ((k == 0 || k == 16) ? 1 : 2);
    }
    int idx[15];
    for (int k = 0; k < 15; k++) idx[k] = k + 1;
    sort_energy = energy;
    qsort(idx, 15, sizeof *idx, cmp_partial);
    int chosen[4] = { idx[0], idx[1], idx[2], idx[3] };
    for (int i = 0; i < 4; i++)
        for (int j = i + 1; j < 4; j++)
            if (chosen[j] < chosen[i]) {
                int t = chosen[i];
                chosen[i] = chosen[j];
                chosen[j] = t;
            }
    for (int i = 0; i < 4; i++) {
        out->harmonics[i] = chosen[i];
        out->amplitudes[i] = 2 * mag[chosen[i]];
    }
}

static void spectrum_from_values(const long values[32], Spectrum *out) {
    uint8_t raw[32];
    for (int j = 0; j < 32; j++) {
        long v = values[j];
        if (v < -128) v = -128;
        if (v > 127) v = 127;
        raw[j] = (uint8_t)(v & 255);
    }
    spectrum_from_bytes(raw, out);
}

static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* musical_wave_target._spectrum.  Returns 1 with perf->err set when
   the Python code would raise. */
static int compute_spectrum(Perf *p, int device, int voice, Losses *losses,
                            Spectrum *out) {
    Builder *b = p->b;
    const JDValue *params = voice >= 0 ? perf_voice_params(p, voice) : NULL;
    const char *hex = params ? jd_string(jd_get(params, "waveform_hex")) : NULL;
    if (hex && hex[0]) {
        size_t len = strlen(hex);
        if (len != 64) {
            snprintf(p->err, sizeof p->err,
                     "SCC additive target requires all 32 waveform bytes");
            return 1;
        }
        uint8_t raw[32];
        for (int j = 0; j < 32; j++) {
            int hi = hexval(hex[2 * j]), lo = hexval(hex[2 * j + 1]);
            if (hi < 0 || lo < 0) {
                snprintf(p->err, sizeof p->err, "Invalid waveform hex");
                return 1;
            }
            raw[j] = (uint8_t)((hi << 4) | lo);
        }
        spectrum_from_bytes(raw, out);
        return 0;
    }
    const JDValue *wave5 = params ? jd_get(params, "waveform_u5") : NULL;
    if (wave5 && wave5->type == JD_ARRAY && wave5->count > 0) {
        const JDValue *known = jd_get(params, "waveform_known");
        if (known && known->type == JD_ARRAY && known->count > 0) {
            int all = 1;
            for (size_t i = 0; i < known->count; i++)
                if (!jd_truthy(known->items[i])) all = 0;
            if (!all) loss_add(losses, "waveform_unknown_cells_approximated");
        }
        if (wave5->count != 32) {
            snprintf(p->err, sizeof p->err,
                     "SCC additive target requires all 32 waveform bytes");
            return 1;
        }
        long values[32];
        for (int j = 0; j < 32; j++) {
            const JDValue *item = wave5->items[j];
            if (!item || (item->type != JD_INT && item->type != JD_DOUBLE &&
                          item->type != JD_BOOL)) {
                snprintf(p->err, sizeof p->err,
                         "Waveform cell has no numeric value");
                return 1;
            }
            values[j] = py_round((jd_double(item, 0) - 15.5) * 8);
        }
        spectrum_from_values(values, out);
        return 0;
    }
    const JDValue *wave6 = params ? jd_get(params, "waveform_u6") : NULL;
    if (wave6 && wave6->type == JD_ARRAY && wave6->count > 0) {
        if (wave6->count < 64) {
            snprintf(p->err, sizeof p->err, "FDS waveform is incomplete");
            return 1;
        }
        long values[32];
        for (int j = 0; j < 32; j++) {
            const JDValue *a = wave6->items[2 * j];
            const JDValue *c = wave6->items[2 * j + 1];
            if (!a || !c || (a->type != JD_INT && a->type != JD_DOUBLE) ||
                (c->type != JD_INT && c->type != JD_DOUBLE)) {
                snprintf(p->err, sizeof p->err,
                         "Waveform cell has no numeric value");
                return 1;
            }
            values[j] = py_round(((jd_double(a, 0) + jd_double(c, 0)) / 2 -
                                  31.5) * 4);
        }
        loss_add(losses, "fds_64_to_32_wave_cells");
        spectrum_from_values(values, out);
        return 0;
    }
    if (voice >= 0 && strcmp(b->devices[device].chip, "nesapu") == 0 &&
        b->voices[voice].section &&
        strcmp(b->voices[voice].section, "triangle") == 0) {
        long values[32];
        for (int j = 0; j < 32; j++) {
            int tri = j < 16 ? 15 - j : j - 16;
            values[j] = py_round((tri - 7.5) * 16);
        }
        spectrum_from_values(values, out);
        return 0;
    }
    if (params && jd_has(params, "duty") &&
        strcmp(b->devices[device].chip, "nesapu") == 0) {
        long duty = jd_int(jd_get(params, "duty"), 0);
        if (duty < 0 || duty > 3) {
            snprintf(p->err, sizeof p->err, "NES duty index out of range");
            return 1;
        }
        static const int high_tab[4] = {4, 8, 16, 24};
        long values[32];
        for (int j = 0; j < 32; j++)
            values[j] = j < high_tab[duty] ? 124 : -124;
        spectrum_from_values(values, out);
        return 0;
    }
    spectrum_square(out);
    return 0;
}

typedef struct {
    int voice; /* -2 = the no-voice square */
    Spectrum spec;
} SpecEntry;

static const Spectrum *spectrum_for(Perf *p, SpecEntry **cache, size_t *n,
                                    size_t *cap, int device, int voice,
                                    Losses *losses, int *err) {
    int key = voice >= 0 ? voice : -2;
    for (size_t i = 0; i < *n; i++)
        if ((*cache)[i].voice == key) return &(*cache)[i].spec;
    if (*n == *cap) {
        *cap = *cap ? *cap * 2 : 16;
        *cache = realloc(*cache, *cap * sizeof **cache);
    }
    SpecEntry *e = &(*cache)[(*n)++];
    e->voice = key;
    if (compute_spectrum(p, device, voice, losses, &e->spec)) {
        *err = 1;
        return NULL;
    }
    return &e->spec;
}

/* ------------------------------------------------------------------ */
/* Pitch helpers duplicated from the OPL projections                   */
/* ------------------------------------------------------------------ */

static void opl_pitch144(double hz, double clock, int *block, int *fnum) {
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

static int opl_mult_field(int harmonic) {
    int best = 1;
    double best_err = 0;
    for (int field = 1; field < 16; field++) {
        double err = fabs(log2(OPL_MULT_ACTUAL[field] / harmonic));
        if (field == 1 || err < best_err) {
            best = field;
            best_err = err;
        }
    }
    return best;
}

/* ------------------------------------------------------------------ */
/* Lanes                                                               */
/* ------------------------------------------------------------------ */

typedef struct {
    int device;
    long channel;
} Lane;

static int cmp_lane(const void *a, const void *b, void *arg) {
    Builder *bd = arg;
    const Lane *x = a, *y = b;
    int c = strcmp(bd->devices[x->device].device_id,
                   bd->devices[y->device].device_id);
    if (c) return c;
    return x->channel < y->channel ? -1 : x->channel > y->channel;
}

/* qsort_r portability shim (GNU variant is used elsewhere already). */
static Builder *lane_sort_builder;
static int cmp_lane_gnu(const void *a, const void *b) {
    return cmp_lane(a, b, lane_sort_builder);
}

static void lanes_sort(Lane *lanes, size_t n, Builder *b) {
    lane_sort_builder = b;
    qsort(lanes, n, sizeof *lanes, cmp_lane_gnu);
}

static int lane_index(const Lane *lanes, size_t n, int device, long channel) {
    for (size_t i = 0; i < n; i++)
        if (lanes[i].device == device && lanes[i].channel == channel)
            return (int)i;
    return -1;
}

static int reserved_has(const int *reserved, size_t n, int v) {
    for (size_t i = 0; i < n; i++)
        if (reserved[i] == v) return 1;
    return 0;
}

/* ------------------------------------------------------------------ */
/* project_waves                                                       */
/* ------------------------------------------------------------------ */

typedef struct {
    int has;
    int block, fnum;
} LastPitch;

static void wave_emit(VRows *rows, int device, int64_t at, double order,
                      int cmd0, int reg, long value) {
    rows_push3(rows, at, order, cmd0, reg, (int)(value & 255), device);
}

static void opl3_emit(VRows *rows, int device, int64_t at, double order,
                      int ch, int reg, long value) {
    rows_push3(rows, at, order, ch >= 9 ? 0x5f : 0x5e, reg,
               (int)(value & 255), device);
}

/* One rendering of an OPL3 wave lane: a four-op pair base, its
   pan bits, and the waveform select for the sounding operators
   (-1 writes none). */
typedef struct { int base, pan, ws; } Rendition;

static void gate_off_opl3(VRows *rows, int device, int64_t at, double order,
                          const Rendition *rend, size_t n_rend,
                          const LastPitch *lp, int started) {
    if (!lp->has || !started) return;
    /* Mute the sounding operators with the key-off: if the key-off
       write is lost on the playback route, a sustaining voice would
       otherwise ring past the phrase end.  The next gate's full
       setup restores every TL, so no note can start muted. */
    for (size_t k = 0; k < n_rend; k++) {
        int base = rend[k].base;
        const int chs[3] = {base, base + 3, base + 3};
        const int offs[3] = {OFFSETS[base % 9], OFFSETS[(base + 3) % 9],
                             OFFSETS[(base + 3) % 9] + 3};
        for (int i = 0; i < 3; i++)
            opl3_emit(rows, device, at, order, chs[i], 0x40 + offs[i], 63);
        opl3_emit(rows, device, at, order, base, 0xb0 + base % 9,
                  (lp->block << 2) | (lp->fnum >> 8));
    }
}

/* musical_wave_target._opl3_4op_patch: OP4 carries the strongest
   measured harmonic above the fundamental as a plain sine partial,
   OP1 (self-feedback) and OP3 (modulated by OP2) share the energy
   left after that partial, and spectral brightness sets how much
   of the body moves into the modulated operator, the feedback and
   the modulation depth. */
typedef struct {
    long feedback, modulator_tl;
    double factors[3];
    int partial_harmonic;
} Opl3Patch;

static Opl3Patch opl3_4op_patch(const Spectrum *spec) {
    Opl3Patch patch;
    double total2 = 0, upper2 = 0;
    int partial = 1;
    double partial_amp = 0;
    int have_upper = 0;
    for (int i = 0; i < 4; i++) {
        double a = spec->amplitudes[i];
        total2 += a * a;
        if (spec->harmonics[i] > 1) {
            upper2 += a * a;
            if (!have_upper || a > partial_amp ||
                (a == partial_amp && spec->harmonics[i] < partial)) {
                partial = spec->harmonics[i];
                partial_amp = a;
                have_upper = 1;
            }
        }
    }
    double total = sqrt(total2);
    double brightness = total ? sqrt(upper2) / total : 0;
    double body = sqrt(fmax(0, total * total - partial_amp * partial_amp));
    double ratio = .45 + .5 * brightness;
    double op1 = body / sqrt(1 + ratio * ratio);
    patch.feedback = clampl(py_round(6 * brightness), 0, 6);
    patch.modulator_tl = clampl(py_round(52 - 34 * brightness), 18, 52);
    patch.factors[0] = op1;
    patch.factors[1] = ratio * op1;
    patch.factors[2] = partial_amp;
    patch.partial_harmonic = partial;
    return patch;
}

static void gate_off_y8950(VRows *rows, int device, int64_t at, double order,
                           int target, const LastPitch *lp,
                           const Spectrum *spec) {
    if (!lp->has) return;
    for (int bank = 0; bank < 4; bank++) {
        int ch = target + bank;
        (void)spec;
        wave_emit(rows, device, at, order, 0x5c, 0xb0 + ch,
                  (lp->block << 2) | (lp->fnum >> 8));
    }
}

/* Score-boundary selection for the OPM and OPNA wave arms
   (2026-12-18, chosen by RTL listening over an early key-off,
   which would move musical time, and over dropping the boundaries
   altogether, which lost the hardness of real note heads).  The
   musical layer keeps every boundary with its reasons; this is
   projection policy only, and a boundary that does not re-key
   still gets its curve writes at its own time.  A boundary re-keys
   only when it looks like a note head in the source driver's own
   terms: a restart (the envelope had been decaying and rises
   again, or a pitch or waveform change sits within the lookback),
   a legato pitch step that is not a frame-grid arpeggio or a
   glissando stair, or a PSG hardware-envelope reset on a voice
   that actually uses the envelope.  Every threshold comes from
   measurement and is meant to be moved by listening, not defended
   as a specification; py/musical_wave_target.py records the
   counts and the unverified corners. */
#define SAMPLES_PER_MS (44100.0 / 1000)
#define BOUNDARY_GATE_HEAD_MS 25
#define BOUNDARY_GATE_END_MS 10
#define BOUNDARY_LOOKBACK_MS 5
#define BOUNDARY_RISE_LOOKAHEAD_MS 3
#define BOUNDARY_CLUSTER_MS 5
#define BOUNDARY_ARPEGGIO_MS 40
#define BOUNDARY_PITCH_MOVED_CENTS 50
#define BOUNDARY_LEGATO_CENTS 90
#define BOUNDARY_GLISSANDO_CENTS 130
/* Fragment units shorter than this do not sound on any FM wave
   arm: the enable toggles around a waveform-RAM rewrite, sitting
   just before the real gate, which has its own full setup.  The
   rule describes the source driver, so the YMF262 and Y8950 arms
   share it even though their boundary exemption stands.  Removing
   a fragment does not bridge the silence around it. */
#define FRAGMENT_UNIT_MS 2

static double wave_amplitude_at(const char *chip, const Unit *u,
                                const HucVolPt *hv, size_t nhv,
                                uint64_t at) {
    VolVal v = strcmp(chip, "huc6280") == 0
        ? huc_volume_at(hv, nhv, at) : icurve_volume_at(&u->volume, at);
    return amplitude_of(chip, &v);
}

/* "restart", "legato" or "envelope" if this boundary re-keys,
   otherwise "drop:<why>" for the diagnostics. */
static const char *boundary_kind(Perf *p, const Unit *u, const char *chip,
                                 const HucVolPt *hv, size_t nhv,
                                 uint64_t at, int hw_reset) {
    double ms = SAMPLES_PER_MS;
    if ((double)(at - u->start) < BOUNDARY_GATE_HEAD_MS * ms)
        return "drop:gate_head_shaping";
    if ((double)(u->end - at) < BOUNDARY_GATE_END_MS * ms)
        return "drop:gate_end_prewrite";
    double before = wave_amplitude_at(chip, u, hv, nhv, at - 1);
    double after = wave_amplitude_at(chip, u, hv, nhv, at);
    /* The last two volume points before the boundary, None points
       included (their amplitude is 0). */
    double prev_amp[2] = {0, 0};
    size_t n_prev = 0;
    if (strcmp(chip, "huc6280") == 0) {
        for (size_t i = 0; i < nhv; i++) {
            if (hv[i].sample >= at) continue;
            VolVal v;
            memset(&v, 0, sizeof v);
            v.found = hv[i].has;
            v.is_tuple = hv[i].is_tuple;
            memcpy(v.t, hv[i].t, sizeof v.t);
            v.scalar = hv[i].scalar;
            prev_amp[0] = prev_amp[1];
            prev_amp[1] = amplitude_of(chip, &v);
            n_prev++;
        }
    } else {
        for (size_t i = 0; i < u->volume.n; i++) {
            if (u->volume.v[i].sample >= at) continue;
            VolVal v;
            memset(&v, 0, sizeof v);
            v.found = u->volume.v[i].has;
            v.scalar = (double)u->volume.v[i].v;
            prev_amp[0] = prev_amp[1];
            prev_amp[1] = amplitude_of(chip, &v);
            n_prev++;
        }
    }
    int has_step = n_prev >= 2;
    double previous_step = prev_amp[1] - prev_amp[0];
    uint64_t lookback = at - (uint64_t)(int)(BOUNDARY_LOOKBACK_MS * ms);
    double pitch_before = 0, pitch_after = 0;
    int has_before = pitch_at(&u->pitch, lookback, &pitch_before);
    int has_after = pitch_at(&u->pitch, at, &pitch_after);
    double cents = (has_before && has_after && pitch_before > 0 &&
                    pitch_after > 0)
        ? 1200 * log2(pitch_after / pitch_before) : 0;
    int pitch_moved = fabs(cents) >= BOUNDARY_PITCH_MOVED_CENTS;
    int voice_near = voice_at(&u->voice, lookback) != voice_at(&u->voice, at);
    const char *section = unit_section(u);
    if (after > before && after > 0) {
        /* Sources whose retrigger already splits the unit cannot
           have an interior note head without a pitch move. */
        int retrigger =
            (strcmp(chip, "nesapu") == 0 &&
             (strcmp(section, "pulse") == 0 ||
              strcmp(section, "triangle") == 0 ||
              strcmp(section, "noise") == 0)) ||
            (strcmp(chip, "gbdmg") == 0 &&
             (strcmp(section, "pulse") == 0 ||
              strcmp(section, "wave") == 0 ||
              strcmp(section, "noise") == 0));
        if (retrigger && !pitch_moved)
            return "drop:retrigger_source_shaping";
        if ((has_step && previous_step < 0) || pitch_moved || voice_near) {
            if (has_step && previous_step > 0 && !pitch_moved)
                return "drop:attack_staircase";
            return "restart";
        }
        return "drop:crescendo_or_staircase";
    }
    if (fabs(cents) >= BOUNDARY_LEGATO_CENTS) {
        int has_point = 0;
        uint64_t last_point = 0;
        for (size_t i = 0; i < u->pitch.n; i++)
            if (u->pitch.v[i].sample < lookback) {
                has_point = 1;
                last_point = u->pitch.v[i].sample;
            }
        if (has_point &&
            (double)(at - last_point) < BOUNDARY_ARPEGGIO_MS * ms)
            return "drop:arpeggio_or_gliss_step";
        double rise = wave_amplitude_at(
            chip, u, hv, nhv,
            at + (uint64_t)(int)(BOUNDARY_RISE_LOOKAHEAD_MS * ms));
        /* SCC, PSG and HuC6280 drivers reset the envelope at real
           note heads, so a bare semitone step there is a glissando
           stair; FDS and APU legato has no envelope evidence. */
        if ((strcmp(chip, "scc") == 0 || strcmp(chip, "psg") == 0 ||
             strcmp(chip, "huc6280") == 0) &&
            fabs(cents) < BOUNDARY_GLISSANDO_CENTS && !(rise > before))
            return "drop:glissando_stair";
        return "legato";
    }
    int voice = voice_at(&u->voice, at);
    if (hw_reset && !pitch_moved && voice >= 0 &&
        jd_truthy(jd_get(perf_voice_params(p, voice),
                         "hardware_envelope")))
        return "envelope";
    if (fabs(cents) >= 10) return "drop:vibrato_or_small_pitch";
    return "drop:settings_or_no_change";
}


int project_waves(Perf *p, const char *target_chip, double clock,
                  const int *reserved, size_t n_reserved, int force,
                  int include_psg, const char **chips, size_t n_chips,
                  int score_boundaries,
                  VRows *rows, Losses *losses, Alloc *alloc) {
    Builder *b = p->b;
    LossSnap snap;
    loss_snap_take(losses, &snap);
    int rc = 1;

    /* Source chip filter. */
    static const char *default_plain[3] = {"scc", "huc6280", "nesapu"};
    static const char *default_psg[4] = {"scc", "huc6280", "nesapu", "psg"};
    const char **chip_list = chips;
    size_t n_chip_list = n_chips;
    if (!chip_list) {
        chip_list = include_psg ? default_psg : default_plain;
        n_chip_list = include_psg ? 4 : 3;
    }
    /* Selected units, in performance order. */
    size_t *units = malloc((b->n_units ? b->n_units : 1) * sizeof *units);
    size_t n_units = 0;
    for (size_t i = 0; i < b->n_units; i++) {
        const Unit *u = &b->units[i];
        const char *chip = b->devices[u->device].chip;
        int in = 0;
        for (size_t k = 0; k < n_chip_list; k++)
            if (strcmp(chip, chip_list[k]) == 0) in = 1;
        if (!in) continue;
        const char *section = unit_section(u);
        if (strcmp(section, "pcm_dda") == 0 ||
            strcmp(section, "dpcm") == 0 ||
            strcmp(section, "noise") == 0)
            continue;
        if (strcmp(unit_role(u), "unpitched") == 0) continue;
        units[n_units++] = i;
    }
    /* Two separate policies meet here.  Boundary selection belongs
       to the OPM and OPNA arms alone: the YMF262 and Y8950
       projections are exempt from score boundaries altogether.
       That exemption is about score boundaries, though, not about
       the source driver's enable toggles, so fragment removal runs
       on every FM wave arm, and before lanes are collected, because
       a lane made only of fragments shouldn't hold a channel. */
    int selecting = strcmp(target_chip, "opm") == 0 ||
        strcmp(target_chip, "opna") == 0;
    if (selecting || strcmp(target_chip, "opl3") == 0 ||
        strcmp(target_chip, "y8950") == 0) {
        size_t w = 0;
        long fragments = 0;
        for (size_t i = 0; i < n_units; i++) {
            const Unit *u = &b->units[units[i]];
            const char *chip = b->devices[u->device].chip;
            if ((strcmp(chip, "scc") == 0 ||
                 strcmp(chip, "nesapu") == 0 ||
                 strcmp(chip, "huc6280") == 0) &&
                (double)(u->end - u->start) <
                    FRAGMENT_UNIT_MS * SAMPLES_PER_MS)
                fragments++;
            else
                units[w++] = units[i];
        }
        n_units = w;
        if (fragments)
            loss_addn(losses, "wave_fragment_units_not_sounded", fragments);
    }
    /* Lanes: sorted set of (device_id, channel). */
    Lane *lanes = malloc((n_units ? n_units : 1) * sizeof *lanes);
    size_t n_lanes = 0;
    for (size_t i = 0; i < n_units; i++) {
        const Unit *u = &b->units[units[i]];
        if (lane_index(lanes, n_lanes, u->device, u->channel) < 0) {
            lanes[n_lanes].device = u->device;
            lanes[n_lanes].channel = u->channel;
            n_lanes++;
        }
    }
    lanes_sort(lanes, n_lanes, b);
    /* Free target channels and the zip allocation. */
    int free_list[18];
    size_t n_free = 0;
    if (strcmp(target_chip, "opl3") == 0) {
        /* Each wave lane takes one four-op pair, (0,3), (1,4) or
           (2,5) in either bank, so at most six lanes fit and a
           reserved channel on either side breaks its pair. */
        static const int bases[6] = {0, 1, 2, 9, 10, 11};
        for (int i = 0; i < 6; i++)
            if (!reserved_has(reserved, n_reserved, bases[i]) &&
                !reserved_has(reserved, n_reserved, bases[i] + 3))
                free_list[n_free++] = bases[i];
    } else if (strcmp(target_chip, "y8950") == 0) {
        for (int bi = 0; bi < 2; bi++) {
            int base = bi * 4, ok = 1;
            for (int k = 0; k < 4; k++)
                if (reserved_has(reserved, n_reserved, base + k)) ok = 0;
            if (ok) free_list[n_free++] = base;
        }
    } else {
        int capacity = strcmp(target_chip, "opm") == 0 ? 8 : 6;
        for (int i = 0; i < capacity; i++)
            if (!reserved_has(reserved, n_reserved, i))
                free_list[n_free++] = i;
    }
    for (size_t i = 0; i < n_lanes && i < n_free; i++)
        alloc_put(alloc, lanes[i].device, lanes[i].channel, free_list[i]);
    Alloc opl3_twins = {0};
    size_t opl3_rows_start = rows->n;
    int opl3_used[18] = {0};
    if (strcmp(target_chip, "opl3") == 0) {
        /* NES APU lanes double when pairs remain free (owner,
           2026-12-17).  Every lane gets its single pair first, so a
           twin can never take a pair another lane needs; SCC,
           HuC6280 and PSG lanes do not double.  The corresponding
           pair in the other bank is preferred, then any pair still
           free. */
        int remaining[6];
        size_t n_rem = 0;
        for (size_t i = 0; i < n_free; i++) {
            int used = 0;
            for (size_t k = 0; k < alloc->n; k++)
                if (alloc->v[k].target == free_list[i]) used = 1;
            if (!used) remaining[n_rem++] = free_list[i];
        }
        for (int pass = 0; pass < 2; pass++)
            for (size_t i = 0; i < n_lanes; i++) {
                int base = alloc_get(alloc, lanes[i].device,
                                     lanes[i].channel);
                if (base < 0 ||
                    strcmp(b->devices[lanes[i].device].chip, "nesapu") ||
                    alloc_get(&opl3_twins, lanes[i].device,
                              lanes[i].channel) >= 0)
                    continue;
                int want = pass == 0 ? (base < 9 ? base + 9 : base - 9)
                                     : (n_rem ? remaining[0] : -1);
                for (size_t k = 0; k < n_rem; k++)
                    if (remaining[k] == want) {
                        alloc_put(&opl3_twins, lanes[i].device,
                                  lanes[i].channel, want);
                        memmove(&remaining[k], &remaining[k + 1],
                                (--n_rem - k) * sizeof *remaining);
                        break;
                    }
            }
    }

    int is_opm = strcmp(target_chip, "opm") == 0;
    int is_opl3 = strcmp(target_chip, "opl3") == 0;
    int is_y8950 = strcmp(target_chip, "y8950") == 0;

    SpecEntry *spec_cache = NULL;
    size_t n_spec = 0, cap_spec = 0;

    for (size_t ui = 0; ui < n_units; ui++) {
        Unit *u = &b->units[units[ui]];
        int device = u->device;
        const char *chip = b->devices[device].chip;
        int target = alloc_get(alloc, device, u->channel);
        if (target < 0) {
            loss_add(losses, "wave_channel_capacity_units_omitted");
            continue;
        }
        /* A doubled APU lane renders the same patch twice: the
           original at WS0 panned left, the twin with WS4 on the
           sounding operators panned right, with no detune or level
           trim.  A single voice writes no waveform select at all. */
        Rendition rend[2];
        size_t n_rend = 1;
        rend[0].base = target; rend[0].pan = 0x30; rend[0].ws = -1;
        if (is_opl3) {
            int twin = alloc_get(&opl3_twins, device, u->channel);
            if (twin >= 0) {
                rend[0].pan = 0x10;
                rend[1].base = twin; rend[1].pan = 0x20; rend[1].ws = 4;
                n_rend = 2;
            }
        }
        HucVolPt *hv = NULL;
        size_t nhv = 0;
        if (strcmp(chip, "huc6280") == 0) nhv = huc_volume_parse(u, &hv);
        if (strcmp(chip, "huc6280") == 0) {
            int stereo = 0;
            for (size_t i = 0; i < nhv; i++)
                if (hv[i].has && hv[i].is_tuple && hv[i].t[1] != hv[i].t[2])
                    stereo = 1;
            /* Python also sees the plain ICurve points; the C
               builder stores HuC volumes only in volume_json. */
            if (stereo)
                loss_add(losses, "wave_stereo_balance_folded_to_mono");
        }
        if (strcmp(unit_role(u), "noise") == 0)
            loss_add(losses, "noise_periodic_spectrum_approximation");
        if (jd_truthy(jd_get(perf_unit_params(p, (int)units[ui]),
                              "lfo_pitch_phase_unmodeled")))
            loss_add(losses, "huc_lfo_base_pitch_approximation");
        loss_add(losses, is_opl3 ? "opl3_4op_spectrum_approximation"
                                : "four_harmonic_phase_free_wave_approximation");
        if (strcmp(chip, "psg") == 0) {
            int hw_env = 0;
            for (size_t i = 0; i < u->voice.n && !hw_env; i++) {
                int v = u->voice.v[i].voice;
                if (v >= 0 &&
                    jd_truthy(jd_get(perf_voice_params(p, v),
                                     "hardware_envelope")))
                    hw_env = 1;
            }
            if (hw_env)
                loss_add(losses, "psg_hardware_envelope_shape_not_doubled");
        }

        int started = 0, psg_noise_muted = 0, mult_noted = 0;
        int opl3_identity = -999, opl3_has_previous = 0;
        Opl3Patch opl3_patch;
        long opl3_tls[4] = {0, 0, 0, 0};
        int64_t opl3_previous_at = 0;
        memset(&opl3_patch, 0, sizeof opl3_patch);
        LastPitch last_pitch = {0, 0, 0};
        const Spectrum *spectrum = NULL;
        /* Score-layer articulation boundaries carried as
           auxiliary unit evidence: at an interior boundary the
           sounding gate is re-articulated (key-off, then key-on
           at the same sample with the carried curve state).  No
           such evidence exists in legacy performances.  A caller
           may suppress them for a target whose EG makes sub-frame
           re-articulations audible (the YMF262 and Y8950
           projections in variant_export.c). */
        uint64_t *bounds = NULL;
        size_t n_bounds = 0;
        if (score_boundaries) {
            const JDValue *sb = jd_get(
                perf_unit_params(p, (int)units[ui]), "score_boundaries");
            if (sb && sb->type == JD_ARRAY) {
                /* Carried boundaries in sorted order, as Python's
                   sorted(carried) visits them. */
                size_t *order = malloc((sb->count ? sb->count : 1) *
                                       sizeof *order);
                size_t n_order = 0;
                for (size_t bi = 0; bi < sb->count; bi++) {
                    const JDValue *item = sb->items[bi];
                    if (!item || item->type != JD_ARRAY ||
                        item->count < 1)
                        continue;
                    size_t pos = n_order;
                    while (pos > 0 &&
                           jd_int(sb->items[order[pos - 1]]->items[0], 0) >
                               jd_int(item->items[0], 0)) {
                        order[pos] = order[pos - 1];
                        pos--;
                    }
                    order[pos] = bi;
                    n_order++;
                }
                bounds = malloc((sb->count ? sb->count : 1) *
                                sizeof *bounds);
                for (size_t oi = 0; oi < n_order; oi++) {
                    const JDValue *item = sb->items[order[oi]];
                    uint64_t at = (uint64_t)jd_int(item->items[0], 0);
                    if (!(at > u->start && at < u->end)) continue;
                    if (!selecting) {
                        bounds[n_bounds++] = at;
                        continue;
                    }
                    /* Only the boundaries judged to be note heads
                       re-key; the rest are counted and play through
                       on their curve writes.  The curve itself plays
                       as written -- intermediate pitches included,
                       since the decode-side coalescing is held. */
                    int hw_reset = 0;
                    if (item->count > 1 &&
                        item->items[1]->type == JD_ARRAY)
                        for (size_t k = 0; k < item->items[1]->count; k++) {
                            const char *reason =
                                jd_string(item->items[1]->items[k]);
                            if (reason &&
                                strcmp(reason,
                                       "hardware_envelope_reset") == 0)
                                hw_reset = 1;
                        }
                    const char *kind = boundary_kind(p, u, chip, hv, nhv,
                                                     at, hw_reset);
                    if (strncmp(kind, "drop", 4) != 0 && n_bounds &&
                        (double)(at - bounds[n_bounds - 1]) <
                            BOUNDARY_CLUSTER_MS * SAMPLES_PER_MS)
                        kind = "drop:cluster";
                    {
                        char name[96];
                        snprintf(name, sizeof name, "score_boundary_%s",
                                 kind);
                        for (char *c = name; *c; c++)
                            if (*c == ':') *c = '_';
                        loss_add(losses, name);
                    }
                    if (strncmp(kind, "drop", 4) != 0)
                        bounds[n_bounds++] = at;
                }
                free(order);
            }
        }
        uint64_t *times = NULL;
        size_t n_times = collect_times(u, hv, nhv, bounds, n_bounds,
                                       &times);
        int failed = 0;
        for (size_t ti = 0; ti < n_times && !failed; ti++) {
            int64_t at = (int64_t)times[ti];
            int voice = voice_at(&u->voice, times[ti]);
            int spec_err = 0;
            spectrum = spectrum_for(p, &spec_cache, &n_spec, &cap_spec,
                                    device, voice, losses, &spec_err);
            if (spec_err) { failed = 1; break; }
            const JDValue *vp = voice >= 0 ? perf_voice_params(p, voice)
                                           : NULL;
            if (strcmp(chip, "psg") == 0 && voice >= 0 && vp &&
                jd_has(vp, "mode") &&
                !(jd_int(jd_get(vp, "mode"), 0) & 1)) {
                psg_noise_muted = 1;
                if (started) {
                    if (is_opm)
                        wave_emit(rows, device, at, 0, 0x54, 8, target);
                    else if (is_opl3)
                        gate_off_opl3(rows, device, at, 0, rend, n_rend,
                                      &last_pitch, started);
                    else if (is_y8950)
                        gate_off_y8950(rows, device, at, 0, target,
                                       &last_pitch, spectrum);
                    else
                        wave_emit(rows, device, at, 0, 0x56, 0x28,
                                  (target % 3) | (target >= 3 ? 4 : 0));
                    started = 0;
                }
                continue;
            }
            double hz = 0;
            int has_hz = 0;
            {
                double pv;
                if (pitch_at(&u->pitch, times[ti], &pv) && pv != 0) {
                    hz = pv;
                    has_hz = 1;
                } else if (vp) {
                    const JDValue *bf = jd_get(vp, "base_frequency_hz");
                    if (bf && bf->type != JD_NULL) {
                        hz = jd_double(bf, 0);
                        has_hz = hz != 0;
                    }
                }
            }
            if (!has_hz || !isfinite(hz) || hz <= 0) {
                loss_add(losses, "unknown_wave_pitch_intervals_muted");
                if (is_opm)
                    wave_emit(rows, device, at, 0, 0x54, 0x20 + target, 7);
                else if (is_opl3)
                    { gate_off_opl3(rows, device, at, 0, rend, n_rend,
                                    &last_pitch, started);
                      started = 0; }
                else if (is_y8950)
                    gate_off_y8950(rows, device, at, 0, target, &last_pitch,
                                   spectrum);
                else
                    wave_emit(rows, device, at, 0,
                              0x56 + target / 3, 0xb4 + target % 3, 0);
                continue;
            }
            VolVal vv = strcmp(chip, "huc6280") == 0
                            ? huc_volume_at(hv, nhv, times[ti])
                            : icurve_volume_at(&u->volume, times[ti]);
            double level = amplitude_of(chip, &vv);
            int rearticulate = 0;
            if (started)
                for (size_t bi = 0; bi < n_bounds; bi++)
                    if (bounds[bi] == times[ti]) {
                        rearticulate = 1;
                        break;
                    }
            if (is_opm) {
                int kc = 0, kf = 0;
                if (rearticulate)
                    wave_emit(rows, device, at, -1, 0x54, 8, target);
                opm_pitch(hz, clock, 1, &kc, &kf);
                wave_emit(rows, device, at, 0, 0x54, 0x20 + target, 0xc7);
                wave_emit(rows, device, at, 0, 0x54, 0x38 + target, 0);
                wave_emit(rows, device, at, 0, 0x54, 0x28 + target, kc);
                wave_emit(rows, device, at, 0, 0x54, 0x30 + target, kf);
                for (int bank = 0; bank < 4; bank++) {
                    int offset = target + bank * 8;
                    long tl = (long)carrier_tl(level *
                                               spectrum->amplitudes[bank]);
                    wave_emit(rows, device, at, 0, 0x54, 0x40 + offset,
                              spectrum->harmonics[bank]);
                    wave_emit(rows, device, at, 0, 0x54, 0x60 + offset, tl);
                    wave_emit(rows, device, at, 0, 0x54, 0x80 + offset, 31);
                    wave_emit(rows, device, at, 0, 0x54, 0xa0 + offset, 0);
                    wave_emit(rows, device, at, 0, 0x54, 0xc0 + offset, 0);
                    wave_emit(rows, device, at, 0, 0x54, 0xe0 + offset, 15);
                }
                if (!started || rearticulate)
                    wave_emit(rows, device, at, 0, 0x54, 8, 0x78 | target);
            } else if (is_opl3) {
                if (rearticulate) {
                    gate_off_opl3(rows, device, at, -1, rend, n_rend,
                                  &last_pitch, started);
                    started = 0;
                }
                /* musical_opl3_target._pitch: the 288 form. */
                int block = 7, fnum = 1023;
                for (int bb = 0; bb < 8; bb++) {
                    long f = py_round(hz * 288 * pow(2.0, 20 - bb) /
                                      clock);
                    if (f <= 1023) {
                        block = bb;
                        fnum = (int)(f < 1 ? 1 : f);
                        break;
                    }
                }
                int identity = voice >= 0 ? voice : -2;
                Opl3Patch patch = opl3_4op_patch(spectrum);
                int mult = opl_mult_field(patch.partial_harmonic);
                if (OPL_MULT_ACTUAL[mult] != patch.partial_harmonic &&
                    !mult_noted) {
                    loss_add(losses,
                             "wave_harmonic_multiplier_approximated");
                    mult_noted = 1;
                }
                /* TL steps are 0.75 dB; the YMF262 range ends at 63.
                   The modulator keeps its spectrum-derived depth
                   while the sounding operators follow the volume
                   curve. */
                long tls[4];
                tls[0] = clampl((long)carrier_tl(level * patch.factors[0]),
                                0, 63);
                tls[1] = patch.modulator_tl;
                tls[2] = clampl((long)carrier_tl(level * patch.factors[1]),
                                0, 63);
                tls[3] = clampl((long)carrier_tl(level * patch.factors[2]),
                                0, 63);
                int restore_loop = started && p->loop_sample >= 0 &&
                    opl3_has_previous && opl3_previous_at < p->loop_sample &&
                    p->loop_sample <= at;
                if (!started || restore_loop) {
                    /* The full operator setup belongs to the gate
                       start (and to the first step after a song loop,
                       whose repeat starts from the ending chip
                       state).  Rewriting envelope registers or the
                       key-on at volume steps audibly perturbs a
                       sustained voice, so steps below write only what
                       changed.  Setup and level writes carry order
                       -0.5 while pitch and keys stay at 0, so the
                       assembler groups every lane's setup before the
                       tick's A0/B0 writes. */
                    for (size_t k = 0; k < n_rend; k++) {
                        int base = rend[k].base;
                        const int channels[4] = {base, base, base + 3,
                                                 base + 3};
                        const int offsets[4] = {
                            OFFSETS[base % 9], OFFSETS[base % 9] + 3,
                            OFFSETS[(base + 3) % 9],
                            OFFSETS[(base + 3) % 9] + 3};
                        for (int op = 0; op < 4; op++) {
                            int off = offsets[op];
                            opl3_emit(rows, device, at, -0.5, channels[op],
                                      0x20 + off,
                                      0x20 | (op == 3 ? mult : 1));
                            opl3_emit(rows, device, at, -0.5, channels[op],
                                      0x40 + off, tls[op]);
                            opl3_emit(rows, device, at, -0.5, channels[op],
                                      0x60 + off, 0xf0);
                            opl3_emit(rows, device, at, -0.5, channels[op],
                                      0x80 + off, 0x0f);
                            if (rend[k].ws >= 0 && op != 1)
                                opl3_emit(rows, device, at, -0.5,
                                          channels[op], 0xe0 + off,
                                          rend[k].ws);
                        }
                        /* Pan bits go on both pair members: the
                           composite output is mixed from the
                           secondary channel. */
                        opl3_emit(rows, device, at, -0.5, base,
                                  0xc0 + base % 9,
                                  rend[k].pan | (patch.feedback << 1) | 1);
                        opl3_emit(rows, device, at, -0.5, base + 3,
                                  0xc0 + (base + 3) % 9, rend[k].pan | 1);
                        opl3_emit(rows, device, at, 0, base, 0xa0 + base % 9,
                                  fnum & 255);
                        opl3_emit(rows, device, at, 0, base, 0xb0 + base % 9,
                                  (block << 2) | (fnum >> 8) | 0x20);
                        opl3_used[base] = 1;
                    }
                } else {
                    for (size_t k = 0; k < n_rend; k++) {
                        int base = rend[k].base;
                        const int channels[4] = {base, base, base + 3,
                                                 base + 3};
                        const int offsets[4] = {
                            OFFSETS[base % 9], OFFSETS[base % 9] + 3,
                            OFFSETS[(base + 3) % 9],
                            OFFSETS[(base + 3) % 9] + 3};
                        if (identity != opl3_identity) {
                            /* A waveform change inside the gate moves
                               only the patch registers that differ, so
                               the voice morphs without retriggering. */
                            if (mult != opl_mult_field(
                                    opl3_patch.partial_harmonic))
                                opl3_emit(rows, device, at, -0.5, base + 3,
                                          0x20 + offsets[3], 0x20 | mult);
                            if (patch.feedback != opl3_patch.feedback)
                                opl3_emit(rows, device, at, -0.5, base,
                                          0xc0 + base % 9,
                                          rend[k].pan |
                                              (patch.feedback << 1) | 1);
                        }
                        for (int op = 0; op < 4; op++)
                            if (tls[op] != opl3_tls[op])
                                opl3_emit(rows, device, at, -0.5,
                                          channels[op], 0x40 + offsets[op],
                                          tls[op]);
                        if (!last_pitch.has || last_pitch.block != block ||
                            last_pitch.fnum != fnum) {
                            opl3_emit(rows, device, at, 0, base,
                                      0xa0 + base % 9, fnum & 255);
                            opl3_emit(rows, device, at, 0, base,
                                      0xb0 + base % 9,
                                      (block << 2) | (fnum >> 8) | 0x20);
                        }
                    }
                }
                last_pitch.has = 1;
                last_pitch.block = block;
                last_pitch.fnum = fnum;
                opl3_identity = identity;
                opl3_patch = patch;
                memcpy(opl3_tls, tls, sizeof tls);
                opl3_previous_at = at;
                opl3_has_previous = 1;
            } else if (is_y8950) {
                int block, fnum;
                if (rearticulate)
                    gate_off_y8950(rows, device, at, -1, target,
                                   &last_pitch, spectrum);
                opl_pitch144(hz, clock, &block, &fnum);
                last_pitch.has = 1;
                last_pitch.block = block;
                last_pitch.fnum = fnum;
                for (int bank = 0; bank < 4; bank++) {
                    int ch = target + bank;
                    int off = OFFSETS[ch];
                    long tl = (long)carrier_tl(level *
                                               spectrum->amplitudes[bank]);
                    if (tl < 0) tl = 0;
                    if (tl > 63) tl = 63;
                    int mult = opl_mult_field(spectrum->harmonics[bank]);
                    if (OPL_MULT_ACTUAL[mult] != spectrum->harmonics[bank] &&
                        !mult_noted) {
                        loss_add(losses,
                                 "wave_harmonic_multiplier_approximated");
                        mult_noted = 1;
                    }
                    wave_emit(rows, device, at, 0, 0x5c, 0x20 + off, 0x21);
                    wave_emit(rows, device, at, 0, 0x5c, 0x40 + off, 63);
                    wave_emit(rows, device, at, 0, 0x5c, 0x60 + off, 0xf0);
                    wave_emit(rows, device, at, 0, 0x5c, 0x80 + off, 0x0f);
                    wave_emit(rows, device, at, 0, 0x5c, 0x20 + off + 3,
                              0x20 | mult);
                    wave_emit(rows, device, at, 0, 0x5c, 0x40 + off + 3, tl);
                    wave_emit(rows, device, at, 0, 0x5c, 0x60 + off + 3,
                              0xf0);
                    wave_emit(rows, device, at, 0, 0x5c, 0x80 + off + 3,
                              0x0f);
                    wave_emit(rows, device, at, 0, 0x5c, 0xc0 + ch, 0);
                    wave_emit(rows, device, at, 0, 0x5c, 0xa0 + ch,
                              fnum & 255);
                    wave_emit(rows, device, at, 0, 0x5c, 0xb0 + ch,
                              (block << 2) | (fnum >> 8) | 0x20);
                }
            } else {
                int block, fnum;
                opna_pitch(hz, clock, &block, &fnum);
                int ch = target % 3, port = target / 3;
                int cmd0 = 0x56 + port;
                /* 28h exists on port 0 only, with bit 2 selecting
                   channels 3-5.  Carrying the channel's port here
                   sent ch3-5 boundary key-offs to port 1, where the
                   chip ignores them, so those lanes played every
                   boundary legato by accident. */
                if (rearticulate)
                    wave_emit(rows, device, at, -1, 0x56, 0x28,
                              ch | (port ? 4 : 0));
                wave_emit(rows, device, at, 0, cmd0, 0xb0 + ch, 7);
                wave_emit(rows, device, at, 0, cmd0, 0xb4 + ch, 0xc0);
                wave_emit(rows, device, at, 0, cmd0, 0xa4 + ch,
                          (block << 3) | (fnum >> 8));
                wave_emit(rows, device, at, 0, cmd0, 0xa0 + ch, fnum & 255);
                for (int bank = 0; bank < 4; bank++) {
                    int offset = ch + bank * 4;
                    long tl = (long)carrier_tl(level *
                                               spectrum->amplitudes[bank]);
                    wave_emit(rows, device, at, 0, cmd0, 0x30 + offset,
                              spectrum->harmonics[bank]);
                    wave_emit(rows, device, at, 0, cmd0, 0x40 + offset, tl);
                    wave_emit(rows, device, at, 0, cmd0, 0x50 + offset, 31);
                    wave_emit(rows, device, at, 0, cmd0, 0x60 + offset, 0);
                    wave_emit(rows, device, at, 0, cmd0, 0x70 + offset, 0);
                    wave_emit(rows, device, at, 0, cmd0, 0x80 + offset, 15);
                    wave_emit(rows, device, at, 0, cmd0, 0x90 + offset, 0);
                }
                if (!started || rearticulate)
                    /* Python's gate-start emit passes no port, so
                       the command byte stays 0x56 even for port 1. */
                    wave_emit(rows, device, at, 0, 0x56, 0x28,
                              0xf0 | ch | (port ? 4 : 0));
            }
            started = 1;
        }
        free(times);
        free(bounds);
        free(hv);
        if (failed) {
            free(units);
            free(lanes);
            free(spec_cache);
            loss_snap_free(&snap);
            return 1;
        }
        /* Held-loop skip. */
        {
            const JDValue *term = jd_get(perf_unit_params(p, (int)units[ui]),
                                          "termination");
            int held_term;
            if (!term) held_term = 1;
            else if (term->type == JD_STRING)
                held_term = strcmp(term->string, "observation_end") == 0 ||
                            strcmp(term->string,
                                   "source_observation_end") == 0;
            else held_term = 0;
            if (u->end == b->end_sample && p->loop_sample >= 0 && held_term)
                continue;
        }
        if (strcmp(chip, "psg") != 0 || started) {
            double ord = u->end > u->start ? -1 : 1;
            if (is_opl3) {
                gate_off_opl3(rows, device, (int64_t)u->end, ord, rend,
                              n_rend, &last_pitch, started);
            } else if (is_y8950) {
                gate_off_y8950(rows, device, (int64_t)u->end, ord, target,
                               &last_pitch, spectrum);
            } else {
                if (is_opm)
                    wave_emit(rows, device, (int64_t)u->end, 0, 0x54, 8,
                              target);
                else
                    wave_emit(rows, device, (int64_t)u->end, 0, 0x56, 0x28,
                              (target % 3) | (target >= 3 ? 4 : 0));
                if (rows->n) rows->v[rows->n - 1].order = ord;
            }
        }
        if (psg_noise_muted)
            loss_add(losses, "psg_noise_only_intervals_not_doubled");
    }

    if (is_opl3) {
        long mask = 0;
        for (int base = 0; base < 18; base++)
            if (opl3_used[base]) mask |= 1L << ((base / 9) * 3 + base % 9);
        if (mask) {
            /* One pair-enable setup write covering exactly the pairs
               this projection actually keyed, at the head of its own
               rows; the variant assembler ORs it with the FM
               projection's mask when a file carries both. */
            if (rows->n == rows->cap) {
                rows->cap = rows->cap ? rows->cap * 2 : 64;
                rows->v = realloc(rows->v, rows->cap * sizeof *rows->v);
            }
            memmove(&rows->v[opl3_rows_start + 1],
                    &rows->v[opl3_rows_start],
                    (rows->n - opl3_rows_start) * sizeof *rows->v);
            rows->n++;
            VRow *row = &rows->v[opl3_rows_start];
            memset(row, 0, sizeof *row);
            row->sample = 0;
            row->order = -2;
            row->len = 3;
            row->cmd = malloc(3);
            row->cmd[0] = 0x5f;
            row->cmd[1] = 0x04;
            row->cmd[2] = (uint8_t)mask;
            row->device = -1;
        }
    }
    alloc_free(&opl3_twins);
    free(units);
    free(lanes);
    free(spec_cache);
    if (!force && loss_error(p, losses, &snap,
                             "Wave target requires approximation: ")) {
        loss_snap_free(&snap);
        return 1;
    }
    loss_snap_free(&snap);
    (void)rc;
    return 0;
}

/* ------------------------------------------------------------------ */
/* project_psg_opll                                                    */
/* ------------------------------------------------------------------ */

typedef struct {
    int unit;
    uint64_t at;
    long rank;
} PsgAction;

static Builder *action_sort_builder;
static int cmp_action(const void *a, const void *b) {
    const PsgAction *x = a, *y = b;
    if (x->at != y->at) return x->at < y->at ? -1 : 1;
    if (x->rank != y->rank) return x->rank < y->rank ? -1 : 1;
    return strcmp(action_sort_builder->units[x->unit].unit_id,
                  action_sort_builder->units[y->unit].unit_id);
}

typedef struct {
    int device;
    long channel;
    long period;
} NDemand;

static void nd_remove(NDemand *d, size_t *n, int device, long channel) {
    for (size_t i = 0; i < *n; i++)
        if (d[i].device == device && d[i].channel == channel) {
            memmove(d + i, d + i + 1, (*n - i - 1) * sizeof *d);
            (*n)--;
            return;
        }
}

static void nd_set(NDemand *d, size_t *n, int device, long channel,
                   long period) {
    for (size_t i = 0; i < *n; i++)
        if (d[i].device == device && d[i].channel == channel) {
            d[i].period = period;
            return;
        }
    d[*n].device = device;
    d[*n].channel = channel;
    d[*n].period = period;
    (*n)++;
}

static int nd_distinct(const NDemand *d, size_t n) {
    int count = 0;
    for (size_t i = 0; i < n; i++) {
        int seen = 0;
        for (size_t k = 0; k < i; k++)
            if (d[k].period == d[i].period) seen = 1;
        if (!seen) count++;
    }
    return count;
}

static long nd_chosen(Builder *b, const NDemand *d, size_t n) {
    size_t best = 0;
    for (size_t i = 1; i < n; i++) {
        int c = strcmp(b->devices[d[i].device].device_id,
                       b->devices[d[best].device].device_id);
        if (c < 0 || (c == 0 && d[i].channel < d[best].channel)) best = i;
    }
    return d[best].period;
}

typedef struct {
    int cmd, ch;
} Dest;

static size_t owned_dests(const Lane *lanes, size_t n_lanes,
                          const Alloc *map, int device, Dest *out) {
    size_t n = 0;
    for (size_t i = 0; i < n_lanes; i++) {
        if (lanes[i].device != device) continue;
        int idx = alloc_get(map, lanes[i].device, lanes[i].channel);
        if (idx < 0) continue;
        out[n].cmd = idx < 3 ? 0xa0 : 0x56;
        out[n].ch = idx % 3;
        n++;
    }
    return n;
}

static long dcsg_volume_for(long attenuation, double gain) {
    if (attenuation >= 15) return 0;
    double level_db = -2.0 * attenuation + 20.0 * log10(gain);
    long volume = 15 - py_round(-level_db / 3.19);
    return volume > 0 ? volume : 0;
}

static Builder *psg_lane_builder;
static int cmp_psg_lane(const void *a, const void *b) {
    const Lane *x = a, *y = b;
    int x_psg = strcmp(psg_lane_builder->devices[x->device].chip, "psg") == 0;
    int y_psg = strcmp(psg_lane_builder->devices[y->device].chip, "psg") == 0;
    if (x_psg != y_psg) return x_psg ? -1 : 1;
    int c = strcmp(psg_lane_builder->devices[x->device].device_id,
                   psg_lane_builder->devices[y->device].device_id);
    if (c) return c;
    return x->channel < y->channel ? -1 : x->channel > y->channel;
}

int project_psg_opll(Perf *p, double dcsg_gain, int opna, int force,
                     int opll_fm_device, VRows *rows, Losses *losses) {
    Builder *b = p->b;
    LossSnap snap;
    loss_snap_take(losses, &snap);

    /* Source units (Python's operator precedence: A or (B and C)
       or (D and E)). */
    size_t *units = malloc((b->n_units ? b->n_units : 1) * sizeof *units);
    size_t n_units = 0;
    for (size_t i = 0; i < b->n_units; i++) {
        const Unit *u = &b->units[i];
        const char *chip = b->devices[u->device].chip;
        const char *section = unit_section(u);
        int in = strcmp(chip, "psg") == 0 || strcmp(chip, "dcsg") == 0 ||
                 ((strcmp(chip, "opna") == 0 || strcmp(chip, "opn") == 0) &&
                  strcmp(section, "ssg") == 0) ||
                 ((strcmp(chip, "huc6280") == 0 ||
                   strcmp(chip, "nesapu") == 0) &&
                  strcmp(section, "noise") == 0);
        if (in) units[n_units++] = i;
    }
    Lane *lanes = malloc((n_units ? n_units : 1) * sizeof *lanes);
    size_t n_lanes = 0;
    for (size_t i = 0; i < n_units; i++) {
        const Unit *u = &b->units[units[i]];
        if (lane_index(lanes, n_lanes, u->device, u->channel) < 0) {
            lanes[n_lanes].device = u->device;
            lanes[n_lanes].channel = u->channel;
            n_lanes++;
        }
    }
    psg_lane_builder = b;
    qsort(lanes, n_lanes, sizeof *lanes, cmp_psg_lane);
    Alloc lane_map = {0};
    size_t lane_cap = opna ? 6 : 3;
    for (size_t i = 0; i < n_lanes && i < lane_cap; i++)
        alloc_put(&lane_map, lanes[i].device, lanes[i].channel, (int)i);

    long mixer[2] = {63, 63};
    NDemand demands[2][8];
    size_t n_demands[2] = {0, 0};

    PsgAction *actions = NULL;
    size_t n_actions = 0, cap_actions = 0;
    for (size_t ui = 0; ui < n_units; ui++) {
        Unit *u = &b->units[units[ui]];
        if (alloc_get(&lane_map, u->device, u->channel) < 0) {
            loss_add(losses, "psg_channel_capacity_units_omitted");
            continue;
        }
        HucVolPt *hv = NULL;
        size_t nhv = 0;
        if (strcmp(b->devices[u->device].chip, "huc6280") == 0)
            nhv = huc_volume_parse(u, &hv);
        uint64_t *times = NULL;
        size_t n_times = collect_times(u, hv, nhv, NULL, 0, &times);
        for (size_t ti = 0; ti < n_times; ti++) {
            if (n_actions == cap_actions) {
                cap_actions = cap_actions ? cap_actions * 2 : 64;
                actions = realloc(actions, cap_actions * sizeof *actions);
            }
            actions[n_actions].unit = (int)units[ui];
            actions[n_actions].at = times[ti];
            actions[n_actions].rank = 0;
            n_actions++;
        }
        if (n_actions == cap_actions) {
            cap_actions = cap_actions ? cap_actions * 2 : 64;
            actions = realloc(actions, cap_actions * sizeof *actions);
        }
        actions[n_actions].unit = (int)units[ui];
        actions[n_actions].at = u->end;
        actions[n_actions].rank = u->end > u->start ? -1 : 1;
        n_actions++;
        free(times);
        free(hv);
    }
    action_sort_builder = b;
    qsort(actions, n_actions, sizeof *actions, cmp_action);

    for (size_t ai = 0; ai < n_actions; ai++) {
        Unit *u = &b->units[actions[ai].unit];
        int device = u->device;
        const char *chip = b->devices[device].chip;
        int idx = alloc_get(&lane_map, device, u->channel);
        int cmd = idx < 3 ? 0xa0 : 0x56;
        int ch = idx % 3;
        int ci = cmd == 0xa0 ? 0 : 1;
        int64_t at = (int64_t)actions[ai].at;
        long rank = actions[ai].rank;
        if (rank != 0) {
            nd_remove(demands[ci], &n_demands[ci], device, u->channel);
            mixer[ci] |= (1 << ch) | (8 << ch);
            rows_push3(rows, at, (double)rank, cmd, 7, (int)mixer[ci],
                       device);
            rows_push3(rows, at, (double)rank, cmd, 8 + ch, 0, device);
            continue;
        }
        int voice = voice_at(&u->voice, actions[ai].at);
        const JDValue *vp = voice >= 0 ? perf_voice_params(p, voice) : NULL;
        long mode;
        if (vp && jd_has(vp, "mode"))
            mode = jd_int(jd_get(vp, "mode"), 0);
        else
            mode = strcmp(unit_section(u), "noise") == 0 ? 2 : 1;
        int tone = vp && jd_has(vp, "tone_enabled")
                       ? jd_truthy(jd_get(vp, "tone_enabled"))
                       : (mode & 1) != 0;
        int noise = vp && jd_has(vp, "noise_enabled")
                        ? jd_truthy(jd_get(vp, "noise_enabled"))
                        : (mode & 2) != 0;
        double hz = 0;
        int has_hz = 0;
        {
            double pv;
            if (pitch_at(&u->pitch, actions[ai].at, &pv) && pv != 0) {
                hz = pv;
                has_hz = 1;
            } else if (vp) {
                const JDValue *nn = jd_get(vp, "native_noise_rate_hz");
                const JDValue *nr = jd_get(vp, "noise_rate_hz");
                if (nn && nn->type != JD_NULL && jd_double(nn, 0) != 0) {
                    hz = jd_double(nn, 0);
                    has_hz = 1;
                } else if (nr && nr->type != JD_NULL &&
                           jd_double(nr, 0) != 0) {
                    hz = jd_double(nr, 0);
                    has_hz = 1;
                }
            }
        }
        double effective_clock = cmd == 0xa0 ? AY_CLOCK : 2000000.0;
        if (tone && !has_hz) {
            tone = 0;
            loss_add(losses, "psg_unknown_pitch_interval_muted");
        }
        if (has_hz && tone) {
            long period = clampl(py_round(effective_clock / (16 * hz)),
                                 1, 4095);
            rows_push3(rows, at, (double)rank, cmd, ch * 2,
                       (int)(period & 255), device);
            rows_push3(rows, at, (double)rank, cmd, ch * 2 + 1,
                       (int)(period >> 8), device);
        }
        HucVolPt *hv = NULL;
        size_t nhv = 0;
        if (strcmp(chip, "huc6280") == 0) nhv = huc_volume_parse(u, &hv);
        VolVal vv = strcmp(chip, "huc6280") == 0
                        ? huc_volume_at(hv, nhv, actions[ai].at)
                        : icurve_volume_at(&u->volume, actions[ai].at);
        long volume = vv.found ? (long)vv.scalar : 0;
        if (strcmp(chip, "dcsg") == 0) {
            volume = dcsg_volume_for(volume, dcsg_gain);
            loss_add(losses, "dcsg_ay_level_and_noise_approximation");
        }
        if (strcmp(chip, "huc6280") == 0 || strcmp(chip, "nesapu") == 0) {
            double amp = amplitude_of(chip, &vv);
            volume = amp > 0
                         ? clampl(py_round(15 + 20 * log10(amp) / 3.19),
                                  0, 15)
                         : 0;
            if (vp && jd_truthy(jd_get(vp, "lfsr_mode")))
                loss_add(losses, "noise_lfsr_mode_substituted_by_ay");
        }
        free(hv);
        if (vp && jd_truthy(jd_get(vp, "hardware_envelope"))) volume = 16;
        mixer[ci] = (mixer[ci] & ~((1 << ch) | (8 << ch))) |
                    (tone ? 0 : (1 << ch)) | (noise ? 0 : (8 << ch));
        rows_push3(rows, at, (double)rank, cmd, 7, (int)mixer[ci], device);
        rows_push3(rows, at, (double)rank, cmd, 8 + ch, (int)(volume & 31),
                   device);
        if (noise && (strcmp(chip, "dcsg") == 0 ||
                      strcmp(chip, "huc6280") == 0 ||
                      strcmp(chip, "nesapu") == 0)) {
            long period;
            if (has_hz) {
                double exact = effective_clock / (16 * hz);
                period = clampl(py_round(exact), 1, 31);
                if (!(1 <= exact && exact <= 31))
                    loss_add(losses, "noise_rate_clamped_to_ay_range");
            } else {
                period = 16;
                loss_add(losses, "unknown_noise_rate_assumed_period16");
            }
            nd_set(demands[ci], &n_demands[ci], device, u->channel, period);
            if (nd_distinct(demands[ci], n_demands[ci]) > 1)
                loss_add(losses, "shared_noise_period_conflict");
            rows_push3(rows, at, (double)rank, cmd, 6,
                       (int)nd_chosen(b, demands[ci], n_demands[ci]),
                       device);
            loss_add(losses, "source_noise_spectrum_approximated_by_ay");
        }
    }
    free(actions);

    /* Shared AY generator controls. */
    for (size_t ci2 = 0; ci2 < b->n_controls; ci2++) {
        Control *c = &b->controls[ci2];
        Dest owned[16];
        size_t n_owned = owned_dests(lanes, n_lanes, &lane_map,
                                      c->device, owned);
        if (!n_owned) continue;
        if (strcmp(c->kind, "ssg_noise") != 0 &&
            strcmp(c->kind, "ssg_envelope_low") != 0 &&
            strcmp(c->kind, "ssg_envelope_high") != 0 &&
            strcmp(c->kind, "ssg_shape") != 0)
            continue;
        uint8_t raw[4];
        size_t raw_len = perf_encode_control(p, (int)ci2, raw);
        long value = raw_len ? raw[raw_len - 1] : c->value;
        if (strcmp(c->kind, "ssg_envelope_low") == 0 ||
            strcmp(c->kind, "ssg_envelope_high") == 0)
            continue;
        int cmd = owned[0].cmd;
        if (strcmp(c->kind, "ssg_noise") == 0) {
            double source_clock =
                strcmp(b->devices[c->device].chip, "psg") == 0
                    ? (double)b->devices[c->device].clock_hz
                    : (double)b->devices[c->device].clock_hz / 4;
            double target_clock = cmd == 0xa0 ? AY_CLOCK : 2000000.0;
            value = clampl(py_round((value & 31) * target_clock /
                                    source_clock),
                           1, 31);
        }
        long reg = dom_int(perf_control_params(p, (int)ci2), "register",
                           c->reg);
        rows_push3(rows, (int64_t)c->sample, (double)c->order, cmd,
                   (int)reg, (int)value, c->device);
    }
    /* Envelope period pairs, projected atomically. */
    for (size_t di = 0; di < b->n_devices; di++) {
        Dest owned[16];
        size_t n_owned = owned_dests(lanes, n_lanes, &lane_map,
                                      (int)di, owned);
        if (!n_owned) continue;
        long period = 0;
        double source_clock = strcmp(b->devices[di].chip, "psg") == 0
                                  ? (double)b->devices[di].clock_hz
                                  : (double)b->devices[di].clock_hz / 4;
        double target_clock = owned[0].cmd == 0xa0 ? AY_CLOCK : 2000000.0;
        for (size_t ci2 = 0; ci2 < b->n_controls; ci2++) {
            Control *c = &b->controls[ci2];
            if (c->device != (int)di) continue;
            int low = strcmp(c->kind, "ssg_envelope_low") == 0;
            int high = strcmp(c->kind, "ssg_envelope_high") == 0;
            if (!low && !high) continue;
            uint8_t raw[4];
            size_t raw_len = perf_encode_control(p, (int)ci2, raw);
            long value = raw_len ? raw[raw_len - 1] : c->value;
            period = low ? ((period & 0xff00) | value)
                         : ((period & 255) | (value << 8));
            long projected = clampl(py_round(period * target_clock /
                                             source_clock),
                                    1, 65535);
            rows_push3(rows, (int64_t)c->sample, (double)c->order,
                       owned[0].cmd, 11, (int)(projected & 255),
                       (int)di);
            rows_push3(rows, (int64_t)c->sample, (double)c->order,
                       owned[0].cmd, 12, (int)(projected >> 8), (int)di);
        }
    }

    /* Native OPLL lane (first OPLL device only). */
    int first_opll = -1;
    size_t n_opll = 0;
    for (size_t di = 0; di < b->n_devices; di++)
        if (strcmp(b->devices[di].chip, "opll") == 0) {
            if (first_opll < 0) first_opll = (int)di;
            n_opll++;
        }
    if (first_opll >= 0) {
        int device = first_opll;
        if (b->devices[device].clock_raw & 0x80000000u)
            loss_add(losses, "vrc7_patch_rom_approximated_by_opll");
        if (device != opll_fm_device) {
            for (size_t ui = 0; ui < b->n_units; ui++) {
                Unit *u = &b->units[ui];
                if (u->device != device) continue;
                if (!(0 <= u->channel && u->channel < 9)) continue;
                int ch = (int)u->channel;
                long last_pitch = 0;
                uint64_t *times = NULL;
                size_t n_times = collect_times(u, NULL, 0, NULL, 0,
                                               &times);
                for (size_t ti = 0; ti < n_times; ti++) {
                    int64_t at = (int64_t)times[ti];
                    double hz;
                    if (!pitch_at(&u->pitch, times[ti], &hz) || hz == 0) {
                        loss_add(losses, "opll_unknown_pitch");
                        continue;
                    }
                    long f_of_b[8];
                    int best_b = 0;
                    double best_diff = 0;
                    for (int bb = 0; bb < 8; bb++) {
                        long f = clampl(py_round(hz * 72 *
                                                 pow(2.0, 19 - bb) /
                                                 3579545.0),
                                        1, 511);
                        double actual = 3579545.0 / 72 * f *
                                        pow(2.0, bb) / 524288.0;
                        double diff = fabs(hz - actual);
                        f_of_b[bb] = f;
                        if (bb == 0 || diff < best_diff) {
                            best_b = bb;
                            best_diff = diff;
                        }
                    }
                    long f = f_of_b[best_b];
                    last_pitch = (best_b << 1) | (f >> 8);
                    int voice = voice_at(&u->voice, times[ti]);
                    const JDValue *vp = voice >= 0
                                            ? perf_voice_params(p, voice)
                                            : NULL;
                    long inst = 0;
                    if (vp) {
                        const JDValue *iv = jd_get(vp, "instrument");
                        if (iv && iv->type != JD_NULL)
                            inst = jd_int(iv, 0);
                    }
                    if (inst == 0 && vp) {
                        const JDValue *patch = jd_get(vp, "custom_patch");
                        if (patch && patch->type == JD_ARRAY)
                            for (size_t ri = 0; ri < patch->count; ri++) {
                                const JDValue *item = patch->items[ri];
                                if (item && item->type != JD_NULL)
                                    rows_push3(rows, at, 0, 0x51, (int)ri,
                                               (int)jd_int(item, 0),
                                               device);
                            }
                    }
                    long level = 15;
                    {
                        long lv;
                        if (volume_at(&u->volume, times[ti], &lv))
                            level = lv;
                    }
                    rows_push3(rows, at, 0, 0x51, 0x30 + ch,
                               (int)((inst << 4) | clampl(level, 0, 15)),
                               device);
                    rows_push3(rows, at, 0, 0x51, 0x10 + ch,
                               (int)(f & 255), device);
                    long sustain = 0;
                    for (size_t ci2 = b->n_controls; ci2-- > 0;) {
                        Control *c = &b->controls[ci2];
                        if (c->device != device || c->channel != ch ||
                            strcmp(c->kind, "opll_pitch_high") != 0 ||
                            c->sample > times[ti])
                            continue;
                        sustain = dom_int(perf_control_params(p, (int)ci2),
                                          "sustain", 0);
                        break;
                    }
                    rows_push3(rows, at, 0, 0x51, 0x20 + ch,
                               (int)(16 | (sustain ? 32 : 0) |
                                     (best_b << 1) | (f >> 8)),
                               device);
                }
                free(times);
                rows_push3(rows, (int64_t)u->end,
                           u->end > u->start ? -1 : 1, 0x51, 0x20 + ch,
                           (int)last_pitch, device);
            }
            for (size_t ci2 = 0; ci2 < b->n_controls; ci2++) {
                Control *c = &b->controls[ci2];
                if (c->device != device) continue;
                const char *section = c->section ? c->section : "";
                if (strcmp(section, "shared") != 0) continue;
                if (strcmp(c->kind, "opll_patch") == 0) continue;
                uint8_t raw[4];
                size_t raw_len = perf_encode_control(p, (int)ci2, raw);
                if (!raw_len) continue;
                rows_push(rows, (int64_t)c->sample, (double)c->order, raw,
                          raw_len, c->device);
            }
        }
    }
    if (n_opll > 1)
        loss_addn(losses, "second_opll_device_omitted", (long)n_opll - 1);

    free(units);
    free(lanes);
    alloc_free(&lane_map);
    if (!force && loss_error(p, losses, &snap, "Auxiliary target loss: ")) {
        loss_snap_free(&snap);
        return 1;
    }
    loss_snap_free(&snap);
    return 0;
}
