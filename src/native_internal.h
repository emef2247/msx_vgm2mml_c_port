/*
 * native_internal.h - Shared builder state for the C native stage.
 *
 * The native stage mirrors py/native_source_music.py's _Builder:
 * devices, controls, voices, units, percussion and PCM packets are
 * single ordered collections shared by every per-chip builder, so
 * the record types and the JSON/curve helpers live here instead of
 * inside one translation unit. native.c owns the OPLL/legacy
 * builders and the CSV dump; nativefm.c owns the milestone-7
 * source families (FM, DCSG, Y8950/YMF262, PCM, HuC6280/NES).
 */
#ifndef VGM2MML_NATIVE_INTERNAL_H
#define VGM2MML_NATIVE_INTERNAL_H

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "vgm.h"

struct JVal;

/* ------------------------------------------------------------------ */
/* Growable string buffer and JSON helpers. The JSON text produced   */
/* here must match Python's json.dumps byte for byte: ", " between   */
/* items, ": " after dict keys (unused: parameters are pair lists),  */
/* shortest-round-trip floats via opll_fmt_double, null for None.    */
/* ------------------------------------------------------------------ */

typedef struct {
    char  *buf;
    size_t len;
    size_t cap;
} NStrBuf;

void nsb_init(NStrBuf *s);
void nsb_addn(NStrBuf *s, const char *p, size_t n);
void nsb_adds(NStrBuf *s, const char *p);
void nsb_addc(NStrBuf *s, char c);
void nsb_addi(NStrBuf *s, long long v);
void nsb_add_double(NStrBuf *s, double v);
void nsb_add_json_string(NStrBuf *s, const char *p);

char *nxstrdup(const char *p);
void *xgrow(void *ptr, size_t *cap, size_t elem);
void int_push(int **arr, size_t *n, size_t *cap, int v);

/* Builder for a parameters pair list: [["name", value], ...]. */
typedef struct {
    NStrBuf sb;
    int    count;
} Pj;

void pj_init(Pj *p);
void pj_int(Pj *p, const char *name, long value);
void pj_none(Pj *p, const char *name);
void pj_bool(Pj *p, const char *name, int value);
void pj_str(Pj *p, const char *name, const char *value);
char *pj_finish(Pj *p); /* ownership of the buffer passes to caller */

/* One carried score-layer articulation boundary: a sample inside
 * a gate unit plus its merged reason vocabulary (borrowed
 * strings).  ScbList mirrors the merged dict of the Python
 * builders: sb_add merges reasons per sample (first-seen order,
 * duplicates dropped), sb_sort orders by sample, and
 * pj_score_boundaries emits the ["score_boundaries", ...] pair. */
typedef struct {
    uint64_t   at;
    const char **reasons;
    size_t     n_reasons, cap_reasons;
} ScbItem;

typedef struct {
    ScbItem *v;
    size_t  n, cap;
} ScbList;

void scb_add(ScbList *l, uint64_t at, const char **reasons,
            size_t n_reasons);
void scb_sort(ScbList *l);
void scb_free(ScbList *l);
void pj_score_boundaries(Pj *p, const ScbList *l);

/* ------------------------------------------------------------------ */
/* Records. Curves mirror Python's (sample, value) point lists with  */
/* _add_curve dedup: a point is appended only when the value differs */
/* from the last one (None counts as a value).                       */
/* ------------------------------------------------------------------ */

typedef struct { uint64_t sample; int has; double v; } DPt;
typedef struct { uint64_t sample; int has; long v; } IPt;
typedef struct { uint64_t sample; int voice; } VPt;

typedef struct { DPt *v; size_t n, cap; } DCurve;
typedef struct { IPt *v; size_t n, cap; } ICurve;
typedef struct { VPt *v; size_t n, cap; } VCurve;

void dcurve_add(DCurve *c, uint64_t sample, int has, double v);
void icurve_add(ICurve *c, uint64_t sample, int has, long v);
void vcurve_add(VCurve *c, uint64_t sample, int voice);

typedef struct {
    char       *device_id;   /* "opll:0" */
    const char *chip;        /* "opll" / "psg" / "scc" / ... */
    int         instance;
    uint32_t    clock_raw;   /* _clock() result, unmasked */
    uint32_t    clock_hz;    /* clock_raw & 0x3fffffff */
    char       *params_json;
} Device;

typedef struct {
    char       *control_id;  /* "<device>:control:<order>" */
    int         device;
    const char *section;
    long        channel;     /* -1 = None */
    uint64_t    sample;
    long        order;
    const char *kind;
    char       *params_json;
    long        source_event_id;
    int         reg;         /* register byte for register builders */
    int         value;       /* data byte (encode_control identity) */
    int         port;        /* port for opna/opn2/ymf262/scc */
    int        *unit_ids;    /* unit indices, membership step */
    size_t      n_unit_ids, cap_unit_ids;
} Control;

typedef struct {
    char       *voice_id;
    int         device;
    const char *section;
    char       *params_json;
} Voice;

typedef struct {
    char    *unit_id;
    int      device;
    long     channel;
    uint64_t start, end;
    DCurve   pitch;
    ICurve   volume;
    VCurve   voice;
    int     *cids;
    size_t   n_cids, cap_cids;
    /* NULL section/role/params keep the OPLL dump defaults
     * ("fm", "melody", the observed-key parameters); the legacy
     * PSG/SCC units and the milestone-7 builders set their own. */
    const char *section;
    const char *role;
    char       *params_json;
    char       *source_indices_json;
    /* When set, replaces the ICurve volume dump (HuC6280 volume
     * points carry (level, left, right) tuples). */
    char       *volume_json;
} Unit;

typedef struct {
    int         device;
    int         instrument;  /* OPLL: 0=BD 1=SD 2=TOM 3=CYM 4=HH */
    const char *family;
    uint64_t    start;
    int         has_stop;
    uint64_t    stop;
    ICurve      volume;
    int        *cids;
    size_t      n_cids, cap_cids;
    char       *params_json; /* NULL keeps the OPLL default text */
} Perc;

typedef struct {
    char   *packet_id;       /* "<chip>:packet:<order>" */
    int     device;          /* device index, or -1 ('pcm' lane) */
    const char *chip;
    uint64_t sample;
    long     order;
    char   *command_hex;
    const char *kind;
    int    *deps;            /* packet indices, dependency order */
    size_t  n_deps, cap_deps;
    long    source_event_id;
} Packet;

typedef struct {
    char    *asset_id;
    int      device;
    uint64_t start, end;
    double   rate_hz;
    int      rate_is_int;   /* Python int rates dump without .0 */
    int32_t *samples;
    size_t   n_samples, cap_samples;
    long    *source_ids;    /* deduplicated, first-seen order */
    size_t   n_ids, cap_ids;
    char    *params_json;
} PcmAsset;

typedef struct {
    size_t   address;
    int      command;
    uint64_t vgmticks;
} NativeEvent;

typedef struct {
    Device  *devices;  size_t n_devices, cap_devices;
    Control *controls; size_t n_controls, cap_controls;
    Voice   *voices;   size_t n_voices, cap_voices;
    Unit    *units;    size_t n_units, cap_units;
    Perc    *percs;    size_t n_percs, cap_percs;
    Packet  *packets;  size_t n_packets, cap_packets;
    PcmAsset *assets;  size_t n_assets, cap_assets;
    uint64_t end_sample;
    /* Source image and the native_imports header view of it
     * (version + data_start with native_imports semantics), used
     * by the version-gated device clocks. */
    const uint8_t *raw;
    size_t   raw_size;
    uint32_t version;
    size_t   nstart;         /* native_imports data_start */
    /* Milestone 9: _Builder.decisions, retained for
     * native_music.json (each entry a JVal array). */
    struct JVal *decisions;
    /* The build_native_performance legacy_score_boundaries
     * option (Python v2.6.6): when set, the PSG/SCC, NES APU/FDS
     * and HuC6280 builders carry their judged articulation
     * boundaries on the gate units as a 'score_boundaries'
     * parameter.  Callers set it before native_build; the option
     * is on by default (the CLI passes 1 unless
     * --no-score-boundaries is given). */
    int score_boundaries;
} Builder;

/* Append one decision tuple (a JVal array) to the builder. */
void builder_decide(Builder *b, struct JVal *item);

/* _Builder.device(): find or create the device for (chip,
 * instance), with the native clock and parameter rules. */
int device_get(Builder *b, const char *chip, int instance);

/* Append a control; the caller fills reg/value/port afterwards
 * when a register builder needs them. */
Control *control_add(Builder *b, int device, const char *section,
                     long channel, uint64_t sample, long order,
                     const char *kind, char *params_json);

/* Append a packet (py/native_source_music.py _Builder.packet). */
Packet *packet_add(Builder *b, const char *chip, int device,
                   uint64_t sample, long order, const char *hex,
                   const char *kind, long source_event_id);

/* Intern a voice by its JSON parameter text (_Builder.voice). */
int voice_intern(Builder *b, int device, const char *section,
                 const char *params_json);

/* _Builder.control_ids(): indices of the device's controls whose
 * section is `section` or 'shared' (plus the SCC wave rule), whose
 * channel is `channel` or None, with start <= sample <= stop, in
 * builder order (which is (sample, order) order). When wave_ch3 is
 * set, wave controls of channel 3 also match channel 4 (the SCC
 * tone rule); pass wave_section=NULL for the plain rule. */
void control_ids_collect(Builder *b, int device, const char *section,
                         long channel, uint64_t start, uint64_t stop,
                         int **out, size_t *n, size_t *cap);

char *curve_pitch_json(const Builder *b, const DCurve *c);
char *unit_ids_json(const Builder *b, const Control *c);
char *curve_level_json(const Builder *b, const ICurve *c);
char *curve_voice_json(const Builder *b, const VCurve *c);
char *cids_json(const Builder *b, const int *cids, size_t n);

/* Version-gated little-endian header field with
 * py/native_imports semantics: 0 unless version >= since and the
 * field lies inside the native data_start. */
uint32_t native_field(const Builder *b, size_t off, size_t size,
                      uint32_t since);

#endif /* VGM2MML_NATIVE_INTERNAL_H */
