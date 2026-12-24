/*
 * bperf.h - A NativePerformance-shaped value for the blueprint
 * stage (milestone 9 step 8).
 *
 * The blueprint pipeline (py/musical_blueprint.py,
 * py/score_normalization.py, py/native_blueprint.py,
 * py/ndp_blueprint.py) consumes NativePerformance objects.  The C
 * native stage keeps its performance in the Builder records, and
 * the accepted-plan fallback (_legacy_performance) derives one
 * from a MusicalPlan; both are normalised here into one owned
 * structure.  Parameters are kept as JV_ARRAY pair lists, the
 * same encoding natjson emits.
 */
#ifndef VGM2MML_BPERF_H
#define VGM2MML_BPERF_H

#include <stddef.h>

#include "jsonw.h"
#include "native_internal.h"
#include "plan.h"

struct JDValue;
/* Object-aware JDValue -> JVal conversion (jd_parse represents
 * JSON objects as pair-list arrays; this restores JV_OBJECTs). */
JVal *jd_obj_to_jv(const struct JDValue *jd);

typedef struct { long long sample; int has; double v; } BPitchPt;
typedef struct { long long sample; JVal *value; } BVolPt;
typedef struct { long long sample; char *voice_id; } BVoicePt;

typedef struct {
    char *device_id;
    char *chip;
    long  instance;
    long long clock_hz;
    JVal *parameters;       /* JV_ARRAY of [key, value] pairs */
} BDevice;

typedef struct {
    char *unit_id;
    int   device;           /* index into devices */
    char *section;
    long  channel;
    long long start, end;
    BPitchPt *pitch;  size_t n_pitch, cap_pitch;
    BVolPt   *volume; size_t n_volume, cap_volume;
    BVoicePt *voice;  size_t n_voice, cap_voice;
    long *source_indices; size_t n_indices, cap_indices;
    char *role;
    JVal *parameters;
} BUnit;

typedef struct {
    char *voice_id;
    int   device;
    char *section;
    JVal *parameters;
} BVoice;

typedef struct {
    char *event_id;
    int   device;
    char *instrument_id;
    char *family;
    long long start;
    int   has_stop;
    long long stop;
    int   observed;
    JVal *parameters;
} BPerc;

typedef struct {
    int   device;
    char *control_id;
    long long source_event_id;
    long long sample;
    long long order;
    char *kind;
    JVal *parameters;
} BControl;

typedef struct {
    BDevice  *devices;  size_t n_devices, cap_devices;
    BUnit    *units;    size_t n_units, cap_units;
    BVoice   *voices;   size_t n_voices, cap_voices;
    BPerc    *percs;    size_t n_percs, cap_percs;
    BControl *controls; size_t n_controls, cap_controls;
    char    **packet_chips; size_t n_packet_chips, cap_packet_chips;
    long long end_sample;
    char *source_sha256;
    int   has_song_loop;
    long long song_loop_sample;
} BPerf;

void bperf_init(BPerf *perf);
void bperf_free(BPerf *perf);

/* From the native Builder (build_native_performance's result). */
BPerf *bperf_from_builder(const Builder *b, const char *source_sha256,
                          int has_song_loop, long long song_loop_sample);

/* _legacy_performance(plan) of py/musical_blueprint.py. */
BPerf *bperf_from_plan(const Plan *plan);

/* Find a device index by id, or -1. */
int bperf_device_index(const BPerf *perf, const char *device_id);
/* Find a voice by id, or NULL. */
const BVoice *bperf_voice(const BPerf *perf, const char *voice_id);

/* dict(pair_list).get(name): the last pair with this key, or NULL. */
const JVal *bperf_param(const JVal *pairs, const char *name);

/* Python repr() of a JSON-shaped value (strings single-quoted,
 * tuples in parentheses, True/False/None capitalised).  Used for
 * the legacy voice identity hash and for csv cells of container
 * values.  malloc'd. */
char *py_repr(const JVal *value);

/* json.dumps(value, sort_keys=True) in the compact form: object
 * keys sorted bytewise, dict() semantics (last pair wins) applied
 * to pair-list arrays first when `pairs` is set.  malloc'd. */
char *py_json_sorted(const JVal *value, int pairs);
char *py_json_sorted_dumps(const JVal *value, int pairs);

#endif /* VGM2MML_BPERF_H */
