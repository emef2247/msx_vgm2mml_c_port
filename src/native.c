#include "native.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "opll.h"
#include "perf.h"
#include "psgscc.h"
#include "sha256.h"

#include "jsonw.h"
#include "native_internal.h"
#include "nativefm.h"
#include "nativepcm.h"
#include "nativewave.h"

#include <stdio.h>

#include "opll.h"
#include "sha256.h"

void nsb_init(NStrBuf *s)
{
    s->cap = 64;
    s->len = 0;
    s->buf = (char *)malloc(s->cap);
    s->buf[0] = '\0';
}

static void sb_grow(NStrBuf *s, size_t need)
{
    if (s->len + need + 1 > s->cap) {
        while (s->len + need + 1 > s->cap)
            s->cap *= 2;
        s->buf = (char *)realloc(s->buf, s->cap);
    }
}

void nsb_addn(NStrBuf *s, const char *p, size_t n)
{
    sb_grow(s, n);
    memcpy(s->buf + s->len, p, n);
    s->len += n;
    s->buf[s->len] = '\0';
}

void nsb_adds(NStrBuf *s, const char *p)
{
    nsb_addn(s, p, strlen(p));
}

void nsb_addc(NStrBuf *s, char c)
{
    sb_grow(s, 1);
    s->buf[s->len++] = c;
    s->buf[s->len] = '\0';
}

void nsb_addi(NStrBuf *s, long long v)
{
    char tmp[32];
    snprintf(tmp, sizeof tmp, "%lld", v);
    nsb_adds(s, tmp);
}

void nsb_add_double(NStrBuf *s, double v)
{
    char tmp[64];
    opll_fmt_double(tmp, sizeof tmp, v);
    nsb_adds(s, tmp);
}

/* Append p as a JSON string literal (Python json.dumps escaping). */
void nsb_add_json_string(NStrBuf *s, const char *p)
{
    nsb_addc(s, '"');
    for (; *p; p++) {
        unsigned char c = (unsigned char)*p;
        switch (c) {
        case '"':  nsb_adds(s, "\\\""); break;
        case '\\': nsb_adds(s, "\\\\"); break;
        case '\n': nsb_adds(s, "\\n"); break;
        case '\r': nsb_adds(s, "\\r"); break;
        case '\t': nsb_adds(s, "\\t"); break;
        case '\b': nsb_adds(s, "\\b"); break;
        case '\f': nsb_adds(s, "\\f"); break;
        default:
            if (c < 0x20) {
                char tmp[8];
                snprintf(tmp, sizeof tmp, "\\u%04x", c);
                nsb_adds(s, tmp);
            } else {
                nsb_addc(s, (char)c);
            }
        }
    }
    nsb_addc(s, '"');
}

char *nxstrdup(const char *p)
{
    size_t n = strlen(p) + 1;
    char *out = (char *)malloc(n);
    memcpy(out, p, n);
    return out;
}

void *xgrow(void *ptr, size_t *cap, size_t elem)
{
    *cap = *cap ? *cap * 2 : 16;
    return realloc(ptr, *cap * elem);
}

void pj_init(Pj *p)
{
    nsb_init(&p->sb);
    nsb_addc(&p->sb, '[');
    p->count = 0;
}

void pj_int(Pj *p, const char *name, long value)
{
    if (p->count)
        nsb_adds(&p->sb, ", ");
    nsb_addc(&p->sb, '[');
    nsb_add_json_string(&p->sb, name);
    nsb_adds(&p->sb, ", ");
    nsb_addi(&p->sb, value);
    nsb_addc(&p->sb, ']');
    p->count++;
}

void pj_none(Pj *p, const char *name)
{
    if (p->count)
        nsb_adds(&p->sb, ", ");
    nsb_addc(&p->sb, '[');
    nsb_add_json_string(&p->sb, name);
    nsb_adds(&p->sb, ", null]");
    p->count++;
}

void pj_bool(Pj *p, const char *name, int value)
{
    if (p->count)
        nsb_adds(&p->sb, ", ");
    nsb_addc(&p->sb, '[');
    nsb_add_json_string(&p->sb, name);
    nsb_adds(&p->sb, value ? ", true]" : ", false]");
    p->count++;
}

void pj_str(Pj *p, const char *name, const char *value)
{
    if (p->count)
        nsb_adds(&p->sb, ", ");
    nsb_addc(&p->sb, '[');
    nsb_add_json_string(&p->sb, name);
    nsb_adds(&p->sb, ", ");
    nsb_add_json_string(&p->sb, value);
    nsb_addc(&p->sb, ']');
    p->count++;
}

char *pj_finish(Pj *p)
{
    nsb_addc(&p->sb, ']');
    return p->sb.buf; /* ownership passes to the caller */
}

void scb_add(ScbList *l, uint64_t at, const char **reasons,
            size_t n_reasons)
{
    ScbItem *item = NULL;
    size_t i, k;
    for (i = 0; i < l->n; i++)
        if (l->v[i].at == at) {
            item = &l->v[i];
            break;
        }
    if (!item) {
        if (l->n == l->cap)
            l->v = (ScbItem *)xgrow(l->v, &l->cap, sizeof *l->v);
        item = &l->v[l->n++];
        memset(item, 0, sizeof *item);
        item->at = at;
    }
    for (k = 0; k < n_reasons; k++) {
        int seen = 0;
        for (i = 0; i < item->n_reasons; i++)
            if (strcmp(item->reasons[i], reasons[k]) == 0)
                seen = 1;
        if (seen)
            continue;
        if (item->n_reasons == item->cap_reasons)
            item->reasons = (const char **)xgrow(
                item->reasons, &item->cap_reasons,
                sizeof *item->reasons);
        item->reasons[item->n_reasons++] = reasons[k];
    }
}

static int scb_cmp(const void *a, const void *b)
{
    uint64_t x = ((const ScbItem *)a)->at, y = ((const ScbItem *)b)->at;
    return x < y ? -1 : x > y;
}

void scb_sort(ScbList *l)
{
    if (l->n > 1)
        qsort(l->v, l->n, sizeof *l->v, scb_cmp);
}

void scb_free(ScbList *l)
{
    size_t i;
    for (i = 0; i < l->n; i++)
        free(l->v[i].reasons);
    free(l->v);
    memset(l, 0, sizeof *l);
}

void pj_score_boundaries(Pj *p, const ScbList *l)
{
    size_t i, k;
    if (p->count)
        nsb_adds(&p->sb, ", ");
    nsb_adds(&p->sb, "[\"score_boundaries\", [");
    for (i = 0; i < l->n; i++) {
        if (i)
            nsb_adds(&p->sb, ", ");
        nsb_addc(&p->sb, '[');
        nsb_addi(&p->sb, (long long)l->v[i].at);
        nsb_adds(&p->sb, ", [");
        for (k = 0; k < l->v[i].n_reasons; k++) {
            if (k)
                nsb_adds(&p->sb, ", ");
            nsb_add_json_string(&p->sb, l->v[i].reasons[k]);
        }
        nsb_adds(&p->sb, "]]");
    }
    nsb_adds(&p->sb, "]]");
    p->count++;
}

void dcurve_add(DCurve *c, uint64_t sample, int has, double v)
{
    DPt *last;
    if (c->n) {
        last = &c->v[c->n - 1];
        if (last->has == has && (!has || last->v == v))
            return;
    }
    if (c->n == c->cap) {
        c->cap = c->cap ? c->cap * 2 : 8;
        c->v = (DPt *)realloc(c->v, c->cap * sizeof *c->v);
    }
    c->v[c->n].sample = sample;
    c->v[c->n].has = has;
    c->v[c->n].v = v;
    c->n++;
}

void icurve_add(ICurve *c, uint64_t sample, int has, long v)
{
    IPt *last;
    if (c->n) {
        last = &c->v[c->n - 1];
        if (last->has == has && (!has || last->v == v))
            return;
    }
    if (c->n == c->cap) {
        c->cap = c->cap ? c->cap * 2 : 8;
        c->v = (IPt *)realloc(c->v, c->cap * sizeof *c->v);
    }
    c->v[c->n].sample = sample;
    c->v[c->n].has = has;
    c->v[c->n].v = v;
    c->n++;
}

void vcurve_add(VCurve *c, uint64_t sample, int voice)
{
    if (c->n && c->v[c->n - 1].voice == voice)
        return;
    if (c->n == c->cap) {
        c->cap = c->cap ? c->cap * 2 : 8;
        c->v = (VPt *)realloc(c->v, c->cap * sizeof *c->v);
    }
    c->v[c->n].sample = sample;
    c->v[c->n].voice = voice;
    c->n++;
}

uint32_t native_field(const Builder *b, size_t off, size_t size,
                      uint32_t since)
{
    uint32_t v = 0;
    size_t i;
    if (b->version < since || off + size > b->nstart)
        return 0;
    for (i = 0; i < size; i++)
        v |= (uint32_t)b->raw[off + i] << (8 * i);
    return v;
}

/* _clock() of py/native_source_music.py: chips with a *_clock_raw
 * entry in the native_imports header use that version-gated field;
 * the rest read the raw header word at HEADER_OFFSETS bounded by
 * data_start. */
static uint32_t device_clock(const Builder *b, const char *chip,
                             int *offset_out)
{
    static const struct { const char *chip; int off; } OFFS[] = {
        {"opm", 0x30}, {"opna", 0x48}, {"opn2", 0x2C}, {"opn", 0x44},
        {"dcsg", 0x0C}, {"msm6258", 0x90}, {"msm6295", 0x98},
        {"segapcm", 0x38}, {"c140", 0xA8}, {"psg", 0x74},
        {"scc", 0x9C}, {"opll", 0x10}, {"huc6280", 0xA4},
        {"nesapu", 0x84}, {"y8950", 0x58}, {"ymf262", 0x5C},
    };
    size_t i;
    int off = 0;
    for (i = 0; i < sizeof OFFS / sizeof OFFS[0]; i++)
        if (strcmp(chip, OFFS[i].chip) == 0) {
            off = OFFS[i].off;
            break;
        }
    *offset_out = off;
    if (strcmp(chip, "opm") == 0)
        return native_field(b, 0x30, 4, 0x110);
    if (strcmp(chip, "opna") == 0)
        return native_field(b, 0x48, 4, 0x151);
    if (strcmp(chip, "opn2") == 0)
        return native_field(b, 0x2C, 4, 0x150);
    if (strcmp(chip, "opn") == 0)
        return native_field(b, 0x44, 4, 0x110);
    if (strcmp(chip, "dcsg") == 0)
        return native_field(b, 0x0C, 4, 0x100);
    if (strcmp(chip, "msm6258") == 0)
        return native_field(b, 0x90, 4, 0x161);
    if (strcmp(chip, "msm6295") == 0)
        return native_field(b, 0x98, 4, 0x161);
    if (strcmp(chip, "segapcm") == 0)
        return native_field(b, 0x38, 4, 0x151);
    if (strcmp(chip, "c140") == 0)
        return native_field(b, 0xA8, 4, 0x161);
    if (strcmp(chip, "scc") == 0)
        return native_field(b, 0x9C, 4, 0x161);
    /* opll, psg, huc6280, nesapu, y8950, ymf262: raw word bounded
     * by data_start, no version gate. */
    if ((size_t)off + 4 <= b->nstart)
        return (uint32_t)b->raw[off] | ((uint32_t)b->raw[off + 1] << 8) |
               ((uint32_t)b->raw[off + 2] << 16) |
               ((uint32_t)b->raw[off + 3] << 24);
    return 0;
}

int device_get(Builder *b, const char *chip, int instance)
{
    size_t i;
    Device *d;
    uint32_t clock;
    int offset;
    Pj pj;

    for (i = 0; i < b->n_devices; i++)
        if (b->devices[i].instance == instance &&
            strcmp(b->devices[i].chip, chip) == 0)
            return (int)i;
    if (b->n_devices == b->cap_devices)
        b->devices = (Device *)xgrow(b->devices, &b->cap_devices,
                                      sizeof *b->devices);
    d = &b->devices[b->n_devices];
    clock = device_clock(b, chip, &offset);
    d->chip = chip;
    d->instance = instance;
    d->clock_raw = clock;
    d->clock_hz = clock & 0x3FFFFFFF;
    {
        char id[48];
        snprintf(id, sizeof id, "%s:%d", chip, instance);
        d->device_id = nxstrdup(id);
    }
    pj_init(&pj);
    pj_int(&pj, "header_clock_offset", offset);
    pj_bool(&pj, "declared", clock != 0);
    if (strcmp(chip, "dcsg") == 0) {
        pj_int(&pj, "feedback", (long)native_field(b, 0x28, 2, 0x110));
        pj_int(&pj, "shift_width", (long)native_field(b, 0x2A, 1, 0x110));
        pj_int(&pj, "flags", (long)native_field(b, 0x2B, 1, 0x151));
    } else if (strcmp(chip, "c140") == 0) {
        pj_int(&pj, "chip_type", (long)native_field(b, 0x96, 1, 0x161));
    } else if (strcmp(chip, "segapcm") == 0) {
        pj_int(&pj, "interface",
               (long)native_field(b, 0x3C, 4, 0x151));
    } else if (strcmp(chip, "msm6258") == 0) {
        pj_int(&pj, "flags", (long)native_field(b, 0x94, 1, 0x161));
    }
    d->params_json = pj_finish(&pj);
    if (instance && native_field(b, 0xBC, 4, 0x170)) {
        JVal *decision = jv_array();
        jv_push(decision, jv_string("extra_chip_clock_not_interpreted"));
        jv_push(decision, jv_string(d->device_id));
        builder_decide(b, decision);
    }
    return (int)b->n_devices++;
}

void builder_decide(Builder *b, JVal *item)
{
    if (!b->decisions)
        b->decisions = jv_array();
    jv_push(b->decisions, item);
}

Packet *packet_add(Builder *b, const char *chip, int device,
                   uint64_t sample, long order, const char *hex,
                   const char *kind, long source_event_id)
{
    Packet *p;
    char id[96];
    if (b->n_packets == b->cap_packets)
        b->packets = (Packet *)xgrow(b->packets, &b->cap_packets,
                                     sizeof *b->packets);
    p = &b->packets[b->n_packets];
    memset(p, 0, sizeof *p);
    snprintf(id, sizeof id, "%s:packet:%ld", chip, order);
    p->packet_id = nxstrdup(id);
    p->device = device;
    p->chip = chip;
    p->sample = sample;
    p->order = order;
    p->command_hex = nxstrdup(hex);
    p->kind = kind;
    p->source_event_id = source_event_id;
    return &b->packets[b->n_packets++];
}

Control *control_add(Builder *b, int device, const char *section,
                            long channel, uint64_t sample, long order,
                            const char *kind, char *params_json)
{
    Control *c;
    char id[96];
    if (b->n_controls == b->cap_controls)
        b->controls = (Control *)xgrow(b->controls, &b->cap_controls,
                                        sizeof *b->controls);
    c = &b->controls[b->n_controls++];
    memset(c, 0, sizeof *c);
    snprintf(id, sizeof id, "%s:control:%ld",
             b->devices[device].device_id, order);
    c->control_id = nxstrdup(id);
    c->device = device;
    c->section = section;
    c->channel = channel;
    c->sample = sample;
    c->order = order;
    c->kind = kind;
    c->params_json = params_json;
    c->source_event_id = order;
    c->reg = -1;
    return c;
}

/* ------------------------------------------------------------------ */
/* Control decoders (py/native_registers.py). The register value an  */
/* OPLL control carries is recovered in Python through               */
/* encode_control, which for every OPLL recipe is the identity on    */
/* the data byte; the C decoder keeps the byte directly.             */
/* ------------------------------------------------------------------ */

static void decode_opll(Builder *b, int device, int reg, int data,
                        uint64_t sample, long order)
{
    Pj pj;
    const char *section, *kind;
    long channel = -1;
    Control *c;

    pj_init(&pj);
    pj_int(&pj, "register", reg);
    pj_int(&pj, "port", 0);
    if (reg >= 0x10 && reg <= 0x18) {
        kind = "opll_pitch_low"; section = "fm"; channel = reg - 0x10;
        pj_int(&pj, "fnum_low", data);
        pj_int(&pj, "reserved", 0);
    } else if (reg >= 0x20 && reg <= 0x28) {
        kind = "opll_pitch_high"; section = "fm"; channel = reg - 0x20;
        pj_int(&pj, "fnum_high", data & 1);
        pj_int(&pj, "block", (data & 14) >> 1);
        pj_int(&pj, "key_on", (data & 16) >> 4);
        pj_int(&pj, "sustain", (data & 32) >> 5);
        pj_int(&pj, "reserved", data & 0xC0);
    } else if (reg >= 0x30 && reg <= 0x38) {
        kind = "opll_instrument_level"; section = "fm";
        channel = reg - 0x30;
        pj_int(&pj, "attenuation", data & 15);
        pj_int(&pj, "instrument", (data & 0xF0) >> 4);
        pj_int(&pj, "reserved", 0);
    } else if (reg <= 7) {
        kind = "opll_patch"; section = "shared";
        pj_int(&pj, "patch_byte", data);
        pj_int(&pj, "reserved", 0);
    } else if (reg == 14) {
        kind = "opll_rhythm"; section = "rhythm";
        pj_int(&pj, "instrument_mask", data & 31);
        pj_int(&pj, "mode", (data & 32) >> 5);
        pj_int(&pj, "reserved", data & 0xC0);
    } else {
        kind = "opll_shared_parameter"; section = "shared";
        pj_int(&pj, "native_value", data);
    }
    c = control_add(b, device, section, channel, sample, order, kind,
                    pj_finish(&pj));
    c->reg = reg;
    c->value = data;
}

static void decode_psg(Builder *b, int device, int reg, int data,
                       uint64_t sample, long order)
{
    Pj pj;
    const char *kind;
    long channel = -1;

    reg &= 127;
    if (reg <= 5)
        channel = reg / 2;
    else if (reg >= 8 && reg <= 10)
        channel = reg - 8;
    pj_init(&pj);
    pj_int(&pj, "register", reg);
    pj_int(&pj, "port", 0);
    if (reg <= 5) {
        if (reg & 1) {
            kind = "ssg_period_high";
            pj_int(&pj, "period_high", data & 15);
            pj_int(&pj, "reserved", data & 0xF0);
        } else {
            kind = "ssg_period_low";
            pj_int(&pj, "period_low", data);
            pj_int(&pj, "reserved", 0);
        }
    } else if (reg == 6) {
        kind = "ssg_noise";
        pj_int(&pj, "period", data & 31);
        pj_int(&pj, "reserved", data & 0xE0);
    } else if (reg == 7) {
        kind = "ssg_mixer";
        pj_int(&pj, "tone_disable_mask", data & 7);
        pj_int(&pj, "noise_disable_mask", (data & 56) >> 3);
        pj_int(&pj, "io_flags", (data & 192) >> 6);
        pj_int(&pj, "reserved", 0);
    } else if (reg >= 8 && reg <= 10) {
        kind = "ssg_amplitude";
        pj_int(&pj, "level", data & 15);
        pj_int(&pj, "envelope_enabled", (data & 16) >> 4);
        pj_int(&pj, "reserved", data & 0xE0);
    } else if (reg == 11) {
        kind = "ssg_envelope_low";
        pj_int(&pj, "envelope_low", data);
        pj_int(&pj, "reserved", 0);
    } else if (reg == 12) {
        kind = "ssg_envelope_high";
        pj_int(&pj, "envelope_high", data);
        pj_int(&pj, "reserved", 0);
    } else if (reg == 13) {
        kind = "ssg_shape";
        pj_int(&pj, "shape", data & 15);
        pj_int(&pj, "reserved", data & 0xF0);
    } else {
        kind = "ssg_io";
        pj_int(&pj, "native_value", data);
    }
    {
        Control *c = control_add(b, device, "tone", channel, sample,
                                 order, kind, pj_finish(&pj));
        c->reg = reg;
        c->value = data;
    }
}

static void decode_scc(Builder *b, int device, int port, int reg,
                       int data, uint64_t sample, long order)
{
    Pj pj;
    const char *section, *kind;
    long channel = -1;

    pj_init(&pj);
    pj_int(&pj, "register", reg);
    pj_int(&pj, "port", port);
    if (port == 0 || port == 4) {
        kind = "scc_wave"; section = "wave"; channel = reg / 32;
        pj_int(&pj, "sample_byte", data);
        pj_int(&pj, "reserved", 0);
    } else if (port == 1) {
        section = "tone"; channel = reg / 2;
        if (reg & 1) {
            kind = "scc_period_high";
            pj_int(&pj, "period_high", data & 15);
            pj_int(&pj, "reserved", data & 0xF0);
        } else {
            kind = "scc_period_low";
            pj_int(&pj, "period_low", data);
            pj_int(&pj, "reserved", 0);
        }
    } else if (port == 2) {
        kind = "scc_level"; section = "tone"; channel = reg;
        pj_int(&pj, "level", data & 15);
        pj_int(&pj, "reserved", data & 0xF0);
    } else if (port == 3) {
        kind = "scc_enable"; section = "tone";
        pj_int(&pj, "mask", data & 31);
        pj_int(&pj, "reserved", data & 0xE0);
    } else {
        kind = "scc_native_parameter"; section = "shared";
        pj_int(&pj, "native_value", data);
    }
    {
        Control *c = control_add(b, device, section, channel, sample,
                                 order, kind, pj_finish(&pj));
        c->reg = reg;
        c->value = data;
        c->port = port;
    }
}

/* ------------------------------------------------------------------ */
/* Voices: interned by their JSON parameter text, as _Builder.voice  */
/* interns by identity string (device:section:voice:<sha256 prefix   */
/* of the JSON parameters>).                                         */
/* ------------------------------------------------------------------ */

int voice_intern(Builder *b, int device, const char *section,
                        const char *params_json)
{
    size_t i;
    Voice *v;
    char digest[17];
    char id[128];

    for (i = 0; i < b->n_voices; i++)
        if (b->voices[i].device == device &&
            strcmp(b->voices[i].section, section) == 0 &&
            strcmp(b->voices[i].params_json, params_json) == 0)
            return (int)i;
    if (b->n_voices == b->cap_voices)
        b->voices = (Voice *)xgrow(b->voices, &b->cap_voices,
                                   sizeof *b->voices);
    v = &b->voices[b->n_voices];
    sha256_hex_prefix((const uint8_t *)params_json, strlen(params_json),
                      digest, 16);
    snprintf(id, sizeof id, "%s:%s:voice:%s",
             b->devices[device].device_id, section, digest);
    v->voice_id = nxstrdup(id);
    v->device = device;
    v->section = section;
    v->params_json = nxstrdup(params_json);
    return (int)b->n_voices++;
}

/* ------------------------------------------------------------------ */
/* The OPLL builder (_opll in py/native_source_music.py): melodic    */
/* gates follow the key bits of registers 0x20-0x28 (suppressed for  */
/* channels 6-8 while rhythm mode is on), rhythm percussion follows  */
/* register 0x0E. Pitch/volume/voice curves are sampled at every     */
/* control of the device while a gate is open.                       */
/* ------------------------------------------------------------------ */

typedef struct {
    int      on;
    uint64_t start;
    DCurve   pitch;
    ICurve   volume;
    VCurve   voice;
} Gate;

typedef struct {
    Builder *b;
    int      device;
    uint8_t  regs[64];
    uint8_t  known[64];
    Gate     gate[9];
    int      active_order[9];
    int      n_active_order;
    int      gate_index[9];
    int      r_active[5];    /* instrument -> percs index, or -1 */
    int      r_order[5];
    int      n_r_order;
    int      perc_base;      /* first percs index of this device */
} OpllRun;

static const int RHYTHM_BITS[5] = {16, 8, 4, 2, 1};
static const char *const RHYTHM_FAMILIES[5] = {"BD", "SD", "TOM", "CYM", "HH"};

void int_push(int **arr, size_t *n, size_t *cap, int v)
{
    if (*n == *cap)
        *arr = (int *)xgrow(*arr, cap, sizeof(int));
    (*arr)[(*n)++] = v;
}

static void gate_finish(OpllRun *r, int ch, uint64_t at)
{
    Builder *b = r->b;
    Gate *g = &r->gate[ch];
    Unit *u;
    size_t i;
    int k;

    if (!g->on)
        return;
    g->on = 0;
    for (k = 0; k < r->n_active_order; k++)
        if (r->active_order[k] == ch) {
            memmove(&r->active_order[k], &r->active_order[k + 1],
                    (size_t)(r->n_active_order - k - 1) * sizeof(int));
            r->n_active_order--;
            break;
        }
    if (b->n_units == b->cap_units)
        b->units = (Unit *)xgrow(b->units, &b->cap_units,
                                 sizeof *b->units);
    u = &b->units[b->n_units++];
    memset(u, 0, sizeof *u);
    {
        char id[128];
        snprintf(id, sizeof id, "%s:fm:%d:gate:%d",
                 b->devices[r->device].device_id, ch,
                 r->gate_index[ch]++);
        u->unit_id = nxstrdup(id);
    }
    u->device = r->device;
    u->channel = ch;
    u->start = g->start;
    u->end = at;
    u->pitch = g->pitch;
    u->volume = g->volume;
    u->voice = g->voice;
    memset(&g->pitch, 0, sizeof g->pitch);
    memset(&g->volume, 0, sizeof g->volume);
    memset(&g->voice, 0, sizeof g->voice);
    /* control_ids: this device's fm/shared controls for the
     * channel (or channel-less) inside [start, at], in builder
     * order - already (sample, order) sorted, as controls are
     * stored chronologically. */
    for (i = 0; i < b->n_controls; i++) {
        Control *c = &b->controls[i];
        if (c->device != r->device)
            continue;
        if (strcmp(c->section, "fm") != 0 &&
            strcmp(c->section, "shared") != 0)
            continue;
        if (c->channel != ch && c->channel != -1)
            continue;
        if (c->sample < u->start || c->sample > at)
            continue;
        int_push(&u->cids, &u->n_cids, &u->cap_cids, (int)i);
    }
}

static void opll_pitch(const OpllRun *r, int ch, int *has, double *out)
{
    const Device *d = &r->b->devices[r->device];
    int high, fnum, block;

    *has = 0;
    if (!r->known[0x10 + ch] || !r->known[0x20 + ch])
        return;
    if (!d->clock_hz)
        return;
    high = r->regs[0x20 + ch];
    fnum = r->regs[0x10 + ch] | ((high & 1) << 8);
    block = (high >> 1) & 7;
    *out = (double)d->clock_hz / 72.0 * fnum * (double)(1 << block) /
           524288.0;
    *has = 1;
}

static int opll_voice(OpllRun *r, int ch)
{
    const Device *d = &r->b->devices[r->device];
    int inst_known = r->known[0x30 + ch] != 0;
    int inst = inst_known ? (r->regs[0x30 + ch] >> 4) : -1;
    Pj pj;
    char *params;
    int id;

    pj_init(&pj);
    if (inst_known)
        pj_int(&pj, "instrument", inst);
    else
        pj_none(&pj, "instrument");
    /* custom_patch is present for the user patch (inst 0) and for
     * an unknown instrument; a fixed ROM instrument gets []. */
    if (!inst_known || inst == 0) {
        NStrBuf *sb = &pj.sb;
        int i;
        if (pj.count)
            nsb_adds(sb, ", ");
        nsb_adds(sb, "[\"custom_patch\", [");
        for (i = 0; i < 8; i++) {
            if (i)
                nsb_adds(sb, ", ");
            if (r->known[i])
                nsb_addi(sb, r->regs[i]);
            else
                nsb_adds(sb, "null");
        }
        nsb_adds(sb, "]]");
        pj.count++;
    } else {
        NStrBuf *sb = &pj.sb;
        if (pj.count)
            nsb_adds(sb, ", ");
        nsb_adds(sb, "[\"custom_patch\", []]");
        pj.count++;
    }
    params = pj_finish(&pj);
    id = voice_intern(r->b, r->device, "fm", params);
    free(params);
    (void)d;
    return id;
}

static void opll_run_device(Builder *b, int device)
{
    OpllRun r;
    size_t i;
    int ch, k;

    memset(&r, 0, sizeof r);
    r.b = b;
    r.device = device;
    r.perc_base = (int)b->n_percs;
    for (k = 0; k < 5; k++)
        r.r_active[k] = -1;

    for (i = 0; i < b->n_controls; i++) {
        Control *c = &b->controls[i];
        int reg, value, old_rhythm, new_rhythm;
        if (c->device != device || c->reg < 0)
            continue;
        reg = c->reg;
        value = c->value;
        if (reg >= 64)
            continue;
        old_rhythm = r.regs[14];
        r.regs[reg] = (uint8_t)value;
        r.known[reg] = 1;
        new_rhythm = r.regs[14];
        for (ch = 0; ch < 9; ch++) {
            int enabled = (r.regs[0x20 + ch] & 16) &&
                          !(ch >= 6 && (new_rhythm & 32));
            Gate *g = &r.gate[ch];
            int has;
            double pitch = 0; /* set by opll_pitch when has */
            if (!enabled) {
                gate_finish(&r, ch, c->sample);
                continue;
            }
            if (!g->on) {
                g->on = 1;
                g->start = c->sample;
                r.active_order[r.n_active_order++] = ch;
            }
            opll_pitch(&r, ch, &has, &pitch);
            dcurve_add(&g->pitch, c->sample, has, pitch);
            icurve_add(&g->volume, c->sample,
                       r.known[0x30 + ch] != 0,
                       r.known[0x30 + ch] ? (r.regs[0x30 + ch] & 15) : 0);
            vcurve_add(&g->voice, c->sample, opll_voice(&r, ch));
        }
        if (reg == 14) {
            int old_bits = (old_rhythm & 32) ? (old_rhythm & 31) : 0;
            int new_bits = (new_rhythm & 32) ? (new_rhythm & 31) : 0;
            for (k = 0; k < 5; k++) {
                int bit = RHYTHM_BITS[k];
                if ((old_bits & bit) && !(new_bits & bit) &&
                    r.r_active[k] >= 0) {
                    Perc *p = &b->percs[r.r_active[k]];
                    p->has_stop = 1;
                    p->stop = c->sample;
                    int_push(&p->cids, &p->n_cids, &p->cap_cids,
                             (int)i);
                    r.r_active[k] = -1;
                    {
                        int j;
                        for (j = 0; j < r.n_r_order; j++)
                            if (r.r_order[j] == k) {
                                memmove(&r.r_order[j],
                                        &r.r_order[j + 1],
                                        (size_t)(r.n_r_order - j - 1) *
                                            sizeof(int));
                                r.n_r_order--;
                                break;
                            }
                    }
                }
                if ((new_bits & bit) && !(old_bits & bit)) {
                    Perc *p;
                    if (b->n_percs == b->cap_percs)
                        b->percs = (Perc *)xgrow(b->percs,
                                                 &b->cap_percs,
                                                 sizeof *b->percs);
                    p = &b->percs[b->n_percs];
                    memset(p, 0, sizeof *p);
                    p->device = device;
                    p->instrument = k;
                    p->family = RHYTHM_FAMILIES[k];
                    p->start = c->sample;
                    r.r_active[k] = (int)b->n_percs++;
                    r.r_order[r.n_r_order++] = k;
                }
            }
        }
        /* Active rhythm rows collect a volume point and this
         * control's id at every control, as in Python. */
        {
            int levels[5];
            int has_levels[5];
            levels[0] = r.regs[0x36] & 15; has_levels[0] = r.known[0x36];
            levels[1] = r.regs[0x37] & 15; has_levels[1] = r.known[0x37];
            levels[2] = r.regs[0x38] >> 4;  has_levels[2] = r.known[0x38];
            levels[3] = r.regs[0x38] & 15; has_levels[3] = r.known[0x38];
            levels[4] = r.regs[0x37] >> 4;  has_levels[4] = r.known[0x37];
            for (k = 0; k < r.n_r_order; k++) {
                int inst = r.r_order[k];
                Perc *p = &b->percs[r.r_active[inst]];
                icurve_add(&p->volume, c->sample, has_levels[inst],
                           levels[inst]);
                int_push(&p->cids, &p->n_cids, &p->cap_cids, (int)i);
            }
        }
    }
    /* Finish open gates in gate-start order (dict order in
     * Python). Percussion rows are already in creation order. */
    {
        int order[9];
        int n = r.n_active_order;
        memcpy(order, r.active_order, (size_t)n * sizeof(int));
        for (k = 0; k < n; k++)
            gate_finish(&r, order[k], b->end_sample);
    }
}

/* ------------------------------------------------------------------ */
/* CSV dump (py/native_music.py NativePerformance.dump): fields in  */
/* dataclass order, tuples as json.dumps text, None as empty, CRLF   */
/* line endings, Python csv quoting (quote when the field contains  */
/* a comma, a quote, CR or LF; quotes doubled).                      */
/* ------------------------------------------------------------------ */

static void csv_field(FILE *fp, const char *s, int first)
{
    if (!first)
        fputc(',', fp);
    if (!s)
        s = "";
    if (!strpbrk(s, ",\"\r\n")) {
        fputs(s, fp);
        return;
    }
    fputc('"', fp);
    for (; *s; s++) {
        if (*s == '"')
            fputc('"', fp);
        fputc(*s, fp);
    }
    fputc('"', fp);
}

static void csv_endl(FILE *fp)
{
    fputs("\r\n", fp);
}

static void csv_int(FILE *fp, long long v, int first)
{
    char tmp[32];
    snprintf(tmp, sizeof tmp, "%lld", v);
    csv_field(fp, tmp, first);
}

char *curve_pitch_json(const Builder *b, const DCurve *c)
{
    NStrBuf sb;
    size_t i;
    (void)b;
    nsb_init(&sb);
    nsb_addc(&sb, '[');
    for (i = 0; i < c->n; i++) {
        if (i)
            nsb_adds(&sb, ", ");
        nsb_addc(&sb, '[');
        nsb_addi(&sb, (long long)c->v[i].sample);
        nsb_adds(&sb, ", ");
        if (c->v[i].has)
            nsb_add_double(&sb, c->v[i].v);
        else
            nsb_adds(&sb, "null");
        nsb_addc(&sb, ']');
    }
    nsb_addc(&sb, ']');
    return sb.buf;
}

char *curve_level_json(const Builder *b, const ICurve *c)
{
    NStrBuf sb;
    size_t i;
    (void)b;
    nsb_init(&sb);
    nsb_addc(&sb, '[');
    for (i = 0; i < c->n; i++) {
        if (i)
            nsb_adds(&sb, ", ");
        nsb_addc(&sb, '[');
        nsb_addi(&sb, (long long)c->v[i].sample);
        nsb_adds(&sb, ", ");
        if (c->v[i].has)
            nsb_addi(&sb, c->v[i].v);
        else
            nsb_adds(&sb, "null");
        nsb_addc(&sb, ']');
    }
    nsb_addc(&sb, ']');
    return sb.buf;
}

char *curve_voice_json(const Builder *b, const VCurve *c)
{
    NStrBuf sb;
    size_t i;
    nsb_init(&sb);
    nsb_addc(&sb, '[');
    for (i = 0; i < c->n; i++) {
        if (i)
            nsb_adds(&sb, ", ");
        nsb_addc(&sb, '[');
        nsb_addi(&sb, (long long)c->v[i].sample);
        nsb_adds(&sb, ", ");
        nsb_add_json_string(&sb, b->voices[c->v[i].voice].voice_id);
        nsb_addc(&sb, ']');
    }
    nsb_addc(&sb, ']');
    return sb.buf;
}

char *cids_json(const Builder *b, const int *cids, size_t n)
{
    NStrBuf sb;
    size_t i;
    nsb_init(&sb);
    nsb_addc(&sb, '[');
    for (i = 0; i < n; i++) {
        if (i)
            nsb_adds(&sb, ", ");
        nsb_add_json_string(&sb, b->controls[cids[i]].control_id);
    }
    nsb_addc(&sb, ']');
    return sb.buf;
}

void control_ids_collect(Builder *b, int device, const char *section,
                         long channel, uint64_t start, uint64_t stop,
                         int **out, size_t *n, size_t *cap)
{
    size_t i;
    int is_scc = strcmp(b->devices[device].chip, "scc") == 0;
    for (i = 0; i < b->n_controls; i++) {
        Control *c = &b->controls[i];
        int ok;
        if (c->device != device)
            continue;
        if (strcmp(c->section, section) == 0 ||
            strcmp(c->section, "shared") == 0)
            ok = c->channel == channel || c->channel == -1;
        else if (is_scc && strcmp(section, "tone") == 0 &&
                 strcmp(c->section, "wave") == 0)
            ok = c->channel == channel ||
                 (channel == 4 && c->channel == 3);
        else
            ok = 0;
        if (!ok)
            continue;
        if (c->sample < start || c->sample > stop)
            continue;
        int_push(out, n, cap, (int)i);
    }
}

char *unit_ids_json(const Builder *b, const Control *c)
{
    NStrBuf sb;
    size_t i;
    nsb_init(&sb);
    nsb_addc(&sb, '[');
    for (i = 0; i < c->n_unit_ids; i++) {
        if (i)
            nsb_adds(&sb, ", ");
        nsb_add_json_string(&sb, b->units[c->unit_ids[i]].unit_id);
    }
    nsb_addc(&sb, ']');
    return sb.buf;
}

static FILE *dump_open(const char *outdir, const char *stem,
                       const char *name, char *path, size_t path_size)
{
    FILE *fp;
    snprintf(path, path_size, "%s/%s.native_music.%s.csv", outdir,
             stem, name);
    fp = fopen(path, "wb");
    if (fp)
        printf("Wrote:           %s\n", path);
    return fp;
}

static int dump_all(const Builder *b, const char *outdir,
                    const char *stem)
{
    char path[1024];
    FILE *fp;
    size_t i;

    /* devices, sorted by device_id */
    fp = dump_open(outdir, stem, "devices", path, sizeof path);
    if (!fp)
        return -1;
    fputs("device_id,chip,instance,clock_hz,clock_raw,parameters", fp);
    csv_endl(fp);
    {
        size_t order[64];
        size_t n = b->n_devices, a, c;
        if (n > 64)
            return -1;
        for (a = 0; a < n; a++)
            order[a] = a;
        for (a = 0; a < n; a++)
            for (c = a + 1; c < n; c++)
                if (strcmp(b->devices[order[c]].device_id,
                           b->devices[order[a]].device_id) < 0) {
                    size_t t = order[a];
                    order[a] = order[c];
                    order[c] = t;
                }
        for (a = 0; a < n; a++) {
            const Device *d = &b->devices[order[a]];
            csv_field(fp, d->device_id, 1);
            csv_field(fp, d->chip, 0);
            csv_int(fp, d->instance, 0);
            csv_int(fp, (long long)d->clock_hz, 0);
            csv_int(fp, (long long)d->clock_raw, 0);
            csv_field(fp, d->params_json, 0);
            csv_endl(fp);
        }
    }
    fclose(fp);

    /* units */
    fp = dump_open(outdir, stem, "units", path, sizeof path);
    if (!fp)
        return -1;
    fputs("unit_id,device_id,section,channel,start_sample,end_sample,"
          "pitch_curve,volume_curve,voice_curve,control_ids,"
          "source_indices,role,parameters", fp);
    csv_endl(fp);
    for (i = 0; i < b->n_units; i++) {
        const Unit *u = &b->units[i];
        char *pj = curve_pitch_json(b, &u->pitch);
        char *vj = u->volume_json ? nxstrdup(u->volume_json)
                                  : curve_level_json(b, &u->volume);
        char *oj = curve_voice_json(b, &u->voice);
        char *cj = cids_json(b, u->cids, u->n_cids);
        csv_field(fp, u->unit_id, 1);
        csv_field(fp, b->devices[u->device].device_id, 0);
        csv_field(fp, u->section ? u->section : "fm", 0);
        csv_int(fp, u->channel, 0);
        csv_int(fp, (long long)u->start, 0);
        csv_int(fp, (long long)u->end, 0);
        csv_field(fp, pj, 0);
        csv_field(fp, vj, 0);
        csv_field(fp, oj, 0);
        csv_field(fp, cj, 0);
        csv_field(fp, u->source_indices_json
                         ? u->source_indices_json
                         : "[]",
                  0);
        csv_field(fp, u->role ? u->role : "melody", 0);
        csv_field(fp, u->params_json
                          ? u->params_json
                          : "[[\"boundary_origin\", "
                            "\"observed_key_or_rhythm_resource\"], "
                            "[\"volume_domain\", "
                            "\"native_attenuation\"]]",
                  0);
        csv_endl(fp);
        free(pj); free(vj); free(oj); free(cj);
    }
    fclose(fp);

    /* controls */
    fp = dump_open(outdir, stem, "controls", path, sizeof path);
    if (!fp)
        return -1;
    fputs("control_id,device_id,section,channel,sample,order,kind,"
          "parameters,source_event_id,source_indices,unit_ids", fp);
    csv_endl(fp);
    for (i = 0; i < b->n_controls; i++) {
        const Control *c = &b->controls[i];
        char *uj = unit_ids_json(b, c);
        csv_field(fp, c->control_id, 1);
        csv_field(fp, b->devices[c->device].device_id, 0);
        csv_field(fp, c->section, 0);
        if (c->channel >= 0)
            csv_int(fp, c->channel, 0);
        else
            csv_field(fp, "", 0);
        csv_int(fp, (long long)c->sample, 0);
        csv_int(fp, c->order, 0);
        csv_field(fp, c->kind, 0);
        csv_field(fp, c->params_json, 0);
        csv_int(fp, c->source_event_id, 0);
        csv_field(fp, "[]", 0);
        csv_field(fp, uj, 0);
        csv_endl(fp);
        free(uj);
    }
    fclose(fp);

    /* voices */
    fp = dump_open(outdir, stem, "voices", path, sizeof path);
    if (!fp)
        return -1;
    fputs("voice_id,device_id,section,parameters", fp);
    csv_endl(fp);
    for (i = 0; i < b->n_voices; i++) {
        const Voice *v = &b->voices[i];
        csv_field(fp, v->voice_id, 1);
        csv_field(fp, b->devices[v->device].device_id, 0);
        csv_field(fp, v->section, 0);
        csv_field(fp, v->params_json, 0);
        csv_endl(fp);
    }
    fclose(fp);

    /* percussion */
    fp = dump_open(outdir, stem, "percussion", path, sizeof path);
    if (!fp)
        return -1;
    fputs("event_id,device_id,instrument_id,instrument_family,"
          "start_sample,stop_sample,volume_curve,pitch_curve,"
          "control_ids,observed,parameters", fp);
    csv_endl(fp);
    {
        /* Per-device creation index for the event id. */
        size_t *seen = (size_t *)calloc(b->n_devices ? b->n_devices : 1,
                                        sizeof(size_t));
        for (i = 0; i < b->n_percs; i++) {
            const Perc *p = &b->percs[i];
            char id[128];
            char inst[16];
            char *vj = curve_level_json(b, &p->volume);
            char *cj = cids_json(b, p->cids, p->n_cids);
            snprintf(id, sizeof id, "%s:rhythm:%zu",
                     b->devices[p->device].device_id,
                     seen[p->device]++);
            snprintf(inst, sizeof inst, "%d", p->instrument);
            csv_field(fp, id, 1);
            csv_field(fp, b->devices[p->device].device_id, 0);
            csv_field(fp, inst, 0);
            csv_field(fp, p->family, 0);
            csv_int(fp, (long long)p->start, 0);
            if (p->has_stop)
                csv_int(fp, (long long)p->stop, 0);
            else
                csv_field(fp, "", 0);
            csv_field(fp, vj, 0);
            csv_field(fp, "[]", 0);
            csv_field(fp, cj, 0);
            csv_field(fp, "True", 0);
            csv_field(fp, p->params_json
                              ? p->params_json
                              : "[[\"volume_domain\", "
                                "\"native_attenuation\"]]",
                      0);
            csv_endl(fp);
            free(vj); free(cj);
        }
        free(seen);
    }
    fclose(fp);

    /* pcm_packets */
    fp = dump_open(outdir, stem, "pcm_packets", path, sizeof path);
    if (!fp)
        return -1;
    fputs("packet_id,sample,order,command_hex,chip,kind,"
          "dependencies,source_event_id", fp);
    csv_endl(fp);
    for (i = 0; i < b->n_packets; i++) {
        const Packet *p = &b->packets[i];
        NStrBuf sb;
        size_t j;
        nsb_init(&sb);
        nsb_addc(&sb, '[');
        for (j = 0; j < p->n_deps; j++) {
            if (j)
                nsb_adds(&sb, ", ");
            nsb_add_json_string(&sb,
                               b->packets[p->deps[j]].packet_id);
        }
        nsb_addc(&sb, ']');
        csv_field(fp, p->packet_id, 1);
        csv_int(fp, (long long)p->sample, 0);
        csv_int(fp, p->order, 0);
        csv_field(fp, p->command_hex, 0);
        csv_field(fp, p->chip, 0);
        csv_field(fp, p->kind, 0);
        csv_field(fp, sb.buf, 0);
        csv_int(fp, p->source_event_id, 0);
        csv_endl(fp);
        free(sb.buf);
    }
    fclose(fp);

    fp = dump_open(outdir, stem, "pcm_assets", path, sizeof path);
    if (!fp)
        return -1;
    fputs("asset_id,device_id,start_sample,end_sample,rate_hz,"
          "samples,source_event_ids,parameters", fp);
    csv_endl(fp);
    for (i = 0; i < b->n_assets; i++) {
        const PcmAsset *a = &b->assets[i];
        NStrBuf sb, ib;
        size_t j;
        nsb_init(&sb);
        nsb_addc(&sb, '[');
        for (j = 0; j < a->n_samples; j++) {
            if (j)
                nsb_adds(&sb, ", ");
            nsb_addi(&sb, a->samples[j]);
        }
        nsb_addc(&sb, ']');
        nsb_init(&ib);
        nsb_addc(&ib, '[');
        for (j = 0; j < a->n_ids; j++) {
            if (j)
                nsb_adds(&ib, ", ");
            nsb_addi(&ib, a->source_ids[j]);
        }
        nsb_addc(&ib, ']');
        csv_field(fp, a->asset_id, 1);
        csv_field(fp, b->devices[a->device].device_id, 0);
        csv_int(fp, (long long)a->start, 0);
        csv_int(fp, (long long)a->end, 0);
        if (a->rate_is_int)
            csv_int(fp, (long long)a->rate_hz, 0);
        else {
            NStrBuf rb;
            nsb_init(&rb);
            nsb_add_double(&rb, a->rate_hz);
            csv_field(fp, rb.buf, 0);
            free(rb.buf);
        }
        csv_field(fp, sb.buf, 0);
        csv_field(fp, ib.buf, 0);
        csv_field(fp, a->params_json, 0);
        csv_endl(fp);
        free(sb.buf);
        free(ib.buf);
    }
    fclose(fp);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Event collection and the stage entry point. The stream is walked  */
/* with the milestone-1 walker; py/vgm_timing.command_times and      */
/* py/native_imports' command_times (loop_count=1) yield the same    */
/* event list, so the walked events are the native events.           */
/* ------------------------------------------------------------------ */

typedef struct {
    NativeEvent *v;
    size_t       n, cap;
} EventList;

static void collect_event(void *ctx, size_t offset, uint8_t cmd,
                          uint64_t vgmticks, const uint8_t *bytes)
{
    EventList *l = (EventList *)ctx;
    (void)bytes;
    if (l->n == l->cap)
        l->v = (NativeEvent *)xgrow(l->v, &l->cap, sizeof *l->v);
    l->v[l->n].address = offset;
    l->v[l->n].command = cmd;
    l->v[l->n].vgmticks = vgmticks;
    l->n++;
}

static void builder_free(Builder *b)
{
    size_t i;
    for (i = 0; i < b->n_devices; i++) {
        free(b->devices[i].device_id);
        free(b->devices[i].params_json);
    }
    for (i = 0; i < b->n_controls; i++) {
        free(b->controls[i].control_id);
        free(b->controls[i].params_json);
        free(b->controls[i].unit_ids);
    }
    for (i = 0; i < b->n_voices; i++) {
        free(b->voices[i].voice_id);
        free(b->voices[i].params_json);
    }
    for (i = 0; i < b->n_units; i++) {
        free(b->units[i].unit_id);
        free(b->units[i].pitch.v);
        free(b->units[i].volume.v);
        free(b->units[i].voice.v);
        free(b->units[i].cids);
        free(b->units[i].params_json);
        free(b->units[i].source_indices_json);
        free(b->units[i].volume_json);
    }
    for (i = 0; i < b->n_percs; i++) {
        free(b->percs[i].volume.v);
        free(b->percs[i].cids);
        free(b->percs[i].params_json);
    }
    for (i = 0; i < b->n_packets; i++) {
        free(b->packets[i].packet_id);
        free(b->packets[i].command_hex);
        free(b->packets[i].deps);
    }
    for (i = 0; i < b->n_assets; i++) {
        free(b->assets[i].asset_id);
        free(b->assets[i].samples);
        free(b->assets[i].source_ids);
        free(b->assets[i].params_json);
    }
    free(b->assets);
    free(b->devices);
    free(b->controls);
    free(b->voices);
    free(b->units);
    free(b->percs);
    free(b->packets);
    jv_free(b->decisions);
}

/* ------------------------------------------------------------------ */
/* The legacy PSG/SCC route (_legacy_performances + _legacy_units    */
/* in py/native_source_music.py, milestone 5): when the stream has    */
/* PSG or SCC commands, the PSG/SCC segment pipelines run over the   */
/* vgmticks trace variant and py/psg_scc_performance's audibility    */
/* gates become tone units, ahead of the OPLL units. The gate        */
/* construction is the established inference route, kept as-is:      */
/* gates are inferred from Segment audibility, not observed key-ons. */
/* ------------------------------------------------------------------ */

static void legacy_run(Builder *b, const uint8_t *data,
                       const VgmHeader *header,
                       const EventList *events)
{
    static const int scc_bases[3] = {0x9880, 0x988A, 0x988F};
    PsgState psg;
    SccState scc;
    uint32_t scc_raw;
    int has_k051649, observed = 0;
    size_t i;
    int chip_idx;

    for (i = 0; i < events->n; i++)
        if (events->v[i].command == 0xA0 ||
            events->v[i].command == 0xD2) {
            observed = 1;
            break;
        }
    if (!observed)
        return;
    scc_raw = (header->version >= 0x161 && header->data_start >= 0xA0)
                  ? (uint32_t)data[0x9C] |
                        ((uint32_t)data[0x9D] << 8) |
                        ((uint32_t)data[0x9E] << 16) |
                        ((uint32_t)data[0x9F] << 24)
                  : 0;
    has_k051649 = (scc_raw & 0x3FFFFFFFu) != 0;
    psg_init(&psg, 1);
    scc_init(&scc, (scc_raw & 0x80000000u) != 0, 1);
    for (i = 0; i < events->n; i++) {
        const NativeEvent *e = &events->v[i];
        size_t pos = e->address;
        if (e->command == 0xA0) {
            psg_write(&psg, e->vgmticks, data[pos + 1], data[pos + 2]);
        } else if (e->command == 0xD2 && has_k051649) {
            int port = data[pos + 1] & 0x7F;
            if (port == 0 || port == 4)
                scc_write_wave(&scc, e->vgmticks, data[pos + 2],
                               data[pos + 3]);
            else if (port >= 1 && port <= 3)
                scc_write_scc(&scc, e->vgmticks,
                              scc_bases[port - 1] + data[pos + 2],
                              data[pos + 3]);
        }
    }
    for (chip_idx = 0; chip_idx < 2; chip_idx++) {
        int is_scc = chip_idx == 1;
        const char *chip = is_scc ? "scc" : "psg";
        ChipSegSet segs;
        GateSet gates;
        size_t total_gates = 0;
        int device, ci;
        /* The score layer's analysis of this chip, run only
         * under the score-boundaries build option; its Boundary
         * records are carried onto the gate units below
         * (_gate_score_boundaries). */
        Perf perf;
        int have_perf = 0;

        if (is_scc)
            scc_build_segments(&scc, 1, NULL, NULL, &segs);
        else
            psg_build_segments(&psg, 1, NULL, NULL, &segs);
        psg_scc_gates(&segs, is_scc, &gates);
        for (ci = 0; ci < segs.nch; ci++)
            total_gates += gates.per[ci].n;
        if (!total_gates) {
            gates_free(&gates, segs.nch);
            chip_segs_free(&segs);
            continue;
        }
        device = device_get(b, chip, 0);
        if (b->score_boundaries) {
            perf_analyze(&segs, &gates, is_scc, &perf);
            have_perf = 1;
        }
        for (ci = 0; ci < segs.nch; ci++) {
            long channel = segs.chs[ci];
            const ChipSegVec *rows = &segs.per[ci];
            size_t gi;
            for (gi = 0; gi < gates.per[ci].n; gi++) {
                const GateIdx *gate = &gates.per[ci].v[gi];
                const ChipSeg *first = &rows->v[gate->idx[0]];
                const ChipSeg *last =
                    &rows->v[gate->idx[gate->n - 1]];
                Unit *u;
                DCurve pitch;
                ICurve volume;
                VCurve voice;
                size_t k;
                char id[160], gate_id[96];
                Pj pj;
                NStrBuf sb;

                if (!first->has_vgmticks ||
                    !last->has_vgmticks_end)
                    continue; /* unknown_legacy_source_boundary */
                memset(&pitch, 0, sizeof pitch);
                memset(&volume, 0, sizeof volume);
                memset(&voice, 0, sizeof voice);
                for (k = 0; k < gate->n; k++) {
                    const ChipSeg *row = &rows->v[gate->idx[k]];
                    uint64_t at;
                    long period;
                    char *params;
                    int voice_idx;
                    Pj vp;
                    if (!row->has_vgmticks)
                        continue;
                    at = (uint64_t)row->vgmticks;
                    period = row->tone_period + (is_scc ? 1 : 0);
                    if (period > 0)
                        dcurve_add(&pitch, at, 1,
                                   (double)b->devices[device]
                                       .clock_hz /
                                       (16.0 * (double)period));
                    else
                        dcurve_add(&pitch, at, 0, 0.0);
                    icurve_add(&volume, at, 1, row->volume);
                    pj_init(&vp);
                    if (is_scc) {
                        pj_str(&vp, "waveform_hex",
                               row->waveform_hex);
                    } else {
                        pj_int(&vp, "mode", row->mode);
                        pj_bool(&vp, "hardware_envelope",
                                row->envelope_enabled != 0);
                        if (row->envelope_enabled)
                            pj_int(&vp, "envelope_shape",
                                   row->envelope_shape);
                        else
                            pj_none(&vp, "envelope_shape");
                    }
                    params = pj_finish(&vp);
                    voice_idx = voice_intern(b, device, "tone",
                                             params);
                    free(params);
                    vcurve_add(&voice, at, voice_idx);
                }
                if (b->n_units == b->cap_units)
                    b->units = (Unit *)xgrow(b->units, &b->cap_units,
                                             sizeof *b->units);
                u = &b->units[b->n_units++];
                memset(u, 0, sizeof *u);
                snprintf(id, sizeof id, "%s:tone:%ld:unit:%zu",
                         b->devices[device].device_id, channel, gi);
                u->unit_id = nxstrdup(id);
                u->device = device;
                u->channel = channel;
                u->start = (uint64_t)first->vgmticks;
                u->end = (uint64_t)last->vgmticks_end;
                u->pitch = pitch;
                u->volume = volume;
                u->voice = voice;
                u->section = "tone";
                u->role = (!is_scc && first->mode == 2)
                              ? "unpitched"
                              : "melody";
                /* control_ids: this device's tone/shared controls
                 * for the channel (or channel-less) inside
                 * [start, stop]; SCC wave controls of the channel
                 * (channel 3's for channel 4) join them. Builder
                 * order is (sample, order) order. */
                for (i = 0; i < b->n_controls; i++) {
                    Control *c = &b->controls[i];
                    int section_ok;
                    if (c->device != device)
                        continue;
                    if (strcmp(c->section, "tone") == 0 ||
                        strcmp(c->section, "shared") == 0)
                        section_ok = c->channel == channel ||
                                     c->channel == -1;
                    else if (is_scc &&
                             strcmp(c->section, "wave") == 0)
                        section_ok = c->channel == channel ||
                                     (channel == 4 &&
                                      c->channel == 3);
                    else
                        section_ok = 0;
                    if (!section_ok)
                        continue;
                    if (c->sample < u->start || c->sample > u->end)
                        continue;
                    int_push(&u->cids, &u->n_cids, &u->cap_cids,
                             (int)i);
                }
                /* source_indices: the gate's segment indices. */
                nsb_init(&sb);
                nsb_addc(&sb, '[');
                for (k = 0; k < gate->n; k++) {
                    if (k)
                        nsb_adds(&sb, ", ");
                    nsb_addi(&sb, (long long)gate->idx[k]);
                }
                nsb_addc(&sb, ']');
                u->source_indices_json = sb.buf;
                /* parameters: source gate id + boundary origin. */
                snprintf(gate_id, sizeof gate_id, "%s:%ld:gate%zu",
                         chip, channel, gi);
                pj_init(&pj);
                if (pj.count)
                    nsb_adds(&pj.sb, ", ");
                nsb_adds(&pj.sb, "[\"source_gate_ids\", [");
                nsb_add_json_string(&pj.sb, gate_id);
                nsb_adds(&pj.sb, "]]");
                pj.count++;
                pj_str(&pj, "boundary_origin",
                       "inferred_source_audibility_gate");
                if (have_perf) {
                    ScbList sb;
                    size_t bi, mi;
                    memset(&sb, 0, sizeof sb);
                    for (bi = 0; bi < perf.nbounds; bi++) {
                        const PerfBoundary *pb = &perf.bounds[bi];
                        int member = 0;
                        if (pb->channel != channel ||
                            !pb->has_source)
                            continue;
                        for (mi = 0; mi < gate->n; mi++)
                            if ((long)gate->idx[mi] ==
                                pb->segment_index)
                                member = 1;
                        if (!member)
                            continue;
                        if (!((uint64_t)pb->source_sample >
                                  u->start &&
                              (uint64_t)pb->source_sample < u->end))
                            continue;
                        scb_add(&sb, (uint64_t)pb->source_sample,
                               (const char **)pb->reasons,
                               pb->nreasons);
                    }
                    scb_sort(&sb);
                    if (sb.n)
                        pj_score_boundaries(&pj, &sb);
                    scb_free(&sb);
                }
                u->params_json = pj_finish(&pj);
            }
        }
        if (have_perf)
            perf_free(&perf);
        gates_free(&gates, segs.nch);
        chip_segs_free(&segs);
    }
    psg_free(&psg);
    scc_free(&scc);
}

/* ------------------------------------------------------------------ */
/* _Builder.commands() (py/native_source_music.py): the full        */
/* command dispatch. Returns -1 with errbuf set on the inputs      */
/* Python rejects with ValueError.                                  */
/* ------------------------------------------------------------------ */

static const char *block_chip_name(int kind)
{
    switch (kind) {
    case 0x00: case 0x40: return "opn2";
    case 0x04: case 0x44: return "msm6258";
    case 0x7F: return "pcm";
    case 0x80: return "segapcm";
    case 0x81: return "opna";
    case 0x8B: return "msm6295";
    case 0x8D: return "c140";
    case 0xC0: case 0xC1: case 0xC2: return "nesapu";
    default: return NULL;
    }
}

static const char *stream_chip_name(int target)
{
    switch (target) {
    case 0x00: return "dcsg";
    case 0x01: return "opll";
    case 0x02: return "opn2";
    case 0x03: return "opm";
    case 0x04: return "segapcm";
    case 0x07: return "opna";
    case 0x12: return "psg";
    case 0x17: return "msm6258";
    case 0x18: return "msm6295";
    case 0x19: return "scc";
    case 0x1C: return "c140";
    default: return NULL;
    }
}

static const char *command_chip_name(int cmd)
{
    switch (cmd) {
    case 0x54: case 0xA4: return "opm";
    case 0x56: case 0x57: case 0xA6: case 0xA7: return "opna";
    case 0x52: case 0x53: case 0xA2: case 0xA3: return "opn2";
    case 0x55: return "opn";
    case 0x50: case 0x30: case 0x4F: case 0x3F: return "dcsg";
    case 0xB7: return "msm6258";
    case 0xB8: return "msm6295";
    case 0xC0: return "segapcm";
    case 0xD4: return "c140";
    case 0xA0: return "psg";
    case 0xD2: return "scc";
    case 0x51: case 0xA1: return "opll";
    case 0xB9: return "huc6280";
    case 0xB4: return "nesapu";
    case 0x5C: return "y8950";
    case 0x5E: case 0x5F: return "ymf262";
    default: return NULL;
    }
}

static int command_instance(int cmd, const uint8_t *raw, size_t pos)
{
    switch (cmd) {
    case 0xA4: case 0xA6: case 0xA7: case 0xA1: case 0x30:
    case 0x3F: case 0xA2: case 0xA3:
        return 1;
    case 0xB7: case 0xB8: case 0xA0: case 0xB9: case 0xD2:
        return raw[pos + 1] >> 7;
    case 0xC0:
        return ((int)raw[pos + 1] | ((int)raw[pos + 2] << 8)) >> 15;
    case 0xD4:
        return raw[pos + 1] >> 7;
    default:
        return 0;
    }
}

static char *hex_bytes(const uint8_t *p, size_t n)
{
    static const char HEXD[] = "0123456789abcdef";
    char *s = (char *)malloc(2 * n + 1);
    size_t i;
    for (i = 0; i < n; i++) {
        s[2 * i] = HEXD[p[i] >> 4];
        s[2 * i + 1] = HEXD[p[i] & 15];
    }
    s[2 * n] = '\0';
    return s;
}

typedef struct {
    int has;
    const char *chip;
    long setup;      /* packet index of the 0x90 setup packet */
    int has_bank;
    int bank;
} StreamState;

static int native_commands(Builder *b, EventList *events,
                           char *errbuf, size_t errbuf_size)
{
    StreamState streams[256];
    long banks[256];   /* keyed by block kind & 63, as in Python */
    int bank_order[64];
    int n_bank_order = 0;
    int dcsg_latch[256];
    HucLatch huc_latch[256];
    size_t i;
    int k;
    memset(streams, 0, sizeof streams);
    for (k = 0; k < 256; k++)
        banks[k] = -1;
    for (k = 0; k < 256; k++) {
        dcsg_latch[k] = -1;
        nfm_huc_latch_init(&huc_latch[k]);
    }
    for (i = 0; i < events->n; i++) {
        const NativeEvent *e = &events->v[i];
        size_t pos = e->address;
        int cmd = e->command;
        const uint8_t *raw = b->raw;
        if (cmd == 0x61 || cmd == 0x62 || cmd == 0x63 || cmd == 0x64 ||
            cmd == 0x66 || (cmd >= 0x70 && cmd <= 0x7F))
            continue;
        if (cmd == 0x67) {
            int kind = raw[pos + 2];
            const char *chip = block_chip_name(kind);
            uint32_t length;
            int instance, device = -1;
            long pidx;
            char *hex;
            if (!chip) {
                snprintf(errbuf, errbuf_size,
                         "native stage: unsupported data block "
                         "0x%02X at 0x%zX", kind, pos);
                return -1;
            }
            length = (uint32_t)raw[pos + 3] |
                     ((uint32_t)raw[pos + 4] << 8) |
                     ((uint32_t)raw[pos + 5] << 16) |
                     ((uint32_t)raw[pos + 6] << 24);
            instance = (int)(length >> 31);
            if (strcmp(chip, "pcm") != 0)
                device = device_get(b, chip, instance);
            hex = hex_bytes(raw + pos, 7 + (length & 0x7FFFFFFFu));
            pidx = (long)b->n_packets;
            packet_add(b, chip, device, e->vgmticks, (long)i, hex,
                       "data_block", (long)i);
            free(hex);
            if (banks[kind & 63] < 0)
                bank_order[n_bank_order++] = kind & 63;
            banks[kind & 63] = pidx;
            continue;
        }
        if (cmd >= 0x90 && cmd <= 0x95) {
            static const int SIZES[6] = {5, 5, 6, 11, 2, 5};
            int sid = raw[pos + 1];
            StreamState *st = &streams[sid];
            const char *chip;
            long deps[4];
            int n_deps = 0, j;
            char *hex;
            Packet *p;
            long pidx;
            if (cmd == 0x90) {
                int target = raw[pos + 2];
                chip = stream_chip_name(target & 127);
                if (!chip) {
                    snprintf(errbuf, errbuf_size,
                             "native stage: unsupported DAC stream "
                             "chip 0x%02X at 0x%zX", target & 127, pos);
                    return -1;
                }
                device_get(b, chip, target >> 7);
                st->has = 1;
                st->chip = chip;
                st->setup = (long)b->n_packets;
                st->has_bank = 0;
            }
            chip = st->has ? st->chip : "pcm";
            if (st->has)
                deps[n_deps++] = st->setup;
            if (cmd == 0x91) {
                /* Python keeps the bank on a throwaway dict when
                 * the stream was never set up; the dependency
                 * lookup uses the raw bank byte either way. */
                int bank = raw[pos + 2];
                if (st->has) {
                    st->bank = bank;
                    st->has_bank = 1;
                }
                if (bank < 64 && banks[bank] >= 0)
                    deps[n_deps++] = banks[bank];
                if (st->has && st->has_bank && banks[st->bank] >= 0) {
                    long dep = banks[st->bank];
                    int seen = 0;
                    for (j = 0; j < n_deps; j++)
                        if (deps[j] == dep)
                            seen = 1;
                    if (!seen)
                        deps[n_deps++] = dep;
                }
            } else if (st->has && st->has_bank &&
                       banks[st->bank] >= 0) {
                long dep = banks[st->bank];
                int seen = 0;
                for (j = 0; j < n_deps; j++)
                    if (deps[j] == dep)
                        seen = 1;
                if (!seen)
                    deps[n_deps++] = dep;
            }
            hex = hex_bytes(raw + pos, (size_t)SIZES[cmd - 0x90]);
            pidx = (long)b->n_packets;
            p = packet_add(b, chip, -1, e->vgmticks, (long)i, hex,
                           "stream_control", (long)i);
            free(hex);
            for (j = 0; j < n_deps; j++) {
                int dup = 0, m;
                for (m = 0; m < (int)p->n_deps; m++)
                    if (p->deps[m] == (int)deps[j])
                        dup = 1;
                if (!dup)
                    int_push(&p->deps, &p->n_deps, &p->cap_deps,
                             (int)deps[j]);
            }
            (void)pidx;
            continue;
        }
        if (cmd == 0x68) {
            char *hex;
            Packet *p;
            int j;
            if (raw[pos + 1] != 0x66) {
                snprintf(errbuf, errbuf_size,
                         "native stage: invalid PCM RAM block marker "
                         "at 0x%zX", pos);
                return -1;
            }
            hex = hex_bytes(raw + pos, 12);
            p = packet_add(b, "pcm", -1, e->vgmticks, (long)i, hex,
                           "ram_copy", (long)i);
            free(hex);
            {
                JVal *decision = jv_array();
                jv_push(decision, jv_string("opaque_pcm_ram_copy"));
                jv_push(decision, jv_int((long long)i));
                builder_decide(b, decision);
            }
            for (j = 0; j < n_bank_order; j++)
                int_push(&p->deps, &p->n_deps, &p->cap_deps,
                         (int)banks[bank_order[j]]);
            continue;
        }
        if (cmd == 0xE0 || (cmd >= 0x80 && cmd <= 0x8F)) {
            int device = device_get(b, "opn2", 0);
            char *hex;
            Packet *p;
            int j;
            hex = hex_bytes(raw + pos, cmd == 0xE0 ? 5 : 1);
            p = packet_add(b, "opn2", device, e->vgmticks, (long)i,
                           hex, cmd == 0xE0 ? "dac_seek" : "dac_inline",
                           (long)i);
            free(hex);
            for (j = 0; j < n_bank_order; j++)
                int_push(&p->deps, &p->n_deps, &p->cap_deps,
                         (int)banks[bank_order[j]]);
            continue;
        }
        {
            const char *chip = command_chip_name(cmd);
            int instance, device;
            if (!chip) {
                snprintf(errbuf, errbuf_size,
                         "native stage: unsupported command 0x%02X "
                         "at 0x%zX", cmd, pos);
                return -1;
            }
            instance = command_instance(cmd, raw, pos);
            device = device_get(b, chip, instance);
            if (strcmp(chip, "opn2") == 0 &&
                (cmd == 0x52 || cmd == 0xA2) && raw[pos + 1] == 0x2A) {
                char *hex = hex_bytes(raw + pos, 3);
                packet_add(b, chip, device, e->vgmticks, (long)i, hex,
                           "dac_data_register", (long)i);
                free(hex);
            } else if (strcmp(chip, "msm6258") == 0 ||
                       strcmp(chip, "msm6295") == 0 ||
                       strcmp(chip, "segapcm") == 0 ||
                       strcmp(chip, "c140") == 0) {
                char *hex = hex_bytes(raw + pos,
                                      (cmd == 0xC0 || cmd == 0xD4)
                                          ? 4 : 3);
                packet_add(b, chip, device, e->vgmticks, (long)i, hex,
                           "native_pcm_register", (long)i);
                free(hex);
            } else if (strcmp(chip, "opna") == 0 &&
                       (cmd == 0x57 || cmd == 0xA7) &&
                       raw[pos + 1] < 0x11) {
                char *hex = hex_bytes(raw + pos, 3);
                packet_add(b, chip, device, e->vgmticks, (long)i, hex,
                           "adpcm_b_register", (long)i);
                free(hex);
            } else if (strcmp(chip, "opll") == 0) {
                decode_opll(b, device, raw[pos + 1], raw[pos + 2],
                            e->vgmticks, (long)i);
            } else if (strcmp(chip, "psg") == 0) {
                decode_psg(b, device, raw[pos + 1], raw[pos + 2],
                           e->vgmticks, (long)i);
            } else if (strcmp(chip, "scc") == 0) {
                decode_scc(b, device, raw[pos + 1] & 127,
                           raw[pos + 2], raw[pos + 3], e->vgmticks,
                           (long)i);
            } else {
                nfm_decode(b, chip, device, cmd, raw, pos,
                           e->vgmticks, (long)i, &dcsg_latch[device],
                           &huc_latch[device]);
            }
        }
    }
    return 0;
}

/* Build the shared representation and hand the live Builder to
 * the caller (milestone 8: the variants stage consumes it in
 * memory instead of through the dump CSVs).  The caller owns the
 * Builder and releases it with native_builder_free.  The Builder
 * must be zero-initialised before the call. */
int native_build(const uint8_t *data, size_t size, const VgmHeader *header,
                 Builder *bp, char *errbuf, size_t errbuf_size)
{
    EventList events;
    VgmStats stats;
    Builder *b = bp;
    size_t i;

    memset(&events, 0, sizeof events);
    if (vgm_walk_events(data, size, header, collect_event, &events,
                        &stats) != 0) {
        snprintf(errbuf, errbuf_size,
                 "native stage: stream walk failed at 0x%zX",
                 stats.error_offset);
        free(events.v);
        return -1;
    }
    b->end_sample = stats.total_samples;
    b->raw = data;
    b->raw_size = size;
    b->version = header->version;
    {
        uint32_t off = 0;
        if (b->version >= 0x150 && size >= 0x38)
            off = (uint32_t)data[0x34] | ((uint32_t)data[0x35] << 8) |
                  ((uint32_t)data[0x36] << 16) |
                  ((uint32_t)data[0x37] << 24);
        b->nstart = off ? 0x34 + (size_t)off : 0x40;
    }

    /* _Builder.commands(): waits and the end command keep their
     * order index but produce no record. Data blocks, DAC stream
     * commands and PCM RAM copies become packets; register writes
     * become controls through the chip decoders. */
    if (native_commands(b, &events, errbuf, errbuf_size) != 0) {
        free(events.v);
        return -1;
    }
    /* Builders, in build_native_performance order: the FM gate
     * builder, the DCSG builder, the legacy PSG/SCC gates, then
     * the register-state builders (_opll, _y8950, _ymf262,
     * _opna_aux, _opn_aux). */
    nfm_huc6280_units_build(b, events.v, events.n);
    nfm_nesapu_units_build(b, events.v, events.n);
    nfm_fm_build_all(b, events.v, events.n);
    nfm_opn2_pcm_build(b, events.v, events.n);
    nfm_msm6258_pcm_build(b, events.v, events.n);
    nfm_segapcm_pcm_build(b, events.v, events.n);
    nfm_dcsg_build(b, events.v, events.n);
    legacy_run(b, data, header, &events);
    /* _opll for each opll device, in device creation order. */
    for (i = 0; i < b->n_devices; i++)
        if (strcmp(b->devices[i].chip, "opll") == 0)
            opll_run_device(b, (int)i);
    nfm_y8950_build(b);
    nfm_ymf262_build(b);
    nfm_opna_aux_build(b);
    nfm_opn_aux_build(b);
    /* Membership: each control learns the units referencing it,
     * in unit order. */
    for (i = 0; i < b->n_units; i++) {
        size_t j;
        for (j = 0; j < b->units[i].n_cids; j++) {
            Control *c = &b->controls[b->units[i].cids[j]];
            int_push(&c->unit_ids, &c->n_unit_ids, &c->cap_unit_ids,
                     (int)i);
        }
    }
    free(events.v);
    return 0;
}

void native_builder_free(Builder *b)
{
    builder_free(b);
}

int native_dump(const Builder *b, const char *outdir, const char *stem)
{
    return dump_all(b, outdir, stem);
}

int native_run(const uint8_t *data, size_t size, const VgmHeader *header,
               const char *outdir, const char *stem,
               int score_boundaries,
               char *errbuf, size_t errbuf_size)
{
    Builder b;
    int rc = -1;

    memset(&b, 0, sizeof b);
    b.score_boundaries = score_boundaries;
    if (native_build(data, size, header, &b, errbuf, errbuf_size) != 0)
        goto done;
    if (dump_all(&b, outdir, stem) != 0) {
        snprintf(errbuf, errbuf_size,
                 "native stage: cannot write dump CSVs in %s", outdir);
        goto done;
    }
    rc = 0;
done:
    builder_free(&b);
    return rc;
}
