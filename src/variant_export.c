/*
 * variant_export.c - The export driver of the variants stage
 * (milestone 8): ports of py/musical_variants.py's project_variant
 * orchestration and export_variants sweep, plus the Perf build
 * (native representation, song loop observation and GD3 retention
 * of py/native_source_music.py's build_native_performance).
 *
 * A projection ValueError makes the profile unavailable (no file),
 * exactly like the Python driver's per-profile records.  The C
 * driver publishes only the variant VGMs themselves: the writes
 * CSVs and projection JSON records are diagnostics the export_mgs
 * default run does not need here (see variants.h).
 */
#define _GNU_SOURCE 1
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <errno.h>

#include "variant_internal.h"
#include "native.h"

static void *xmalloc(size_t n) {
    void *p = malloc(n ? n : 1);
    if (!p) { fprintf(stderr, "out of memory\n"); exit(1); }
    return p;
}

static void *xrealloc(void *ptr, size_t n) {
    void *p = realloc(ptr, n ? n : 1);
    if (!p) { fprintf(stderr, "out of memory\n"); exit(1); }
    return p;
}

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
    if (n) memcpy(b->buf + b->len, data, n);
    b->len += n;
}

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint16_t rd16(const uint8_t *p) {
    return (uint16_t)(p[0] | (p[1] << 8));
}

/* py/native_imports/vgm_loop.py's read_loop_metadata: the loop
   start sample when the declared loop validates, else -1. */
static int64_t read_loop_sample(const uint8_t *raw, size_t size) {
    if (size < 0x40) return -1;
    uint32_t version = rd32(raw + 8);
    uint32_t offset = version >= 0x150 ? rd32(raw + 0x34) : 0;
    int64_t start = offset ? 0x34 + (int64_t)offset : 0x40;
    uint32_t relative = rd32(raw + 0x1c);
    if (!relative) return -1;
    int64_t address = 0x1c + (int64_t)relative;
    uint32_t eof = rd32(raw + 4);
    int64_t end = eof ? (int64_t)(size < (size_t)eof + 4 ? size : (size_t)eof + 4)
                      : (int64_t)size;
    if (!(start <= address && address < end)) return -1;
    int64_t pos = start, samples = 0, loop_samples = -1;
    long waits[256];
    for (int i = 0; i < 256; i++) waits[i] = 0;
    waits[0x62] = 735;
    waits[0x63] = 882;
    while (pos < end) {
        if (pos == address) loop_samples = samples;
        int cmd = raw[pos];
        int64_t csize = 1, wait = 0;
        if (cmd == 0x66)
            return loop_samples;
        if (cmd == 0x61) {
            csize = 3;
            if (pos + csize <= end) wait = rd16(raw + pos + 1);
        } else if (cmd == 0x62 || cmd == 0x63) {
            wait = waits[cmd];
        } else if (0x70 <= cmd && cmd <= 0x7f) {
            wait = (cmd & 15) + 1;
        } else if (0x80 <= cmd && cmd <= 0x8f) {
            wait = cmd & 15;
        } else if (cmd == 0x67) {
            csize = 7;
            if (pos + csize <= end && raw[pos + 1] == 0x66)
                csize += rd32(raw + pos + 3) & 0x7fffffff;
            else
                return -1;
        } else if (cmd == 0x68) {
            csize = 12;
        } else if (cmd == 0x64) {
            csize = 4;
            if (pos + csize <= end &&
                (raw[pos + 1] == 0x62 || raw[pos + 1] == 0x63))
                waits[raw[pos + 1]] = rd16(raw + pos + 2);
        } else if (cmd == 0x4f || cmd == 0x50 ||
                   (0x30 <= cmd && cmd <= 0x3f)) {
            csize = 2;
        } else if ((0x51 <= cmd && cmd <= 0x5f) ||
                   (0xa0 <= cmd && cmd <= 0xbf)) {
            csize = 3;
        } else if (0xc0 <= cmd && cmd <= 0xdf) {
            csize = 4;
        } else if (cmd == 0xe0 || cmd == 0xe1) {
            csize = 5;
        } else if (0x90 <= cmd && cmd <= 0x95) {
            static const int sizes[6] = {5, 5, 6, 11, 2, 5};
            csize = sizes[cmd - 0x90];
        } else {
            return -1;
        }
        if (pos + csize > end) return -1;
        if (pos < address && address < pos + csize) return -1;
        samples += wait;
        pos += csize;
    }
    return loop_samples;
}

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */
/* ------------------------------------------------------------------ */

static const char *device_chip(Perf *p, int device) {
    if (device < 0 || (size_t)device >= p->b->n_devices) return "";
    return p->b->devices[device].chip;
}

static int chip_in(const char *chip, const char *const *set, size_t n) {
    for (size_t i = 0; i < n; i++)
        if (strcmp(chip, set[i]) == 0) return 1;
    return 0;
}

/* Chips of devices that actually sound (units, percussion,
   PCM packets), as musical_variants' gates count them. */
static int sounding_bad(Perf *p, const char *const *allowed, size_t n) {
    Builder *b = p->b;
    for (size_t i = 0; i < b->n_units; i++)
        if (!chip_in(device_chip(p, b->units[i].device), allowed, n))
            return 1;
    for (size_t i = 0; i < b->n_percs; i++)
        if (!chip_in(device_chip(p, b->percs[i].device), allowed, n))
            return 1;
    for (size_t i = 0; i < b->n_packets; i++)
        if (!chip_in(b->packets[i].chip, allowed, n)) return 1;
    return 0;
}

static int chip_sounding(Perf *p, const char *chip) {
    Builder *b = p->b;
    for (size_t i = 0; i < b->n_units; i++)
        if (strcmp(device_chip(p, b->units[i].device), chip) == 0) return 1;
    for (size_t i = 0; i < b->n_percs; i++)
        if (strcmp(device_chip(p, b->percs[i].device), chip) == 0) return 1;
    for (size_t i = 0; i < b->n_packets; i++)
        if (strcmp(b->packets[i].chip, chip) == 0) return 1;
    return 0;
}

static int budget_gate(const Losses *l) {
    for (size_t i = 0; i < l->n; i++) {
        if (l->counts[i] <= 0) continue;
        if (strstr(l->names[i], "budget") &&
            (strstr(l->names[i], "omitted") || strstr(l->names[i], "dropped")))
            return 1;
    }
    return 0;
}

static int *union_values(int *dst, size_t *n_dst, const int *src, size_t n) {
    for (size_t i = 0; i < n; i++) {
        int found = 0;
        for (size_t k = 0; k < *n_dst; k++)
            if (dst[k] == src[i]) found = 1;
        if (!found) {
            dst = xrealloc(dst, (*n_dst + 1) * sizeof *dst);
            dst[(*n_dst)++] = src[i];
        }
    }
    return dst;
}

/* ------------------------------------------------------------------ */
/* _split_pcm_assets                                                   */
/* ------------------------------------------------------------------ */

typedef struct {
    PcmAsset *assets; /* shallow copies */
    size_t n;
} LaneSet;

static int asset_start_cmp(const void *a, const void *b, void *ctx) {
    const PcmAsset *x = *(const PcmAsset *const *)a;
    const PcmAsset *y = *(const PcmAsset *const *)b;
    (void)ctx;
    if (x->start != y->start) return x->start < y->start ? -1 : 1;
    return strcmp(x->asset_id, y->asset_id);
}

static void split_pcm_assets(Perf *p, PcmAsset *assets, size_t n,
                             int lane_count, LaneSet *lanes) {
    for (int i = 0; i < lane_count; i++) {
        lanes[i].assets = NULL;
        lanes[i].n = 0;
    }
    if (!n) return;
    const PcmAsset **sorted = xmalloc(n * sizeof *sorted);
    for (size_t i = 0; i < n; i++) sorted[i] = &assets[i];
    qsort_r(sorted, n, sizeof *sorted, asset_start_cmp, NULL);
    int single_stream = 1, all_msm = 1;
    for (size_t i = 0; i < n; i++) {
        const char *chip = device_chip(p, sorted[i]->device);
        JDValue *dom = sorted[i]->params_json
                           ? jd_parse(sorted[i]->params_json) : NULL;
        int has_dac = dom && jd_has(dom, "dac_timeline");
        if (strcmp(chip, "msm6258") != 0) all_msm = 0;
        if (!(strcmp(chip, "msm6258") == 0 ||
              (strcmp(chip, "opn2") == 0 && has_dac)))
            single_stream = 0;
        jd_free(dom);
    }
    if (single_stream || all_msm) {
        lanes[0].assets = xmalloc(n * sizeof *lanes[0].assets);
        for (size_t i = 0; i < n; i++)
            lanes[0].assets[lanes[0].n++] = *sorted[i];
        free(sorted);
        return;
    }
    uint64_t *free_at = xmalloc((size_t)lane_count * sizeof *free_at);
    size_t *caps = xmalloc((size_t)lane_count * sizeof *caps);
    for (int i = 0; i < lane_count; i++) { free_at[i] = 0; caps[i] = 0; }
    for (size_t i = 0; i < n; i++) {
        int lane = -1;
        for (int l = 0; l < lane_count; l++)
            if (sorted[i]->start >= free_at[l]) { lane = l; break; }
        if (lane < 0) lane = 0;
        if (lanes[lane].n == caps[lane]) {
            caps[lane] = caps[lane] ? caps[lane] * 2 : 8;
            lanes[lane].assets = xrealloc(lanes[lane].assets,
                                          caps[lane] * sizeof *lanes[lane].assets);
        }
        lanes[lane].assets[lanes[lane].n++] = *sorted[i];
        if (sorted[i]->end > free_at[lane]) free_at[lane] = sorted[i]->end;
    }
    free(caps);
    free(free_at);
    free(sorted);
}

static void lanes_free(LaneSet *lanes, int count) {
    for (int i = 0; i < count; i++) free(lanes[i].assets);
}

/* ------------------------------------------------------------------ */
/* Layer projections                                                   */
/* ------------------------------------------------------------------ */

/* musical_variants._project_fm_layer.  On success *reserved_out
   holds the union of the layer's allocation values. */
static int project_fm_layer(Perf *p, const char *chip, double clock_hz,
                            int force, int include_psg, VRows *rows,
                            Losses *losses, int **reserved_out,
                            size_t *n_reserved_out) {
    Alloc a_fm = {0}, a_opll = {0}, a_wave = {0};
    int rc = 1;
    if (project_fm(p, chip, clock_hz, force, rows, losses, &a_fm)) goto done;
    {
        size_t n_res = 0;
        int *res = alloc_values(&a_fm, &n_res);
        int frc = project_opll_fm(p, chip, clock_hz, res, n_res, force, 0,
                                  strcmp(chip, "opna") == 0
                                      ? p->offsets.opna_melody
                                      : p->offsets.opm_melody,
                                  rows, losses, &a_opll);
        free(res);
        if (frc) goto done;
    }
    {
        size_t n1 = 0, n2 = 0, n_res = 0;
        int *v1 = alloc_values(&a_fm, &n1);
        int *v2 = alloc_values(&a_opll, &n2);
        int *res = NULL;
        res = union_values(res, &n_res, v1, n1);
        res = union_values(res, &n_res, v2, n2);
        free(v1);
        free(v2);
        int wrc = project_waves(p, chip, clock_hz, res, n_res, 1, include_psg,
                                NULL, 0, 1, rows, losses, &a_wave);
        free(res);
        if (wrc) goto done;
    }
    if (loss_get(losses, "wave_channel_capacity_units_omitted") && !force)
        goto done;
    {
        size_t n1 = 0, n2 = 0, n3 = 0, n_all = 0;
        int *v1 = alloc_values(&a_fm, &n1);
        int *v2 = alloc_values(&a_opll, &n2);
        int *v3 = alloc_values(&a_wave, &n3);
        int *all = NULL;
        all = union_values(all, &n_all, v1, n1);
        all = union_values(all, &n_all, v2, n2);
        all = union_values(all, &n_all, v3, n3);
        free(v1);
        free(v2);
        free(v3);
        *reserved_out = all;
        *n_reserved_out = n_all;
    }
    rc = 0;
done:
    alloc_free(&a_fm);
    alloc_free(&a_opll);
    alloc_free(&a_wave);
    return rc;
}

/* musical_variants._project_4op_opl3: the OPM/OPNA four-op
   projection, when the chip is free.  It claims groups and
   leftover channels alike, so it does not share the YMF262 with
   OPLL, native or waveform lanes; a mixture keeps the opl3
   profile (and the layer) unavailable, exactly where it landed
   before this projection existed. */
static int project_4op_opl3_wrapped(Perf *p, VRows *rows, Losses *losses,
                                     int *has_plan) {
    static const char *const competing[] = {"opll", "y8950", "ymf262",
                                            "scc", "nesapu", "huc6280"};
    *has_plan = 0;
    if (!chip_sounding(p, "opm") && !chip_sounding(p, "opna")) return 0;
    for (size_t i = 0; i < 6; i++)
        if (chip_sounding(p, competing[i])) {
            snprintf(p->err, sizeof p->err,
                     "opl3 four-op FM does not share the YMF262 with %s",
                     competing[i]);
            return 1;
        }
    return project_4op_opl3(p, rows, losses, has_plan);
}

static int project_opl3_layer(Perf *p, int force, int include_psg,
                              VRows *rows, Losses *losses) {
    static const char *const allowed[] = {"opll", "y8950", "ymf262", "psg",
                                          "dcsg", "nesapu", "huc6280",
                                          "segapcm", "scc", "opm", "opna"};
    if (sounding_bad(p, allowed, 11)) return 1;
    Alloc a_fm = {0};
    int rc = 1;
    if (project_opl3_fm(p, force, rows, losses, &a_fm)) goto done;
    {
        /* OPM and OPNA songs get this layer too: their layered
           stack was OPM+OPNA only, because no four-op projection
           existed.  SSG, rhythm and ADPCM need nothing here,
           since the stack's other layers already carry them. */
        int four_plan = 0;
        if (project_4op_opl3_wrapped(p, rows, losses, &four_plan))
            goto done;
    }
    {
        size_t n_used = 0;
        int *used = alloc_values(&a_fm, &n_used);
        const char *chips[4];
        size_t n_chips = 0;
        /* sorted chip set: huc6280, nesapu, scc (+ psg) */
        if (chip_sounding(p, "huc6280")) chips[n_chips++] = "huc6280";
        if (chip_sounding(p, "nesapu")) chips[n_chips++] = "nesapu";
        if (chip_sounding(p, "scc")) chips[n_chips++] = "scc";
        if (include_psg && chip_sounding(p, "psg")) {
            /* keep the set sorted: psg sorts before scc */
            size_t pos = n_chips;
            while (pos > 0 && strcmp(chips[pos - 1], "psg") > 0) {
                chips[pos] = chips[pos - 1];
                pos--;
            }
            chips[pos] = "psg";
            n_chips++;
        }
        if (n_chips) {
            Alloc a_wave = {0};
            /* The exemption follows the chip, not the profile
               name (owner, 2026-12-16): the YMF262 layer renders
               wave voices without score boundaries, as in the opl3
               base profile; the other layers keep them. */
            int wrc = project_waves(p, "opl3", 14318180.0, used, n_used, 1, 0,
                                    chips, n_chips, 0, rows, losses, &a_wave);
            if (!wrc) {
                size_t nw = 0;
                int *wv = alloc_values(&a_wave, &nw);
                for (size_t i = 0; i < nw; i++) {
                    used = union_values(used, &n_used, wv + i, 1);
                    int plus = wv[i] + 3;
                    used = union_values(used, &n_used, &plus, 1);
                }
                free(wv);
            }
            alloc_free(&a_wave);
            if (wrc) { free(used); goto done; }
            if (loss_get(losses, "wave_channel_capacity_units_omitted") &&
                !force) {
                free(used);
                goto done;
            }
        }
        free(used);
    }
    /* An empty layer still carries the OPL3 init here; the
       project_variant wrapper drops an init no music follows. */
    opl3_merge_pair_enable(rows);
    rc = 0;
done:
    alloc_free(&a_fm);
    return rc;
}

static int project_y8950_layer(Perf *p, int force, int include_psg,
                               VRows *rows, Losses *losses) {
    static const char *const allowed[] = {"y8950", "opll", "psg", "dcsg",
                                          "msm6258", "nesapu", "huc6280",
                                          "segapcm"};
    if (sounding_bad(p, allowed, 8)) return 1;
    Alloc a_fm = {0};
    int rc = 1;
    if (project_opl_fm(p, force, rows, losses, &a_fm)) goto done;
    {
        const char *chips[3];
        size_t n_chips = 0;
        if (chip_sounding(p, "huc6280")) chips[n_chips++] = "huc6280";
        if (chip_sounding(p, "nesapu")) chips[n_chips++] = "nesapu";
        if (include_psg && chip_sounding(p, "psg")) chips[n_chips++] = "psg";
        if (n_chips) {
            size_t n_res = 0;
            int *res = alloc_values(&a_fm, &n_res);
            Alloc a_wave = {0};
            /* The exemption follows the chip (owner, 2026-12-16):
               the Y8950 layer renders wave voices without score
               boundaries, as in the msxaudio base profile. */
            int wrc = project_waves(p, "y8950", 3579545.0, res, n_res, 1, 0,
                                    chips, n_chips, 0, rows, losses, &a_wave);
            free(res);
            alloc_free(&a_wave);
            if (wrc) goto done;
            if (loss_get(losses, "wave_channel_capacity_units_omitted") &&
                !force)
                goto done;
        }
    }
    rc = 0;
done:
    alloc_free(&a_fm);
    return rc;
}

/* ------------------------------------------------------------------ */
/* msxaudio / opl3 base profiles                                       */
/* ------------------------------------------------------------------ */

static int first_device_with_chip(Perf *p, const char *chip) {
    for (size_t i = 0; i < p->b->n_devices; i++)
        if (strcmp(p->b->devices[i].chip, chip) == 0) return (int)i;
    return -1;
}

static int project_msxaudio(Perf *p, int force, int dual_pcm, VRows *rows,
                            uint8_t **prefix, size_t *prefix_len,
                            Losses *losses) {
    static const char *const allowed[] = {"y8950", "opll", "psg", "dcsg",
                                          "msm6258", "nesapu", "huc6280",
                                          "segapcm"};
    *prefix = NULL;
    *prefix_len = 0;
    if (sounding_bad(p, allowed, 8)) return 1;
    Alloc a_fm = {0};
    int rc = 1;
    uint8_t *pcm_prefix = NULL;
    size_t pcm_prefix_len = 0;
    if (project_opl_fm(p, force, rows, losses, &a_fm)) goto done;
    {
        const char *chips[2];
        size_t n_chips = 0;
        if (chip_sounding(p, "huc6280")) chips[n_chips++] = "huc6280";
        if (chip_sounding(p, "nesapu")) chips[n_chips++] = "nesapu";
        if (n_chips) {
            size_t n_res = 0;
            int *res = alloc_values(&a_fm, &n_res);
            Alloc a_wave = {0};
            /* The Y8950 renders wave voices without score
               boundaries (owner, 2026-12-16): with them, the
               phrase tails drag on the chip. */
            int wrc = project_waves(p, "y8950", 3579545.0, res, n_res, 1, 0,
                                    chips, n_chips, 0, rows, losses, &a_wave);
            free(res);
            alloc_free(&a_wave);
            if (wrc) goto done;
            if (loss_get(losses, "wave_channel_capacity_units_omitted") &&
                !force)
                goto done;
        }
    }
    {
        int opll_device = first_device_with_chip(p, "opll");
        if (project_psg_opll(p, 0.25, 0, 1, opll_device, rows, losses))
            goto done;
    }
    if (p->b->n_assets) {
        if (dual_pcm) {
            LaneSet lanes[2];
            split_pcm_assets(p, p->b->assets, p->b->n_assets, 2, lanes);
            BBuf combined = {0};
            int failed = 0;
            for (int instance = 0; instance < 2 && !failed; instance++) {
                if (!lanes[instance].n) continue;
                uint8_t *lp = NULL;
                size_t lp_len = 0;
                Losses lane_losses = {0};
                if (project_pcm_generic(p, lanes[instance].assets,
                                        lanes[instance].n, "y8950", force,
                                        instance, rows, &lp, &lp_len,
                                        &lane_losses)) {
                    losses_merge(losses, &lane_losses);
                    losses_free(&lane_losses);
                    failed = 1;
                    break;
                }
                if (budget_gate(&lane_losses) && !force) {
                    losses_merge(losses, &lane_losses);
                    losses_free(&lane_losses);
                    free(lp);
                    failed = 1;
                    break;
                }
                losses_merge(losses, &lane_losses);
                losses_free(&lane_losses);
                if (lp) {
                    bb_add(&combined, lp, lp_len);
                    free(lp);
                }
            }
            lanes_free(lanes, 2);
            if (failed) { free(combined.buf); goto done; }
            pcm_prefix = combined.buf;
            pcm_prefix_len = combined.len;
        } else {
            Losses pcm_losses = {0};
            if (project_pcm_generic(p, p->b->assets, p->b->n_assets,
                                    "y8950", force, 0, rows, &pcm_prefix,
                                    &pcm_prefix_len, &pcm_losses)) {
                losses_merge(losses, &pcm_losses);
                losses_free(&pcm_losses);
                goto done;
            }
            if (budget_gate(&pcm_losses) && !force) {
                losses_merge(losses, &pcm_losses);
                losses_free(&pcm_losses);
                goto done;
            }
            losses_merge(losses, &pcm_losses);
            losses_free(&pcm_losses);
        }
    }
    if (!rows->n && !pcm_prefix_len) goto done;
    *prefix = pcm_prefix;
    *prefix_len = pcm_prefix_len;
    pcm_prefix = NULL;
    rc = 0;
done:
    free(pcm_prefix);
    alloc_free(&a_fm);
    return rc;
}

static int project_opl3_profile(Perf *p, int force, const char *pcm_aux,
                                VRows *rows, uint8_t **prefix,
                                size_t *prefix_len, Losses *losses) {
    static const char *const allowed[] = {"opll", "y8950", "ymf262", "psg",
                                          "dcsg", "nesapu", "huc6280",
                                          "segapcm", "scc", "opm", "opna"};
    *prefix = NULL;
    *prefix_len = 0;
    if (sounding_bad(p, allowed, 11)) return 1;
    Alloc a_fm = {0};
    int rc = 1;
    uint8_t *pcm_prefix = NULL;
    size_t pcm_prefix_len = 0;
    if (project_opl3_fm(p, force, rows, losses, &a_fm)) goto done;
    {
        int four_plan = 0;
        if (project_4op_opl3_wrapped(p, rows, losses, &four_plan))
            goto done;
        if (four_plan) {
            /* The plain profile is the layer heard alone, and the
               layer is FM only: an OPNA's own rhythm and ADPCM
               stay with the cartridges that have them, so they are
               counted here rather than dropped quietly. */
            long rhythm = 0;
            for (size_t i = 0; i < p->b->n_percs; i++) {
                const char *chip = device_chip(p, p->b->percs[i].device);
                if (strcmp(chip, "opm") == 0 || strcmp(chip, "opna") == 0)
                    rhythm++;
            }
            if (rhythm)
                loss_addn(losses, "opl3_native_rhythm_not_projected",
                          rhythm);
            long packets = 0;
            for (size_t i = 0; i < p->b->n_packets; i++)
                if (strcmp(p->b->packets[i].chip, "opna") == 0) packets++;
            if (packets)
                loss_addn(losses,
                          "opl3_native_opna_adpcm_not_projected", packets);
        }
    }
    {
        size_t n_used = 0;
        int *used = alloc_values(&a_fm, &n_used);
        const char *chips[3];
        size_t n_chips = 0;
        if (chip_sounding(p, "huc6280")) chips[n_chips++] = "huc6280";
        if (chip_sounding(p, "nesapu")) chips[n_chips++] = "nesapu";
        if (chip_sounding(p, "scc")) chips[n_chips++] = "scc";
        if (n_chips) {
            Alloc a_wave = {0};
            /* The opl3 profile renders wave voices without score
               boundaries (owner, 2026-12-16): on APU sources a
               boundary can shred a gate into sub-frame slivers
               that the YMF262 EG makes audible as crackle. */
            int wrc = project_waves(p, "opl3", 14318180.0, used, n_used, 1, 0,
                                    chips, n_chips, 0, rows, losses, &a_wave);
            if (!wrc) {
                size_t nw = 0;
                int *wv = alloc_values(&a_wave, &nw);
                for (size_t i = 0; i < nw; i++) {
                    used = union_values(used, &n_used, wv + i, 1);
                    int plus = wv[i] + 3;
                    used = union_values(used, &n_used, &plus, 1);
                }
                free(wv);
            }
            alloc_free(&a_wave);
            if (wrc) { free(used); goto done; }
            if (loss_get(losses, "wave_channel_capacity_units_omitted") &&
                !force) {
                free(used);
                goto done;
            }
        }
        free(used);
    }
    {
        int opll_device = first_device_with_chip(p, "opll");
        if (project_psg_opll(p, 0.25, 0, 1, opll_device, rows, losses))
            goto done;
    }
    if (p->b->n_assets) {
        if (pcm_aux) {
            Losses pcm_losses = {0};
            if (project_pcm_generic(p, p->b->assets, p->b->n_assets,
                                    pcm_aux, force, 0, rows, &pcm_prefix,
                                    &pcm_prefix_len, &pcm_losses)) {
                losses_merge(losses, &pcm_losses);
                losses_free(&pcm_losses);
                goto done;
            }
            if (budget_gate(&pcm_losses) && !force) {
                losses_merge(losses, &pcm_losses);
                losses_free(&pcm_losses);
                goto done;
            }
            losses_merge(losses, &pcm_losses);
            losses_free(&pcm_losses);
        } else {
            if (!force) goto done;
            loss_addn(losses, "pcm_content_omitted_no_opl3_destination",
                      (long)p->b->n_assets);
        }
    }
    if (!rows->n) goto done;
    opl3_merge_pair_enable(rows);
    *prefix = pcm_prefix;
    *prefix_len = pcm_prefix_len;
    pcm_prefix = NULL;
    rc = 0;
done:
    free(pcm_prefix);
    alloc_free(&a_fm);
    return rc;
}

/* ------------------------------------------------------------------ */
/* project_variant (main route)                                        */
/* ------------------------------------------------------------------ */

static int hexval(int c) {
    if ('0' <= c && c <= '9') return c - '0';
    if ('a' <= c && c <= 'f') return c - 'a' + 10;
    if ('A' <= c && c <= 'F') return c - 'A' + 10;
    return -1;
}

static uint8_t *hex_decode(const char *text, size_t *len_out) {
    size_t n = strlen(text);
    if (n % 2) return NULL;
    uint8_t *out = xmalloc(n / 2 + 1);
    for (size_t i = 0; i < n; i += 2) {
        int hi = hexval((uint8_t)text[i]);
        int lo = hexval((uint8_t)text[i + 1]);
        if (hi < 0 || lo < 0) { free(out); return NULL; }
        out[i / 2] = (uint8_t)((hi << 4) | lo);
    }
    *len_out = n / 2;
    return out;
}

static int str_in(const char *s, const char *const *set, size_t n) {
    for (size_t i = 0; i < n; i++)
        if (strcmp(s, set[i]) == 0) return 1;
    return 0;
}

static int project_variant_inner(Perf *p, const char *profile_name, int force,
                           VRows *rows, uint8_t **prefix,
                           size_t *prefix_len, Losses *losses) {
    *prefix = NULL;
    *prefix_len = 0;
    int real_scc = strcmp(profile_name, "scc_layered") == 0;
    int real_psg = strcmp(profile_name, "psg_layered") == 0;
    char profile[64];
    snprintf(profile, sizeof profile, "%s",
             real_scc || real_psg ? "layered" : profile_name);
    const char *pcm_aux_opl3 = NULL;
    if (strcmp(profile, "opl3_makoto") == 0) {
        pcm_aux_opl3 = "opna";
        snprintf(profile, sizeof profile, "opl3");
    } else if (strcmp(profile, "opl3_msxaudio") == 0) {
        pcm_aux_opl3 = "y8950";
        snprintf(profile, sizeof profile, "opl3");
    }
    int opl3_rhythm_unit = strcmp(profile, "sfg01_opl3") == 0;
    if (strcmp(profile, "msxaudio") == 0)
        return project_msxaudio(p, force, 0, rows, prefix, prefix_len,
                                losses);
    if (strcmp(profile, "msxaudio_msxaudio") == 0)
        return project_msxaudio(p, force, 1, rows, prefix, prefix_len,
                                losses);
    if (strcmp(profile, "opl3") == 0)
        return project_opl3_profile(p, force, pcm_aux_opl3, rows, prefix,
                                    prefix_len, losses);
    /* main route */
    static const char *const opna_profiles[] = {
        "makoto", "makoto_msxaudio", "makoto_msxaudio_msxaudio", "misato",
        "misato_msxaudio"};
    int is_opna = str_in(profile, opna_profiles, 5);
    const char *chip = is_opna ? "opna" : "opm";
    double clock_hz = is_opna ? 8000000.0 : 3579545.0;
    const char *auxiliary = NULL;
    static const char *const aux_opna[] = {
        "makoto", "makoto_msxaudio", "makoto_msxaudio_msxaudio",
        "sfg01_makoto", "layered"};
    static const char *const aux_misato[] = {
        "misato", "sfg01_misato", "misato_msxaudio"};
    if (str_in(profile, aux_opna, 5)) auxiliary = "opna";
    else if (str_in(profile, aux_misato, 3)) auxiliary = "misato";
    else if (strcmp(profile, "sfg01_msxaudio") == 0) auxiliary = "y8950";
    const char *pcm_auxiliary =
        strcmp(profile, "misato_msxaudio") == 0 ? "y8950" : auxiliary;
    int pcm_lanes = 0; /* 0 = none, else lane count */
    const char *lane_targets[3] = {NULL, NULL, NULL};
    int lane_instances[3] = {0, 0, 0};
    if (strcmp(profile, "makoto_msxaudio") == 0) {
        pcm_lanes = 2;
        lane_targets[0] = "opna";
        lane_targets[1] = "y8950";
    } else if (strcmp(profile, "makoto_msxaudio_msxaudio") == 0) {
        pcm_lanes = 3;
        lane_targets[0] = "opna";
        lane_targets[1] = "y8950";
        lane_targets[2] = "y8950";
        lane_instances[2] = 1;
    }
    int fm_rhythm_table = strcmp(profile, "sfg01") == 0;
    int rc = 1;
    BBuf prefix_buf = {0};
    int *reserved_all = NULL;
    size_t n_reserved_all = 0;
    PcmAsset *derived = NULL;
    size_t n_derived = 0;
    PcmAsset *pcm_assets = p->b->assets;
    size_t n_pcm_assets = p->b->n_assets;
    int rhythm_pcm = 0;
    /* supported gate over all devices */
    {
        static const char *const supported[] = {
            "opm", "opna", "opn2", "opn", "psg", "opll", "scc", "dcsg",
            "huc6280", "nesapu", "msm6258", "segapcm"};
        for (size_t i = 0; i < p->b->n_devices; i++)
            if (!chip_in(p->b->devices[i].chip, supported, 12)) goto done;
    }
    /* The C Builder carries no decisions list: the MSM6258
       source-issue gate (a no-force ValueError in Python) cannot
       trigger here; with --force it only ever added losses. */
    if (real_psg) {
        int has_psg_unit = 0;
        for (size_t i = 0; i < p->b->n_units; i++) {
            const Unit *u = &p->b->units[i];
            if (strcmp(device_chip(p, u->device), "psg") == 0 &&
                strcmp(unit_section(u), "noise") != 0 &&
                strcmp(unit_role(u), "unpitched") != 0)
                has_psg_unit = 1;
        }
        if (!has_psg_unit) goto done;
        /* sounding set must be exactly {psg} */
        static const char *const only_psg[] = {"psg"};
        if (sounding_bad(p, only_psg, 1)) goto done;
    }
    if (real_scc) {
        if (project_scc(p, rows, losses)) goto done;
    }
    /* FM layers */
    {
        const char *targets_chip[2];
        double targets_clock[2];
        size_t n_targets = 1;
        targets_chip[0] = chip;
        targets_clock[0] = clock_hz;
        if (strcmp(profile, "layered") == 0) {
            targets_chip[1] = "opna";
            targets_clock[1] = 8000000.0;
            n_targets = 2;
        }
        for (size_t t = 0; t < n_targets; t++) {
            int *res = NULL;
            size_t n_res = 0;
            if (project_fm_layer(p, targets_chip[t], targets_clock[t], force,
                                 real_psg, rows, losses, &res, &n_res))
                goto done;
            reserved_all = union_values(reserved_all, &n_reserved_all, res,
                                        n_res);
            free(res);
        }
    }
    if (strcmp(profile, "layered") == 0) {
        VRows layer_rows = {0};
        Losses layer_losses = {0};
        if (!project_opl3_layer(p, force, real_psg, &layer_rows,
                                &layer_losses)) {
            rows_extend(rows, &layer_rows);
            losses_merge(losses, &layer_losses);
        }
        rows_free(&layer_rows);
        losses_free(&layer_losses);
        VRows layer2_rows = {0};
        Losses layer2_losses = {0};
        if (!project_y8950_layer(p, force, real_psg, &layer2_rows,
                                 &layer2_losses)) {
            rows_extend(rows, &layer2_rows);
            losses_merge(losses, &layer2_losses);
        }
        rows_free(&layer2_rows);
        losses_free(&layer2_losses);
    }
    /* auxiliary PSG/OPLL lanes */
    {
        int opll_fm_device = -1;
        for (size_t i = 0; i < p->b->n_devices; i++) {
            if (strcmp(p->b->devices[i].chip, "opll") != 0) continue;
            int has_fm = 0;
            for (size_t u = 0; u < p->b->n_units; u++)
                if (p->b->units[u].device == (int)i &&
                    strcmp(unit_section(&p->b->units[u]), "fm") == 0)
                    has_fm = 1;
            if (has_fm) { opll_fm_device = (int)i; break; }
        }
        int layered_opll = strcmp(profile, "layered") == 0 &&
                           first_device_with_chip(p, "opll") >= 0;
        if (project_psg_opll(p, 0.25,
                             auxiliary && strcmp(auxiliary, "y8950") != 0,
                             1, layered_opll ? -1 : opll_fm_device, rows,
                             losses))
            goto done;
        if ((loss_get(losses, "psg_channel_capacity_units_omitted") ||
             loss_get(losses, "second_opll_device_omitted")) && !force)
            goto done;
    }
    /* PCM lanes */
    {
        int layered_opll = strcmp(profile, "layered") == 0 &&
                           first_device_with_chip(p, "opll") >= 0;
        int opll_percussion = 0;
        for (size_t i = 0; i < p->b->n_percs; i++)
            if (strcmp(device_chip(p, p->b->percs[i].device), "opll") == 0)
                opll_percussion = 1;
        if (!n_pcm_assets && auxiliary &&
            (strcmp(auxiliary, "opna") == 0 ||
             strcmp(auxiliary, "y8950") == 0) &&
            !(layered_opll && opll_percussion)) {
            Losses derived_losses = {0};
            if (build_rhythm_pcm_assets(p, p->offsets.pcm_rhythm, &derived, &n_derived,
                                        &derived_losses) == 0 && derived &&
                n_derived) {
                pcm_assets = derived;
                n_pcm_assets = n_derived;
                rhythm_pcm = 1;
            }
            losses_merge(losses, &derived_losses);
            losses_free(&derived_losses);
        }
    }
    if (n_pcm_assets && pcm_auxiliary &&
        strcmp(pcm_auxiliary, "misato") == 0) {
        if (!force) goto done;
        loss_addn(losses, "pcm_content_omitted_no_misato_destination",
                  (long)n_pcm_assets);
    } else if (n_pcm_assets && !pcm_auxiliary) {
        /* Plain SFG01 profiles have no PCM destination either
           (owner, 2026-12-13): like Misato and OPL3, the PCM
           content is an explicit omission under --force only,
           not a reason to fail the whole profile.  Without
           --force Python raises "SFG01 has no PCM destination
           (use --force to omit the PCM content)". */
        if (!force) goto done;
        loss_addn(losses, "pcm_content_omitted_no_sfg01_destination",
                  (long)n_pcm_assets);
    } else if (n_pcm_assets) {
        if (pcm_lanes && !rhythm_pcm) {
            LaneSet *lanes = xmalloc((size_t)pcm_lanes * sizeof *lanes);
            split_pcm_assets(p, pcm_assets, n_pcm_assets, pcm_lanes, lanes);
            int failed = 0;
            for (int li = 0; li < pcm_lanes && !failed; li++) {
                if (!lanes[li].n) continue;
                uint8_t *lp = NULL;
                size_t lp_len = 0;
                Losses lane_losses = {0};
                if (project_pcm_generic(p, lanes[li].assets, lanes[li].n,
                                        lane_targets[li], force,
                                        lane_instances[li], rows, &lp,
                                        &lp_len, &lane_losses)) {
                    losses_merge(losses, &lane_losses);
                    losses_free(&lane_losses);
                    failed = 1;
                    break;
                }
                if (budget_gate(&lane_losses) && !force) {
                    losses_merge(losses, &lane_losses);
                    losses_free(&lane_losses);
                    free(lp);
                    failed = 1;
                    break;
                }
                losses_merge(losses, &lane_losses);
                losses_free(&lane_losses);
                if (lp) {
                    bb_add(&prefix_buf, lp, lp_len);
                    free(lp);
                }
            }
            lanes_free(lanes, pcm_lanes);
            free(lanes);
            if (failed) goto done;
        } else {
            Losses pcm_losses = {0};
            uint8_t *pp = NULL;
            size_t pp_len = 0;
            if (project_pcm_generic(p, pcm_assets, n_pcm_assets,
                                    pcm_auxiliary, force, 0, rows, &pp,
                                    &pp_len, &pcm_losses)) {
                losses_merge(losses, &pcm_losses);
                losses_free(&pcm_losses);
                goto done;
            }
            if (budget_gate(&pcm_losses) && !force) {
                losses_merge(losses, &pcm_losses);
                losses_free(&pcm_losses);
                free(pp);
                goto done;
            }
            losses_merge(losses, &pcm_losses);
            losses_free(&pcm_losses);
            if (pp) {
                bb_add(&prefix_buf, pp, pp_len);
                free(pp);
            }
        }
    }
    /* native OPNA ADPCM packets */
    {
        size_t n_native = 0;
        for (size_t i = 0; i < p->b->n_packets; i++)
            if (strcmp(p->b->packets[i].chip, "opna") == 0) n_native++;
        if (n_native) {
            int exceeds = 0;
            for (size_t i = 0; i < p->b->n_packets && !exceeds; i++) {
                const Packet *pk = &p->b->packets[i];
                if (strcmp(pk->chip, "opna") != 0) continue;
                size_t blen = 0;
                uint8_t *bytes = hex_decode(pk->command_hex, &blen);
                if (!bytes) { exceeds = 1; break; }
                if (bytes[0] == 0x67) {
                    if (blen < 15) {
                        exceeds = 1;
                    } else {
                        uint32_t a = rd32(bytes + 7);
                        uint32_t b = rd32(bytes + 11);
                        if (a > 262144u || b + (uint32_t)blen - 15 > 262144u)
                            exceeds = 1;
                    }
                }
                free(bytes);
            }
            if (exceeds) {
                if (!force) goto done;
                n_native = 0;
            }
            if (n_native && auxiliary &&
                strcmp(auxiliary, "misato") == 0) {
                if (!force) goto done;
                n_native = 0;
            }
            if (n_native) {
                if (n_pcm_assets) goto done;
                if (!auxiliary || strcmp(auxiliary, "opna") != 0) goto done;
                int failed = 0;
                for (size_t i = 0; i < p->b->n_packets && !failed; i++) {
                    const Packet *pk = &p->b->packets[i];
                    if (strcmp(pk->chip, "opna") != 0) continue;
                    size_t blen = 0;
                    uint8_t *bytes = hex_decode(pk->command_hex, &blen);
                    if (!bytes || !blen) {
                        free(bytes);
                        failed = 1;
                        break;
                    }
                    if (bytes[0] == 0x67) {
                        if (pk->sample != 0) failed = 1;
                        else bb_add(&prefix_buf, bytes, blen);
                    } else if (bytes[0] == 0x56 || bytes[0] == 0x57) {
                        rows_push(rows, (int64_t)pk->sample, (double)pk->order,
                                  bytes, blen, pk->device);
                    } else {
                        failed = 1;
                    }
                    free(bytes);
                }
                if (failed) goto done;
            }
        }
    }
    /* rhythm */
    if (fm_rhythm_table) {
        if (project_opll_rhythm_fm(p, reserved_all, n_reserved_all, force,
                                   p->offsets.opm_rhythm, rows, losses))
            goto done;
    }
    if (opl3_rhythm_unit) {
        if (project_opl3_rhythm(p, rows, losses)) goto done;
    }
    if (project_rhythm(p, auxiliary && strcmp(auxiliary, "y8950") != 0,
                       rhythm_pcm, fm_rhythm_table,
                       auxiliary && strcmp(auxiliary, "misato") == 0,
                       opl3_rhythm_unit, p->offsets.opna_rhythm, rows, losses))
        goto done;
    if (!rows->n && !prefix_buf.len) goto done;
    *prefix = prefix_buf.buf;
    *prefix_len = prefix_buf.len;
    prefix_buf.buf = NULL;
    rc = 0;
done:
    free(prefix_buf.buf);
    free(reserved_all);
    if (derived) pcm_assets_free(derived, n_derived);
    return rc;
}


/* Project one profile, then give its chips their file-head init.
   The init follows the actual content rather than the profile
   name, once, at the one exit every profile shares: OPM writes in
   the music bring the YM2151 init, OPNA writes bring the YM2608's
   (including a Makoto that only carries PCM beside an OPL3), each
   Y8950 unit that sounds brings its own, and an OPL3 init that no
   OPL3 music follows is dropped, so a file doesn't declare a
   cartridge it does not use. */
static int project_variant(Perf *p, const char *profile, int force,
                           VRows *rows, uint8_t **prefix,
                           size_t *prefix_len, Losses *losses) {
    int rc = project_variant_inner(p, profile, force, rows, prefix,
                                   prefix_len, losses);
    if (rc) return rc;
    int music[256] = {0};
    for (size_t i = 0; i < rows->n; i++)
        if (!rows->v[i].init) music[rows->v[i].cmd[0]] = 1;
    if (!music[0x5e] && !music[0x5f]) {
        size_t w = 0;
        for (size_t i = 0; i < rows->n; i++) {
            if (rows->v[i].init == INIT_OPL3) free(rows->v[i].cmd);
            else rows->v[w++] = rows->v[i];
        }
        rows->n = w;
    }
    if (music[0x51]) fm_init_opll(rows);
    if (music[0x54]) fm_init_opm(rows);
    if (music[0x56] || music[0x57]) {
        int unobserved = fm_init_adpcm_without_level(rows);
        if (unobserved)
            loss_add(losses,
                     "opna_adpcm_level_not_observed_init_level_omitted");
        fm_init_opna(rows, !unobserved);
    }
    if (music[0x5c]) fm_init_y8950(rows, INIT_Y8950, 0x5c);
    if (music[0xac]) fm_init_y8950(rows, INIT_Y8950_2, 0xac);
    int any_init = 0;
    for (size_t i = 0; i < rows->n; i++)
        if (rows->v[i].init) any_init = 1;
    if (any_init) {
        if (music[0xa0]) fm_init_psg_mute(rows);
        if (music[0xd2]) {
            uint32_t clock = 0;
            for (size_t i = 0; i < rows->n; i++)
                if (rows->v[i].cmd[0] == 0xd2) {
                    clock = rows->v[i].scc_raw;
                    break;
                }
            fm_init_scc_mute(rows, clock);
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* export_variants sweep                                               */
/* ------------------------------------------------------------------ */

static const char *const PROFILES[] = {
    "sfg01", "sfg01_opllrhythm", "sfg01_opl3", "makoto",
    "makoto_msxaudio", "makoto_msxaudio_msxaudio", "misato",
    "misato_msxaudio", "sfg01_makoto", "sfg01_msxaudio", "sfg01_misato",
    "msxaudio", "msxaudio_msxaudio", "opl3", "opl3_makoto",
    "opl3_msxaudio", "layered", "scc_layered", "psg_layered"};
#define N_PROFILES (sizeof PROFILES / sizeof PROFILES[0])

static const char *profile_parent(const char *profile) {
    static const struct { const char *name, *parent; } table[] = {
        {"sfg01_opllrhythm", "sfg01"}, {"sfg01_opl3", "sfg01"},
        {"sfg01_makoto", "sfg01"}, {"sfg01_msxaudio", "sfg01"},
        {"sfg01_misato", "sfg01"}, {"makoto_msxaudio", "makoto"},
        {"misato_msxaudio", "misato"},
        {"makoto_msxaudio_msxaudio", "makoto_msxaudio"},
        {"msxaudio_msxaudio", "msxaudio"}, {"opl3_makoto", "opl3"},
        {"opl3_msxaudio", "opl3"}, {"scc_layered", "layered"},
        {"psg_layered", "layered"}};
    for (size_t i = 0; i < sizeof table / sizeof table[0]; i++)
        if (strcmp(profile, table[i].name) == 0) return table[i].parent;
    return NULL;
}

static const char *profile_element(const char *profile) {
    static const struct { const char *name, *element; } table[] = {
        {"sfg01_opllrhythm", "opllrhythm"}, {"sfg01_opl3", "opl3"},
        {"sfg01_makoto", "makoto"}, {"sfg01_msxaudio", "msxaudio"},
        {"sfg01_misato", "misato"}, {"makoto_msxaudio", "msxaudio"},
        {"misato_msxaudio", "msxaudio"},
        {"makoto_msxaudio_msxaudio", "msxaudio"},
        {"msxaudio_msxaudio", "msxaudio"}, {"opl3_makoto", "makoto"},
        {"opl3_msxaudio", "msxaudio"}, {"scc_layered", "scc"},
        {"psg_layered", "psg"}};
    for (size_t i = 0; i < sizeof table / sizeof table[0]; i++)
        if (strcmp(profile, table[i].name) == 0) return table[i].element;
    return profile;
}

/* variant_folder: "a/b/c" relative path for a profile. */
static void variant_folder(const char *profile, char *out, size_t out_size) {
    const char *parent = profile_parent(profile);
    if (!parent) {
        snprintf(out, out_size, "%s", profile);
        return;
    }
    char parent_folder[256];
    variant_folder(parent, parent_folder, sizeof parent_folder);
    snprintf(out, out_size, "%s/%s", parent_folder,
             profile_element(profile));
}

static int mkdirs(const char *path) {
    char tmp[2048];
    snprintf(tmp, sizeof tmp, "%s", path);
    size_t len = strlen(tmp);
    for (size_t i = 1; i < len; i++) {
        if (tmp[i] == '/') {
            tmp[i] = '\0';
            if (mkdir(tmp, 0777) != 0 && errno != EEXIST) return -1;
            tmp[i] = '/';
        }
    }
    if (mkdir(tmp, 0777) != 0 && errno != EEXIST) return -1;
    return 0;
}

static int write_file(const char *path, const uint8_t *data, size_t len) {
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    if (len && fwrite(data, 1, len, f) != len) {
        fclose(f);
        return -1;
    }
    return fclose(f) == 0 ? 0 : -1;
}

static uint8_t *read_file(const char *path, size_t *len_out) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size < 0) { fclose(f); return NULL; }
    uint8_t *buf = xmalloc((size_t)size + 1);
    if (size && fread(buf, 1, (size_t)size, f) != (size_t)size) {
        free(buf);
        fclose(f);
        return NULL;
    }
    fclose(f);
    *len_out = (size_t)size;
    return buf;
}

int variants_run(const uint8_t *data, size_t size,
                 const VgmHeader *header, const char *outdir,
                 const char *stem, int force, int score_boundaries,
                 const VolumeOffsets *offsets, char *errbuf, size_t errbuf_size) {
    /* GD3 retention, validated as in build_native_performance. */
    uint8_t *gd3 = NULL;
    size_t gd3_len = 0;
    if (size >= 0x18) {
        uint32_t off = rd32(data + 0x14);
        if (off) {
            size_t address = 0x14 + (size_t)off;
            if (address + 12 > size || memcmp(data + address, "Gd3 ", 4)) {
                snprintf(errbuf, errbuf_size,
                         "Invalid native source GD3 metadata");
                return -1;
            }
            size_t length = (size_t)rd32(data + address + 8) + 12;
            if (address + length > size) {
                snprintf(errbuf, errbuf_size,
                         "Truncated native source GD3 metadata");
                return -1;
            }
            gd3 = xmalloc(length);
            memcpy(gd3, data + address, length);
            gd3_len = length;
        }
    }
    int64_t loop_sample = read_loop_sample(data, size);
    Builder builder;
    memset(&builder, 0, sizeof builder);
    builder.score_boundaries = score_boundaries;
    char nerr[512] = {0};
    if (native_build(data, size, header, &builder, nerr, sizeof nerr) != 0) {
        snprintf(errbuf, errbuf_size, "%s", nerr);
        native_builder_free(&builder);
        free(gd3);
        return -1;
    }
    Perf perf;
    memset(&perf, 0, sizeof perf);
    perf.b = &builder;
    perf.loop_sample = loop_sample;
    perf.gd3 = gd3;
    perf.gd3_len = gd3_len;
    if (offsets) perf.offsets = *offsets;
    perf.voice_dom = calloc(builder.n_voices ? builder.n_voices : 1,
                            sizeof *perf.voice_dom);
    perf.unit_dom = calloc(builder.n_units ? builder.n_units : 1,
                           sizeof *perf.unit_dom);
    perf.control_dom = calloc(builder.n_controls ? builder.n_controls : 1,
                              sizeof *perf.control_dom);
    perf.asset_dom = calloc(builder.n_assets ? builder.n_assets : 1,
                            sizeof *perf.asset_dom);
    if (!perf.voice_dom || !perf.unit_dom || !perf.control_dom ||
        !perf.asset_dom) {
        snprintf(errbuf, errbuf_size, "out of memory");
        native_builder_free(&builder);
        free(gd3);
        return -1;
    }
    char root[2048];
    snprintf(root, sizeof root, "%s/vgm-variants", outdir);
    mkdirs(root);
    for (size_t pi = 0; pi < N_PROFILES; pi++) {
        const char *profile = PROFILES[pi];
        char folder_rel[512];
        variant_folder(profile, folder_rel, sizeof folder_rel);
        char folder[4096], path[8192];
        snprintf(folder, sizeof folder, "%s/%s", root, folder_rel);
        mkdirs(folder);
        snprintf(path, sizeof path, "%s/%s.vgm", folder, stem);
        remove(path);
        VRows rows = {0};
        uint8_t *prefix = NULL;
        size_t prefix_len = 0;
        Losses losses = {0};
        int prc = project_variant(&perf, profile, force, &rows, &prefix,
                                  &prefix_len, &losses);
        losses_free(&losses);
        if (prc == 0) {
            uint8_t *bytes = NULL;
            size_t bytes_len = 0;
            if (variant_write(&perf, &rows, prefix, prefix_len, 0, &bytes,
                              &bytes_len) == 0) {
                if (write_file(path, bytes, bytes_len) == 0) {
                    /* identical_to_parent suppression */
                    const char *parent = profile_parent(profile);
                    while (parent) {
                        char pfolder_rel[512], ppath[8192];
                        variant_folder(parent, pfolder_rel,
                                       sizeof pfolder_rel);
                        snprintf(ppath, sizeof ppath, "%s/%s/%s.vgm", root,
                                 pfolder_rel, stem);
                        size_t plen = 0;
                        uint8_t *pbytes = read_file(ppath, &plen);
                        if (pbytes) {
                            if (plen == bytes_len &&
                                memcmp(pbytes, bytes, plen) == 0)
                                remove(path);
                            free(pbytes);
                            break;
                        }
                        parent = profile_parent(parent);
                    }
                }
                free(bytes);
            }
        }
        rows_free(&rows);
        free(prefix);
    }
    /* release lazily parsed parameter DOMs */
    if (perf.voice_dom) {
        for (size_t i = 0; i < builder.n_voices; i++)
            jd_free(perf.voice_dom[i]);
        free(perf.voice_dom);
    }
    if (perf.unit_dom) {
        for (size_t i = 0; i < builder.n_units; i++)
            jd_free(perf.unit_dom[i]);
        free(perf.unit_dom);
    }
    if (perf.control_dom) {
        for (size_t i = 0; i < builder.n_controls; i++)
            jd_free(perf.control_dom[i]);
        free(perf.control_dom);
    }
    if (perf.asset_dom) {
        for (size_t i = 0; i < builder.n_assets; i++)
            jd_free(perf.asset_dom[i]);
        free(perf.asset_dom);
    }
    native_builder_free(&builder);
    free(gd3);
    return 0;
}
