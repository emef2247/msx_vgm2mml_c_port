/*
 * bperf.c - see bperf.h.
 */
#include "bperf.h"

#include <math.h>

extern void opll_fmt_double(char *out, size_t out_size, double x);

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "jsondom.h"
#include "sha256.h"
#include "util.h"

JVal *jd_to_jv(const JDValue *jd);

#define GROW(arr, n, cap)                                                  \
    do {                                                                   \
        if ((n) >= (cap)) {                                                \
            (cap) = (cap) ? (cap) * 2 : 8;                                 \
            (arr) = xrealloc((arr), (cap) * sizeof *(arr));                \
        }                                                                  \
    } while (0)

void bperf_init(BPerf *perf)
{
    memset(perf, 0, sizeof *perf);
    perf->source_sha256 = xstrdup("");
}

static void unit_clear(BUnit *u)
{
    size_t i;
    free(u->unit_id);
    free(u->section);
    free(u->role);
    free(u->pitch);
    for (i = 0; i < u->n_volume; i++)
        jv_free(u->volume[i].value);
    free(u->volume);
    for (i = 0; i < u->n_voice; i++)
        free(u->voice[i].voice_id);
    free(u->voice);
    free(u->source_indices);
    jv_free(u->parameters);
}

void bperf_free(BPerf *perf)
{
    size_t i;
    for (i = 0; i < perf->n_devices; i++) {
        free(perf->devices[i].device_id);
        free(perf->devices[i].chip);
        jv_free(perf->devices[i].parameters);
    }
    free(perf->devices);
    for (i = 0; i < perf->n_units; i++)
        unit_clear(&perf->units[i]);
    free(perf->units);
    for (i = 0; i < perf->n_voices; i++) {
        free(perf->voices[i].voice_id);
        free(perf->voices[i].section);
        jv_free(perf->voices[i].parameters);
    }
    free(perf->voices);
    for (i = 0; i < perf->n_percs; i++) {
        free(perf->percs[i].event_id);
        free(perf->percs[i].instrument_id);
        free(perf->percs[i].family);
        jv_free(perf->percs[i].parameters);
    }
    free(perf->percs);
    for (i = 0; i < perf->n_controls; i++) {
        free(perf->controls[i].control_id);
        free(perf->controls[i].kind);
        jv_free(perf->controls[i].parameters);
    }
    free(perf->controls);
    for (i = 0; i < perf->n_packet_chips; i++)
        free(perf->packet_chips[i]);
    free(perf->packet_chips);
    free(perf->source_sha256);
    bperf_init(perf);
}

int bperf_device_index(const BPerf *perf, const char *device_id)
{
    size_t i;
    for (i = 0; i < perf->n_devices; i++)
        if (strcmp(perf->devices[i].device_id, device_id) == 0)
            return (int)i;
    return -1;
}

const BVoice *bperf_voice(const BPerf *perf, const char *voice_id)
{
    size_t i;
    for (i = 0; i < perf->n_voices; i++)
        if (strcmp(perf->voices[i].voice_id, voice_id) == 0)
            return &perf->voices[i];
    return NULL;
}

const JVal *bperf_param(const JVal *pairs, const char *name)
{
    const JVal *found = NULL;
    size_t i;
    if (!pairs || pairs->kind != JV_ARRAY)
        return NULL;
    for (i = 0; i < pairs->n; i++) {
        const JVal *pair = pairs->items[i];
        if (pair->kind == JV_ARRAY && pair->n >= 2 &&
            pair->items[0]->kind == JV_STRING &&
            strcmp(pair->items[0]->text, name) == 0)
            found = pair->items[1];
    }
    return found;
}

/* ---------------------------------------------------------------- */
/* Python repr / sorted json.dumps for JSON-shaped values.          */
/* ---------------------------------------------------------------- */

static void repr_into(StrBuf *sb, const JVal *v);

static void repr_string(StrBuf *sb, const char *s)
{
    /* CPython repr of a str: single quotes unless the string
     * contains a single quote and no double quote. */
    int has_single = strchr(s, '\'') != NULL;
    int has_double = strchr(s, '"') != NULL;
    char quote = (has_single && !has_double) ? '"' : '\'';
    const unsigned char *p = (const unsigned char *)s;
    sb_putc(sb, quote);
    for (; *p; p++) {
        unsigned char c = *p;
        if (c == quote || c == '\\') {
            sb_putc(sb, '\\');
            sb_putc(sb, (char)c);
        } else if (c == '\n') {
            sb_puts(sb, "\\n");
        } else if (c == '\r') {
            sb_puts(sb, "\\r");
        } else if (c == '\t') {
            sb_puts(sb, "\\t");
        } else if (c < 0x20 || c == 0x7f) {
            sb_printf(sb, "\\x%02x", c);
        } else {
            sb_putc(sb, (char)c);
        }
    }
    sb_putc(sb, quote);
}

static void repr_into(StrBuf *sb, const JVal *v)
{
    size_t i;
    if (!v) {
        sb_puts(sb, "None");
        return;
    }
    switch (v->kind) {
    case JV_NULL:
        sb_puts(sb, "None");
        break;
    case JV_BOOL:
        sb_puts(sb, v->boolean ? "True" : "False");
        break;
    case JV_INT:
        sb_printf(sb, "%lld", v->integer);
        break;
    case JV_DOUBLE: {
        char tmp[64];
        opll_fmt_double(tmp, sizeof tmp, v->number);
        char *t = xstrdup(tmp);
        sb_puts(sb, t);
        free(t);
        break;
    }
    case JV_STRING:
        repr_string(sb, v->text);
        break;
    case JV_RAW: {
        /* A raw pair-list text: parse and repr the value. */
        JDValue *jd = jd_parse(v->text);
        JVal *parsed = jd ? jd_to_jv(jd) : NULL;
        if (jd)
            jd_free(jd);
        repr_into(sb, parsed);
        jv_free(parsed);
        break;
    }
    case JV_ARRAY:
        sb_putc(sb, '[');
        for (i = 0; i < v->n; i++) {
            if (i)
                sb_puts(sb, ", ");
            repr_into(sb, v->items[i]);
        }
        sb_putc(sb, ']');
        break;
    case JV_OBJECT:
        sb_putc(sb, '{');
        for (i = 0; i < v->on; i++) {
            if (i)
                sb_puts(sb, ", ");
            repr_string(sb, v->keys[i]);
            sb_puts(sb, ": ");
            repr_into(sb, v->vals[i]);
        }
        sb_putc(sb, '}');
        break;
    }
}

char *py_repr(const JVal *value)
{
    StrBuf sb;
    sb_init(&sb);
    repr_into(&sb, value);
    return sb.buf ? sb.buf : xstrdup("");
}

/* A pair-list array viewed as a dict object (last pair wins,
 * first-seen key order retained, as CPython dict() does). */
static JVal *pairs_to_object(const JVal *pairs)
{
    JVal *obj = jv_object();
    size_t i;
    if (!pairs || pairs->kind != JV_ARRAY)
        return obj;
    for (i = 0; i < pairs->n; i++) {
        const JVal *pair = pairs->items[i];
        if (pair->kind == JV_ARRAY && pair->n >= 2 &&
            pair->items[0]->kind == JV_STRING)
            jv_set(obj, pair->items[0]->text, jv_clone(pair->items[1]));
    }
    return obj;
}

static void sorted_into(StrBuf *sb, const JVal *v, int pairs, int dumps)
{
    size_t i;
    if (pairs && v && v->kind == JV_ARRAY) {
        JVal *obj = pairs_to_object(v);
        sorted_into(sb, obj, 0, dumps);
        jv_free(obj);
        return;
    }
    if (!v) {
        sb_puts(sb, "null");
        return;
    }
    switch (v->kind) {
    case JV_OBJECT: {
        const char **keys = xmalloc(v->on * sizeof *keys);
        size_t *order = xmalloc(v->on * sizeof *order);
        for (i = 0; i < v->on; i++) {
            keys[i] = v->keys[i];
            order[i] = i;
        }
        /* stable sort of indices by key */
        {
            size_t a, b;
            for (a = 0; a < v->on; a++)
                for (b = a + 1; b < v->on; b++)
                    if (strcmp(keys[order[b]], keys[order[a]]) < 0) {
                        size_t t = order[a];
                        order[a] = order[b];
                        order[b] = t;
                    }
        }
        sb_putc(sb, '{');
        for (i = 0; i < v->on; i++) {
            if (i)
                sb_puts(sb, ", ");
            if (dumps) {
                JVal *key = jv_string(v->keys[order[i]]);
                char *t = jv_dumps(key, 0, 1);
                sb_puts(sb, t);
                free(t);
                jv_free(key);
            } else {
                repr_string(sb, v->keys[order[i]]);
            }
            sb_puts(sb, ": ");
            sorted_into(sb, v->vals[order[i]], 0, dumps);
        }
        sb_putc(sb, '}');
        free(keys);
        free(order);
        break;
    }
    case JV_ARRAY:
        sb_putc(sb, '[');
        for (i = 0; i < v->n; i++) {
            if (i)
                sb_puts(sb, ", ");
            sorted_into(sb, v->items[i], 0, dumps);
        }
        sb_putc(sb, ']');
        break;
    case JV_STRING: {
        /* json.dumps string escaping (ensure_ascii): reuse the
         * JSON writer for exactness. */
        JVal *one = jv_string(v->text);
        char *t = jv_dumps(one, 0, 1);
        sb_puts(sb, t);
        free(t);
        jv_free(one);
        break;
    }
    case JV_RAW: {
        JDValue *jd = jd_parse(v->text);
        JVal *parsed = jd ? jd_to_jv(jd) : NULL;
        if (jd)
            jd_free(jd);
        sorted_into(sb, parsed, 0, dumps);
        jv_free(parsed);
        break;
    }
    default: {
        char *t = jv_dumps(v, 0, 1);
        sb_puts(sb, t);
        free(t);
        break;
    }
    }
}

char *py_json_sorted(const JVal *value, int pairs)
{
    StrBuf sb;
    sb_init(&sb);
    sorted_into(&sb, value, pairs, 0);
    return sb.buf ? sb.buf : xstrdup("");
}

/* json.dumps(..., sort_keys=True) spelling: object keys use JSON
 * string escaping instead of the Python repr spelling. */
char *py_json_sorted_dumps(const JVal *value, int pairs)
{
    StrBuf sb;
    sb_init(&sb);
    sorted_into(&sb, value, pairs, 1);
    return sb.buf ? sb.buf : xstrdup("");
}

/* ---------------------------------------------------------------- */
/* JDValue -> JVal conversion (parameter pair lists).               */
/* ---------------------------------------------------------------- */

JVal *jd_to_jv(const JDValue *jd)
{
    size_t i;
    if (!jd)
        return jv_null();
    switch (jd->type) {
    case JD_NULL:
        return jv_null();
    case JD_BOOL:
        return jv_bool(jd->integer != 0);
    case JD_INT:
        return jv_int(jd->integer);
    case JD_DOUBLE:
        return jv_double(jd->number);
    case JD_STRING:
        return jv_string(jd->string ? jd->string : "");
    case JD_ARRAY: {
        JVal *arr = jv_array();
        for (i = 0; i < jd->count; i++)
            jv_push(arr, jd_to_jv(jd->items[i]));
        return arr;
    }
    }
    return jv_null();
}

/* Deep-convert a parsed JSON document, turning pair-list objects
 * into JV_OBJECTs (jd_parse represents objects as pair arrays and
 * flags them is_object, which also settles empty containers). */
JVal *jd_obj_to_jv(const JDValue *jd)
{
    size_t i;
    if (!jd)
        return jv_null();
    if (jd->type == JD_ARRAY && jd->is_object) {
        JVal *obj = jv_object();
        for (i = 0; i < jd->count; i++)
            jv_set(obj, jd->items[i]->items[0]->string,
                   jd_obj_to_jv(jd->items[i]->items[1]));
        return obj;
    }
    if (jd->type == JD_ARRAY) {
        JVal *arr = jv_array();
        for (i = 0; i < jd->count; i++)
            jv_push(arr, jd_obj_to_jv(jd->items[i]));
        return arr;
    }
    return jd_to_jv(jd);
}

static JVal *params_from_json(const char *text)
{
    JDValue *jd;
    JVal *out;
    if (!text)
        return jv_array();
    jd = jd_parse(text);
    if (!jd)
        return jv_array();
    out = jd_to_jv(jd);
    jd_free(jd);
    return out;
}

/* ---------------------------------------------------------------- */
/* From the native Builder.                                         */
/* ---------------------------------------------------------------- */

static void push_pitch(BUnit *u, long long sample, int has, double v)
{
    GROW(u->pitch, u->n_pitch, u->cap_pitch);
    u->pitch[u->n_pitch].sample = sample;
    u->pitch[u->n_pitch].has = has;
    u->pitch[u->n_pitch].v = v;
    u->n_pitch++;
}

static void push_volume(BUnit *u, long long sample, JVal *value)
{
    GROW(u->volume, u->n_volume, u->cap_volume);
    u->volume[u->n_volume].sample = sample;
    u->volume[u->n_volume].value = value;
    u->n_volume++;
}

static void push_voice(BUnit *u, long long sample, const char *voice_id)
{
    GROW(u->voice, u->n_voice, u->cap_voice);
    u->voice[u->n_voice].sample = sample;
    u->voice[u->n_voice].voice_id = xstrdup(voice_id);
    u->n_voice++;
}

BPerf *bperf_from_builder(const Builder *b, const char *source_sha256,
                          int has_song_loop, long long song_loop_sample)
{
    BPerf *perf = xmalloc(sizeof *perf);
    size_t i, j;
    bperf_init(perf);
    free(perf->source_sha256);
    perf->source_sha256 = xstrdup(source_sha256 ? source_sha256 : "");
    perf->end_sample = (long long)b->end_sample;
    perf->has_song_loop = has_song_loop;
    perf->song_loop_sample = song_loop_sample;
    for (i = 0; i < b->n_devices; i++) {
        const Device *d = &b->devices[i];
        BDevice *out;
        GROW(perf->devices, perf->n_devices, perf->cap_devices);
        out = &perf->devices[perf->n_devices++];
        out->device_id = xstrdup(d->device_id);
        out->chip = xstrdup(d->chip);
        out->instance = d->instance;
        out->clock_hz = (long long)d->clock_hz;
        out->parameters = params_from_json(d->params_json);
    }
    for (i = 0; i < b->n_voices; i++) {
        const Voice *v = &b->voices[i];
        BVoice *out;
        GROW(perf->voices, perf->n_voices, perf->cap_voices);
        out = &perf->voices[perf->n_voices++];
        out->voice_id = xstrdup(v->voice_id);
        out->device = v->device;
        out->section = xstrdup(v->section);
        out->parameters = params_from_json(v->params_json);
    }
    for (i = 0; i < b->n_units; i++) {
        const Unit *u = &b->units[i];
        BUnit *out;
        GROW(perf->units, perf->n_units, perf->cap_units);
        out = &perf->units[perf->n_units++];
        memset(out, 0, sizeof *out);
        out->unit_id = xstrdup(u->unit_id);
        out->device = u->device;
        out->section = xstrdup(u->section ? u->section : "fm");
        out->channel = u->channel;
        out->start = (long long)u->start;
        out->end = (long long)u->end;
        out->role = xstrdup(u->role ? u->role : "melody");
        out->parameters = params_from_json(u->params_json);
        for (j = 0; j < u->pitch.n; j++)
            push_pitch(out, (long long)u->pitch.v[j].sample,
                       u->pitch.v[j].has, u->pitch.v[j].v);
        if (u->volume_json) {
            JDValue *jd = jd_parse(u->volume_json);
            if (jd && jd->type == JD_ARRAY) {
                for (j = 0; j < jd->count; j++) {
                    const JDValue *pt = jd->items[j];
                    if (pt->type == JD_ARRAY && pt->count >= 2)
                        push_volume(out, jd_int(pt->items[0], 0),
                                    jd_to_jv(pt->items[1]));
                }
            }
            if (jd)
                jd_free(jd);
        } else {
            for (j = 0; j < u->volume.n; j++) {
                const IPt *pt = &u->volume.v[j];
                push_volume(out, (long long)pt->sample,
                            pt->has ? jv_int(pt->v) : jv_null());
            }
        }
        for (j = 0; j < u->voice.n; j++) {
            int vi = u->voice.v[j].voice;
            push_voice(out, (long long)u->voice.v[j].sample,
                       vi >= 0 && (size_t)vi < b->n_voices
                           ? b->voices[vi].voice_id
                           : "");
        }
        if (u->source_indices_json) {
            JDValue *jd = jd_parse(u->source_indices_json);
            if (jd && jd->type == JD_ARRAY) {
                for (j = 0; j < jd->count; j++) {
                    GROW(out->source_indices, out->n_indices,
                         out->cap_indices);
                    out->source_indices[out->n_indices++] =
                        (long)jd_int(jd->items[j], 0);
                }
            }
            if (jd)
                jd_free(jd);
        }
    }
    {
        size_t *seen = calloc(b->n_devices ? b->n_devices : 1,
                              sizeof(size_t));
        for (i = 0; i < b->n_percs; i++) {
            const Perc *p = &b->percs[i];
            BPerc *out;
            char id[200], inst[24];
            GROW(perf->percs, perf->n_percs, perf->cap_percs);
            out = &perf->percs[perf->n_percs++];
            memset(out, 0, sizeof *out);
            snprintf(id, sizeof id, "%s:rhythm:%zu",
                     b->devices[p->device].device_id, seen[p->device]++);
            snprintf(inst, sizeof inst, "%d", p->instrument);
            out->event_id = xstrdup(id);
            out->device = p->device;
            out->instrument_id = xstrdup(inst);
            out->family = xstrdup(p->family);
            out->start = (long long)p->start;
            out->has_stop = p->has_stop;
            out->stop = (long long)p->stop;
            out->observed = 1;
            out->parameters = params_from_json(p->params_json);
        }
        free(seen);
    }
    for (i = 0; i < b->n_controls; i++) {
        const Control *c = &b->controls[i];
        BControl *out;
        GROW(perf->controls, perf->n_controls, perf->cap_controls);
        out = &perf->controls[perf->n_controls++];
        memset(out, 0, sizeof *out);
        out->device = c->device;
        out->control_id = xstrdup(c->control_id);
        out->source_event_id = c->source_event_id;
        out->sample = (long long)c->sample;
        out->order = c->order;
        out->kind = xstrdup(c->kind);
        out->parameters = params_from_json(c->params_json);
    }
    for (i = 0; i < b->n_packets; i++) {
        GROW(perf->packet_chips, perf->n_packet_chips,
             perf->cap_packet_chips);
        perf->packet_chips[perf->n_packet_chips++] =
            xstrdup(b->packets[i].chip);
    }
    /* build_native_performance sorts devices by device_id; the
     * blueprint consumers iterate in that order.  Remap indices. */
    {
        size_t n = perf->n_devices, a, b2;
        size_t *order = xmalloc((n ? n : 1) * sizeof *order);
        int *remap = xmalloc((n ? n : 1) * sizeof *remap);
        BDevice *sorted = xmalloc((n ? n : 1) * sizeof *sorted);
        for (a = 0; a < n; a++)
            order[a] = a;
        for (a = 1; a < n; a++) {
            size_t tmp = order[a];
            b2 = a;
            while (b2 > 0 &&
                   strcmp(perf->devices[order[b2 - 1]].device_id,
                          perf->devices[tmp].device_id) > 0) {
                order[b2] = order[b2 - 1];
                b2--;
            }
            order[b2] = tmp;
        }
        for (a = 0; a < n; a++) {
            remap[order[a]] = (int)a;
            sorted[a] = perf->devices[order[a]];
        }
        memcpy(perf->devices, sorted, n * sizeof *sorted);
        for (a = 0; a < perf->n_units; a++)
            perf->units[a].device = remap[perf->units[a].device];
        for (a = 0; a < perf->n_voices; a++)
            perf->voices[a].device = remap[perf->voices[a].device];
        for (a = 0; a < perf->n_percs; a++)
            perf->percs[a].device = remap[perf->percs[a].device];
        for (a = 0; a < perf->n_controls; a++)
            perf->controls[a].device = remap[perf->controls[a].device];
        free(order);
        free(remap);
        free(sorted);
    }
    return perf;
}

/* ---------------------------------------------------------------- */
/* _legacy_performance(plan) of py/musical_blueprint.py.            */
/* ---------------------------------------------------------------- */

typedef struct {
    const PlanControl **v;
    size_t n, cap;
} CtlVec;

static void ctl_push(CtlVec *vec, const PlanControl *c)
{
    GROW(vec->v, vec->n, vec->cap);
    vec->v[vec->n++] = c;
}

static int ctl_cmp(const void *a, const void *b)
{
    const PlanControl *ca = *(const PlanControl *const *)a;
    const PlanControl *cb = *(const PlanControl *const *)b;
    if (ca->sample != cb->sample)
        return ca->sample < cb->sample ? -1 : 1;
    if (ca->order != cb->order)
        return ca->order < cb->order ? -1 : 1;
    return 0;
}

static long clock_of(const Plan *plan, const char *chip, long fallback)
{
    size_t i;
    for (i = 0; i < plan->n_clocks; i++)
        if (strcmp(plan->clock_chips[i], chip) == 0)
            return plan->clock_hz[i];
    return fallback;
}

static int legacy_device(BPerf *perf, const Plan *plan, const char *chip)
{
    char id[160];
    BDevice *d;
    int idx;
    snprintf(id, sizeof id, "%s:0", chip);
    idx = bperf_device_index(perf, id);
    if (idx >= 0)
        return idx;
    GROW(perf->devices, perf->n_devices, perf->cap_devices);
    idx = (int)perf->n_devices++;
    d = &perf->devices[idx];
    d->device_id = xstrdup(id);
    d->chip = xstrdup(chip);
    d->instance = 0;
    d->clock_hz = clock_of(plan, chip, 1789773);
    d->parameters = jv_array();
    return idx;
}

/* The current tuple state tracked across a unit's controls. */
typedef struct {
    const long *pitch;      /* NULL = None */
    size_t n_pitch;
    int inst_present;
    long inst;
    int vol_present;
    long vol;
} LegacyCurrent;

/* Python repr of the voice parameter tuple, for the sha256
 * identity: (('instrument', 0), ('patch', (None, ...))) shape. */
static char *legacy_params_repr(const JVal *params)
{
    StrBuf sb;
    size_t i;
    sb_init(&sb);
    sb_putc(&sb, '(');
    for (i = 0; i < params->n; i++) {
        const JVal *pair = params->items[i];
        const JVal *key = pair->items[0];
        const JVal *value = pair->items[1];
        if (i)
            sb_puts(&sb, ", ");
        sb_putc(&sb, '(');
        {
            JVal *k = jv_string(key->text);
            char *r = py_repr(k);
            sb_puts(&sb, r);
            free(r);
            jv_free(k);
        }
        sb_puts(&sb, ", ");
        if (value->kind == JV_ARRAY && key->kind == JV_STRING &&
            strcmp(key->text, "patch") == 0) {
            size_t j;
            sb_putc(&sb, '(');
            for (j = 0; j < value->n; j++) {
                char *r;
                if (j)
                    sb_puts(&sb, ", ");
                r = py_repr(value->items[j]);
                sb_puts(&sb, r);
                free(r);
            }
            if (value->n == 1)
                sb_putc(&sb, ',');
            sb_putc(&sb, ')');
        } else {
            char *r = py_repr(value);
            sb_puts(&sb, r);
            free(r);
        }
        sb_putc(&sb, ')');
    }
    if (params->n == 1)
        sb_putc(&sb, ',');
    sb_putc(&sb, ')');
    return sb.buf ? sb.buf : xstrdup("");
}

static const char *legacy_voice(BPerf *perf, int device, const char *section,
                                const char *chip,
                                const LegacyCurrent *current,
                                const PlanUnit *original,
                                const PlanControl **ordered, size_t n_ordered,
                                long long at)
{
    JVal *params = jv_array();
    char id[512];
    const BVoice *existing;
    if (strcmp(chip, "opll") == 0) {
        JVal *pair = jv_array();
        jv_push(pair, jv_string("instrument"));
        jv_push(pair, current->inst_present ? jv_int(current->inst)
                                            : jv_null());
        jv_push(params, pair);
        if (current->inst_present && current->inst == 0) {
            JVal *patch = jv_array();
            JVal *ppair = jv_array();
            int vals[8];
            int has[8] = {0, 0, 0, 0, 0, 0, 0, 0};
            size_t i;
            int j;
            memset(vals, 0, sizeof vals);
            for (i = 0; i < n_ordered; i++) {
                const PlanControl *c = ordered[i];
                if (c->sample > at)
                    break;
                if (strcmp(c->chip, "opll") == 0 &&
                    strcmp(c->kind, "patch_write") == 0 &&
                    c->n_value >= 2 && c->value[0] >= 0 &&
                    c->value[0] < 8) {
                    vals[c->value[0]] = (int)c->value[1];
                    has[c->value[0]] = 1;
                }
            }
            for (j = 0; j < 8; j++)
                jv_push(patch, has[j] ? jv_int(vals[j]) : jv_null());
            jv_push(ppair, jv_string("patch"));
            jv_push(ppair, patch);
            jv_push(params, ppair);
        }
    } else if (strcmp(chip, "scc") == 0) {
        const JVal *wid = bperf_param(original->parameters, "waveform_id");
        const JVal *whex = bperf_param(original->parameters, "waveform_hex");
        JVal *pair = jv_array();
        jv_push(pair, jv_string("waveform_id"));
        jv_push(pair, wid ? jv_clone(wid) : jv_null());
        jv_push(params, pair);
        pair = jv_array();
        jv_push(pair, jv_string("waveform_hex"));
        jv_push(pair, whex ? jv_clone(whex) : jv_null());
        jv_push(params, pair);
    } else {
        const JVal *mode = bperf_param(original->parameters, "mode");
        JVal *pair = jv_array();
        jv_push(pair, jv_string("mode"));
        jv_push(pair, mode ? jv_clone(mode) : jv_int(1));
        jv_push(params, pair);
    }
    {
        char *repr = legacy_params_repr(params);
        Sha256 sha;
        uint8_t digest[32];
        char hex[65];
        static const char hexd[] = "0123456789abcdef";
        int j;
        sha256_init(&sha);
        sha256_update(&sha, (const uint8_t *)repr, strlen(repr));
        sha256_final(&sha, digest);
        for (j = 0; j < 32; j++) {
            hex[2 * j] = hexd[digest[j] >> 4];
            hex[2 * j + 1] = hexd[digest[j] & 15];
        }
        hex[64] = 0;
        free(repr);
        snprintf(id, sizeof id, "%s:voice:%.12s",
                 perf->devices[device].device_id, hex);
    }
    existing = bperf_voice(perf, id);
    if (existing) {
        jv_free(params);
        return existing->voice_id;
    }
    {
        BVoice *v;
        GROW(perf->voices, perf->n_voices, perf->cap_voices);
        v = &perf->voices[perf->n_voices++];
        v->voice_id = xstrdup(id);
        v->device = device;
        v->section = xstrdup(section);
        v->parameters = params;
        return v->voice_id;
    }
}

static int legacy_frequency(const char *chip, const LegacyCurrent *current,
                            const Plan *plan, double *out)
{
    long clock;
    if (!current->pitch)
        return 0;
    if (strcmp(chip, "opll") == 0) {
        long fnum = current->n_pitch > 0 ? current->pitch[0] : 0;
        long block = current->n_pitch > 1 ? current->pitch[1] : 0;
        if (!fnum)
            return 0;
        *out = ldexp(49716.0 * (double)fnum, (int)block - 19);
        return 1;
    }
    {
        long period = current->n_pitch > 0 ? current->pitch[0] : 0;
        int is_scc = strcmp(chip, "scc") == 0;
        long denom;
        if (!period && !is_scc)
            return 0;
        denom = period + (is_scc ? 1 : 0);
        if (denom < 1)
            denom = 1;
        clock = clock_of(plan, chip, 1789773);
        *out = (double)clock / (16.0 * (double)denom);
        return 1;
    }
}

typedef struct {
    BPitchPt *pitch; size_t n_pitch, cap_pitch;
    BVolPt *volume; size_t n_volume, cap_volume;
} LegacyCurves;

static void legacy_close(BPerf *perf, const Plan *plan, int device,
                         const char *section, const PlanUnit *original,
                         long long start, long long stop,
                         LegacyCurves *curves, const char *selected_voice,
                         const LegacyCurrent *current,
                         const PlanControl **ordered, size_t n_ordered,
                         long piece)
{
    BUnit *u;
    (void)plan;
    const JVal *mode;
    size_t i;
    if (stop <= start) {
        for (i = 0; i < curves->n_volume; i++)
            jv_free(curves->volume[i].value);
        curves->n_volume = 0;
        curves->n_pitch = 0;
        return;
    }
    GROW(perf->units, perf->n_units, perf->cap_units);
    u = &perf->units[perf->n_units++];
    memset(u, 0, sizeof *u);
    {
        char suffix[40];
        StrBuf sb;
        sb_init(&sb);
        sb_puts(&sb, original->unit_id);
        if (piece) {
            snprintf(suffix, sizeof suffix, ":attack%lld", (long long)piece);
            sb_puts(&sb, suffix);
        }
        u->unit_id = sb.buf ? sb.buf : xstrdup("");
    }
    u->device = device;
    u->section = xstrdup(section);
    u->channel = original->channel;
    u->start = start;
    u->end = stop;
    u->pitch = curves->pitch;
    u->n_pitch = curves->n_pitch;
    u->cap_pitch = curves->cap_pitch;
    u->volume = curves->volume;
    u->n_volume = curves->n_volume;
    u->cap_volume = curves->cap_volume;
    curves->pitch = NULL;
    curves->volume = NULL;
    curves->n_pitch = curves->n_volume = 0;
    curves->cap_pitch = curves->cap_volume = 0;
    if (!selected_voice)
        selected_voice = legacy_voice(perf, device, section,
                                      original->chip, current, original,
                                      ordered, n_ordered, start);
    push_voice(u, start, selected_voice);
    for (i = 0; i < original->n_indices; i++) {
        GROW(u->source_indices, u->n_indices, u->cap_indices);
        u->source_indices[u->n_indices++] = original->source_indices[i];
    }
    mode = bperf_param(original->parameters, "mode");
    u->role = xstrdup(strcmp(original->chip, "psg") == 0 && mode &&
                              mode->kind == JV_INT && mode->integer == 2
                          ? "noise"
                          : "melody");
    {
        JVal *params = jv_array();
        JVal *pair = jv_array();
        JVal *ids = jv_array();
        jv_push(pair, jv_string("legacy_unit_ids"));
        jv_push(ids, jv_string(original->unit_id));
        jv_push(pair, ids);
        jv_push(params, pair);
        pair = jv_array();
        ids = jv_array();
        jv_push(pair, jv_string("source_gate_ids"));
        for (i = 0; i < original->n_gate_ids; i++)
            jv_push(ids, jv_string(original->gate_ids[i]));
        jv_push(pair, ids);
        jv_push(params, pair);
        u->parameters = params;
    }
}

BPerf *bperf_from_plan(const Plan *plan)
{
    BPerf *perf = xmalloc(sizeof *perf);
    CtlVec ordered = {NULL, 0, 0};
    size_t i, j;
    bperf_init(perf);
    free(perf->source_sha256);
    {
        const JVal *sha = plan_meta_get(plan, "source_sha256");
        perf->source_sha256 =
            xstrdup(sha && sha->kind == JV_STRING ? sha->text : "");
    }
    perf->end_sample = plan->end_sample;
    for (i = 0; i < plan->n_controls; i++)
        ctl_push(&ordered, &plan->controls[i]);
    if (ordered.n)
        qsort(ordered.v, ordered.n, sizeof *ordered.v, ctl_cmp);
    /* by_channel groups are implicit: rows are filtered per unit
     * from the ordered list. */
    for (i = 0; i < plan->n_units; i++) {
        const PlanUnit *original = &plan->units[i];
        const char *chip = original->chip;
        const char *section;
        int device;
        LegacyCurrent current;
        LegacyCurves curves;
        const char *selected_voice = NULL;
        int active = 1;
        long long start = original->start_sample;
        long piece = 0;
        CtlVec events = {NULL, 0, 0};
        size_t epos = 0;
        if (original->rest || original->end_sample <= original->start_sample ||
            (original->articulation &&
             strcmp(original->articulation, "inferred_percussion") == 0))
            continue;
        section = strcmp(chip, "opll") == 0 ? "fm"
                  : strcmp(chip, "psg") == 0 ? "tone"
                  : strcmp(chip, "scc") == 0 ? "wave"
                                             : "tone";
        device = legacy_device(perf, plan, chip);
        memset(&current, 0, sizeof current);
        for (j = 0; j < ordered.n; j++) {
            const PlanControl *c = ordered.v[j];
            if (strcmp(c->chip, chip) != 0 || !c->has_channel ||
                c->channel != original->channel)
                continue;
            if (c->sample < original->start_sample &&
                (strcmp(c->kind, "pitch") == 0 ||
                 strcmp(c->kind, "instrument") == 0 ||
                 strcmp(c->kind, "volume") == 0)) {
                if (strcmp(c->kind, "pitch") == 0) {
                    current.pitch = c->value;
                    current.n_pitch = c->n_value;
                } else if (strcmp(c->kind, "instrument") == 0) {
                    current.inst_present = c->n_value > 0;
                    current.inst = c->n_value ? c->value[0] : 0;
                } else {
                    current.vol_present = c->n_value > 0;
                    current.vol = c->n_value ? c->value[0] : 0;
                }
            }
            if (c->sample >= original->start_sample &&
                c->sample < original->end_sample &&
                (!c->unit_id || strcmp(c->unit_id, original->unit_id) == 0))
                ctl_push(&events, c);
        }
        /* The pre-unit scan above must run before `current` is
         * reset; it already has been (initialised at declaration
         * in Python as fresh Nones before this loop).  Events were
         * collected in ordered order. */
        memset(&curves, 0, sizeof curves);
        for (;;) {
            long long at;
            int incoming, off_seen = 0;
            size_t gstart, gend;
            if (epos == 0)
                at = original->start_sample;
            else {
                /* subsequent distinct event samples */
                size_t k = epos;
                if (k >= events.n)
                    break;
                at = events.v[k]->sample;
            }
            gstart = epos;
            while (epos < events.n && events.v[epos]->sample == at)
                epos++;
            gend = epos;
            if (gstart == 0 && at != original->start_sample) {
                /* events before the unit start cannot occur (they
                 * were filtered), so this is unreachable. */
            }
            incoming = active;
            for (j = gstart; j < gend; j++) {
                const PlanControl *c = events.v[j];
                if (strcmp(c->kind, "pitch") == 0) {
                    current.pitch = c->value;
                    current.n_pitch = c->n_value;
                } else if (strcmp(c->kind, "instrument") == 0) {
                    current.inst_present = c->n_value > 0;
                    current.inst = c->n_value ? c->value[0] : 0;
                } else if (strcmp(c->kind, "volume") == 0) {
                    current.vol_present = c->n_value > 0;
                    current.vol = c->n_value ? c->value[0] : 0;
                } else if (strcmp(c->kind, "gate") == 0) {
                    if (c->n_value == 1 && c->value[0] == 0)
                        off_seen = 1;
                    active = c->n_value > 0 && c->value[0] != 0;
                }
            }
            if (incoming && (!active || (off_seen && at > start)))
                legacy_close(perf, plan, device, section, original,
                             start, at, &curves, selected_voice,
                             &current, ordered.v, ordered.n, piece);
            if (active && (!incoming || (off_seen && at > start))) {
                piece++;
                start = at;
                curves.n_pitch = 0;
                for (j = 0; j < curves.n_volume; j++)
                    jv_free(curves.volume[j].value);
                curves.n_volume = 0;
                selected_voice = legacy_voice(
                    perf, device, section, chip, &current, original,
                    ordered.v, ordered.n, at);
            }
            if (active) {
                double freq = 0;
                int has_freq;
                if (!selected_voice)
                    selected_voice = legacy_voice(
                        perf, device, section, chip, &current, original,
                        ordered.v, ordered.n, at);
                has_freq = legacy_frequency(chip, &current, plan, &freq);
                if (curves.n_pitch == 0 ||
                    curves.pitch[curves.n_pitch - 1].has != has_freq ||
                    (has_freq &&
                     curves.pitch[curves.n_pitch - 1].v != freq)) {
                    GROW(curves.pitch, curves.n_pitch, curves.cap_pitch);
                    curves.pitch[curves.n_pitch].sample = at;
                    curves.pitch[curves.n_pitch].has = has_freq;
                    curves.pitch[curves.n_pitch].v = freq;
                    curves.n_pitch++;
                }
                if (curves.n_volume == 0 ||
                    curves.volume[curves.n_volume - 1].value->kind !=
                        (current.vol_present ? JV_INT : JV_NULL) ||
                    (current.vol_present &&
                     curves.volume[curves.n_volume - 1].value->integer !=
                         current.vol)) {
                    GROW(curves.volume, curves.n_volume,
                         curves.cap_volume);
                    curves.volume[curves.n_volume].sample = at;
                    curves.volume[curves.n_volume].value =
                        current.vol_present ? jv_int(current.vol)
                                            : jv_null();
                    curves.n_volume++;
                }
            }
            if (epos >= events.n && gstart != 0)
                break;
            if (epos >= events.n && gstart == 0 && events.n == 0)
                break;
            if (epos >= events.n)
                break;
        }
        free(events.v);
        if (active)
            legacy_close(perf, plan, device, section, original, start,
                         original->end_sample, &curves, selected_voice,
                         &current, ordered.v, ordered.n, piece);
        free(curves.pitch);
        for (j = 0; j < curves.n_volume; j++)
            jv_free(curves.volume[j].value);
        free(curves.volume);
    }
    /* Merge adjacent partitions sharing gate evidence. */
    {
        /* observed gate-off edges */
        typedef struct { const char *chip; long channel; long long sample; } Edge;
        Edge *edges = NULL;
        size_t n_edges = 0, cap_edges = 0;
        for (i = 0; i < ordered.n; i++) {
            const PlanControl *c = ordered.v[i];
            if (strcmp(c->kind, "gate") == 0 && c->n_value == 1 &&
                c->value[0] == 0 && c->origin &&
                strncmp(c->origin, "observed_", 9) == 0) {
                GROW(edges, n_edges, cap_edges);
                edges[n_edges].chip = c->chip;
                edges[n_edges].channel = c->channel;
                edges[n_edges].sample = c->sample;
                n_edges++;
            }
        }
        /* stable sort units by (device_id, section, channel, start) */
        {
            size_t a, b;
            for (a = 1; a < perf->n_units; a++) {
                BUnit tmp = perf->units[a];
                const char *ta = perf->devices[tmp.device].device_id;
                b = a;
                while (b > 0) {
                    BUnit *prev = &perf->units[b - 1];
                    const char *tp = perf->devices[prev->device].device_id;
                    int cmp = strcmp(tp, ta);
                    if (cmp == 0)
                        cmp = strcmp(prev->section, tmp.section);
                    if (cmp == 0)
                        cmp = prev->channel < tmp.channel ? -1
                                : prev->channel > tmp.channel ? 1 : 0;
                    if (cmp == 0)
                        cmp = prev->start < tmp.start ? -1
                                : prev->start > tmp.start ? 1 : 0;
                    if (cmp <= 0)
                        break;
                    perf->units[b] = perf->units[b - 1];
                    b--;
                }
                perf->units[b] = tmp;
            }
        }
        {
            size_t out = 0;
            for (i = 0; i < perf->n_units; i++) {
                BUnit *unit = &perf->units[i];
                int merged = 0;
                if (out > 0) {
                    BUnit *prev = &perf->units[out - 1];
                    const JVal *ag = bperf_param(prev->parameters,
                                                 "source_gate_ids");
                    const JVal *bg = bperf_param(unit->parameters,
                                                 "source_gate_ids");
                    int shared = 0;
                    int source_edge = 0;
                    if (ag && bg) {
                        size_t x, y;
                        for (x = 0; x < ag->n && !shared; x++)
                            for (y = 0; y < bg->n; y++)
                                if (ag->items[x]->kind == JV_STRING &&
                                    bg->items[y]->kind == JV_STRING &&
                                    strcmp(ag->items[x]->text,
                                           bg->items[y]->text) == 0)
                                    shared = 1;
                    }
                    for (j = 0; j < n_edges; j++) {
                        if (edges[j].sample == unit->start &&
                            strcmp(edges[j].chip,
                                   perf->devices[unit->device].chip) == 0 &&
                            edges[j].channel == unit->channel)
                            source_edge = 1;
                    }
                    if (prev->device == unit->device &&
                        strcmp(prev->section, unit->section) == 0 &&
                        prev->channel == unit->channel &&
                        prev->end == unit->start && shared &&
                        !source_edge) {
                        const JVal *al = bperf_param(prev->parameters,
                                                     "legacy_unit_ids");
                        const JVal *bl = bperf_param(unit->parameters,
                                                     "legacy_unit_ids");
                        JVal *params = jv_array();
                        JVal *pair = jv_array();
                        JVal *ids = jv_array();
                        size_t x;
                        prev->end = unit->end;
                        for (x = 0; x < unit->n_pitch; x++)
                            push_pitch(prev, unit->pitch[x].sample,
                                       unit->pitch[x].has,
                                       unit->pitch[x].v);
                        for (x = 0; x < unit->n_volume; x++)
                            push_volume(prev, unit->volume[x].sample,
                                        jv_clone(unit->volume[x].value));
                        for (x = 0; x < unit->n_voice; x++)
                            push_voice(prev, unit->voice[x].sample,
                                       unit->voice[x].voice_id);
                        for (x = 0; x < unit->n_indices; x++) {
                            GROW(prev->source_indices, prev->n_indices,
                                 prev->cap_indices);
                            prev->source_indices[prev->n_indices++] =
                                unit->source_indices[x];
                        }
                        jv_push(pair, jv_string("legacy_unit_ids"));
                        if (al)
                            for (x = 0; x < al->n; x++)
                                jv_push(ids, jv_clone(al->items[x]));
                        if (bl)
                            for (x = 0; x < bl->n; x++)
                                jv_push(ids, jv_clone(bl->items[x]));
                        jv_push(pair, ids);
                        jv_push(params, pair);
                        pair = jv_array();
                        ids = jv_array();
                        jv_push(pair, jv_string("source_gate_ids"));
                        if (ag)
                            for (x = 0; x < ag->n; x++)
                                jv_push(ids, jv_clone(ag->items[x]));
                        if (bg)
                            for (x = 0; x < bg->n; x++) {
                                int dup = 0;
                                size_t y;
                                for (y = 0; y < ids->n; y++)
                                    if (ids->items[y]->kind == JV_STRING &&
                                        bg->items[x]->kind == JV_STRING &&
                                        strcmp(ids->items[y]->text,
                                               bg->items[x]->text) == 0)
                                        dup = 1;
                                if (!dup)
                                    jv_push(ids, jv_clone(bg->items[x]));
                            }
                        jv_push(pair, ids);
                        jv_push(params, pair);
                        jv_free(prev->parameters);
                        prev->parameters = params;
                        merged = 1;
                    }
                }
                if (merged) {
                    unit_clear(unit);
                } else {
                    if (out != i)
                        perf->units[out] = *unit;
                    out++;
                }
            }
            perf->n_units = out;
        }
        free(edges);
    }
    /* Percussion from ordered controls. */
    {
        static const struct { int bit; const char *family; } bits[] = {
            {16, "BD"}, {8, "SD"}, {4, "TOM"}, {2, "CYM"}, {1, "HH"}};
        static const char *families[] = {"BD", "SD", "TOM", "CYM", "HH"};
        long source_mask = 0;
        struct { int bit; long index; } held[5];
        size_t n_held = 0;
        typedef struct { char *id; long index; } Overlay;
        Overlay *overlay = NULL;
        size_t n_overlay = 0, cap_overlay = 0;
        for (i = 0; i < ordered.n; i++) {
            const PlanControl *c = ordered.v[i];
            if (strcmp(c->chip, "opll") != 0)
                continue;
            if (strcmp(c->kind, "rhythm_register") == 0 &&
                c->n_value >= 2 && c->value[0] == 14) {
                int device = legacy_device(perf, plan, "opll");
                long new_mask = (c->value[1] & 32) ? (c->value[1] & 31) : 0;
                int b;
                for (b = 0; b < 5; b++) {
                    int bit = bits[b].bit;
                    if ((new_mask & bit) && !(source_mask & bit)) {
                        BPerc *p;
                        char id[256];
                        snprintf(id, sizeof id, "opll:rhythm:%s:%zu",
                                 bits[b].family, perf->n_percs);
                        GROW(perf->percs, perf->n_percs, perf->cap_percs);
                        p = &perf->percs[perf->n_percs];
                        memset(p, 0, sizeof *p);
                        p->event_id = xstrdup(id);
                        p->device = device;
                        p->instrument_id = xstrdup(bits[b].family);
                        p->family = xstrdup(bits[b].family);
                        p->start = c->sample;
                        p->observed = 1;
                        {
                            JVal *pair = jv_array();
                            p->parameters = jv_array();
                            jv_push(pair, jv_string("origin"));
                            jv_push(pair,
                                    jv_string("observed_opll_rhythm"));
                            jv_push(p->parameters, pair);
                        }
                        held[n_held].bit = bit;
                        held[n_held].index = (long)perf->n_percs;
                        n_held++;
                        perf->n_percs++;
                    } else if ((source_mask & bit) && !(new_mask & bit)) {
                        size_t h;
                        for (h = 0; h < n_held; h++)
                            if (held[h].bit == bit) {
                                perf->percs[held[h].index].has_stop = 1;
                                perf->percs[held[h].index].stop = c->sample;
                                held[h] = held[n_held - 1];
                                n_held--;
                                break;
                            }
                    }
                }
                source_mask = new_mask;
            } else if (strcmp(c->kind, "percussion") == 0 &&
                       c->n_value >= 3) {
                int device = legacy_device(perf, plan, "opll");
                long instrument = c->value[0];
                int enabled = c->value[2] != 0;
                const char *family =
                    instrument >= 0 && instrument < 5
                        ? families[instrument]
                        : "BD";
                char idbuf[512];
                const char *identity = c->unit_id;
                if (!identity) {
                    snprintf(idbuf, sizeof idbuf, "opll:inferred:%s:%lld",
                             family,
                             c->has_source_sample ? c->source_sample : 0);
                    identity = idbuf;
                }
                if (enabled) {
                    BPerc *p;
                    GROW(perf->percs, perf->n_percs, perf->cap_percs);
                    p = &perf->percs[perf->n_percs];
                    memset(p, 0, sizeof *p);
                    p->event_id = xstrdup(identity);
                    p->device = device;
                    p->instrument_id = xstrdup(family);
                    p->family = xstrdup(family);
                    p->start = c->sample;
                    p->observed = 0;
                    {
                        JVal *pair = jv_array();
                        p->parameters = jv_array();
                        jv_push(pair, jv_string("origin"));
                        jv_push(pair, jv_string("inferred_percussion"));
                        jv_push(p->parameters, pair);
                    }
                    GROW(overlay, n_overlay, cap_overlay);
                    overlay[n_overlay].id = xstrdup(identity);
                    overlay[n_overlay].index = (long)perf->n_percs;
                    n_overlay++;
                    perf->n_percs++;
                } else {
                    size_t h;
                    for (h = 0; h < n_overlay; h++)
                        if (strcmp(overlay[h].id, identity) == 0) {
                            perf->percs[overlay[h].index].has_stop = 1;
                            perf->percs[overlay[h].index].stop = c->sample;
                            free(overlay[h].id);
                            overlay[h] = overlay[n_overlay - 1];
                            n_overlay--;
                            break;
                        }
                }
            }
        }
        for (i = 0; i < n_overlay; i++)
            free(overlay[i].id);
        free(overlay);
    }
    free(ordered.v);
    return perf;
}
