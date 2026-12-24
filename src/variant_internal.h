/*
 * variant_internal.h - Shared state for the variants stage
 * (milestone 8): the C port of py/musical_variants.py and the
 * projection modules it orchestrates.
 *
 * A Perf wraps the native Builder plus lazily parsed JSON DOMs of
 * the parameter pair lists (the Python projections read the same
 * fields through dict(parameters)).  Projection rows are VGM
 * command byte strings with a sample position and a fractional
 * sort order, exactly the Python row dicts minus the diagnostic
 * fields (unit/device ids are kept only as Builder indices, which
 * the writer's SCC clock side channel needs).
 *
 * Python ValueError in a projection maps to a function returning
 * 1 with perf->err set; the export driver records the profile as
 * unavailable, mirroring export_variants.
 */
#ifndef VGM2MML_VARIANT_INTERNAL_H
#define VGM2MML_VARIANT_INTERNAL_H

#include <stddef.h>
#include <stdint.h>

#include "native_internal.h"
#include "jsondom.h"
#include "variants.h"

typedef struct Perf Perf;
struct Perf {
    Builder *b;
    JDValue **voice_dom;
    JDValue **unit_dom;
    JDValue **control_dom;
    JDValue **asset_dom;
    int64_t loop_sample;      /* song_loop_sample, -1 = None */
    uint8_t *gd3;
    size_t gd3_len;
    VolumeOffsets offsets;
    char err[512];
};

/* Parameter DOM access (dict(parameters) equivalents). */
const JDValue *perf_voice_params(Perf *p, int voice);
const JDValue *perf_unit_params(Perf *p, int unit);
const JDValue *perf_control_params(Perf *p, int control);
const JDValue *perf_asset_params(Perf *p, int asset);
long long dom_int(const JDValue *dom, const char *name, long long fallback);
int dom_has(const JDValue *dom, const char *name);
/* dict.get(name) is not None: sets *out and returns 1. */
int dom_has_int(const JDValue *dom, const char *name, long long *out);

const char *unit_section(const Unit *u);   /* "fm" when unset */
const char *unit_role(const Unit *u);      /* "melody" when unset */

/* Shared comparators (variant_fm.c). */
int cmp_ll(const void *a, const void *b);
int fm_control_cmp(const void *a, const void *b);

/* Curve reads mirroring musical_fm_target._at / curve_value:
   return 1 and set *out when a point at or before sample exists. */
int pitch_at(const DCurve *c, uint64_t sample, double *out);
int volume_at(const ICurve *c, uint64_t sample, long *out);
int voice_at(const VCurve *c, uint64_t sample); /* voice index or -1 */

/* Python round(): round-half-to-even. */
long py_round(double x);

/* Counted losses (collections.Counter). */
typedef struct {
    char **names;
    long *counts;
    size_t n, cap;
} Losses;

void loss_add(Losses *l, const char *name);
void loss_addn(Losses *l, const char *name, long n);
long loss_get(const Losses *l, const char *name);
void losses_merge(Losses *dst, const Losses *src);
void losses_free(Losses *l);

/* Projection rows. */
typedef struct {
    int64_t sample;
    double order;
    uint8_t *cmd;
    size_t len;
    int device;          /* Builder device index, -1 = no device */
    int init;            /* INIT_* section, 0 = music */
    int has_scc_raw;
    uint32_t scc_raw;
} VRow;

typedef struct {
    VRow *v;
    size_t n, cap;
} VRows;

/* File-head preparation sections, in preparation order; the OPL3
   always closes it (fm_init.c). */
enum { INIT_OPLL = 1, INIT_PSG, INIT_SCC, INIT_OPM, INIT_OPNA,
       INIT_Y8950, INIT_Y8950_2, INIT_OPL3 };
void fm_init_opm(VRows *rows);
void fm_init_opna(VRows *rows, int adpcm_level);
void fm_init_opll(VRows *rows);
void fm_init_psg_mute(VRows *rows);
void fm_init_scc_mute(VRows *rows, uint32_t scc_raw);
void fm_init_y8950(VRows *rows, int init, int command);
int fm_init_adpcm_without_level(const VRows *rows);
int64_t fm_init_pace(VRows *rows);

void rows_push(VRows *r, int64_t sample, double order,
               const uint8_t *cmd, size_t len, int device);
void rows_push3(VRows *r, int64_t sample, double order,
                int c0, int c1, int c2, int device);
void rows_free(VRows *r);
void rows_sort(VRows *r); /* stable, by (sample, order) */
void rows_extend(VRows *dst, VRows *src); /* moves rows, empties src */

/* Lane allocation map: (device, channel) -> target channel. */
typedef struct {
    int device;
    long channel;
    int target;
} AllocEntry;

typedef struct {
    AllocEntry *v;
    size_t n, cap;
} Alloc;

void alloc_put(Alloc *a, int device, long channel, int target);
int alloc_get(const Alloc *a, int device, long channel); /* -1 absent */
void alloc_free(Alloc *a);

/* native_registers.encode_control over a Builder control.
   Writes into out (at most 4 bytes) and returns the length. */
size_t perf_encode_control(Perf *p, int control, uint8_t out[4]);

/* The writer: musical_variants._write.  Builds the VGM bytes in
   memory.  Returns 0 on success, 1 with perf->err set. */
int variant_write(Perf *p, VRows *rows, const uint8_t *prefix,
                  size_t prefix_len, int opl3_keyon_wait,
                  uint8_t **out, size_t *out_len);

/* Shared pitch helpers (psg_scc_opm / opm_target_vgm). */
int opm_pitch(double hz, double clock_hz, int clamp_mode,
              int *kc, int *kf); /* 0 ok, 1 out of range (unclamped) */
void opna_pitch(double hz, double target_clock, int *block, int *fnum);
double opm_lfo_hz(int rate_byte, double clock_hz);
int opna_lfo_rate(double hz, double target_clock); /* index only */
int opna_pms(double source_cents);
int opna_ams(double source_db);
double carrier_tl(double amplitude);

/* FM projections (variant_fm.c). */
int project_fm(Perf *p, const char *target_chip, double target_clock,
               int force, VRows *rows, Losses *losses, Alloc *alloc);
int project_opll_fm(Perf *p, const char *target_chip, double target_clock,
                    const int *reserved, size_t n_reserved, int force,
                    int soundcore_levels, long melody_tl_offset,
                    VRows *rows, Losses *losses, Alloc *alloc);
/* The target-channel values of an allocation, as a malloc'd set. */
int *alloc_values(const Alloc *a, size_t *n_out);

/* Y8950 projection (variant_opl.c). */
int project_opl_fm(Perf *p, int force, VRows *rows, Losses *losses,
                   Alloc *alloc);
long opl_rhythm_level(const char *family, long att);

/* OPL3 projection (variant_opl3.c). */
int project_opl3_fm(Perf *p, int force, VRows *rows, Losses *losses,
                    Alloc *alloc);
/* OPM/OPNA four-op projection onto the OPL3 (variant_4op.c). */
int project_4op_opl3(Perf *p, VRows *rows, Losses *losses, int *has_plan);
int project_opl3_rhythm(Perf *p, VRows *rows, Losses *losses);
void opl3_merge_pair_enable(VRows *rows);

/* Wave projections (variant_wave.c). */
int project_waves(Perf *p, const char *target_chip, double clock,
                  const int *reserved, size_t n_reserved, int force,
                  int include_psg, const char **chips, size_t n_chips,
                  int score_boundaries,
                  VRows *rows, Losses *losses, Alloc *alloc);
int project_psg_opll(Perf *p, double dcsg_gain, int opna, int force,
                     int opll_fm_device, VRows *rows, Losses *losses);

/* Rhythm / SCC / PCM projections (variant_misc.c). */
int project_rhythm(Perf *p, int makoto, int opll_pcm, int opll_fm,
                   int opna_rhythm, int opl3_rhythm,
                   long opna_rhythm_tl_offset, VRows *rows, Losses *losses);
int project_scc(Perf *p, VRows *rows, Losses *losses);
int project_pcm_generic(Perf *p, PcmAsset *assets, size_t n_assets,
                        const char *target, int force, int instance,
                        VRows *rows, uint8_t **prefix, size_t *prefix_len,
                        Losses *losses);
int build_rhythm_pcm_assets(Perf *p, long rhythm_tl_offset,
                            PcmAsset **out, size_t *n_out, Losses *losses);
void pcm_assets_free(PcmAsset *assets, size_t n);
int project_opll_rhythm_fm(Perf *p, const int *reserved, size_t n_reserved,
                           int force, long tl_offset,
                           VRows *rows, Losses *losses);

#endif /* VGM2MML_VARIANT_INTERNAL_H */
