#include "mml.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* ---------------------------------------------------------------- */
/* py/mml_utils.py: tone table and conversions                       */
/* ---------------------------------------------------------------- */

typedef struct {
    long        key;
    const char *tone;
} ToneEntry;

/* REG2TONE, keys descending (the dict order is irrelevant; the
 * nearest-higher scan uses the descending key list). */
static const ToneEntry REG2TONE[] = {
    {3421, "o1c"}, {3228, "o1c+"}, {3047, "o1d"}, {2876, "o1d+"},
    {2715, "o1e"}, {2562, "o1f"}, {2419, "o1f+"}, {2283, "o1g"},
    {2155, "o1g+"}, {2034, "o1a"}, {1920, "o1a+"}, {1812, "o1b"},
    {1711, "o2c"}, {1614, "o2c+"}, {1524, "o2d"}, {1438, "o2d+"},
    {1358, "o2e"}, {1281, "o2f"}, {1210, "o2f+"}, {1142, "o2g"},
    {1078, "o2g+"}, {1017, "o2a"}, {960, "o2a+"}, {906, "o2b"},
    {855, "o3c"}, {807, "o3c+"}, {762, "o3d"}, {719, "o3d+"},
    {679, "o3e"}, {641, "o3f"}, {605, "o3f+"}, {571, "o3g"},
    {539, "o3g+"}, {509, "o3a"}, {480, "o3a+"}, {453, "o3b"},
    {428, "o4c"}, {404, "o4c+"}, {381, "o4d"}, {360, "o4d+"},
    {339, "o4e"}, {320, "o4f"}, {302, "o4f+"}, {285, "o4g"},
    {269, "o4g+"}, {254, "o4a"}, {240, "o4a+"}, {227, "o4b"},
    {214, "o5c"}, {202, "o5c+"}, {190, "o5d"}, {180, "o5d+"},
    {170, "o5e"}, {160, "o5f"}, {151, "o5f+"}, {143, "o5g"},
    {135, "o5g+"}, {127, "o5a"}, {120, "o5a+"}, {113, "o5b"},
    {107, "o6c"}, {101, "o6c+"}, {95, "o6d"}, {90, "o6d+"},
    {85, "o6e"}, {80, "o6f"}, {76, "o6f+"}, {71, "o6g"},
    {67, "o6g+"}, {64, "o6a"}, {60, "o6a+"}, {57, "o6b"},
    {53, "o7c"}, {50, "o7c+"}, {48, "o7d"}, {45, "o7d+"},
    {42, "o7e"}, {40, "o7f"}, {38, "o7f+"}, {36, "o7g"},
    {34, "o7g+"}, {32, "o7a"}, {30, "o7a+"}, {28, "o7b"},
    {27, "o8c"}, {25, "o8c+"}, {24, "o8d"}, {22, "o8d+"},
    {21, "o8e"}, {20, "o8f"}, {19, "o8f+"}, {18, "o8g"},
    {17, "o8g+"}, {16, "o8a"}, {15, "o8a+"}, {14, "o8b"},
    {0, "rest"},
};
#define N_TONES (sizeof REG2TONE / sizeof REG2TONE[0])

const char *mml_get_tone(long reg)
{
    size_t i;
    long stamp_key = 3421;
    const char *stamp_tone = "o1c";
    if (reg == 0)
        return "r";
    for (i = 0; i < N_TONES; i++) {
        if (REG2TONE[i].key == reg)
            return REG2TONE[i].tone;
    }
    for (i = 0; i < N_TONES; i++) {
        if (REG2TONE[i].key > reg) {
            stamp_key = REG2TONE[i].key;
            stamp_tone = REG2TONE[i].tone;
        } else {
            (void)stamp_key;
            return stamp_tone;
        }
    }
    return stamp_tone;
}

long mml_get_octave(long reg)
{
    const char *tone = mml_get_tone(reg);
    if (strcmp(tone, "r") == 0)
        return 1;
    return tone[1] - '0';
}

const char *mml_get_scale(long reg)
{
    const char *tone = mml_get_tone(reg);
    if (strcmp(tone, "r") == 0)
        return "r";
    return tone + 2;
}

long mml_get_ticks(double t)
{
    long ticks = (long)ceil(t * 60.0);
    if (ticks == 1)
        ticks = 0;
    return ticks;
}

/* ---------------------------------------------------------------- */
/* Text machinery                                                    */
/* ---------------------------------------------------------------- */

#include <stdarg.h>
#include <stdio.h>

#include "opll.h"

typedef struct {
    char  *buf;
    size_t len, cap;
} Text;

static void tx_init(Text *t)
{
    t->cap = 256;
    t->len = 0;
    t->buf = (char *)malloc(t->cap);
    t->buf[0] = '\0';
}

static void tx_free(Text *t)
{
    free(t->buf);
    t->buf = NULL;
    t->len = t->cap = 0;
}

static void tx_addn(Text *t, const char *p, size_t n)
{
    if (t->len + n + 1 > t->cap) {
        while (t->len + n + 1 > t->cap)
            t->cap *= 2;
        t->buf = (char *)realloc(t->buf, t->cap);
    }
    memcpy(t->buf + t->len, p, n);
    t->len += n;
    t->buf[t->len] = '\0';
}

static void tx_adds(Text *t, const char *p)
{
    tx_addn(t, p, strlen(p));
}

static void tx_addf(Text *t, const char *fmt, ...)
{
    char scratch[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(scratch, sizeof scratch, fmt, ap);
    va_end(ap);
    tx_adds(t, scratch);
}

/* A per-channel list of MML fragments (Python's mml_buffer lists). */
typedef struct {
    char **items;
    size_t n, cap;
} Items;

static void items_add(Items *list, const char *s)
{
    if (list->n == list->cap) {
        list->cap = list->cap ? list->cap * 2 : 16;
        list->items = (char **)realloc(
            list->items, list->cap * sizeof(char *));
    }
    list->items[list->n] = (char *)malloc(strlen(s) + 1);
    strcpy(list->items[list->n], s);
    list->n++;
}

static void items_free(Items *list)
{
    size_t i;
    for (i = 0; i < list->n; i++)
        free(list->items[i]);
    free(list->items);
    list->items = NULL;
    list->n = list->cap = 0;
}

/* py/mml_utils.estimate_mml_used over one channel's fragments. */
static long estimate_used(const Items *list)
{
    long used = 0;
    size_t i;
    for (i = 0; i < list->n; i++) {
        const char *p = list->items[i];
        while (p) {
            const char *nl = strchr(p, '\n');
            size_t len = nl ? (size_t)(nl - p) : strlen(p);
            size_t a = 0, b = len, k;
            /* line.strip() emptiness / comment test */
            while (a < b && (p[a] == ' ' || p[a] == '\t' ||
                             p[a] == '\r' || p[a] == '\x0B' ||
                             p[a] == '\x0C'))
                a++;
            if (a < b && p[a] != ';') {
                for (k = 0; k < len; k++)
                    if (p[k] != ' ' && p[k] != '\t' && p[k] != '\r')
                        used++;
            }
            p = nl ? nl + 1 : NULL;
            if (p && !*p)
                p = NULL;
        }
    }
    return used;
}

/* py/mml_utils.estimate_alloc with its defaults. */
static long estimate_alloc_for(long used)
{
    long margin = (long)ceil((double)used * 0.15);
    long alloc;
    if (margin < 64)
        margin = 64;
    alloc = used + 32 + margin;
    return ((alloc + 15) / 16) * 16;
}

/* py/mml_utils.track_id_to_mgsdrv. */
static char track_id_of(long ch_num, char out[2])
{
    if (ch_num >= 1 && ch_num <= 9)
        out[0] = (char)('0' + ch_num);
    else
        out[0] = (char)('a' + (ch_num - 10));
    out[1] = '\0';
    return out[0];
}

/* ---------------------------------------------------------------- */
/* py/mml_utils.py: length and note-token helpers                    */
/* ---------------------------------------------------------------- */

static void ticks_to_mml_length(Text *out, long ticks,
                                const char *scale)
{
    static const long table[7][2] = {
        {64, 1}, {32, 2}, {16, 4}, {8, 8}, {4, 16}, {2, 32}, {1, 64}
    };
    long remaining = ticks;
    int parts = 0, i;
    for (i = 0; i < 7; i++) {
        while (remaining >= table[i][0]) {
            tx_addf(out, "%s%ld", scale, table[i][1]);
            remaining -= table[i][0];
            parts++;
        }
    }
    if (!parts)
        tx_adds(out, "r64");
}

static void mgs_length_to_str(Text *out, const char *scale,
                              long length)
{
    int parts = 0;
    while (length > 0) {
        if (length >= 64) {
            tx_addf(out, "%s1", scale);
            length -= 64;
        } else if (length >= 48) {
            tx_addf(out, "%s2.", scale);
            length -= 48;
        } else if (length >= 32) {
            tx_addf(out, "%s2", scale);
            length -= 32;
        } else if (length >= 16) {
            tx_addf(out, "%s4", scale);
            length -= 16;
        } else if (length >= 12) {
            tx_addf(out, "%s8.", scale);
            length -= 12;
        } else if (length >= 8) {
            tx_addf(out, "%s8", scale);
            length -= 8;
        } else if (length >= 6) {
            tx_addf(out, "%s16.", scale);
            length -= 6;
        } else if (length >= 4) {
            tx_addf(out, "%s16", scale);
            length -= 4;
        } else if (length == 3) {
            tx_addf(out, "%s32.", scale);
            length -= 3;
        } else if (length == 2) {
            tx_addf(out, "%s32", scale);
            length -= 2;
        } else if (length == 1) {
            tx_adds(out, scale);
            length -= 1;
        } else {
            tx_addf(out, "[%s]%ld", scale, length);
            length = 0;
        }
        parts++;
    }
    if (!parts)
        tx_addf(out, "%s64", scale);
}

static void mgs_octave_prefix(Text *out, long o, long o_stamp)
{
    long diff = o - o_stamp, k;
    if (diff > 3 || diff < -3) {
        tx_addf(out, "o%ld", o);
        return;
    }
    if (diff < 0)
        for (k = 0; k < -diff; k++)
            tx_adds(out, "<");
    else
        for (k = 0; k < diff; k++)
            tx_adds(out, ">");
}

static void mgs_vol_prefix(Text *out, long v, long v_diff, long cnt,
                           long v_stamp)
{
    long k;
    if (cnt == 1)
        v_diff = v - v_stamp;
    if (v_diff > 3 || v_diff < -3) {
        tx_addf(out, "v%ld", v);
        return;
    }
    if (v_diff < 0)
        for (k = 0; k < -v_diff; k++)
            tx_adds(out, "(");
    else
        for (k = 0; k < v_diff; k++)
            tx_adds(out, ")");
}

/* get_mgs_note_token / get_mgs_note_token_pct. */
static void mgs_note_token(Text *out, long l, long v, long v_diff,
                           const char *scale, long cnt, long o,
                           long o_stamp, long v_stamp, int pct)
{
    Text body;
    tx_init(&body);
    mgs_vol_prefix(&body, v, v_diff, cnt, v_stamp);
    if (pct)
        tx_addf(&body, "%s%%%ld", scale, l);
    else
        mgs_length_to_str(&body, scale, l);
    mgs_octave_prefix(out, o, o_stamp);
    if (cnt > 1) {
        tx_adds(out, "[");
        tx_adds(out, body.buf);
        tx_addf(out, "]%ld", cnt);
    } else {
        tx_adds(out, body.buf);
    }
    tx_free(&body);
}

/* ---------------------------------------------------------------- */
/* py/mml_utils.compress_mml_text                                    */
/* ---------------------------------------------------------------- */

static int is_space_char(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' ||
           c == '\x0B' || c == '\x0C';
}

/* Compress one line (without its terminator handling: the caller
 * passes the line including any trailing newline, mirroring
 * splitlines(keepends=True)). */
static void compress_line(Text *out, const char *line)
{
    size_t len = strlen(line), lead = 0, slen, i;
    const char *stripped;
    /* stripped = line.lstrip() */
    while (lead < len && is_space_char(line[lead]))
        lead++;
    stripped = line + lead;
    slen = len - lead;
    if (slen > 1 && stripped[0] != '\0' &&
        ((stripped[0] >= '0' && stripped[0] <= '9') ||
         (stripped[0] >= 'a' && stripped[0] <= 'h')) &&
        stripped[1] == ' ') {
        /* tokenise stripped by whitespace */
        char **tokens = NULL;
        size_t ntok = 0, cap = 0, pos = 0;
        size_t trail_len;
        while (pos < slen) {
            size_t start;
            while (pos < slen && is_space_char(stripped[pos]))
                pos++;
            if (pos >= slen)
                break;
            start = pos;
            while (pos < slen && !is_space_char(stripped[pos]))
                pos++;
            if (ntok == cap) {
                cap = cap ? cap * 2 : 16;
                tokens = (char **)realloc(tokens,
                                          cap * sizeof(char *));
            }
            tokens[ntok] = (char *)malloc(pos - start + 1);
            memcpy(tokens[ntok], stripped + start, pos - start);
            tokens[ntok][pos - start] = '\0';
            ntok++;
        }
        if (ntok > 1) {
            /* trailing = line[len(line.rstrip('\r\n')):] */
            trail_len = 0;
            while (trail_len < len &&
                   (line[len - 1 - trail_len] == '\r' ||
                    line[len - 1 - trail_len] == '\n'))
                trail_len++;
            tx_addn(out, line, lead);
            tx_adds(out, tokens[0]);
            /* RLE over tokens[1:] */
            i = 1;
            while (i < ntok) {
                size_t j = i, count;
                while (j < ntok &&
                       strcmp(tokens[j], tokens[i]) == 0)
                    j++;
                count = j - i;
                if (count >= 2) {
                    tx_addf(out, " [%s]%zu", tokens[i], count);
                } else {
                    size_t k;
                    for (k = 0; k < count; k++)
                        tx_addf(out, " %s", tokens[i]);
                }
                i = j;
            }
            tx_addn(out, line + len - trail_len, trail_len);
            for (i = 0; i < ntok; i++)
                free(tokens[i]);
            free(tokens);
            return;
        }
        for (i = 0; i < ntok; i++)
            free(tokens[i]);
        free(tokens);
    }
    tx_adds(out, line);
}

static char *compress_mml_text(const char *text)
{
    Text out;
    const char *p = text;
    tx_init(&out);
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) + 1 : strlen(p);
        char *line = (char *)malloc(len + 1);
        memcpy(line, p, len);
        line[len] = '\0';
        compress_line(&out, line);
        free(line);
        p += len;
    }
    return out.buf;
}

static int write_text_file(const char *dir, const char *name,
                           const char *text)
{
    char path[1024];
    FILE *fp;
    snprintf(path, sizeof path, "%s/%s", dir, name);
    fp = fopen(path, "wb");
    if (!fp)
        return -1;
    fputs(text, fp);
    fclose(fp);
    return 0;
}

/* ---------------------------------------------------------------- */
/* OPLL (py/opll_mml.py)                                             */
/* ---------------------------------------------------------------- */

static const char *const SCALE_NAMES[12] = {
    "c", "c+", "d", "d+", "e", "f", "f+", "g", "g+", "a", "a+", "b"
};

static const char *const PRESET_NAMES[16] = {
    "User Defined", "Violin", "Guitar", "Piano", "Flute",
    "Clarinet", "Oboe", "Trumpet", "Organ", "Horn", "Synthesizer",
    "Harpsichord", "Vibraphone", "Synthesizer Bass",
    "Acoustic Bass", "Electric Guitar"
};

/* py/opll_mml._opll_note. Writes octave and scale name. */
static void opll_note(long fnum, long block, long *octave,
                      const char **scale)
{
    double freq, midi;
    long midi_int;
    if (fnum == 0) {
        *octave = 1;
        *scale = "r";
        return;
    }
    freq = 49716.0 * (double)fnum * (double)(1 << block) / 524288.0;
    if (freq < 16.0) {
        *octave = 1;
        *scale = "r";
        return;
    }
    midi = 69.0 + 12.0 * log2(freq / 440.0);
    midi_int = (long)nearbyint(midi);
    *octave = midi_int / 12 - 1;
    if (*octave < 1)
        *octave = 1;
    if (*octave > 8)
        *octave = 8;
    *scale = SCALE_NAMES[midi_int % 12];
}

typedef struct {
    uint8_t bytes[8];
} Patch;

typedef struct {
    long  ticks;
    Patch patch;
} PatchEvent;

typedef struct {
    int   is_user;
    long  inst;
    Patch patch;
} VoiceKey;

/* Voice assignment state (py/opll_mml._assign_voice_ids). */
typedef struct {
    PatchEvent *timeline;
    size_t      n_timeline, cap_timeline;
    VoiceKey   *keys;       /* voice_table in encounter order */
    size_t      n_keys, cap_keys;
    Patch      *user_patches; /* at_v_num - 1 -> patch */
    size_t      n_user, cap_user;
    int         warned_note;
} VoiceAssign;

static int hexval(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

/* Parse one voice-CSV row text; returns 1 and fills the outputs
 * when the row is a usable 'patch' row. Mirrors the Python reader,
 * including its skip of rows whose hex does not parse. */
static int parse_patch_row(const char *text, long *ticks_out,
                           Patch *patch_out)
{
    /* fields: type,time,ch,ticks,inst,vol,patch_hex */
    const char *fields[7];
    size_t lens[7];
    const char *p = text;
    int i;
    for (i = 0; i < 7; i++) {
        const char *comma = strchr(p, ',');
        fields[i] = p;
        if (i < 6) {
            if (!comma)
                return 0;
            lens[i] = (size_t)(comma - p);
            p = comma + 1;
        } else {
            lens[i] = strlen(p);
        }
    }
    if (lens[0] != 5 || memcmp(fields[0], "patch", 5) != 0)
        return 0;
    {
        char tmp[32];
        size_t n = lens[3] < 31 ? lens[3] : 31;
        memcpy(tmp, fields[3], n);
        tmp[n] = '\0';
        *ticks_out = strtol(tmp, NULL, 10);
    }
    {
        /* patch_hex (stripped), bytes from pairs at 0,2,...,14 */
        const char *hex = fields[6];
        size_t hlen = lens[6];
        int b;
        while (hlen && (*hex == ' ' || *hex == '\t')) {
            hex++;
            hlen--;
        }
        while (hlen && (hex[hlen - 1] == ' ' || hex[hlen - 1] == '\t'))
            hlen--;
        for (b = 0; b < 8; b++) {
            size_t i0 = (size_t)b * 2;
            int hi, lo = 0;
            if (i0 >= hlen)
                return 0;
            hi = hexval(hex[i0]);
            if (hi < 0)
                return 0;
            if (i0 + 1 < hlen) {
                lo = hexval(hex[i0 + 1]);
                if (lo < 0)
                    return 0;
                patch_out->bytes[b] = (uint8_t)(hi * 16 + lo);
            } else {
                patch_out->bytes[b] = (uint8_t)hi;
            }
        }
    }
    return 1;
}

static void va_init(VoiceAssign *va, const OpllState *opll)
{
    size_t i;
    memset(va, 0, sizeof *va);
    for (i = 0; i < opll->voice.count; i++) {
        long ticks;
        Patch patch;
        if (!parse_patch_row(opll->voice.rows[i].text, &ticks,
                             &patch))
            continue;
        if (va->n_timeline == va->cap_timeline) {
            va->cap_timeline = va->cap_timeline
                                   ? va->cap_timeline * 2
                                   : 16;
            va->timeline = (PatchEvent *)realloc(
                va->timeline, va->cap_timeline * sizeof(PatchEvent));
        }
        va->timeline[va->n_timeline].ticks = ticks;
        va->timeline[va->n_timeline].patch = patch;
        va->n_timeline++;
    }
}

static void va_free(VoiceAssign *va)
{
    free(va->timeline);
    free(va->keys);
    free(va->user_patches);
}

static void va_patch_at(const VoiceAssign *va, long tick, Patch *out)
{
    size_t i;
    memset(out->bytes, 0, 8);
    for (i = 0; i < va->n_timeline; i++) {
        if (va->timeline[i].ticks <= tick)
            *out = va->timeline[i].patch;
        else
            break;
    }
}

static int va_voice_id(VoiceAssign *va, const VoiceKey *key)
{
    size_t i;
    for (i = 0; i < va->n_keys; i++) {
        const VoiceKey *k = &va->keys[i];
        if (k->is_user == key->is_user &&
            (key->is_user
                 ? memcmp(k->patch.bytes, key->patch.bytes, 8) == 0
                 : k->inst == key->inst))
            return (int)i;
    }
    if (va->n_keys == va->cap_keys) {
        va->cap_keys = va->cap_keys ? va->cap_keys * 2 : 16;
        va->keys = (VoiceKey *)realloc(va->keys,
                                       va->cap_keys * sizeof(VoiceKey));
    }
    va->keys[va->n_keys] = *key;
    return (int)va->n_keys++;
}

/* 1-based @v number for a user patch, interning on first use. */
static int va_user_v_num(VoiceAssign *va, const Patch *patch)
{
    size_t i;
    for (i = 0; i < va->n_user; i++)
        if (memcmp(va->user_patches[i].bytes, patch->bytes, 8) == 0)
            return (int)i + 1;
    if (va->n_user == va->cap_user) {
        va->cap_user = va->cap_user ? va->cap_user * 2 : 8;
        va->user_patches = (Patch *)realloc(
            va->user_patches, va->cap_user * sizeof(Patch));
    }
    va->user_patches[va->n_user] = *patch;
    return (int)++va->n_user;
}

static long seg_long(const Segment *sg, int field)
{
    const char *v = sg->vals[field];
    return v ? strtol(v, NULL, 10) : 0;
}

/* Decoded MGSDRV @v fields of a user patch
 * (py/opll_mml._ym2413_patch_to_mgsdrv). */
typedef struct {
    long tl, fb;
    long mod[11], car[11];
} PatchDef;

static void patch_def(const Patch *p, PatchDef *d)
{
    const uint8_t *r = p->bytes;
    d->tl = r[1] & 0x3F;
    d->fb = r[5] & 0x07;
    d->mod[0] = (r[2] >> 4) & 0x0F;
    d->mod[1] = r[2] & 0x0F;
    d->mod[2] = (r[3] >> 4) & 0x0F;
    d->mod[3] = r[3] & 0x0F;
    d->mod[4] = (r[1] >> 6) & 0x03;
    d->mod[5] = r[0] & 0x0F;
    d->mod[6] = (r[0] >> 7) & 0x01;
    d->mod[7] = (r[0] >> 6) & 0x01;
    d->mod[8] = (r[0] >> 5) & 0x01;
    d->mod[9] = (r[0] >> 4) & 0x01;
    d->mod[10] = (r[5] >> 3) & 0x01;
    d->car[0] = (r[6] >> 4) & 0x0F;
    d->car[1] = r[6] & 0x0F;
    d->car[2] = (r[7] >> 4) & 0x0F;
    d->car[3] = r[7] & 0x0F;
    d->car[4] = (r[5] >> 6) & 0x03;
    d->car[5] = r[4] & 0x0F;
    d->car[6] = (r[4] >> 7) & 0x01;
    d->car[7] = (r[4] >> 6) & 0x01;
    d->car[8] = (r[4] >> 5) & 0x01;
    d->car[9] = (r[4] >> 4) & 0x01;
    d->car[10] = (r[5] >> 4) & 0x01;
}

/* The shared file header of both OPLL compress variants. */
static char *opll_build_header(const char *stem, int num_channels,
                               int tempo, Items *buffers,
                               const VoiceAssign *va)
{
    Text out;
    int ch;
    size_t i;
    tx_init(&out);
    tx_adds(&out, ";[name=opll]\n");
    tx_addf(&out, "#opll_mode %d\n", num_channels == 6 ? 1 : 0);
    tx_addf(&out, "#tempo %d\n", tempo);
    tx_addf(&out, "#title { \"%s\"}\n", stem);
    for (ch = 0; ch < num_channels; ch++) {
        char tid[2];
        track_id_of(ch + 9, tid);
        tx_addf(&out, "#alloc %s=%ld\n", tid,
                estimate_alloc_for(estimate_used(&buffers[ch])));
    }
    if (va->n_user) {
        size_t n;
        tx_adds(&out, "\n");
        for (n = 0; n < va->n_user; n++) {
            PatchDef d;
            int k;
            patch_def(&va->user_patches[n], &d);
            tx_addf(&out, "@v%zu = {\n", n + 1);
            tx_adds(&out, ";       TL FB\n");
            tx_addf(&out, "        %2ld, %ld,\n", d.tl, d.fb);
            tx_adds(&out, "; AR DR SL RR KL MT AM VB EG KR DT\n");
            tx_adds(&out, "  ");
            for (k = 0; k < 11; k++)
                tx_addf(&out, k ? ", %2ld" : "%2ld", d.mod[k]);
            tx_adds(&out, ",\n  ");
            for (k = 0; k < 11; k++)
                tx_addf(&out, k ? ", %2ld" : "%2ld", d.car[k]);
            tx_adds(&out, " }\n\n");
        }
    }
    if (va->n_keys) {
        tx_adds(&out, "; === OPLL Voice Table ===\n");
        for (i = 0; i < va->n_keys; i++) {
            const VoiceKey *k = &va->keys[i];
            if (!k->is_user) {
                tx_addf(&out, ";@voice %02zu preset inst=%ld (%s)\n",
                        i, k->inst,
                        (k->inst >= 0 && k->inst < 16)
                            ? PRESET_NAMES[k->inst]
                            : "?");
            } else {
                int b;
                tx_addf(&out, ";@voice %02zu user patch=", i);
                for (b = 0; b < 8; b++)
                    tx_addf(&out, "%02x", k->patch.bytes[b]);
                tx_adds(&out, "\n");
            }
        }
        tx_adds(&out, "; =========================\n");
    }
    if (va->warned_note)
        tx_adds(&out, "; NOTE: inst=0 used but no user patch "
                      "registers (0x00-0x07) were written; using "
                      "all-zero patch\n");
    tx_adds(&out, "\n");
    return out.buf;
}

/* Per-channel segment index buckets for channels 0..8. */
typedef struct {
    size_t *idx;
    size_t  n, cap;
} SegBucket;

static void bucket_push(SegBucket *b, size_t idx)
{
    if (b->n == b->cap) {
        b->cap = b->cap ? b->cap * 2 : 32;
        b->idx = (size_t *)realloc(b->idx, b->cap * sizeof(size_t));
    }
    b->idx[b->n++] = idx;
}

typedef struct {
    VoiceAssign va;
    SegBucket buckets[9];
    char **at_tokens;
    int *voice_ids;
    Items buffers[9];
} OpllGen;

static void opll_gen_init(OpllGen *gen, const SegmentList *segs,
                          const OpllState *opll)
{
    int ch;
    memset(gen, 0, sizeof *gen);
    va_init(&gen->va, opll);
    gen->at_tokens = (char **)calloc(segs->count ? segs->count : 1,
                                     sizeof(char *));
    gen->voice_ids = (int *)calloc(segs->count ? segs->count : 1,
                                   sizeof(int));
    {
        size_t i;
        for (i = 0; i < segs->count; i++) {
            long c = seg_long(&segs->segs[i], S_CH);
            if (c >= 0 && c < 9)
                bucket_push(&gen->buckets[c], i);
        }
    }
    /* _assign_voice_ids over channels 0..8 in order. */
    for (ch = 0; ch < 9; ch++) {
        size_t i;
        for (i = 0; i < gen->buckets[ch].n; i++) {
            size_t si = gen->buckets[ch].idx[i];
            const Segment *sg = &segs->segs[si];
            long inst = seg_long(sg, S_INST);
            char token[24];
            VoiceKey key;
            memset(&key, 0, sizeof key);
            if (inst != 0) {
                key.is_user = 0;
                key.inst = inst;
                snprintf(token, sizeof token, "@%ld", inst);
            } else {
                Patch patch;
                va_patch_at(&gen->va, seg_long(sg, S_TICK_START), &patch);
                if (!gen->va.n_timeline && !gen->va.warned_note)
                    gen->va.warned_note = 1;
                key.is_user = 1;
                key.patch = patch;
                /* Python quirk: despite the docstring, the
                 * segment token for a user patch is '@{N}'
                 * (plain number, like a preset); '@v{N}' only
                 * appears in the definition blocks. */
                snprintf(token, sizeof token, "@%d",
                         va_user_v_num(&gen->va, &patch));
            }
            gen->voice_ids[si] = va_voice_id(&gen->va, &key);
            gen->at_tokens[si] = (char *)malloc(strlen(token) + 1);
            strcpy(gen->at_tokens[si], token);
        }
    }
}

static void opll_gen_free(OpllGen *gen, const SegmentList *segs)
{
    int ch;
    size_t i;
    for (ch = 0; ch < 9; ch++) {
        items_free(&gen->buffers[ch]);
        free(gen->buckets[ch].idx);
    }
    for (i = 0; i < segs->count; i++)
        free(gen->at_tokens[i]);
    free(gen->at_tokens);
    free(gen->voice_ids);
    va_free(&gen->va);
}

/* One uncompressed OPLL text: mode 0 = _generate_mml_mgs_pct,
 * 1 = _generate_mml_impl(raw_ticks=False),
 * 2 = _generate_mml_impl(raw_ticks=True). */
static char *opll_build_text(OpllGen *gen, const SegmentList *segs,
                             const char *stem, int num_channels, int mode)
{
    VoiceAssign *va = &gen->va;
    SegBucket *buckets = gen->buckets;
    char **at_tokens = gen->at_tokens;
    Items *buffers = gen->buffers;
    int pct = mode == 0;
    int raw = mode == 2;
    Text full;
    char *header;
    int ch;
        for (ch = 0; ch < num_channels; ch++) {
            char tid[2];
            Text cur;
            long l_cnt = 0, o_stamp = 0;
            long v_stamp = pct ? 0 : -1;
            char at_stamp[24] = "";
            int is_first_group = 1, note_cnt = 0;
            size_t i;
            track_id_of(ch + 9, tid);
            items_free(&buffers[ch]);
            {
                char start[40];
                snprintf(start, sizeof start, "\n\n;ch%s start", tid);
                items_add(&buffers[ch], start);
            }
            tx_init(&cur);
            for (i = 0; i < buckets[ch].n; i++) {
                size_t si = buckets[ch].idx[i];
                const Segment *sg = &segs->segs[si];
                long tick_start = seg_long(sg, S_TICK_START);
                long tick_end = seg_long(sg, S_TICK_END);
                long length = tick_end - tick_start;
                long keyon = seg_long(sg, S_KEYON);
                long fnum = seg_long(sg, S_FNUM);
                long block = seg_long(sg, S_BLOCK);
                long v = 15 - seg_long(sg, S_VOL);
                long octave;
                const char *scale;
                long remaining;
                if (length <= 0)
                    continue;
                opll_note(fnum, block, &octave, &scale);
                if (!keyon || fnum == 0) {
                    scale = "r";
                    if (pct)
                        octave = o_stamp != 0 ? o_stamp : 1;
                }
                remaining = length;
                while (remaining > 0) {
                    long ltmp = remaining < 255 ? remaining : 255;
                    const char *at = at_tokens[si];
                    if (note_cnt == 0) {
                        if (is_first_group) {
                            tx_addf(&cur, "\n%s %s v%ld", tid, at, v);
                            if (pct) {
                                tx_addf(&cur, " o%ld", octave);
                                strcpy(at_stamp, at);
                                v_stamp = v;
                                o_stamp = octave;
                            } else if (!raw) {
                                tx_addf(&cur, " o%ld l64", octave);
                                o_stamp = octave;
                            }
                            is_first_group = 0;
                        } else {
                            tx_addf(&cur, "\n%s", tid);
                            if (strcmp(at, at_stamp) != 0) {
                                tx_addf(&cur, " %s", at);
                                if (pct)
                                    strcpy(at_stamp, at);
                            }
                            if (pct) {
                                tx_addf(&cur, " v%ld", v);
                                v_stamp = v;
                            } else if (v != v_stamp) {
                                tx_addf(&cur, " v%ld", v);
                            }
                        }
                        if (!pct) {
                            strcpy(at_stamp, at);
                            v_stamp = v;
                        }
                    }
                    if (pct) {
                        Text note;
                        tx_init(&note);
                        mgs_note_token(&note, ltmp, v, v - v_stamp,
                                       scale, 1, octave, o_stamp,
                                       v_stamp, 1);
                        tx_adds(&cur, " ");
                        tx_adds(&cur, note.buf);
                        tx_free(&note);
                        o_stamp = octave;
                        v_stamp = v;
                    } else {
                        if (strcmp(at, at_stamp) != 0 &&
                            note_cnt != 0) {
                            tx_addf(&cur, " %s", at);
                            strcpy(at_stamp, at);
                        }
                        if (v != v_stamp && note_cnt != 0) {
                            tx_addf(&cur, " v%ld", v);
                            v_stamp = v;
                        }
                        if (strcmp(scale, "r") != 0 &&
                            octave != o_stamp) {
                            tx_addf(&cur, " o%ld", octave);
                            o_stamp = octave;
                        }
                        tx_adds(&cur, " ");
                        if (raw)
                            tx_addf(&cur, "%s%%%ld", scale, ltmp);
                        else
                            ticks_to_mml_length(&cur, ltmp, scale);
                    }
                    l_cnt += ltmp;
                    remaining -= ltmp;
                    if (remaining > 0) {
                        items_add(&buffers[ch], cur.buf);
                        tx_free(&cur);
                        tx_init(&cur);
                    }
                }
                note_cnt += 1;
                if (note_cnt >= 8 || (!keyon && v == 0)) {
                    char line[64];
                    items_add(&buffers[ch], cur.buf);
                    tx_free(&cur);
                    tx_init(&cur);
                    snprintf(line, sizeof line,
                             "\n;tick count: %ld\n", l_cnt);
                    items_add(&buffers[ch], line);
                    note_cnt = 0;
                }
            }
            if (cur.len)
                items_add(&buffers[ch], cur.buf);
            tx_free(&cur);
            {
                char end[64];
                snprintf(end, sizeof end,
                         "\n;ch%s end: tick count: %ld\n", tid,
                         l_cnt);
                items_add(&buffers[ch], end);
            }
        }
        header = opll_build_header(stem, num_channels,
                                   mode == 1 ? 225 : 75, buffers, va);
        tx_init(&full);
        tx_adds(&full, header);
        free(header);
        for (ch = 0; ch < num_channels; ch++) {
            size_t i;
            for (i = 0; i < buffers[ch].n; i++)
                tx_adds(&full, buffers[ch].items[i]);
        }
        if (full.len == 0 || full.buf[full.len - 1] != '\n')
            tx_adds(&full, "\n");
        {
            char *text = full.buf;
            full.buf = NULL;
            tx_free(&full);
            return text;
        }
}

int mml_write_opll_compress(const char *outdir, const char *stem,
                            const SegmentList *segs,
                            const OpllState *opll, int opll_mode)
{
    int num_channels = opll_mode ? 6 : 9;
    OpllGen gen;
    int variant, rc = 0;
    opll_gen_init(&gen, segs, opll);
    for (variant = 0; variant < 2; variant++) {
        int pct = variant == 0; /* MGS_pct first, as in Python */
        char *text = opll_build_text(&gen, segs, stem, num_channels,
                                     pct ? 0 : 1);
        char *compressed = compress_mml_text(text);
        char name[512];
        free(text);
        snprintf(name, sizeof name,
                 "%s.opll.pass3.compress.%s.mml", stem,
                 pct ? "MGS_pct" : "MGS");
        if (write_text_file(outdir, name, compressed) != 0)
            rc = -1;
        free(compressed);
    }
    opll_gen_free(&gen, segs);
    return rc;
}

/* The debug-only OPLL MML variants of write_opll_mml (milestone
 * 10): the primary text, its simple-MGS copy, the uncompressed
 * MGS_pct text, and the raw-tick simple text. */
int mml_write_opll_debug(const char *outdir, const char *stem,
                         const SegmentList *segs,
                         const OpllState *opll, int opll_mode)
{
    int num_channels = opll_mode ? 6 : 9;
    OpllGen gen;
    char *mml_text, *pct_text, *raw_text;
    char name[512];
    int rc = 0;
    opll_gen_init(&gen, segs, opll);
    mml_text = opll_build_text(&gen, segs, stem, num_channels, 1);
    pct_text = opll_build_text(&gen, segs, stem, num_channels, 0);
    raw_text = opll_build_text(&gen, segs, stem, num_channels, 2);
    snprintf(name, sizeof name, "%s.opll.mml", stem);
    if (write_text_file(outdir, name, mml_text) != 0)
        rc = -1;
    snprintf(name, sizeof name, "%s.opll.pass3.simple.MGS.mml", stem);
    if (write_text_file(outdir, name, mml_text) != 0)
        rc = -1;
    snprintf(name, sizeof name, "%s.opll.pass3.simple.MGS_pct.mml", stem);
    if (write_text_file(outdir, name, pct_text) != 0)
        rc = -1;
    snprintf(name, sizeof name, "%s.opll.pass3.simple.mml", stem);
    if (write_text_file(outdir, name, raw_text) != 0)
        rc = -1;
    free(mml_text);
    free(pct_text);
    free(raw_text);
    opll_gen_free(&gen, segs);
    return rc;
}

/* The dump_passes segment dump of process_opll_csv
 * (py/opll_mml.py): voice ids and at-tokens from the same
 * _assign_voice_ids pass the MML writers run. */
int mml_write_opll_pass0(const char *outdir, const char *stem,
                         const SegmentList *segs,
                         const OpllState *opll, int opll_mode)
{
    int num_channels = opll_mode ? 6 : 9;
    OpllGen gen;
    char name[512];
    FILE *fp;
    int ch, rc = 0;
    opll_gen_init(&gen, segs, opll);
    snprintf(name, sizeof name, "%s.opll.pass0.csv", stem);
    {
        char path[1024];
        snprintf(path, sizeof path, "%s/%s", outdir, name);
        fp = fopen(path, "wb");
    }
    if (!fp) {
        opll_gen_free(&gen, segs);
        return -1;
    }
    fputs("#ch,tick_start,tick_end,keyon,fnum,block,inst,vol,"
          "voice_id,at_token\n", fp);
    for (ch = 0; ch < num_channels; ch++) {
        size_t i;
        for (i = 0; i < gen.buckets[ch].n; i++) {
            size_t si = gen.buckets[ch].idx[i];
            const Segment *sg = &segs->segs[si];
            fprintf(fp, "%d,%ld,%ld,%ld,%ld,%ld,%ld,%ld,%d,%s\n",
                    ch,
                    seg_long(sg, S_TICK_START), seg_long(sg, S_TICK_END),
                    seg_long(sg, S_KEYON), seg_long(sg, S_FNUM),
                    seg_long(sg, S_BLOCK), seg_long(sg, S_INST),
                    seg_long(sg, S_VOL), gen.voice_ids[si],
                    gen.at_tokens[si] ? gen.at_tokens[si] : "");
        }
    }
    if (fclose(fp) != 0)
        rc = -1;
    opll_gen_free(&gen, segs);
    return rc;
}

/* ---------------------------------------------------------------- */
/* PSG (py/psg_mml.py)                                               */
/* ---------------------------------------------------------------- */

/* py/psg_mml._envelope_mml_period. */
static long envelope_mml_period(const ChipSeg *sg)
{
    return (long)(143.03493 * (double)sg->envelope_period);
}

typedef struct {
    const ChipSeg *seg;
    long           cnt;
} SegCnt;

typedef struct {
    SegCnt *v;
    size_t  n, cap;
} SegCntVec;

static void segcnt_push(SegCntVec *vec, const ChipSeg *seg, long cnt)
{
    if (vec->n == vec->cap) {
        vec->cap = vec->cap ? vec->cap * 2 : 32;
        vec->v = (SegCnt *)realloc(vec->v, vec->cap * sizeof(SegCnt));
    }
    vec->v[vec->n].seg = seg;
    vec->v[vec->n].cnt = cnt;
    vec->n++;
}

/* py/psg_mml._update_and_optimize_cnt_psg for one channel. */
static void psg_optimize_cnt(const ChipSegVec *rows, SegCntVec *out)
{
    int stamps_valid = 0;
    long f_stamp = 0, l_stamp = 0, o_stamp = 0, vdiff_stamp = 0;
    long mode_stamp = 0, noise_stamp = 0, shape_stamp = 0;
    long env_period_stamp = 0, cnt_stamp = 0;
    size_t i;
    memset(out, 0, sizeof *out);
    for (i = 0; i < rows->n; i++) {
        const ChipSeg *sg = &rows->v[i];
        long env_period = envelope_mml_period(sg);
        int is_freq = strcmp(sg->ev_type, "fCA") == 0 ||
                      strcmp(sg->ev_type, "fCB") == 0;
        if (is_freq && sg->mode == 0) {
            stamps_valid = 0;
            cnt_stamp = 0;
        }
        if (sg->l != 0) {
            if (is_freq || strcmp(sg->ev_type, "aVC") == 0) {
                if (stamps_valid && sg->tone_period == f_stamp &&
                    sg->l == l_stamp && sg->octave == o_stamp &&
                    sg->volume_delta == vdiff_stamp &&
                    sg->mode == mode_stamp &&
                    sg->noise_period == noise_stamp &&
                    sg->envelope_shape == shape_stamp &&
                    env_period == env_period_stamp) {
                    cnt_stamp += 1;
                    out->v[out->n - 1].cnt = cnt_stamp;
                } else {
                    segcnt_push(out, sg, 1);
                    cnt_stamp = 1;
                }
            } else {
                segcnt_push(out, sg, 1);
                cnt_stamp = 1;
            }
            f_stamp = sg->tone_period;
            l_stamp = sg->l;
            o_stamp = sg->octave;
            vdiff_stamp = sg->volume_delta;
            mode_stamp = sg->mode;
            noise_stamp = sg->noise_period;
            shape_stamp = sg->envelope_shape;
            env_period_stamp = env_period;
            stamps_valid = 1;
        } else {
            segcnt_push(out, sg, 1);
        }
    }
}

static int psg_type_emits(const char *type)
{
    return strcmp(type, "mode") == 0 || strcmp(type, "fCA") == 0 ||
           strcmp(type, "fCB") == 0 || strcmp(type, "aVC") == 0 ||
           strcmp(type, "wNC") == 0 || strcmp(type, "ePL") == 0 ||
           strcmp(type, "evM") == 0 || strcmp(type, "evS") == 0;
}

/* py/psg_mml._build_psg_mml_mgs_buffer(use_cnt=True) for one
 * channel; fragments go to out. */
static void psg_build_channel(const SegCntVec *work, long ch_num,
                              int use_pct, Items *out)
{
    Text cur;
    long note_cnt = 0, l_cnt = 0, o_stamp = 0, v_stamp = 0;
    long mode_stamp = -1;
    int is_first_group = 1;
    size_t i;
    char start[40];
    snprintf(start, sizeof start, "\n\n;ch%ld start", ch_num);
    items_add(out, start);
    tx_init(&cur);
    for (i = 0; i < work->n; i++) {
        const ChipSeg *sg = work->v[i].seg;
        long cnt = work->v[i].cnt < 1 ? 1 : work->v[i].cnt;
        long l = sg->l, v = sg->volume, o = sg->octave;
        long mode = sg->mode;
        const char *scale = sg->scale;
        long noise_freq = sg->noise_period;
        long env_period = envelope_mml_period(sg);
        long env_shape = sg->envelope_shape;
        if (l > 0) {
            long length = l;
            if (note_cnt > 0 && mode != mode_stamp) {
                char line[64];
                items_add(out, cur.buf);
                tx_free(&cur);
                tx_init(&cur);
                snprintf(line, sizeof line, "\n;tick count: %ld\n",
                         l_cnt);
                items_add(out, line);
                note_cnt = 0;
            }
            if (note_cnt == 0) {
                if (mode == 0)
                    v = 0;
                if (mode == 0) {
                    if (is_first_group) {
                        tx_addf(&cur, "\n%ld /0 v%ld o%ld%s",
                                ch_num, v, o, use_pct ? "" : " l64");
                        o_stamp = o;
                        is_first_group = 0;
                    } else {
                        tx_addf(&cur, "\n%ld /0 v%ld", ch_num, v);
                    }
                } else if (mode == 1) {
                    if (is_first_group) {
                        tx_addf(&cur,
                                "\n%ld /1 s%ld m%ld v%ld o%ld%s",
                                ch_num, env_shape, env_period, v, o,
                                use_pct ? "" : " l64");
                        o_stamp = o;
                        is_first_group = 0;
                    } else {
                        tx_addf(&cur, "\n%ld /1 s%ld m%ld v%ld",
                                ch_num, env_shape, env_period, v);
                    }
                } else if (mode == 2) {
                    if (is_first_group) {
                        tx_addf(&cur,
                                "\n%ld /2 s%ld m%ld n%ld v%ld o%ld%s",
                                ch_num, env_shape, env_period,
                                noise_freq, v, o,
                                use_pct ? "" : " l64");
                        o_stamp = o;
                        is_first_group = 0;
                    } else {
                        tx_addf(&cur, "\n%ld /2 s%ld m%ld n%ld v%ld",
                                ch_num, env_shape, env_period,
                                noise_freq, v);
                    }
                } else if (mode == 3) {
                    if (is_first_group) {
                        tx_addf(&cur,
                                "\n%ld /3 s%ld m%ld n%ld v%ld o%ld%s",
                                ch_num, env_shape, env_period,
                                noise_freq, v, o,
                                use_pct ? "" : " l64");
                        o_stamp = o;
                        is_first_group = 0;
                    } else {
                        tx_addf(&cur, "\n%ld /3 s%ld m%ld n%ld v%ld",
                                ch_num, env_shape, env_period,
                                noise_freq, v);
                    }
                }
                v_stamp = v;
            }
            while (length > 0) {
                long ltmp = length < 255 ? length : 255;
                if (psg_type_emits(sg->ev_type)) {
                    Text note;
                    if (mode == 0) {
                        v = 0;
                        scale = "r";
                    }
                    tx_init(&note);
                    mgs_note_token(&note, ltmp, v, sg->volume_delta,
                                   scale, cnt, o, o_stamp, v_stamp,
                                   use_pct);
                    tx_adds(&cur, " ");
                    tx_adds(&cur, note.buf);
                    tx_free(&note);
                    l_cnt += ltmp;
                }
                length -= ltmp;
                if (length >= 0) {
                    items_add(out, cur.buf);
                    tx_free(&cur);
                    tx_init(&cur);
                }
            }
            note_cnt += 1;
            if (note_cnt == 8 || mode == 0) {
                char line[64];
                items_add(out, cur.buf);
                tx_free(&cur);
                tx_init(&cur);
                snprintf(line, sizeof line, "\n;tick count: %ld\n",
                         l_cnt);
                items_add(out, line);
                note_cnt = 0;
            }
            o_stamp = o;
            v_stamp = v;
            mode_stamp = mode;
        }
    }
    if (cur.len)
        items_add(out, cur.buf);
    tx_free(&cur);
    {
        char end[64];
        snprintf(end, sizeof end, "\n;ch%ld end: tick count: %ld\n",
                 ch_num, l_cnt);
        items_add(out, end);
    }
}

/* One PSG MGS file: _build_psg_mml_mgs_buffer + _write_psg_mml.
 * kind is the infix, e.g. "compress.MGS_pct" or "simple.MGS". */
static int psg_write_mgs_file(const char *outdir, const char *stem,
                              const ChipSegSet *set, int use_cnt,
                              int use_pct, const char *kind)
{
    int ci, rc = 0;
    Items *buffers = (Items *)calloc(
        (size_t)(set->nch ? set->nch : 1), sizeof(Items));
    Text full;
    char name[512];
    for (ci = 0; ci < set->nch; ci++) {
        SegCntVec work;
        if (use_cnt) {
            psg_optimize_cnt(&set->per[ci], &work);
        } else {
            size_t k;
            memset(&work, 0, sizeof work);
            for (k = 0; k < set->per[ci].n; k++)
                segcnt_push(&work, &set->per[ci].v[k], 1);
        }
        psg_build_channel(&work, (long)set->chs[ci] + 1, use_pct,
                          &buffers[ci]);
        free(work.v);
    }
    tx_init(&full);
    tx_adds(&full, ";[name=psg lpf=1]\n#opll_mode 1\n");
    tx_addf(&full, "#tempo %d\n", use_pct ? 75 : 225);
    tx_addf(&full, "#title { \"%s\"}\n", stem);
    for (ci = 0; ci < set->nch; ci++)
        tx_addf(&full, "#alloc %ld=%ld\n",
                (long)set->chs[ci] + 1,
                estimate_alloc_for(estimate_used(&buffers[ci])));
    tx_adds(&full, "\n");
    for (ci = 0; ci < set->nch; ci++) {
        size_t i;
        for (i = 0; i < buffers[ci].n; i++)
            tx_adds(&full, buffers[ci].items[i]);
        items_free(&buffers[ci]);
    }
    free(buffers);
    snprintf(name, sizeof name, "%s.psg.pass3.%s.mml", stem, kind);
    if (write_text_file(outdir, name, full.buf) != 0)
        rc = -1;
    tx_free(&full);
    return rc;
}

int mml_write_psg_compress(const char *outdir, const char *stem,
                           const ChipSegSet *set)
{
    int rc = 0;
    if (psg_write_mgs_file(outdir, stem, set, 1, 1,
                           "compress.MGS_pct") != 0)
        rc = -1;
    if (psg_write_mgs_file(outdir, stem, set, 1, 0,
                           "compress.MGS") != 0)
        rc = -1;
    return rc;
}

/* py/psg_mml._build_psg_mml_buffer for one channel. */
static void psg_primary_channel(const ChipSegVec *rows, long ch_num,
                                int raw, Items *out)
{
    long note_cnt = 0, l_cnt = 0, o_stamp = 0, v_stamp = 0;
    long mode_stamp = -1;
    int is_first_group = 1;
    Text cur;
    size_t i;
    char start[40];
    snprintf(start, sizeof start, "\n\n;ch%ld start", ch_num);
    items_add(out, start);
    tx_init(&cur);
    for (i = 0; i < rows->n; i++) {
        const ChipSeg *sg = &rows->v[i];
        long l = sg->l, v = sg->volume, o = sg->octave;
        long mode = sg->mode;
        long hw_period = envelope_mml_period(sg);
        const char *scale = sg->scale;
        if (l > 0) {
            long length = l;
            if (note_cnt > 0 && mode != mode_stamp) {
                char info[64];
                items_add(out, cur.buf);
                tx_free(&cur);
                tx_init(&cur);
                snprintf(info, sizeof info,
                         "\n;tick count: %ld\n", l_cnt);
                items_add(out, info);
                note_cnt = 0;
            }
            if (note_cnt == 0) {
                if (mode == 0)
                    v = 0;
                if (mode == 0) {
                    tx_addf(&cur, "\n%ld /0 v%ld", ch_num, v);
                } else if (mode == 1) {
                    tx_addf(&cur, "\n%ld /1 s%ld m%ld v%ld", ch_num,
                            sg->envelope_shape, hw_period, v);
                } else if (mode == 2) {
                    tx_addf(&cur, "\n%ld /2 s%ld m%ld n%ld v%ld",
                            ch_num, sg->envelope_shape, hw_period,
                            sg->noise_period, v);
                } else if (mode == 3) {
                    tx_addf(&cur, "\n%ld /3 s%ld m%ld n%ld v%ld",
                            ch_num, sg->envelope_shape, hw_period,
                            sg->noise_period, v);
                }
                if (!raw && is_first_group && mode >= 0 &&
                    mode <= 3) {
                    tx_addf(&cur, " o%ld l64", o);
                    o_stamp = o;
                }
                if (mode >= 0 && mode <= 3)
                    is_first_group = 0;
            }
            while (length > 0) {
                long ltmp = length < 255 ? length : 255;
                if (psg_type_emits(sg->ev_type)) {
                    const char *esc = scale;
                    if (mode == 0) {
                        v = 0;
                        esc = "r";
                    }
                    if (v != v_stamp && note_cnt != 0)
                        tx_addf(&cur, " v%ld", v);
                    if (o != o_stamp)
                        tx_addf(&cur, " o%ld", o);
                    if (raw)
                        tx_addf(&cur, " %s%%%ld", esc, ltmp);
                    else {
                        tx_adds(&cur, " ");
                        ticks_to_mml_length(&cur, ltmp, esc);
                    }
                    l_cnt += ltmp;
                }
                length -= ltmp;
                if (length >= 0) {
                    items_add(out, cur.buf);
                    tx_free(&cur);
                    tx_init(&cur);
                }
            }
            note_cnt += 1;
            if (note_cnt == 8 || mode == 0) {
                char info[64];
                items_add(out, cur.buf);
                tx_free(&cur);
                tx_init(&cur);
                snprintf(info, sizeof info,
                         "\n;tick count: %ld\n", l_cnt);
                items_add(out, info);
                note_cnt = 0;
            }
            o_stamp = o;
            v_stamp = v;
            mode_stamp = mode;
        }
    }
    if (cur.len)
        items_add(out, cur.buf);
    tx_free(&cur);
    {
        char end[64];
        snprintf(end, sizeof end,
                 "\n;ch%ld end: tick count: %ld\n", ch_num, l_cnt);
        items_add(out, end);
    }
}

/* py/psg_mml._build_psg_mml_buffer + _write_psg_mml full text. */
static char *psg_primary_text(const ChipSegSet *set, const char *stem,
                              int raw)
{
    int ci;
    Items *buffers = (Items *)calloc(
        (size_t)(set->nch ? set->nch : 1), sizeof(Items));
    Text full;
    for (ci = 0; ci < set->nch; ci++)
        psg_primary_channel(&set->per[ci], (long)set->chs[ci] + 1,
                            raw, &buffers[ci]);
    tx_init(&full);
    tx_adds(&full, ";[name=psg lpf=1]\n#opll_mode 1\n");
    tx_addf(&full, "#tempo %d\n", raw ? 75 : 225);
    tx_addf(&full, "#title { \"%s\"}\n", stem);
    for (ci = 0; ci < set->nch; ci++)
        tx_addf(&full, "#alloc %ld=%ld\n",
                (long)set->chs[ci] + 1,
                estimate_alloc_for(estimate_used(&buffers[ci])));
    tx_adds(&full, "\n");
    for (ci = 0; ci < set->nch; ci++) {
        size_t i;
        for (i = 0; i < buffers[ci].n; i++)
            tx_adds(&full, buffers[ci].items[i]);
        items_free(&buffers[ci]);
    }
    free(buffers);
    return full.buf;
}

/* The debug-only PSG MML variants of write_psg_mml (milestone
 * 10). */
int mml_write_psg_debug(const char *outdir, const char *stem,
                        const ChipSegSet *set)
{
    char *primary = psg_primary_text(set, stem, 0);
    char *raw_text = psg_primary_text(set, stem, 1);
    char name[512];
    int rc = 0;
    snprintf(name, sizeof name, "%s.psg.mml", stem);
    if (write_text_file(outdir, name, primary) != 0)
        rc = -1;
    free(primary);
    snprintf(name, sizeof name, "%s.psg.pass3.simple.mml", stem);
    if (write_text_file(outdir, name, raw_text) != 0)
        rc = -1;
    free(raw_text);
    if (psg_write_mgs_file(outdir, stem, set, 0, 0,
                           "simple.MGS") != 0)
        rc = -1;
    if (psg_write_mgs_file(outdir, stem, set, 0, 1,
                           "simple.MGS_pct") != 0)
        rc = -1;
    return rc;
}

/* ---------------------------------------------------------------- */
/* SCC (py/scc_mml.py)                                               */
/* ---------------------------------------------------------------- */

/* py/scc_mml._update_and_optimize_cnt_scc for one channel. */
static void scc_optimize_cnt(const ChipSegVec *rows, SegCntVec *out)
{
    int have_prev = 0;
    long p_l = 0, p_period = 0, p_octave = 0, p_volume = 0;
    long p_enabled = 0, p_wave = 0;
    const char *p_scale = NULL;
    size_t i;
    memset(out, 0, sizeof *out);
    for (i = 0; i < rows->n; i++) {
        const ChipSeg *sg = &rows->v[i];
        int same = have_prev && sg->l == p_l &&
                   sg->tone_period == p_period &&
                   sg->octave == p_octave &&
                   strcmp(sg->scale, p_scale) == 0 &&
                   sg->volume == p_volume &&
                   sg->enabled == p_enabled &&
                   sg->waveform_id == p_wave;
        if (sg->l > 0 && same) {
            out->v[out->n - 1].cnt += 1;
        } else {
            segcnt_push(out, sg, 1);
        }
        if (sg->l > 0) {
            p_l = sg->l;
            p_period = sg->tone_period;
            p_octave = sg->octave;
            p_scale = sg->scale;
            p_volume = sg->volume;
            p_enabled = sg->enabled;
            p_wave = sg->waveform_id;
            have_prev = 1;
        } else {
            have_prev = 0;
        }
    }
}

/* py/scc_mml._generate_mml_mgs full text. */
static char *scc_generate(const ChipSegSet *set, const char *stem,
                          int use_pct, int use_cnt)
{
    Items *buffers = (Items *)calloc(
        (size_t)(set->nch ? set->nch : 1), sizeof(Items));
    Text full;
    int ci;
    for (ci = 0; ci < set->nch; ci++) {
        SegCntVec work;
        long ch_num = (long)set->chs[ci] + 4;
        Text cur;
        long note_cnt = 0, l_cnt = 0, o_stamp = 0, v_stamp = 0;
        long at_stamp = -1;
        int is_first_group = 1;
        size_t i;
        char start[40];
        if (use_cnt)
            scc_optimize_cnt(&set->per[ci], &work);
        else {
            size_t k;
            memset(&work, 0, sizeof work);
            for (k = 0; k < set->per[ci].n; k++)
                segcnt_push(&work, &set->per[ci].v[k], 1);
        }
        snprintf(start, sizeof start, "\n\n;ch%ld start", ch_num);
        items_add(&buffers[ci], start);
        tx_init(&cur);
        for (i = 0; i < work.n; i++) {
            const ChipSeg *sg = work.v[i].seg;
            long cnt = work.v[i].cnt < 1 ? 1 : work.v[i].cnt;
            long l = sg->l, v = sg->volume, o = sg->octave;
            long en = sg->enabled, wtb = sg->waveform_id;
            if (l > 0) {
                long length = l;
                while (length > 0) {
                    long ltmp = length < 255 ? length : 255;
                    Text note;
                    if (note_cnt == 0) {
                        /* group header assignment, as in
                         * scc_primary_text above */
                        tx_free(&cur);
                        tx_init(&cur);
                        if (is_first_group) {
                            tx_addf(&cur,
                                    "\n%ld @%ld v%ld o%ld%s", ch_num,
                                    wtb, v, o, use_pct ? "" : " l64");
                            at_stamp = wtb;
                            v_stamp = v;
                            o_stamp = o;
                            is_first_group = 0;
                        } else {
                            tx_addf(&cur, "\n%ld", ch_num);
                            if (wtb != at_stamp) {
                                tx_addf(&cur, " @%ld", wtb);
                                at_stamp = wtb;
                            }
                            tx_addf(&cur, " v%ld", v);
                            v_stamp = v;
                        }
                    }
                    if (wtb != at_stamp) {
                        tx_addf(&cur, " @%ld", wtb);
                        at_stamp = wtb;
                    }
                    if (o != o_stamp) {
                        tx_addf(&cur, " o%ld", o);
                        o_stamp = o;
                    }
                    if (v != v_stamp) {
                        tx_addf(&cur, " v%ld", v);
                        v_stamp = v;
                    }
                    tx_init(&note);
                    mgs_note_token(&note, ltmp, v, 0, sg->scale, cnt,
                                   o, o, v, use_pct);
                    tx_adds(&cur, " ");
                    tx_adds(&cur, note.buf);
                    tx_free(&note);
                    l_cnt += ltmp * cnt;
                    length -= ltmp;
                }
                note_cnt += 1;
                if (note_cnt == 8 ||
                    (strcmp(sg->ev_type, "enBit") == 0 && en == 0) ||
                    v == 0) {
                    char line[64];
                    items_add(&buffers[ci], cur.buf);
                    tx_free(&cur);
                    tx_init(&cur);
                    snprintf(line, sizeof line,
                             "\n;tick count: %ld\n", l_cnt);
                    items_add(&buffers[ci], line);
                    note_cnt = 0;
                }
                o_stamp = o;
                v_stamp = v;
            }
        }
        if (cur.len)
            items_add(&buffers[ci], cur.buf);
        tx_free(&cur);
        {
            char end[64];
            snprintf(end, sizeof end,
                     "\n;ch%ld end: tick count: %ld\n", ch_num,
                     l_cnt);
            items_add(&buffers[ci], end);
        }
        free(work.v);
    }
    tx_init(&full);
    tx_adds(&full, ";[name=scc lpf=1]\n#opll_mode 1\n");
    tx_addf(&full, "#tempo %d\n", use_pct ? 75 : 225);
    tx_addf(&full, "#title { \"%s\"}\n", stem);
    for (ci = 0; ci < set->nch; ci++)
        tx_addf(&full, "#alloc %ld=%ld\n", (long)set->chs[ci] + 4,
                estimate_alloc_for(estimate_used(&buffers[ci])));
    tx_adds(&full, "\n");
    {
        size_t i;
        for (i = 0; i < set->n_waveforms; i++)
            tx_addf(&full, "@s%02zu = {%s}\n", i,
                    set->waveforms[i]);
    }
    tx_adds(&full, "\n");
    for (ci = 0; ci < set->nch; ci++) {
        size_t i;
        for (i = 0; i < buffers[ci].n; i++)
            tx_adds(&full, buffers[ci].items[i]);
        items_free(&buffers[ci]);
    }
    free(buffers);
    if (full.len == 0 || full.buf[full.len - 1] != '\n')
        tx_adds(&full, "\n");
    return full.buf;
}

int mml_write_scc_compress(const char *outdir, const char *stem,
                           const ChipSegSet *set)
{
    int variant, rc = 0;
    for (variant = 0; variant < 2; variant++) {
        int use_pct = variant == 0;
        char *text = scc_generate(set, stem, use_pct, 1);
        char name[512];
        snprintf(name, sizeof name,
                 "%s.scc.pass3.compress.%s.mml", stem,
                 use_pct ? "MGS_pct" : "MGS");
        if (write_text_file(outdir, name, text) != 0)
            rc = -1;
        free(text);
    }
    return rc;
}

/* py/scc_mml._generate_mml (raw=0) and
 * _generate_simple_raw_mml (raw=1) full text. */
static char *scc_primary_text(const ChipSegSet *set, const char *stem,
                              int raw)
{
    Items *buffers = (Items *)calloc(
        (size_t)(set->nch ? set->nch : 1), sizeof(Items));
    Text full;
    int ci;
    for (ci = 0; ci < set->nch; ci++) {
        long ch_num = (long)set->chs[ci] + 4;
        Text cur;
        long note_cnt = 0, l_cnt = 0, o_stamp = 0, v_stamp = 0;
        long at_stamp = -1;
        int is_first_group = 1;
        size_t i;
        char start[40];
        snprintf(start, sizeof start, "\n\n;ch%ld start", ch_num);
        items_add(&buffers[ci], start);
        tx_init(&cur);
        for (i = 0; i < set->per[ci].n; i++) {
            const ChipSeg *sg = &set->per[ci].v[i];
            long l = sg->l, v = sg->volume, o = sg->octave;
            long en = sg->enabled, wtb = sg->waveform_id;
            if (l > 0) {
                long length = l;
                while (length > 0) {
                    long ltmp = length < 255 ? length : 255;
                    if (note_cnt == 0) {
                        /* Python assigns the group header
                         * (mml = ...), discarding earlier chunks
                         * of an over-255 segment; only the last
                         * chunk's group survives. */
                        tx_free(&cur);
                        tx_init(&cur);
                        if (is_first_group) {
                            tx_addf(&cur, "\n%ld @%ld v%ld", ch_num,
                                    wtb, v);
                            if (!raw) {
                                tx_addf(&cur, " o%ld l64", o);
                                o_stamp = o;
                            }
                            at_stamp = wtb;
                            v_stamp = v;
                            is_first_group = 0;
                        } else {
                            tx_addf(&cur, "\n%ld", ch_num);
                            if (wtb != at_stamp) {
                                tx_addf(&cur, " @%ld", wtb);
                                at_stamp = wtb;
                            }
                            if (v != v_stamp) {
                                tx_addf(&cur, " v%ld", v);
                                v_stamp = v;
                            }
                        }
                    }
                    if (v != v_stamp && note_cnt != 0) {
                        tx_addf(&cur, " v%ld", v);
                    }
                    if (wtb != at_stamp) {
                        tx_addf(&cur, " @%ld", wtb);
                        at_stamp = wtb;
                    }
                    if (o != o_stamp) {
                        tx_addf(&cur, " o%ld", o);
                    }
                    if (raw)
                        tx_addf(&cur, " %s%%%ld ", sg->scale, ltmp);
                    else {
                        tx_adds(&cur, " ");
                        ticks_to_mml_length(&cur, ltmp, sg->scale);
                        tx_adds(&cur, " ");
                    }
                    l_cnt += ltmp;
                    length -= ltmp;
                }
                note_cnt += 1;
                if (note_cnt == 8 ||
                    (strcmp(sg->ev_type, "enBit") == 0 && en == 0) ||
                    v == 0) {
                    char line[64];
                    items_add(&buffers[ci], cur.buf);
                    tx_free(&cur);
                    tx_init(&cur);
                    snprintf(line, sizeof line,
                             "\n;tick count: %ld\n", l_cnt);
                    items_add(&buffers[ci], line);
                    note_cnt = 0;
                }
                o_stamp = o;
                v_stamp = v;
            }
        }
        if (cur.len)
            items_add(&buffers[ci], cur.buf);
        tx_free(&cur);
        {
            char end[64];
            snprintf(end, sizeof end,
                     "\n;ch%ld end: tick count: %ld\n", ch_num,
                     l_cnt);
            items_add(&buffers[ci], end);
        }
    }
    tx_init(&full);
    tx_adds(&full, ";[name=scc lpf=1]\n#opll_mode 1\n");
    tx_addf(&full, "#tempo %d\n", raw ? 75 : 225);
    tx_addf(&full, "#title { \"%s\"}\n", stem);
    for (ci = 0; ci < set->nch; ci++)
        tx_addf(&full, "#alloc %ld=%ld\n", (long)set->chs[ci] + 4,
                estimate_alloc_for(estimate_used(&buffers[ci])));
    tx_adds(&full, "\n");
    {
        size_t i;
        for (i = 0; i < set->n_waveforms; i++)
            tx_addf(&full, "@s%02zu = {%s}\n", i,
                    set->waveforms[i]);
    }
    tx_adds(&full, "\n");
    for (ci = 0; ci < set->nch; ci++) {
        size_t i;
        for (i = 0; i < buffers[ci].n; i++)
            tx_adds(&full, buffers[ci].items[i]);
        items_free(&buffers[ci]);
    }
    free(buffers);
    if (full.len == 0 || full.buf[full.len - 1] != '\n')
        tx_adds(&full, "\n");
    return full.buf;
}

/* The debug-only SCC MML variants of write_scc_mml (milestone
 * 10). */
int mml_write_scc_debug(const char *outdir, const char *stem,
                        const ChipSegSet *set)
{
    char *primary = scc_primary_text(set, stem, 0);
    char *raw_text = scc_primary_text(set, stem, 1);
    char *mgs = scc_generate(set, stem, 0, 0);
    char *mgs_pct = scc_generate(set, stem, 1, 0);
    char name[512];
    int rc = 0;
    snprintf(name, sizeof name, "%s.scc.mml", stem);
    if (write_text_file(outdir, name, primary) != 0)
        rc = -1;
    snprintf(name, sizeof name, "%s.scc.pass3.simple.mml", stem);
    if (write_text_file(outdir, name, raw_text) != 0)
        rc = -1;
    snprintf(name, sizeof name, "%s.scc.pass3.simple.MGS.mml", stem);
    if (write_text_file(outdir, name, mgs) != 0)
        rc = -1;
    snprintf(name, sizeof name, "%s.scc.pass3.simple.MGS_pct.mml",
             stem);
    if (write_text_file(outdir, name, mgs_pct) != 0)
        rc = -1;
    free(primary);
    free(raw_text);
    free(mgs);
    free(mgs_pct);
    return rc;
}
