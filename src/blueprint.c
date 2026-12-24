/*
 * blueprint.c - see blueprint.h.
 */
#include "blueprint.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "csvw.h"
#include "loopplan.h"
extern void opll_fmt_double(char *out, size_t out_size, double x);
#include "jsondom.h"
#include "loopstruct.h"
#include "merge.h"
#include "mmltext.h"
#include "relmac.h"
#include "scorenorm.h"
#include "sha256.h"
#include "util.h"

#define GROW(arr, n, cap)                                                  \
    do {                                                                   \
        if ((n) >= (cap)) {                                                \
            (cap) = (cap) ? (cap) * 2 : 8;                                 \
            (arr) = xrealloc((arr), (cap) * sizeof *(arr));                \
        }                                                                  \
    } while (0)

/* A Python-side failure inside the blueprint render: message plus
 * the NativeBlueprintError projection_detail kwargs (an object,
 * possibly empty).  `fatal` marks exceptions write_blueprint does
 * not catch (AssertionError), which abort the whole conversion. */
typedef struct {
    char *message;
    JVal *detail;
    int is_blueprint_error;
    int fatal;
} BpError;

static void bp_error_init(BpError *err)
{
    memset(err, 0, sizeof *err);
}

static void bp_error_free(BpError *err)
{
    free(err->message);
    jv_free(err->detail);
    memset(err, 0, sizeof *err);
}

static void bp_fail(BpError *err, const char *message, JVal *detail,
                    int is_blueprint_error)
{
    free(err->message);
    jv_free(err->detail);
    err->message = xstrdup(message);
    err->detail = detail ? detail : jv_object();
    err->is_blueprint_error = is_blueprint_error;
    err->fatal = 0;
}

static const JVal *jv_obj_get2(const JVal *obj, const char *key)
{
    size_t i;
    if (!obj || obj->kind != JV_OBJECT)
        return NULL;
    for (i = 0; i < obj->on; i++)
        if (strcmp(obj->keys[i], key) == 0)
            return obj->vals[i];
    return NULL;
}

/* ---------------------------------------------------------------- */
/* score_structure helpers.                                         */
/* ---------------------------------------------------------------- */

/* midi_pitch(): round-half-even of the float, like Python round()
 * on a float (nearbyint uses the current rounding mode, which is
 * round-half-even by default). */
static int midi_pitch_of(int has, double frequency, long *out)
{
    if (!has || !isfinite(frequency) || frequency <= 0)
        return 0;
    *out = (long)nearbyint(69.0 + 12.0 * log2(frequency / 440.0));
    return 1;
}

typedef struct {
    long long sample;
    int has;
    long midi;
} PitchPoint;

/* pitch_points(unit) of py/score_structure.py. */
static PitchPoint *pitch_points_of(const BUnit *unit, size_t *out_n)
{
    PitchPoint *points = NULL;
    size_t n = 0, cap = 0, i;
    int has = 0;
    long midi = 0;
    for (i = 0; i < unit->n_pitch; i++) {
        if (unit->pitch[i].sample <= unit->start)
            has = midi_pitch_of(unit->pitch[i].has, unit->pitch[i].v,
                                &midi);
    }
    GROW(points, n, cap);
    points[n].sample = unit->start;
    points[n].has = has;
    points[n].midi = midi;
    n++;
    for (i = 0; i < unit->n_pitch; i++) {
        long long at = unit->pitch[i].sample;
        int h;
        long m = 0;
        if (!(unit->start < at && at < unit->end))
            continue;
        h = midi_pitch_of(unit->pitch[i].has, unit->pitch[i].v, &m);
        if (h != points[n - 1].has || (h && m != points[n - 1].midi)) {
            GROW(points, n, cap);
            points[n].sample = at;
            points[n].has = h;
            points[n].midi = m;
            n++;
        }
    }
    *out_n = n;
    return points;
}

/* _voice_at_start(unit). */
static const char *voice_at_start(const BPerf *perf, const BUnit *unit,
                                  char *buf, size_t buf_size)
{
    size_t i;
    const char *found = NULL;
    for (i = 0; i < unit->n_voice; i++)
        if (unit->voice[i].sample <= unit->start)
            found = unit->voice[i].voice_id;
    if (found)
        return found;
    snprintf(buf, buf_size, "%s/%s/unspecified",
             perf->devices[unit->device].device_id, unit->section);
    return buf;
}

/* ---------------------------------------------------------------- */
/* textwrap.wrap(width, break_long_words=True,                    */
/* break_on_hyphens=False) for a single paragraph.                  */
/* ---------------------------------------------------------------- */

static int is_space_byte(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' ||
           c == '\v' || c == '\f';
}

/* Split into chunks the way textwrap does: words are maximal runs
 * split after hyphens only when break_on_hyphens (disabled here),
 * whitespace runs attach to the preceding word; long words are
 * broken at the width when break_long_words is set.  Returns an
 * array of owned lines. */
static char **textwrap_wrap(const char *text, long width, size_t *out_n)
{
    /* Mirror CPython textwrap (drop_whitespace, break_long_words,
     * break_on_hyphens=False): chunks are alternating whitespace
     * and non-whitespace runs, consumed in order. */
    char **chunks = NULL;
    size_t n_chunks = 0, cap_chunks = 0;
    const char *p = text;
    char **lines = NULL;
    size_t n_lines = 0, cap_lines = 0;
    size_t head = 0;            /* next chunk index */
    while (*p) {
        const char *start = p;
        int space = is_space_byte(*p);
        while (*p && is_space_byte(*p) == space)
            p++;
        GROW(chunks, n_chunks, cap_chunks);
        chunks[n_chunks++] = xstrndup(start, (size_t)(p - start));
    }
    while (head < n_chunks) {
        char **cur = NULL;
        size_t n_cur = 0, cap_cur = 0;
        long cur_len = 0, k;
        StrBuf line;
        /* drop a leading whitespace-only chunk (not on line 1) */
        if (n_lines > 0) {
            const char *c = chunks[head];
            size_t ci;
            int only = 1;
            for (ci = 0; c[ci]; ci++)
                if (!is_space_byte(c[ci]))
                    only = 0;
            if (only) {
                free(chunks[head]);
                chunks[head] = NULL;
                head++;
                if (head >= n_chunks)
                    break;
            }
        }
        while (head < n_chunks) {
            long l = (long)strlen(chunks[head]);
            if (cur_len + l <= width) {
                GROW(cur, n_cur, cap_cur);
                cur[n_cur++] = chunks[head];
                chunks[head] = NULL;
                head++;
                cur_len += l;
            } else {
                break;
            }
        }
        /* handle a chunk too big for any line */
        if (head < n_chunks &&
            (long)strlen(chunks[head]) > width) {
            long space_left = width - cur_len;
            char *chunk = chunks[head];
            char *head_piece, *rest;
            if (space_left < 1)
                space_left = 1;
            head_piece = xstrndup(chunk, (size_t)space_left);
            rest = xstrdup(chunk + space_left);
            free(chunk);
            chunks[head] = rest;
            GROW(cur, n_cur, cap_cur);
            cur[n_cur++] = head_piece;
            cur_len = 0;
            for (k = 0; k < (long)n_cur; k++)
                cur_len += (long)strlen(cur[k]);
        }
        /* drop a trailing whitespace-only chunk */
        if (n_cur > 0) {
            const char *c = cur[n_cur - 1];
            size_t ci;
            int only = 1;
            for (ci = 0; c[ci]; ci++)
                if (!is_space_byte(c[ci]))
                    only = 0;
            if (only) {
                cur_len -= (long)strlen(c);
                free(cur[n_cur - 1]);
                n_cur--;
            }
        }
        if (n_cur > 0) {
            sb_init(&line);
            for (k = 0; k < (long)n_cur; k++) {
                sb_puts(&line, cur[k]);
                free(cur[k]);
            }
            free(cur);
            GROW(lines, n_lines, cap_lines);
            lines[n_lines++] = line.buf ? line.buf : xstrdup("");
        } else {
            free(cur);
            break;              /* defensive; Python would spin */
        }
    }
    {
        size_t i;
        for (i = 0; i < n_chunks; i++)
            free(chunks[i]);
    }
    free(chunks);
    *out_n = n_lines;
    return lines;
}

/* ---------------------------------------------------------------- */
/* Length spelling (native_blueprint.encoded_length/duration).    */
/* ---------------------------------------------------------------- */

/* length_tokens(pitch, chunk, raw_ticks=True, tie): one chunk. */
static char *length_token(const char *pitch, long chunk, int tie,
                          int first)
{
    StrBuf sb;
    sb_init(&sb);
    if (strcmp(pitch, "r") != 0 && (!first || tie))
        sb_putc(&sb, '&');
    sb_printf(&sb, "%s%%%ld", pitch, chunk);
    return sb.buf;
}

/* The %N -> plain-number respelling applied by encoded_length. */
static char *respell_percent(const char *text)
{
    StrBuf sb;
    const char *p = text;
    sb_init(&sb);
    while (*p) {
        if (*p == '%' && isdigit((unsigned char)p[1])) {
            char *end;
            long amount = strtol(p + 1, &end, 10);
            if (amount > 0 && 192 % amount == 0 && 192 / amount <= 64) {
                sb_printf(&sb, "%ld", 192 / amount);
            } else {
                sb_putn(&sb, p, (size_t)(end - p));
            }
            p = end;
        } else {
            sb_putc(&sb, *p++);
        }
    }
    return sb.buf ? sb.buf : xstrdup("");
}

static char *encoded_length(const char *pitch, long steps, int tie,
                            long minimum, BpError *err)
{
    StrBuf out;
    int first = 1;
    sb_init(&out);
    while (steps) {
        long chunk = steps < 255 ? steps : 255;
        char *token;
        if (steps - chunk > 0 && steps - chunk < minimum)
            chunk -= minimum - (steps - chunk);
        if (chunk < minimum) {
            JVal *detail = jv_object();
            jv_set(detail, "steps", jv_int(steps));
            jv_set(detail, "minimum_steps", jv_int(minimum));
            bp_fail(err, "Encoded duration is below the MGSC minimum",
                    detail, 1);
            sb_free(&out);
            return NULL;
        }
        token = length_token(pitch, chunk, tie, first);
        {
            char *spelled = respell_percent(token);
            free(token);
            if (!first)
                sb_putc(&out, ' ');
            sb_puts(&out, spelled);
            free(spelled);
        }
        first = 0;
        steps -= chunk;
    }
    return out.buf ? out.buf : xstrdup("");
}

/* duration(): the blueprint's guard plus encoded_length.  The
 * error detail is {tempo, steps, minimum_steps, **context} with
 * the call site's kwargs in written order; context arrives as a
 * JV_ARRAY of [key, value] pairs (or NULL). */
static char *bp_duration(const char *pitch, long count, int tie,
                         long minimum, long tempo, BpError *err,
                         JVal *context_pairs)
{
    if (count > 0 && count < minimum) {
        JVal *detail = jv_object();
        size_t i;
        jv_set(detail, "tempo", jv_int(tempo));
        jv_set(detail, "steps", jv_int(count));
        jv_set(detail, "minimum_steps", jv_int(minimum));
        if (context_pairs)
            for (i = 0; i < context_pairs->n; i++) {
                const JVal *pair = context_pairs->items[i];
                jv_set(detail, pair->items[0]->text,
                       jv_clone(pair->items[1]));
            }
        jv_free(context_pairs);
        bp_fail(err, "Blueprint interval is below the MGSC minimum "
                     "duration",
                detail, 1);
        return NULL;
    }
    jv_free(context_pairs);
    return encoded_length(pitch, count, tie, minimum, err);
}

/* Build a [key, value] pair array for duration() context kwargs. */
static JVal *ctx_pairs(void)
{
    return jv_array();
}

static void ctx_add(JVal *pairs, const char *key, JVal *value)
{
    JVal *pair = jv_array();
    jv_push(pair, jv_string(key));
    jv_push(pair, value);
    jv_push(pairs, pair);
}

static void ctx_add_part(JVal *pairs, const char *device_id,
                         const char *section, long channel)
{
    JVal *tuple = jv_array();
    jv_push(tuple, jv_string(device_id));
    jv_push(tuple, jv_string(section));
    jv_push(tuple, jv_int(channel));
    ctx_add(pairs, "part", tuple);
}

/* ---------------------------------------------------------------- */
/* _parts / _pack.                                                  */
/* ---------------------------------------------------------------- */

static const char *const TRACK_CHARS_PSG = "123";
static const char *const TRACK_CHARS_SCC = "45678";
static const char *const TRACK_CHARS_OPLL = "9abcdefgh";

static const char *tracks_for(const char *chip, long *count)
{
    if (strcmp(chip, "psg") == 0) {
        *count = 3;
        return TRACK_CHARS_PSG;
    }
    if (strcmp(chip, "scc") == 0) {
        *count = 5;
        return TRACK_CHARS_SCC;
    }
    if (strcmp(chip, "opll") == 0) {
        *count = 9;
        return TRACK_CHARS_OPLL;
    }
    *count = 0;
    return NULL;
}

static int chip_in_tracks(const char *chip)
{
    return strcmp(chip, "psg") == 0 || strcmp(chip, "scc") == 0 ||
           strcmp(chip, "opll") == 0;
}

static int chip_is_pcm(const char *chip)
{
    return strcmp(chip, "msm6258") == 0 || strcmp(chip, "msm6295") == 0 ||
           strcmp(chip, "segapcm") == 0 || strcmp(chip, "c140") == 0;
}

typedef struct {
    int device;
    char *section;          /* owned */
    long channel;
    BUnit **units;          /* borrowed, sorted */
    size_t n_units, cap_units;
    char **voices;          /* onset voice ids (owned dups) */
    size_t n_voices, cap_voices;
    long chunk;
} BPart;

static void part_free(BPart *part)
{
    size_t i;
    free(part->section);
    free(part->units);
    for (i = 0; i < part->n_voices; i++)
        free(part->voices[i]);
    free(part->voices);
    memset(part, 0, sizeof *part);
}

static int str_in_set(char **set, size_t n, const char *s)
{
    size_t i;
    for (i = 0; i < n; i++)
        if (strcmp(set[i], s) == 0)
            return 1;
    return 0;
}

static int contains_ci(const char *haystack, const char *needle)
{
    size_t hn = strlen(haystack), nn = strlen(needle), i, j;
    if (nn > hn)
        return 0;
    for (i = 0; i + nn <= hn; i++) {
        int ok = 1;
        for (j = 0; j < nn; j++)
            if (tolower((unsigned char)haystack[i + j]) !=
                tolower((unsigned char)needle[j]))
                ok = 0;
        if (ok)
            return 1;
    }
    return 0;
}

static int unit_ptr_cmp(const void *a, const void *b)
{
    const BUnit *ua = *(BUnit *const *)a;
    const BUnit *ub = *(BUnit *const *)b;
    if (ua->start != ub->start)
        return ua->start < ub->start ? -1 : 1;
    if (ua->end != ub->end)
        return ua->end < ub->end ? -1 : 1;
    return strcmp(ua->unit_id, ub->unit_id);
}

typedef struct {
    int device;
    char *section;
    long channel;
    BUnit **units;
    size_t n_units, cap_units;
} BGroup;

static int group_key_cmp(const BPerf *perf, const BGroup *a,
                         const BGroup *b)
{
    const BDevice *da = &perf->devices[a->device];
    const BDevice *db = &perf->devices[b->device];
    int ta = chip_in_tracks(da->chip) ? 0 : 1;
    int tb = chip_in_tracks(db->chip) ? 0 : 1;
    int cmp;
    if (ta != tb)
        return ta - tb;
    cmp = strcmp(da->chip, db->chip);
    if (cmp)
        return cmp;
    if (da->instance != db->instance)
        return da->instance < db->instance ? -1 : 1;
    cmp = strcmp(a->section, b->section);
    if (cmp)
        return cmp;
    if (a->channel != b->channel)
        return a->channel < b->channel ? -1 : 1;
    return strcmp(da->device_id, db->device_id);
}

static BPart *build_parts(const BPerf *perf, size_t *out_n,
                          JVal *excluded_units)
{
    BGroup *groups = NULL;
    size_t n_groups = 0, cap_groups = 0;
    BPart *parts = NULL;
    size_t n_parts = 0, cap_parts = 0;
    size_t i, g;
    for (i = 0; i < perf->n_units; i++) {
        BUnit *unit = (BUnit *)&perf->units[i];
        const BDevice *device = &perf->devices[unit->device];
        const char *reason = NULL;
        BGroup *group = NULL;
        if (chip_is_pcm(device->chip) ||
            contains_ci(unit->section, "pcm") ||
            strcmp(unit->role, "pcm") == 0 ||
            strcmp(unit->role, "sample") == 0)
            reason = "pcm";
        if (!reason) {
            char lower[128];
            size_t k;
            snprintf(lower, sizeof lower, "%s", unit->section);
            for (k = 0; lower[k]; k++)
                lower[k] = (char)tolower((unsigned char)lower[k]);
            if (strcmp(lower, "rhythm") == 0 ||
                strcmp(lower, "percussion") == 0)
                reason = "percussion";
            else if (unit->end <= unit->start)
                reason = "zero_duration";
        }
        if (reason) {
            JVal *row = jv_object();
            jv_set(row, "unit_id", jv_string(unit->unit_id));
            jv_set(row, "reason", jv_string(reason));
            jv_push(excluded_units, row);
            continue;
        }
        for (g = 0; g < n_groups; g++)
            if (groups[g].device == unit->device &&
                strcmp(groups[g].section, unit->section) == 0 &&
                groups[g].channel == unit->channel)
                group = &groups[g];
        if (!group) {
            GROW(groups, n_groups, cap_groups);
            group = &groups[n_groups++];
            group->device = unit->device;
            group->section = xstrdup(unit->section);
            group->channel = unit->channel;
            group->units = NULL;
            group->n_units = group->cap_units = 0;
        }
        GROW(group->units, group->n_units, group->cap_units);
        group->units[group->n_units++] = unit;
    }
    /* sort groups by the Python key */
    {
        size_t a, b;
        for (a = 1; a < n_groups; a++) {
            BGroup tmp = groups[a];
            b = a;
            while (b > 0 && group_key_cmp(perf, &groups[b - 1], &tmp) > 0) {
                groups[b] = groups[b - 1];
                b--;
            }
            groups[b] = tmp;
        }
    }
    for (g = 0; g < n_groups; g++) {
        BGroup *group = &groups[g];
        BPart *lanes = NULL;
        size_t n_lanes = 0, cap_lanes = 0, li;
        if (group->n_units)
            qsort(group->units, group->n_units, sizeof *group->units,
                  unit_ptr_cmp);
        for (i = 0; i < group->n_units; i++) {
            BUnit *unit = group->units[i];
            BPart *lane = NULL;
            char buf[1024];
            const char *onset;
            for (li = 0; li < n_lanes; li++)
                if (lanes[li].units[lanes[li].n_units - 1]->end <=
                    unit->start) {
                    lane = &lanes[li];
                    break;
                }
            if (!lane) {
                GROW(lanes, n_lanes, cap_lanes);
                lane = &lanes[n_lanes];
                memset(lane, 0, sizeof *lane);
                lane->device = group->device;
                lane->section = xstrdup(group->section);
                lane->channel = group->channel;
                lane->chunk = (long)n_lanes;
                n_lanes++;
            }
            GROW(lane->units, lane->n_units, lane->cap_units);
            lane->units[lane->n_units++] = unit;
            onset = voice_at_start(perf, unit, buf, sizeof buf);
            if (!str_in_set(lane->voices, lane->n_voices, onset)) {
                GROW(lane->voices, lane->n_voices, lane->cap_voices);
                lane->voices[lane->n_voices++] = xstrdup(onset);
            }
        }
        for (li = 0; li < n_lanes; li++) {
            GROW(parts, n_parts, cap_parts);
            parts[n_parts++] = lanes[li];
        }
        free(lanes);
        free(group->section);
        free(group->units);
    }
    free(groups);
    *out_n = n_parts;
    return parts;
}

typedef struct {
    /* (target_chip, target_channel) -> part index, insertion order */
    char (*keys_chip)[16];
    long *keys_ch;
    long *part_idx;
    size_t n, cap;
    char **voices;          /* union of part voices (set) */
    size_t n_voices, cap_voices;
} BFile;

static long bfile_find(const BFile *file, const char *chip, long ch)
{
    size_t i;
    for (i = 0; i < file->n; i++)
        if (strcmp(file->keys_chip[i], chip) == 0 &&
            file->keys_ch[i] == ch)
            return (long)i;
    return -1;
}

static BFile *pack_parts(const BPerf *perf, BPart *parts, size_t n_parts,
                         size_t *out_n)
{
    BFile *files = NULL;
    size_t n_files = 0, cap_files = 0, pi;
    for (pi = 0; pi < n_parts; pi++) {
        BPart *part = &parts[pi];
        const BDevice *device = &perf->devices[part->device];
        /* candidates */
        char cand_chip[24][16];
        long cand_ch[24];
        size_t n_cand = 0, ci;
        long count = 0;
        const char *tracks = tracks_for(device->chip, &count);
        if (tracks) {
            long preferred = part->channel;
            if (preferred >= 0 && preferred < count) {
                snprintf(cand_chip[n_cand], 16, "%s", device->chip);
                cand_ch[n_cand++] = preferred;
            }
            for (ci = 0; ci < (size_t)count; ci++)
                if ((long)ci != preferred) {
                    snprintf(cand_chip[n_cand], 16, "%s", device->chip);
                    cand_ch[n_cand++] = (long)ci;
                }
        } else {
            for (ci = 0; ci < 9; ci++) {
                snprintf(cand_chip[n_cand], 16, "opll");
                cand_ch[n_cand++] = (long)ci;
            }
            for (ci = 0; ci < 3; ci++) {
                snprintf(cand_chip[n_cand], 16, "psg");
                cand_ch[n_cand++] = (long)ci;
            }
        }
        {
            BFile *selected = NULL;
            long sel_ch = 0;
            const char *sel_chip = NULL;
            size_t fi;
            for (fi = 0; fi < n_files && !selected; fi++) {
                for (ci = 0; ci < n_cand; ci++)
                    if (bfile_find(&files[fi], cand_chip[ci],
                                   cand_ch[ci]) < 0) {
                        selected = &files[fi];
                        sel_chip = cand_chip[ci];
                        sel_ch = cand_ch[ci];
                        break;
                    }
            }
            if (!selected) {
                GROW(files, n_files, cap_files);
                selected = &files[n_files++];
                memset(selected, 0, sizeof *selected);
                sel_chip = cand_chip[0];
                sel_ch = cand_ch[0];
            }
            GROW(selected->keys_chip, selected->n, selected->cap);
            {
                size_t slot = selected->n++;
                selected->keys_ch = xrealloc(
                    selected->keys_ch, selected->cap * sizeof(long));
                selected->part_idx = xrealloc(
                    selected->part_idx, selected->cap * sizeof(long));
                snprintf(selected->keys_chip[slot], 16, "%s", sel_chip);
                selected->keys_ch[slot] = sel_ch;
                selected->part_idx[slot] = (long)pi;
            }
            for (ci = 0; ci < part->n_voices; ci++)
                if (!str_in_set(selected->voices, selected->n_voices,
                                part->voices[ci])) {
                    GROW(selected->voices, selected->n_voices,
                         selected->cap_voices);
                    selected->voices[selected->n_voices++] =
                        xstrdup(part->voices[ci]);
                }
        }
    }
    *out_n = n_files;
    return files;
}

static void bfile_free(BFile *file)
{
    size_t i;
    free(file->keys_chip);
    free(file->keys_ch);
    free(file->part_idx);
    for (i = 0; i < file->n_voices; i++)
        free(file->voices[i]);
    free(file->voices);
    memset(file, 0, sizeof *file);
}

/* ---------------------------------------------------------------- */
/* Per-device monotone clocks.                                      */
/* ---------------------------------------------------------------- */

typedef struct {
    long long *samples;     /* sorted */
    long long *steps;
    size_t n, cap;
    int present;
} ClockMap;

static long long clock_get(const ClockMap *map, long long sample,
                           long long fallback)
{
    size_t i;
    if (!map->present)
        return fallback;
    for (i = 0; i < map->n; i++)
        if (map->samples[i] == sample)
            return map->steps[i];
    return fallback;
}

typedef struct {
    long long stop;
    long long start;
} Constraint;

/* _device_clock for one device: fills map and appends rounding
 * rows (without device_id; the caller adds it). */
static void device_clock(const BPerf *perf, BPart *parts, size_t n_parts,
                         int device, const BPerc **sel_percs,
                         size_t n_sel, Frac ratio, long minimum,
                         ClockMap *map, JVal *rows)
{
    Constraint *constraints = NULL;
    size_t n_cons = 0, cap_cons = 0;
    long long *samples = NULL;
    size_t n_samples = 0, cap_samples = 0;
    size_t i, j;
    /* samples set: {0, end} plus every interval endpoint */
    #define ADD_SAMPLE(s)                                                  \
        do {                                                               \
            long long _s = (s);                                            \
            int _found = 0;                                                \
            for (j = 0; j < n_samples; j++)                                \
                if (samples[j] == _s)                                      \
                    _found = 1;                                            \
            if (!_found) {                                                 \
                GROW(samples, n_samples, cap_samples);                     \
                samples[n_samples++] = _s;                                 \
            }                                                                  \
        } while (0)
    #define ADD_INTERVAL(a, b)                                             \
        do {                                                               \
            ADD_SAMPLE(a);                                                 \
            ADD_SAMPLE(b);                                                 \
            if ((b) > (a)) {                                               \
                GROW(constraints, n_cons, cap_cons);                       \
                constraints[n_cons].stop = (b);                            \
                constraints[n_cons].start = (a);                          \
                n_cons++;                                                  \
            }                                                                  \
        } while (0)
    ADD_SAMPLE(0);
    ADD_SAMPLE(perf->end_sample);
    for (i = 0; i < n_parts; i++) {
        BPart *part = &parts[i];
        long long cursor = 0;
        size_t u;
        if (part->device != device)
            continue;
        for (u = 0; u < part->n_units; u++) {
            BUnit *unit = part->units[u];
            PitchPoint *points;
            size_t n_points, k;
            ADD_INTERVAL(cursor, unit->start);
            points = pitch_points_of(unit, &n_points);
            for (k = 0; k + 1 < n_points; k++)
                ADD_INTERVAL(points[k].sample, points[k + 1].sample);
            if (n_points)
                ADD_INTERVAL(points[n_points - 1].sample, unit->end);
            free(points);
            cursor = unit->end;
        }
        ADD_INTERVAL(cursor, perf->end_sample);
    }
    /* rhythm intervals for this device (opll chips only, enforced
     * by the caller passing selected percussion) */
    if (n_sel) {
        long long *times = NULL;
        size_t n_times = 0, cap_times = 0;
        for (i = 0; i < n_sel; i++) {
            const BPerc *event = sel_percs[i];
            int found = 0;
            if (event->has_stop)
                ADD_INTERVAL(event->start, event->stop);
            for (j = 0; j < n_times; j++)
                if (times[j] == event->start)
                    found = 1;
            if (!found) {
                GROW(times, n_times, cap_times);
                times[n_times++] = event->start;
            }
        }
        {
            int found = 0;
            for (j = 0; j < n_times; j++)
                if (times[j] == perf->end_sample)
                    found = 1;
            if (!found) {
                GROW(times, n_times, cap_times);
                times[n_times++] = perf->end_sample;
            }
        }
        /* sort times */
        for (i = 1; i < n_times; i++) {
            long long t = times[i];
            size_t b = i;
            while (b > 0 && times[b - 1] > t) {
                times[b] = times[b - 1];
                b--;
            }
            times[b] = t;
        }
        ADD_INTERVAL(0, n_times ? times[0] : perf->end_sample);
        for (i = 0; i + 1 < n_times; i++)
            ADD_INTERVAL(times[i], times[i + 1]);
        free(times);
    }
    /* sort samples */
    for (i = 1; i < n_samples; i++) {
        long long t = samples[i];
        size_t b = i;
        while (b > 0 && samples[b - 1] > t) {
            samples[b] = samples[b - 1];
            b--;
        }
        samples[b] = t;
    }
    map->samples = xmalloc((n_samples ? n_samples : 1) * sizeof(long long));
    map->steps = xmalloc((n_samples ? n_samples : 1) * sizeof(long long));
    map->n = 0;
    map->cap = n_samples;
    map->present = 1;
    {
        long long previous = 0;
        for (i = 0; i < n_samples; i++) {
            long long sample = samples[i];
            Frac scaled = frac_norm((__int128)sample * ratio.num,
                                    ratio.den);
            long long ideal = frac_round(scaled);
            long long result = ideal > previous ? ideal : previous;
            JVal *row;
            for (j = 0; j < n_cons; j++)
                if (constraints[j].stop == sample) {
                    long long base = clock_get(map, constraints[j].start,
                                               0);
                    if (base + minimum > result)
                        result = base + minimum;
                }
            map->samples[map->n] = sample;
            map->steps[map->n] = result;
            map->n++;
            previous = result;
            row = jv_object();
            jv_set(row, "sample", jv_int(sample));
            jv_set(row, "step", jv_int(result));
            jv_set(row, "rounded_step", jv_int(ideal));
            {
                /* float(Fraction(result)/ratio - sample) */
                Frac diff = frac_norm(
                    (__int128)result * ratio.den -
                        (__int128)sample * ratio.num,
                    ratio.num);
                jv_set(row, "shift_samples",
                       jv_double((double)diff.num / (double)diff.den));
            }
            jv_push(rows, row);
        }
    }
    free(samples);
    free(constraints);
    #undef ADD_SAMPLE
    #undef ADD_INTERVAL
}

/* ---------------------------------------------------------------- */
/* SourceLoopPlan (structural) rendering over the loopstruct tree.  */
/* ---------------------------------------------------------------- */

typedef struct {
    char **commands;
    size_t n_commands;
    JVal *report;           /* rows, without source_part */
    BpError *err;
} LoopRender;

static char *loop_visit(LoopRender *lr, LSNode **nodes, size_t n_nodes,
                        long offset, const char *parent_id, long depth);

static char *loop_visit_node(LoopRender *lr, LSNode *node, long offset,
                             const char *parent_id, long depth)
{
    if (node->n_children == 0)
        return xstrdup(lr->commands[node->start + offset]);
    {
        long width = (node->end - node->start) / node->repeats;
        long identity = (long)lr->report->n;
        char idbuf[32];
        JVal *row = jv_object();
        char **iterations;
        long r;
        StrBuf out;
        snprintf(idbuf, sizeof idbuf, "%ld", identity);
        jv_set(row, "occurrence_id", jv_int(identity));
        if (parent_id[0])
            jv_set(row, "parent_id", jv_int(strtol(parent_id, NULL, 10)));
        else
            jv_set(row, "parent_id", jv_string(""));
        jv_set(row, "depth", jv_int(depth));
        jv_set(row, "pattern_id", jv_int(node->start));
        jv_set(row, "unit_start", jv_int(node->start + offset));
        jv_set(row, "unit_end", jv_int(node->end + offset));
        jv_set(row, "unit_width", jv_int(width));
        jv_set(row, "repeats", jv_int(node->repeats));
        jv_set(row, "emitted_repeats", jv_int(0));
        jv_set(row, "status",
               jv_string("expanded_different_commands"));
        jv_set(row, "strategy", jv_string("source_plan"));
        jv_push(lr->report, row);
        iterations = xmalloc(sizeof(char *) *
                             (node->repeats > 0 ? node->repeats : 1));
        for (r = 0; r < node->repeats; r++)
            iterations[r] = loop_visit(lr, node->children,
                                       node->n_children,
                                       offset + r * width, idbuf,
                                       depth + 1);
        sb_init(&out);
        {
            long first = 0;
            int first_out = 1;
            while (first < node->repeats) {
                long end = first + 1;
                StrBuf plain, loop;
                long remaining;
                int applied = 0;
                while (end < node->repeats &&
                       strcmp(iterations[end], iterations[first]) == 0)
                    end++;
                sb_init(&plain);
                for (r = first; r < end; r++) {
                    if (r > first)
                        sb_putc(&plain, ' ');
                    sb_puts(&plain, iterations[r]);
                }
                sb_init(&loop);
                remaining = end - first;
                {
                    int first_chunk = 1;
                    while (remaining) {
                        long count = remaining < 255 ? remaining : 255;
                        if (!first_chunk)
                            sb_putc(&loop, ' ');
                        if (count > 1)
                            sb_printf(&loop, "[%s]%ld",
                                      iterations[first], count);
                        else
                            sb_puts(&loop, iterations[first]);
                        first_chunk = 0;
                        remaining -= count;
                    }
                }
                if (end - first > 1 &&
                    (loop.len < plain.len)) {
                    if (!first_out)
                        sb_putc(&out, ' ');
                    sb_puts(&out, loop.buf ? loop.buf : "");
                    applied = 1;
                } else {
                    if (!first_out)
                        sb_putc(&out, ' ');
                    sb_puts(&out, plain.buf ? plain.buf : "");
                }
                if (applied) {
                    JVal *myrow = lr->report->items[identity];
                    const JVal *emitted = jv_obj_get2(myrow,
                                                      "emitted_repeats");
                    jv_set(myrow, "emitted_repeats",
                           jv_int((emitted ? emitted->integer : 0) +
                                  (end - first)));
                    jv_set(myrow, "status", jv_string("applied"));
                }
                sb_free(&plain);
                sb_free(&loop);
                first_out = 0;
                first = end;
            }
        }
        for (r = 0; r < node->repeats; r++)
            free(iterations[r]);
        free(iterations);
        return out.buf ? out.buf : xstrdup("");
    }
}

static char *loop_visit(LoopRender *lr, LSNode **nodes, size_t n_nodes,
                        long offset, const char *parent_id, long depth)
{
    StrBuf out;
    size_t i;
    sb_init(&out);
    for (i = 0; i < n_nodes; i++) {
        char *text = loop_visit_node(lr, nodes[i], offset, parent_id,
                                     depth);
        if (i)
            sb_putc(&out, ' ');
        sb_puts(&out, text);
        free(text);
    }
    return out.buf ? out.buf : xstrdup("");
}

/* SourceLoopPlan.build(commands, strategy='structural') + render.
 * Returns the body text (malloc'd) and appends report rows (with
 * candidate_status, without source_part) to *rows_out. */
static char *source_loop_render(char **commands, size_t n_commands,
                                JVal **rows_out, BpError *err)
{
    Key **keys = xmalloc((n_commands ? n_commands : 1) * sizeof *keys);
    Key *storage = xmalloc((n_commands ? n_commands : 1) * sizeof *storage);
    LoopStruct ls;
    LoopRender lr;
    char *text;
    size_t i;
    for (i = 0; i < n_commands; i++) {
        memset(&storage[i], 0, sizeof storage[i]);
        storage[i].kind = KEY_STR;
        storage[i].s = commands[i];
        keys[i] = &storage[i];
    }
    memset(&ls, 0, sizeof ls);
    if (ls_build((const Key *const *)keys, n_commands, &ls) != 0) {
        free(keys);
        free(storage);
        bp_fail(err, "loop structure build failed", jv_object(), 0);
        return NULL;
    }
    lr.commands = commands;
    lr.n_commands = n_commands;
    lr.report = jv_array();
    lr.err = err;
    text = loop_visit(&lr, ls.tree, ls.n_tree, 0, "", 0);
    for (i = 0; i < lr.report->n; i++) {
        JVal *row = lr.report->items[i];
        const JVal *status = jv_obj_get2(row, "status");
        jv_set(row, "candidate_status",
               jv_string(status ? status->text : ""));
    }
    /* expanded_tokens equality assertion */
    {
        char *joined;
        StrBuf sb;
        char **a, **b;
        size_t na = 0, nb = 0;
        int equal = 1;
        sb_init(&sb);
        for (i = 0; i < n_commands; i++) {
            if (i)
                sb_putc(&sb, ' ');
            sb_puts(&sb, commands[i]);
        }
        joined = sb.buf ? sb.buf : xstrdup("");
        a = expanded_tokens(text, &na);
        b = expanded_tokens(joined, &nb);
        if (na != nb)
            equal = 0;
        else
            for (i = 0; i < na; i++)
                if (strcmp(a[i], b[i]) != 0)
                    equal = 0;
        tokens_free(a, na);
        tokens_free(b, nb);
        free(joined);
        if (!equal) {
            free(text);
            jv_free(lr.report);
            ls_free(&ls);
            free(keys);
            free(storage);
            err->fatal = 1;
            bp_fail(err, "Source loop projection changed emitted commands",
                    jv_object(), 0);
            err->fatal = 1;
            return NULL;
        }
    }
    *rows_out = lr.report;
    ls_free(&ls);
    free(keys);
    free(storage);
    return text;
}

/* ---------------------------------------------------------------- */
/* The _TOKEN scanner of py/mml_sync.py (current variant).          */
/* ---------------------------------------------------------------- */

/* Match one token at p; returns its length or 0. */
static size_t token_scan(const char *p)
{
    unsigned char c = (unsigned char)p[0];
    size_t i;
    if (!c)
        return 0;
    if (isspace(c)) {
        i = 1;
        while (isspace((unsigned char)p[i]))
            i++;
        return i;
    }
    if (c == '[')
        return 1;
    if (c == ']') {
        i = 1;
        while (isdigit((unsigned char)p[i]))
            i++;
        return i;
    }
    if (c == '*') {
        if (!isdigit((unsigned char)p[1]))
            return 0;
        i = 1;
        while (isdigit((unsigned char)p[i]))
            i++;
        return i;
    }
    if (c == '^') {
        i = 1;
        if (p[i] == '%') {
            i++;
            if (!isdigit((unsigned char)p[i]))
                return 0;
            while (isdigit((unsigned char)p[i]))
                i++;
        } else {
            while (isdigit((unsigned char)p[i]))
                i++;
        }
        while (p[i] == '.')
            i++;
        return i;
    }
    if (c == '@') {
        /* @[a-z#\\]?[-+]?\d+  then  @f */
        size_t j = 1;
        if (isalpha((unsigned char)p[j]) || p[j] == '#' || p[j] == '\\')
            j++;
        {
            size_t k = j;
            if (p[k] == '-' || p[k] == '+')
                k++;
            if (isdigit((unsigned char)p[k])) {
                while (isdigit((unsigned char)p[k]))
                    k++;
                return k;
            }
        }
        if (p[1] == 'f' || p[1] == 'F')
            return 2;
        return 0;
    }
    if (c == 'l' || c == 'L') {
        size_t j = 1;
        if (p[j] == '%') {
            j++;
            if (!isdigit((unsigned char)p[j]))
                return 0;
            while (isdigit((unsigned char)p[j]))
                j++;
        } else if (isdigit((unsigned char)p[j])) {
            while (isdigit((unsigned char)p[j]))
                j++;
        } else {
            return 0;
        }
        while (p[j] == '.')
            j++;
        return j;
    }
    if ((c == 'h' || c == 'H') &&
        (p[1] == 'o' || p[1] == 'f' || p[1] == 'i' || p[1] == 'O' ||
         p[1] == 'F' || p[1] == 'I'))
        return 2;
    if ((c == 's' || c == 'k' || c == 'S' || c == 'K') &&
        (p[1] == 'o' || p[1] == 'f' || p[1] == 'O' || p[1] == 'F'))
        return 2;
    if ((c >= 'a' && c <= 'g') || (c >= 'A' && c <= 'G') || c == 'r' ||
        c == 'R') {
        size_t j = 1;
        if (p[j] == '+' || p[j] == '#' || p[j] == '-')
            j++;
        if (p[j] == '%') {
            j++;
            if (!isdigit((unsigned char)p[j]))
                return 0;
            while (isdigit((unsigned char)p[j]))
                j++;
        } else if (isdigit((unsigned char)p[j])) {
            while (isdigit((unsigned char)p[j]))
                j++;
        }
        while (p[j] == '.')
            j++;
        return j;
    }
    if (strchr("ovqktpmnsy/\\OVQKTPMNSY", c)) {
        size_t j = 1;
        if (p[j] == '-' || p[j] == '+')
            j++;
        if (!isdigit((unsigned char)p[j]))
            return 0;
        while (isdigit((unsigned char)p[j]))
            j++;
        while (p[j] == ',') {
            size_t k = j + 1;
            if (p[k] == '-' || p[k] == '+')
                k++;
            if (!isdigit((unsigned char)p[k]))
                break;
            while (isdigit((unsigned char)p[k]))
                k++;
            j = k;
        }
        return j;
    }
    if (c == '<' || c == '>' || c == '&')
        return 1;
    if (c == '(' || c == ')') {
        i = 1;
        while (isdigit((unsigned char)p[i]))
            i++;
        return i;
    }
    return 0;
}

/* Tokenise a body fully; returns NULL when the tokens do not tile
 * the body (the compact() bail condition). */
static char **tokenize_body(const char *body, size_t *out_n)
{
    char **tokens = NULL;
    size_t n = 0, cap = 0;
    const char *p = body;
    while (*p) {
        size_t len = token_scan(p);
        if (!len) {
            size_t i;
            for (i = 0; i < n; i++)
                free(tokens[i]);
            free(tokens);
            return NULL;
        }
        GROW(tokens, n, cap);
        tokens[n++] = xstrndup(p, len);
        p += len;
    }
    *out_n = n;
    return tokens;
}

/* _NOTE fullmatch: [a-gr][+#-]?(%\d+|\d+)?(\.*) case-insensitive.
 * On success returns 1 and fills the spans (length part including
 * any '%', dots); spans are (start, len) into the token. */
static int note_parse(const char *token, size_t *len_off, size_t *len_len,
                      size_t *dot_off, size_t *dot_len)
{
    size_t i = 0;
    unsigned char c = (unsigned char)token[0];
    if (!((c >= 'a' && c <= 'g') || (c >= 'A' && c <= 'G') || c == 'r' ||
          c == 'R'))
        return 0;
    i = 1;
    if (token[i] == '+' || token[i] == '#' || token[i] == '-')
        i++;
    *len_off = i;
    *len_len = 0;
    if (token[i] == '%') {
        size_t j = i + 1;
        if (!isdigit((unsigned char)token[j]))
            return 0;
        while (isdigit((unsigned char)token[j]))
            j++;
        *len_len = j - i;
        i = j;
    } else if (isdigit((unsigned char)token[i])) {
        size_t j = i;
        while (isdigit((unsigned char)token[j]))
            j++;
        *len_len = j - i;
        i = j;
    }
    *dot_off = i;
    *dot_len = 0;
    while (token[i] == '.') {
        (*dot_len)++;
        i++;
    }
    return token[i] == 0;
}

/* ---------------------------------------------------------------- */
/* mml_note_values.decompose().                                     */
/* ---------------------------------------------------------------- */

typedef struct {
    int is_track;
    char *line;             /* string parts (owned) */
    char channel;
    PNode *nodes;           /* track parts: parse tree root array */
    size_t n_nodes;
} DPart;

/* Find a definition body by number string. */
typedef struct {
    char **numbers;
    char **bodies;
    size_t n, cap;
} MacroDefs;

static const char *defs_find(const MacroDefs *defs, const char *number)
{
    size_t i;
    for (i = 0; i < defs->n; i++)
        if (strcmp(defs->numbers[i], number) == 0)
            return defs->bodies[i];
    return NULL;
}

static char *expand_macros(const MacroDefs *defs, const char *body,
                             char **stack, size_t n_stack, BpError *err)
{
    StrBuf out;
    const char *p = body;
    sb_init(&out);
    while (*p) {
        if (*p == '*' && isdigit((unsigned char)p[1])) {
            size_t len = 1, i;
            char number[24];
            const char *replacement;
            int recursive = 0;
            while (isdigit((unsigned char)p[len]))
                len++;
            /* \b: next char must not be a word char */
            if (isalnum((unsigned char)p[len]) || p[len] == '_') {
                sb_putc(&out, *p++);
                continue;
            }
            snprintf(number, sizeof number, "%.*s", (int)(len - 1),
                     p + 1);
            replacement = defs_find(defs, number);
            for (i = 0; i < n_stack; i++)
                if (strcmp(stack[i], number) == 0)
                    recursive = 1;
            if (!replacement || recursive) {
                sb_free(&out);
                bp_fail(err, "Undefined or recursive macro",
                        jv_object(), 0);
                return NULL;
            }
            {
                char **new_stack = xmalloc((n_stack + 1) * sizeof(char *));
                char *expanded;
                for (i = 0; i < n_stack; i++)
                    new_stack[i] = stack[i];
                new_stack[n_stack] = number;
                expanded = expand_macros(defs, replacement, new_stack,
                                         n_stack + 1, err);
                free(new_stack);
                if (!expanded) {
                    sb_free(&out);
                    return NULL;
                }
                sb_puts(&out, expanded);
                free(expanded);
            }
            p += len;
        } else {
            sb_putc(&out, *p++);
        }
    }
    return out.buf ? out.buf : xstrdup("");
}

/* parts_from(): returns 0 on success. */
static int parts_from(const char *text, DPart **out_parts,
                      size_t *out_n, int *out_rhythm, BpError *err)
{
    MacroDefs defs;
    StrBuf plain;
    DPart *parts = NULL;
    size_t n_parts = 0, cap_parts = 0;
    const char *p = text;
    int rhythm = 0;
    memset(&defs, 0, sizeof defs);
    sb_init(&plain);
    /* Scan for definitions at line starts; copy everything else
     * into `plain`, consuming definition spans plus following
     * whitespace (the Python re.sub). */
    while (*p) {
        int at_line_start = (p == text || p[-1] == '\n');
        if (at_line_start && *p == '*') {
            const char *q = p + 1;
            char number[24];
            size_t ni = 0;
            while (isdigit((unsigned char)*q) && ni < 20)
                number[ni++] = *q++;
            number[ni] = 0;
            if (ni > 0) {
                while (*q == ' ' || *q == '\t')
                    q++;
                if (*q == '=') {
                    q++;
                    while (*q == ' ' || *q == '\t')
                        q++;
                    if (*q == '{') {
                        const char *close = strchr(q, '}');
                        if (close) {
                            const char *r = close + 1;
                            while (*r == ' ' || *r == '\t' || *r == '\r')
                                r++;
                            if (*r == '\n' || *r == 0) {
                                /* a definition line */
                                GROW(defs.numbers, defs.n, defs.cap);
                                defs.bodies = xrealloc(
                                    defs.bodies,
                                    defs.cap * sizeof(char *));
                                defs.numbers[defs.n] = xstrdup(number);
                                defs.bodies[defs.n] =
                                    xstrndup(q + 1,
                                             (size_t)(close - q - 1));
                                defs.n++;
                                /* consume trailing whitespace */
                                p = close + 1;
                                while (*p && isspace((unsigned char)*p))
                                    p++;
                                continue;
                            }
                        }
                    }
                }
            }
        }
        sb_putc(&plain, *p++);
    }
    rhythm = strstr(text, "#opll_mode") != NULL &&
             ({ const char *q = strstr(text, "#opll_mode");
                q && (q[10] == ' ' || q[10] == '\t') &&
                    (q[11] == '1') &&
                    (q[12] == 0 || q[12] == '\n' || q[12] == ' ' ||
                     q[12] == '\t' || q[12] == '\r'); });
    /* split plain into lines and build parts */
    {
        char *copy = plain.buf ? plain.buf : xstrdup("");
        char *cursor = copy;
        while (1) {
            char *eol = strchr(cursor, '\n');
            size_t len = eol ? (size_t)(eol - cursor) : strlen(cursor);
            char *line = xstrndup(cursor, len);
            /* fullmatch ([1-9a-h])\s+(.*) case-insensitive */
            unsigned char c0 = (unsigned char)line[0];
            if (len >= 2 &&
                ((c0 >= '1' && c0 <= '9') || (c0 >= 'a' && c0 <= 'h') ||
                 (c0 >= 'A' && c0 <= 'H')) &&
                isspace((unsigned char)line[1])) {
                size_t bi = 1;
                char *expanded;
                char ch = (char)tolower(c0);
                while (isspace((unsigned char)line[bi]))
                    bi++;
                expanded = expand_macros(&defs, line + bi, NULL, 0,
                                         err);
                free(line);
                if (!expanded) {
                    free(copy);
                    goto fail;
                }
                if (n_parts && parts[n_parts - 1].is_track &&
                    parts[n_parts - 1].channel == ch) {
                    /* merge bodies as strings pre-parse: keep the
                     * expanded text and reparse at the end; here
                     * bodies are accumulated in `line` storage. */
                    DPart *prev = &parts[n_parts - 1];
                    StrBuf merged;
                    sb_init(&merged);
                    sb_puts(&merged, prev->line);
                    sb_putc(&merged, ' ');
                    sb_puts(&merged, expanded);
                    free(prev->line);
                    free(expanded);
                    prev->line = merged.buf;
                } else {
                    DPart *part;
                    GROW(parts, n_parts, cap_parts);
                    part = &parts[n_parts++];
                    memset(part, 0, sizeof *part);
                    part->is_track = 1;
                    part->channel = ch;
                    part->line = expanded;
                }
            } else {
                DPart *part;
                GROW(parts, n_parts, cap_parts);
                part = &parts[n_parts++];
                memset(part, 0, sizeof *part);
                part->is_track = 0;
                part->line = line;
            }
            if (!eol)
                break;
            cursor = eol + 1;
            if (*cursor == 0)
                break;
        }
        free(copy);
    }
    /* parse track bodies */
    {
        size_t i;
        for (i = 0; i < n_parts; i++) {
            if (!parts[i].is_track)
                continue;
            {
                PNode *root = mparse(parts[i].line,
                                     rhythm && parts[i].channel == 'f',
                                     0);
                if (!root) {
                    bp_fail(err, "Unsupported or incomplete MML",
                            jv_object(), 0);
                    goto fail;
                }
                parts[i].nodes = root->children;
                parts[i].n_nodes = root->nchildren;
                root->children = NULL;
                root->nchildren = 0;
                pnode_free(root);
            }
        }
    }
    {
        size_t i;
        for (i = 0; i < defs.n; i++) {
            free(defs.numbers[i]);
            free(defs.bodies[i]);
        }
        free(defs.numbers);
        free(defs.bodies);
    }
    *out_parts = parts;
    *out_n = n_parts;
    *out_rhythm = rhythm;
    return 0;
fail:
    {
        size_t i;
        for (i = 0; i < defs.n; i++) {
            free(defs.numbers[i]);
            free(defs.bodies[i]);
        }
        free(defs.numbers);
        free(defs.bodies);
        for (i = 0; i < n_parts; i++) {
            free(parts[i].line);
            if (parts[i].nodes)
                pnode_free_forest(parts[i].nodes, parts[i].n_nodes);
        }
        free(parts);
    }
    return -1;
}

static void dparts_free(DPart *parts, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++) {
        free(parts[i].line);
        if (parts[i].nodes)
            pnode_free_forest(parts[i].nodes, parts[i].n_nodes);
    }
    free(parts);
}

/* notes() of decompose: returns a PNode array (token nodes or
 * single-token loop nodes). */
static PNode *decompose_notes(const char *pitch, long amount,
                              long minimum, size_t *out_n)
{
    PNode *out = NULL;
    size_t n = 0, cap = 0;
    int rest = (pitch[0] == 'r' || pitch[0] == 'R');
    int first = 1;
    long residue = amount % 3;
    long tail = residue >= minimum ? residue
                  : residue ? residue + 3
                            : 0;
    /* value -> spelling table */
    long values[32];
    char spellings[32][8];
    size_t n_values = 0;
    static const int denominators[] = {1, 2, 4, 8, 16, 32, 64};
    static const char *dots_table[] = {"", ".", ".."};
    size_t di, dti;
    #define PUSH_NODE(node)                                                \
        do {                                                               \
            if (n >= cap) {                                                \
                cap = cap ? cap * 2 : 8;                                   \
                out = xrealloc(out, cap * sizeof *out);                    \
            }                                                              \
            out[n++] = (node);                                             \
        } while (0)
    if (amount < minimum || tail > amount) {
        char buf[64];
        PNode node;
        snprintf(buf, sizeof buf, "%s%%%ld", pitch, amount);
        memset(&node, 0, sizeof node);
        node.text = xstrdup(buf);
        PUSH_NODE(node);
        *out_n = n;
        return out;
    }
    amount -= tail;
    for (di = 0; di < 7; di++) {
        for (dti = 0; dti < 3; dti++) {
            char den[8];
            long value;
            size_t k;
            int found = -1;
            snprintf(den, sizeof den, "%d", denominators[di]);
            value = mduration(den, dots_table[dti], 48);
            if (value < 0 || value > 192 || value % 3 != 0)
                continue;
            for (k = 0; k < n_values; k++)
                if (values[k] == value)
                    found = (int)k;
            if (found < 0) {
                values[n_values] = value;
                snprintf(spellings[n_values], 8, "%d%s",
                         denominators[di], dots_table[dti]);
                n_values++;
            } else {
                snprintf(spellings[found], 8, "%d%s", denominators[di],
                         dots_table[dti]);
            }
        }
    }
    /* sort descending by value */
    {
        size_t a, b;
        for (a = 1; a < n_values; a++) {
            long v = values[a];
            char s[8];
            snprintf(s, sizeof s, "%s", spellings[a]);
            b = a;
            while (b > 0 && values[b - 1] < v) {
                values[b] = values[b - 1];
                snprintf(spellings[b], 8, "%s", spellings[b - 1]);
                b--;
            }
            values[b] = v;
            snprintf(spellings[b], 8, "%s", s);
        }
    }
    {
        size_t vi;
        for (vi = 0; vi < n_values; vi++) {
            long length = values[vi];
            long count = amount / length;
            char token[64];
            if (!count)
                continue;
            amount %= length;
            snprintf(token, sizeof token, "%s%s", pitch,
                     spellings[vi]);
            if (rest) {
                while (count) {
                    long chunk = count < 255 ? count : 255;
                    if (chunk > 1) {
                        PNode node;
                        memset(&node, 0, sizeof node);
                        node.is_loop = 1;
                        node.count = chunk;
                        node.children = xmalloc(sizeof(PNode));
                        memset(&node.children[0], 0, sizeof(PNode));
                        node.children[0].text = xstrdup(token);
                        node.nchildren = 1;
                        PUSH_NODE(node);
                    } else {
                        PNode node;
                        memset(&node, 0, sizeof node);
                        node.text = xstrdup(token);
                        PUSH_NODE(node);
                    }
                    count -= chunk;
                }
            } else {
                if (first) {
                    PNode node;
                    memset(&node, 0, sizeof node);
                    node.text = xstrdup(token);
                    PUSH_NODE(node);
                    count -= 1;
                    first = 0;
                }
                while (count) {
                    long chunk = count < 255 ? count : 255;
                    if (chunk > 1) {
                        PNode node;
                        memset(&node, 0, sizeof node);
                        node.is_loop = 1;
                        node.count = chunk;
                        node.children = xmalloc(2 * sizeof(PNode));
                        memset(&node.children[0], 0,
                               2 * sizeof(PNode));
                        node.children[0].text = xstrdup("&");
                        node.children[1].text = xstrdup(token);
                        node.nchildren = 2;
                        PUSH_NODE(node);
                    } else {
                        PNode n1, n2;
                        memset(&n1, 0, sizeof n1);
                        n1.text = xstrdup("&");
                        PUSH_NODE(n1);
                        memset(&n2, 0, sizeof n2);
                        n2.text = xstrdup(token);
                        PUSH_NODE(n2);
                    }
                    count -= chunk;
                }
            }
        }
    }
    if (tail) {
        char buf[64];
        PNode node;
        if (!rest && !first) {
            PNode amp;
            memset(&amp, 0, sizeof amp);
            amp.text = xstrdup("&");
            PUSH_NODE(amp);
        }
        snprintf(buf, sizeof buf, "%s%%%ld", pitch, tail);
        memset(&node, 0, sizeof node);
        node.text = xstrdup(buf);
        PUSH_NODE(node);
    }
    *out_n = n;
    return out;
    #undef PUSH_NODE
}

/* walk(): transform a node list in place (returns a new array). */
static PNode *decompose_walk(PNode *nodes, size_t n_nodes,
                             int percussion, int partial_gate,
                             long minimum, size_t *out_n)
{
    PNode *out = NULL;
    size_t n = 0, cap = 0;
    size_t i;
    for (i = 0; i < n_nodes; i++) {
        PNode *node = &nodes[i];
        if (node->is_loop) {
            PNode copy;
            size_t child_n = 0;
            PNode *children = decompose_walk(node->children,
                                             node->nchildren,
                                             percussion, partial_gate,
                                             minimum, &child_n);
            memset(&copy, 0, sizeof copy);
            copy.is_loop = 1;
            copy.count = node->count;
            copy.children = children;
            copy.nchildren = child_n;
            if (n >= cap) {
                cap = cap ? cap * 2 : 8;
                out = xrealloc(out, cap * sizeof *out);
            }
            out[n++] = copy;
            continue;
        }
        {
            const char *token = node->text;
            /* fullmatch ([a-gr][+#-]?)(%\d+)(\.*) */
            size_t pi = 0;
            unsigned char c0 = (unsigned char)token[0];
            int matched = 0;
            char pitch[8];
            long amount = 0;
            if ((c0 >= 'a' && c0 <= 'g') || (c0 >= 'A' && c0 <= 'G') ||
                c0 == 'r' || c0 == 'R') {
                pi = 1;
                if (token[pi] == '+' || token[pi] == '#' ||
                    token[pi] == '-')
                    pi++;
                if (token[pi] == '%') {
                    size_t j = pi + 1;
                    if (isdigit((unsigned char)token[j])) {
                        char lenbuf[24], dotbuf[24];
                        size_t dn = 0;
                        while (isdigit((unsigned char)token[j]))
                            j++;
                        snprintf(lenbuf, sizeof lenbuf, "%.*s",
                                 (int)(j - pi), token + pi);
                        while (token[j] == '.' && dn < 20)
                            dotbuf[dn++] = token[j++];
                        dotbuf[dn] = 0;
                        if (token[j] == 0) {
                            matched = 1;
                            snprintf(pitch, sizeof pitch, "%.*s",
                                     (int)pi, token);
                            amount = mduration(lenbuf, dotbuf, 48);
                        }
                    }
                }
            }
            if (!matched ||
                (percussion && !(pitch[0] == 'r' || pitch[0] == 'R')) ||
                (partial_gate &&
                 !(pitch[0] == 'r' || pitch[0] == 'R'))) {
                PNode copy;
                memset(&copy, 0, sizeof copy);
                copy.text = xstrdup(token);
                if (n >= cap) {
                    cap = cap ? cap * 2 : 8;
                    out = xrealloc(out, cap * sizeof *out);
                }
                out[n++] = copy;
                continue;
            }
            {
                size_t rn = 0, k;
                PNode *rendered = decompose_notes(pitch, amount,
                                                  minimum, &rn);
                for (k = 0; k < rn; k++) {
                    if (n >= cap) {
                        cap = cap ? cap * 2 : 8;
                        out = xrealloc(out, cap * sizeof *out);
                    }
                    out[n++] = rendered[k];
                }
                free(rendered);
            }
        }
    }
    *out_n = n;
    return out;
}

/* emit(): reassemble parts into text (definitions are empty for
 * the blueprint pipeline). */
static char *parts_emit(DPart *parts, size_t n_parts)
{
    StrBuf out;
    size_t i;
    sb_init(&out);
    for (i = 0; i < n_parts; i++) {
        DPart *part = &parts[i];
        if (!part->is_track) {
            sb_puts(&out, part->line);
            sb_putc(&out, '\n');
            continue;
        }
        {
            /* words of the rendered tree */
            PNode holder;
            char *text, **words = NULL;
            size_t n_words = 0, cap_words = 0, w;
            StrBuf line;
            memset(&holder, 0, sizeof holder);
            holder.children = part->nodes;
            holder.nchildren = part->n_nodes;
            {
                /* _text of the node list: join children with ' ' */
                StrBuf body;
                size_t k;
                sb_init(&body);
                for (k = 0; k < part->n_nodes; k++) {
                    char *t = pnode_text(&part->nodes[k]);
                    if (k)
                        sb_putc(&body, ' ');
                    sb_puts(&body, t);
                    free(t);
                }
                text = body.buf ? body.buf : xstrdup("");
            }
            {
                const char *p = text;
                while (*p) {
                    const char *start;
                    while (*p && isspace((unsigned char)*p))
                        p++;
                    if (!*p)
                        break;
                    start = p;
                    while (*p && !isspace((unsigned char)*p))
                        p++;
                    GROW(words, n_words, cap_words);
                    words[n_words++] = xstrndup(start,
                                                (size_t)(p - start));
                }
            }
            free(text);
            sb_init(&line);
            sb_putc(&line, part->channel);
            sb_putc(&line, ' ');
            for (w = 0; w < n_words; w++) {
                if (line.len + strlen(words[w]) + 1 > 120) {
                    /* rstrip + newline */
                    while (line.len > 0 &&
                           line.buf[line.len - 1] == ' ')
                        line.buf[--line.len] = 0;
                    sb_puts(&out, line.buf);
                    sb_putc(&out, '\n');
                    sb_reset(&line);
                    sb_putc(&line, part->channel);
                    sb_putc(&line, ' ');
                }
                sb_puts(&line, words[w]);
                sb_putc(&line, ' ');
                free(words[w]);
            }
            free(words);
            while (line.len > 0 && line.buf[line.len - 1] == ' ')
                line.buf[--line.len] = 0;
            sb_puts(&out, line.buf ? line.buf : "");
            sb_putc(&out, '\n');
            sb_free(&line);
        }
    }
    return out.buf ? out.buf : xstrdup("");
}

/* _meaning(): per-channel rows for the decomposition assertion. */
typedef struct {
    int is_note;
    char *text;             /* pitch (lowercased) or control text */
    long start, end;
    int tie;
} MeanRow;

typedef struct {
    char channel;
    MeanRow *rows;
    size_t n_rows, cap_rows;
} MeanTrack;

static void meaning_of(const char *text, MeanTrack **out_tracks,
                       size_t *out_n, BpError *err)
{
    AnalyzedMml analyzed;
    MeanTrack *tracks = NULL;
    size_t n_tracks = 0, cap_tracks = 0, ti;
    if (analyze_mml(text, 0, &analyzed) != 0) {
        bp_fail(err, "MML sync analysis failed", jv_object(), 0);
        *out_tracks = NULL;
        *out_n = 0;
        return;
    }
    for (ti = 0; ti < analyzed.ntracks; ti++) {
        AnalyzedTrack *track = &analyzed.tracks[ti];
        MeanTrack *mt;
        TNode **leaves = NULL;
        size_t n_leaves = 0, li;
        int tie = 0;
        GROW(tracks, n_tracks, cap_tracks);
        mt = &tracks[n_tracks++];
        memset(mt, 0, sizeof *mt);
        mt->channel = track->channel;
        n_leaves = tnode_leaves(track->nodes, track->nnodes, &leaves);
        for (li = 0; li < n_leaves; li++) {
            TNode *node = leaves[li];
            if (strcmp(node->text, "&") == 0) {
                tie = 1;
                continue;
            }
            if (node->end > node->start) {
                char pitch[64];
                size_t lo, ll, doff, dl;
                MeanRow *row;
                if (note_parse(node->text, &lo, &ll, &doff, &dl)) {
                    size_t name_len = lo;
                    size_t k;
                    if (name_len > 60)
                        name_len = 60;
                    for (k = 0; k < name_len; k++)
                        pitch[k] = (char)tolower(
                            (unsigned char)node->text[k]);
                    pitch[name_len] = 0;
                } else {
                    snprintf(pitch, sizeof pitch, "%s", node->text);
                }
                if (mt->n_rows && mt->rows[mt->n_rows - 1].is_note &&
                    strcmp(mt->rows[mt->n_rows - 1].text, pitch) == 0 &&
                    mt->rows[mt->n_rows - 1].end == node->start &&
                    (tie || strcmp(pitch, "r") == 0)) {
                    mt->rows[mt->n_rows - 1].end = node->end;
                } else {
                    GROW(mt->rows, mt->n_rows, mt->cap_rows);
                    row = &mt->rows[mt->n_rows++];
                    row->is_note = 1;
                    row->text = xstrdup(pitch);
                    row->start = node->start;
                    row->end = node->end;
                    row->tie = tie;
                }
                tie = 0;
            } else {
                MeanRow *row;
                GROW(mt->rows, mt->n_rows, mt->cap_rows);
                row = &mt->rows[mt->n_rows++];
                row->is_note = 0;
                row->text = xstrdup(node->text);
                row->start = node->start;
                row->end = node->end;
                row->tie = 0;
            }
        }
        free(leaves);
    }
    analyzed_free(&analyzed);
    *out_tracks = tracks;
    *out_n = n_tracks;
}

static void meaning_free(MeanTrack *tracks, size_t n)
{
    size_t i, j;
    for (i = 0; i < n; i++) {
        for (j = 0; j < tracks[i].n_rows; j++)
            free(tracks[i].rows[j].text);
        free(tracks[i].rows);
    }
    free(tracks);
}

static int meaning_equal(MeanTrack *a, size_t na, MeanTrack *b,
                         size_t nb)
{
    size_t i, j, k;
    if (na != nb)
        return 0;
    for (i = 0; i < na; i++) {
        MeanTrack *tb = NULL;
        for (j = 0; j < nb; j++)
            if (b[j].channel == a[i].channel)
                tb = &b[j];
        if (!tb || tb->n_rows != a[i].n_rows)
            return 0;
        for (k = 0; k < a[i].n_rows; k++) {
            MeanRow *ra = &a[i].rows[k], *rb = &tb->rows[k];
            if (ra->is_note != rb->is_note ||
                strcmp(ra->text, rb->text) != 0 ||
                ra->start != rb->start)
                return 0;
            if (ra->is_note && (ra->end != rb->end || ra->tie != rb->tie))
                return 0;
        }
    }
    return 1;
}

static char *decompose_text(const char *text, BpError *err)
{
    DPart *parts = NULL;
    size_t n_parts = 0, i;
    int rhythm = 0;
    int partial_gate = 0;
    long tempo = 225, minimum;
    char *result;
    /* partial q gate: \bq[1-7]\b case-insensitive */
    {
        const char *p;
        for (p = text; *p; p++) {
            if ((*p == 'q' || *p == 'Q') && p[1] >= '1' && p[1] <= '7') {
                int before_ok = p == text ||
                                !(isalnum((unsigned char)p[-1]) ||
                                  p[-1] == '_');
                int after_ok = !(isalnum((unsigned char)p[2]) ||
                                 p[2] == '_');
                if (before_ok && after_ok)
                    partial_gate = 1;
            }
        }
    }
    /* tempo: first ^#tempo\s+(\d+) multiline */
    {
        const char *p = text;
        while (*p) {
            if ((p == text || p[-1] == '\n') &&
                strncmp(p, "#tempo", 6) == 0 &&
                (p[6] == ' ' || p[6] == '\t')) {
                const char *q = p + 6;
                while (*q == ' ' || *q == '\t')
                    q++;
                if (isdigit((unsigned char)*q))
                    tempo = strtol(q, NULL, 10);
                break;
            }
            p++;
        }
    }
    minimum = tempo / 75;
    if (minimum < 1)
        minimum = 1;
    if (parts_from(text, &parts, &n_parts, &rhythm, err) != 0)
        return NULL;
    for (i = 0; i < n_parts; i++) {
        if (!parts[i].is_track)
            continue;
        {
            size_t new_n = 0;
            PNode *walked = decompose_walk(parts[i].nodes,
                                           parts[i].n_nodes,
                                           rhythm &&
                                               parts[i].channel == 'f',
                                           partial_gate, minimum,
                                           &new_n);
            /* free the old tree */
            pnode_free_forest(parts[i].nodes, parts[i].n_nodes);
            parts[i].nodes = walked;
            parts[i].n_nodes = new_n;
        }
    }
    result = parts_emit(parts, n_parts);
    dparts_free(parts, n_parts);
    /* _meaning assertion */
    {
        MeanTrack *ma = NULL, *mb = NULL;
        size_t na = 0, nb = 0;
        BpError merr;
        bp_error_init(&merr);
        meaning_of(result, &ma, &na, &merr);
        if (!merr.message)
            meaning_of(text, &mb, &nb, &merr);
        if (merr.message) {
            /* analyze_mml raised ValueError in Python _meaning */
            bp_fail(err, merr.message, jv_object(), 0);
            bp_error_free(&merr);
            meaning_free(ma, na);
            meaning_free(mb, nb);
            free(result);
            return NULL;
        }
        if (!meaning_equal(ma, na, mb, nb)) {
            bp_error_free(&merr);
            meaning_free(ma, na);
            meaning_free(mb, nb);
            free(result);
            bp_fail(err, "Note-value decomposition changed gates or "
                         "controls",
                    jv_object(), 0);
            err->fatal = 1;
            return NULL;
        }
        bp_error_free(&merr);
        meaning_free(ma, na);
        meaning_free(mb, nb);
    }
    return result;
}

/* ---------------------------------------------------------------- */
/* mml_notation.compact().                                          */
/* ---------------------------------------------------------------- */

typedef struct {
    char *key;              /* length+dots string */
    long count;
} CountEntry;

static int line_track_match(const char *line, char *channel,
                            const char **body, int code_only)
{
    /* re.match ^([1-9a-h])\s+(.*) case-insensitive on `line` (or
     * its code part when code_only is set). */
    unsigned char c0 = (unsigned char)line[0];
    size_t i = 1;
    if (!((c0 >= '1' && c0 <= '9') || (c0 >= 'a' && c0 <= 'h') ||
          (c0 >= 'A' && c0 <= 'H')))
        return 0;
    if (!isspace((unsigned char)line[1]))
        return 0;
    while (isspace((unsigned char)line[i]))
        i++;
    *channel = (char)c0;
    *body = line + i;
    (void)code_only;
    return 1;
}

static char *compact_text(const char *text)
{
    int rhythm = 0;
    int additive_ties = 1;
    int protected_ = 0;
    CountEntry *counts = NULL;
    size_t n_counts = 0, cap_counts = 0;
    char *default_len = NULL;
    long default_count = 0;
    /* rhythm: ^#opll_mode\s+1\b */
    {
        const char *p;
        for (p = text; *p; p++) {
            if ((p == text || p[-1] == '\n') &&
                strncmp(p, "#opll_mode", 10) == 0) {
                const char *q = p + 10;
                while (*q == ' ' || *q == '\t')
                    q++;
                if (*q == '1' &&
                    !(isalnum((unsigned char)q[1]) || q[1] == '_'))
                    rhythm = 1;
            }
            if ((*p == 'q' || *p == 'Q') && p[1] >= '1' && p[1] <= '7') {
                int before_ok = p == text ||
                                !(isalnum((unsigned char)p[-1]) ||
                                  p[-1] == '_');
                int after_ok = !(isalnum((unsigned char)p[2]) ||
                                 p[2] == '_');
                if (before_ok && after_ok)
                    additive_ties = 0;
            }
        }
    }
    /* split lines once */
    char **lines = NULL;
    size_t n_lines = 0, cap_lines = 0;
    {
        const char *p = text;
        while (*p) {
            const char *eol = strchr(p, '\n');
            size_t len = eol ? (size_t)(eol - p) : strlen(p);
            GROW(lines, n_lines, cap_lines);
            lines[n_lines++] = xstrndup(p, len);
            p = eol ? eol + 1 : p + len;
        }
    }
    /* protected: (?<![a-z@])l(?:%\d+|\d+) over code parts of lines
     * not starting with '#' */
    {
        size_t li;
        for (li = 0; li < n_lines && !protected_; li++) {
            const char *line = lines[li];
            const char *semi;
            size_t code_len, i;
            if (line[0] == '#')
                continue;
            semi = strchr(line, ';');
            code_len = semi ? (size_t)(semi - line) : strlen(line);
            for (i = 0; i < code_len; i++) {
                unsigned char c = (unsigned char)line[i];
                if (c == 'l' || c == 'L') {
                    int before_ok = i == 0 ||
                                    !(isalpha((unsigned char)line[i - 1]) ||
                                      line[i - 1] == '@');
                    size_t j = i + 1;
                    int ok = 0;
                    if (line[j] == '%') {
                        j++;
                        if (isdigit((unsigned char)line[j]))
                            ok = 1;
                    } else if (isdigit((unsigned char)line[j])) {
                        ok = 1;
                    }
                    if (before_ok && ok)
                        protected_ = 1;
                }
            }
        }
    }
    /* counts over track lines */
    {
        size_t li;
        for (li = 0; li < n_lines; li++) {
            const char *line = lines[li];
            char channel;
            const char *body;
            char *code;
            const char *semi;
            char **tokens;
            size_t n_tokens = 0, ti;
            if (!line_track_match(line, &channel, &body, 0))
                continue;
            if (rhythm && (channel == 'f' || channel == 'F'))
                continue;
            semi = strchr(body, ';');
            code = semi ? xstrndup(body, (size_t)(semi - body))
                        : xstrdup(body);
            tokens = tokenize_body(code, &n_tokens);
            if (tokens) {
                for (ti = 0; ti < n_tokens; ti++) {
                    size_t lo, ll, doff, dl;
                    if (note_parse(tokens[ti], &lo, &ll, &doff, &dl)) {
                        if (ll > 0) {
                            char key[64];
                            size_t ki;
                            snprintf(key, sizeof key, "%.*s%.*s",
                                     (int)ll, tokens[ti] + lo, (int)dl,
                                     tokens[ti] + doff);
                            for (ki = 0; ki < n_counts; ki++)
                                if (strcmp(counts[ki].key, key) == 0)
                                    break;
                            if (ki == n_counts) {
                                GROW(counts, n_counts, cap_counts);
                                counts[n_counts].key = xstrdup(key);
                                counts[n_counts].count = 0;
                                n_counts++;
                            }
                            counts[ki].count++;
                        } else {
                            protected_ = 1;
                        }
                    }
                    free(tokens[ti]);
                }
                free(tokens);
            }
            free(code);
        }
    }
    /* macro bodies with bare notes also protect */
    if (!protected_) {
        const char *p = text;
        while (*p) {
            if ((p == text || p[-1] == '\n') && *p == '*') {
                const char *q = p + 1;
                while (isdigit((unsigned char)*q))
                    q++;
                if (q > p + 1) {
                    while (*q == ' ' || *q == '\t')
                        q++;
                    if (*q == '=') {
                        q++;
                        while (*q == ' ' || *q == '\t')
                            q++;
                        if (*q == '{') {
                            const char *close = strchr(q, '}');
                            if (close) {
                                char *bodytext = xstrndup(
                                    q + 1, (size_t)(close - q - 1));
                                char **tokens;
                                size_t n_tokens = 0, ti;
                                tokens = tokenize_body(bodytext,
                                                       &n_tokens);
                                if (tokens) {
                                    for (ti = 0; ti < n_tokens; ti++) {
                                        size_t lo, ll, doff, dl;
                                        if (note_parse(tokens[ti], &lo,
                                                       &ll, &doff,
                                                       &dl) &&
                                            ll == 0)
                                            protected_ = 1;
                                        free(tokens[ti]);
                                    }
                                    free(tokens);
                                }
                                free(bodytext);
                            }
                        }
                    }
                }
            }
            p++;
        }
    }
    if (!protected_ && n_counts) {
        size_t ki;
        long best = -1;
        for (ki = 0; ki < n_counts; ki++) {
            long score = counts[ki].count *
                         (long)strlen(counts[ki].key);
            if (score > best) {
                best = score;
                default_len = counts[ki].key;
                default_count = counts[ki].count;
            }
        }
    }
    /* tracks: distinct channel chars from ^([1-9a-h])\s+ matches */
    {
        char seen[256] = {0};
        long n_tracks = 0;
        size_t li;
        for (li = 0; li < n_lines; li++) {
            char channel;
            const char *body;
            if (line_track_match(lines[li], &channel, &body, 0) &&
                !seen[(unsigned char)channel]) {
                seen[(unsigned char)channel] = 1;
                n_tracks++;
            }
        }
        if (default_len &&
            default_count * (long)strlen(default_len) <=
                n_tracks * ((long)strlen(default_len) + 2))
            default_len = NULL;
    }
    /* main pass */
    {
        StrBuf out;
        size_t li;
        int macro_depth = 0;
        char *initialized = calloc(256, 1);
        long octaves[256];
        long defaults_dur[256];
        int octave_seen[256] = {0};
        long default_dur = -1;
        if (default_len) {
            size_t lo = 0, ll = 0, doff = 0, dl = 0;
            /* parse default as (%\d+|\d+)(\.*) */
            const char *d = default_len;
            size_t j = 0;
            if (d[j] == '%')
                j++;
            while (isdigit((unsigned char)d[j]))
                j++;
            ll = j;
            doff = j;
            while (d[j] == '.')
                j++;
            dl = j - doff;
            lo = 0;
            {
                char lenbuf[40], dotbuf[40];
                snprintf(lenbuf, sizeof lenbuf, "%.*s", (int)ll, d + lo);
                snprintf(dotbuf, sizeof dotbuf, "%.*s", (int)dl,
                         d + doff);
                default_dur = mduration(lenbuf, dotbuf, 48);
            }
        }
        sb_init(&out);
        for (li = 0; li < n_lines; li++) {
            const char *line = lines[li];
            const char *semi = strchr(line, ';');
            const char *comment = semi ? semi + 1 : NULL;
            char *code = semi ? xstrndup(line, (size_t)(semi - line))
                              : xstrdup(line);
            int is_macro = 0;
            char channel_raw;
            const char *body = NULL;
            {
                const char *q = code;
                if (*q == '*') {
                    q++;
                    if (isdigit((unsigned char)*q)) {
                        while (isdigit((unsigned char)*q))
                            q++;
                        while (*q == ' ' || *q == '\t')
                            q++;
                        if (*q == '=') {
                            q++;
                            while (*q == ' ' || *q == '\t')
                                q++;
                            if (*q == '{')
                                is_macro = 1;
                        }
                    }
                }
            }
            if (is_macro || macro_depth) {
                sb_puts(&out, line);
                sb_putc(&out, '\n');
                {
                    const char *q;
                    for (q = code; *q; q++) {
                        if (*q == '{')
                            macro_depth++;
                        else if (*q == '}')
                            macro_depth--;
                    }
                }
                free(code);
                continue;
            }
            if (!line_track_match(code, &channel_raw, &body, 1) ||
                (rhythm && (channel_raw == 'f' ||
                            channel_raw == 'F'))) {
                sb_puts(&out, line);
                sb_putc(&out, '\n');
                free(code);
                continue;
            }
            {
                char channel = (char)tolower((unsigned char)channel_raw);
                unsigned char ci = (unsigned char)channel;
                char **tokens;
                size_t n_tokens = 0, ti;
                char padding[64];
                StrBuf result;
                long octave = octave_seen[ci] ? octaves[ci] : 4;
                long chan_default = defaults_dur[ci]
                                        ? defaults_dur[ci]
                                        : 48;
                int has_chan_default = defaults_dur[ci] != 0;
                int tie = 0;
                long total = 0;
                int adjacent = 0;
                int have_pitch = 0;
                long pitch_octave = 0;
                char pitch_name[8] = {0};
                int bailed = 0;
                /* padding: whitespace after the channel char */
                {
                    size_t pi = 1;
                    while (code[pi] == ' ' || code[pi] == '\t')
                        pi++;
                    snprintf(padding, sizeof padding, "%.*s",
                             (int)(pi - 1), code + 1);
                }
                tokens = tokenize_body(body, &n_tokens);
                if (!tokens)
                    bailed = 1;
                sb_init(&result);
                if (!bailed) {
                    if (default_len && !initialized[ci]) {
                        sb_printf(&result, "l%s ", default_len);
                        initialized[ci] = 1;
                        chan_default = default_dur;
                        has_chan_default = 1;
                    }
                    for (ti = 0; ti < n_tokens; ti++) {
                        const char *token = tokens[ti];
                        size_t lo, ll, doff, dl;
                        if (strcmp(token, "&") == 0) {
                            tie = 1;
                            continue;
                        }
                        if (note_parse(token, &lo, &ll, &doff, &dl)) {
                            char name[8];
                            char length[64];
                            long count;
                            int same;
                            StrBuf rendered;
                            size_t name_len = lo;
                            size_t k;
                            for (k = 0; k < name_len && k < 7; k++)
                                name[k] = (char)tolower(
                                    (unsigned char)token[k]);
                            name[k] = 0;
                            snprintf(length, sizeof length, "%.*s%.*s",
                                     (int)ll, token + lo, (int)dl,
                                     token + doff);
                            {
                                char lenbuf[40], dotbuf[40];
                                snprintf(lenbuf, sizeof lenbuf, "%.*s",
                                         (int)ll, token + lo);
                                snprintf(dotbuf, sizeof dotbuf, "%.*s",
                                         (int)dl, token + doff);
                                count = mduration(
                                    ll ? lenbuf : "", dotbuf,
                                    has_chan_default ? chan_default
                                                     : 48);
                            }
                            same = additive_ties && adjacent &&
                                   have_pitch &&
                                   pitch_octave == octave &&
                                   strcmp(pitch_name, name) == 0 &&
                                   strcmp(name, "r") != 0 &&
                                   total + count <= 256;
                            sb_init(&rendered);
                            if (tie && same) {
                                sb_printf(&rendered, "^%s", length);
                            } else {
                                if (tie)
                                    sb_puts(&rendered, "& ");
                                sb_puts(&rendered, token);
                            }
                            if (default_len &&
                                strcmp(length, default_len) == 0) {
                                if (!(tie && same)) {
                                    sb_reset(&rendered);
                                    if (tie)
                                        sb_puts(&rendered, "& ");
                                    sb_puts(&rendered, name);
                                }
                            }
                            if (tie && same && ll == 0 && dl == 0) {
                                sb_reset(&rendered);
                                sb_printf(&rendered, "^%%%ld", count);
                            }
                            if (rendered.buf &&
                                rendered.buf[0] == '^') {
                                /* pop trailing whitespace strings:
                                 * result is a flat buffer here, so
                                 * trim trailing spaces */
                                while (result.len > 0 &&
                                       result.buf[result.len - 1] == ' ')
                                    result.buf[--result.len] = 0;
                            }
                            sb_puts(&result,
                                    rendered.buf ? rendered.buf : "");
                            sb_free(&rendered);
                            total = (tie && same) ? total + count
                                                  : count;
                            tie = 0;
                            have_pitch = 1;
                            pitch_octave = octave;
                            snprintf(pitch_name, sizeof pitch_name,
                                     "%s", name);
                            adjacent = 1;
                        } else {
                            /* control token */
                            if ((token[0] == 'o' || token[0] == 'O') &&
                                token[1] &&
                                ({ int ok = 1;
                                   size_t k;
                                   for (k = 1; token[k]; k++)
                                       if (!isdigit((unsigned char)
                                                        token[k]))
                                           ok = 0;
                                   ok; })) {
                                octave = strtol(token + 1, NULL, 10);
                            } else if (strcmp(token, ">") == 0) {
                                octave += 1;
                            } else if (strcmp(token, "<") == 0) {
                                octave -= 1;
                            }
                            if (token[0] == '*' ||
                                strcmp(token, "[") == 0 ||
                                token[0] == ']')
                                have_pitch = 0;
                            {
                                int only_space = 1;
                                size_t k;
                                for (k = 0; token[k]; k++)
                                    if (!isspace((unsigned char)
                                                     token[k]))
                                        only_space = 0;
                                if (!only_space)
                                    adjacent = 0;
                            }
                            if (token[0] == 'l' || token[0] == 'L') {
                                /* l(%\d+|\d+)(\.*) fullmatch */
                                size_t j = 1;
                                int ok = 0;
                                char lenbuf[40], dotbuf[40];
                                size_t lb = 0, db = 0;
                                if (token[j] == '%') {
                                    lenbuf[lb++] = token[j++];
                                    if (isdigit((unsigned char)
                                                    token[j])) {
                                        ok = 1;
                                        while (isdigit((unsigned char)
                                                            token[j]))
                                            lenbuf[lb++] = token[j++];
                                    }
                                } else if (isdigit((unsigned char)
                                                       token[j])) {
                                    ok = 1;
                                    while (isdigit((unsigned char)
                                                        token[j]))
                                        lenbuf[lb++] = token[j++];
                                }
                                if (ok) {
                                    while (token[j] == '.')
                                        dotbuf[db++] = token[j++];
                                    if (token[j] == 0) {
                                        lenbuf[lb] = 0;
                                        dotbuf[db] = 0;
                                        chan_default = mduration(
                                            lenbuf, dotbuf, 48);
                                        has_chan_default = 1;
                                        defaults_dur[ci] = chan_default;
                                    }
                                }
                            }
                            sb_puts(&result, token);
                        }
                    }
                    octaves[ci] = octave;
                    octave_seen[ci] = 1;
                    if (tie)
                        sb_putc(&result, '&');
                }
                if (tokens) {
                    for (ti = 0; ti < n_tokens; ti++)
                        free(tokens[ti]);
                    free(tokens);
                }
                if (bailed) {
                    sb_puts(&out, line);
                    sb_putc(&out, '\n');
                    sb_free(&result);
                } else {
                    /* strip the joined result */
                    char *joined = result.buf ? result.buf : xstrdup("");
                    char *start = joined;
                    size_t jl;
                    while (*start && isspace((unsigned char)*start))
                        start++;
                    jl = strlen(start);
                    while (jl > 0 &&
                           isspace((unsigned char)start[jl - 1]))
                        start[--jl] = 0;
                    sb_putc(&out, channel_raw);
                    sb_puts(&out, padding);
                    sb_puts(&out, start);
                    if (semi) {
                        sb_putc(&out, ';');
                        sb_puts(&out, comment);
                    }
                    sb_putc(&out, '\n');
                    free(joined);
                }
            }
            free(code);
        }
        {
            size_t li2;
            for (li2 = 0; li2 < n_lines; li2++)
                free(lines[li2]);
            free(lines);
            free(initialized);
        }
        {
            size_t ki;
            for (ki = 0; ki < n_counts; ki++)
                free(counts[ki].key);
            free(counts);
        }
        if (out.len >= strlen(text)) {
            sb_free(&out);
            return xstrdup(text);
        }
        return out.buf ? out.buf : xstrdup("");
    }
}

/* finish(): the blueprint's text pipeline. */
static char *finish_text(const char *text, int note_values,
                         const JVal *sync_report, BpError *err)
{
    char *stage = xstrdup(text);
    if (note_values) {
        char *next = decompose_text(stage, err);
        free(stage);
        if (!next)
            return NULL;
        stage = next;
    }
    if (sync_report) {
        char *next = scorenorm_comment_header(stage, sync_report);
        free(stage);
        stage = next;
    }
    {
        char *a = rel_compress_macros(stage);
        char *b = a ? annotate_sync_points(a, 0, 0) : NULL;
        char *c = b ? merge_format_loops(b) : NULL;
        char *d = c ? compact_text(c) : NULL;
        free(stage);
        free(a);
        free(b);
        free(c);
        if (!d) {
            bp_fail(err, "MML finish pipeline failed", jv_object(), 0);
            return NULL;
        }
        return d;
    }
}

/* ---------------------------------------------------------------- */
/* render_native_blueprints.                                        */
/* ---------------------------------------------------------------- */

typedef struct {
    char *text;
    JVal *report;
} BPage;

typedef struct {
    const BPerf *perf;
    long tempo;
    int note_values;
    const JVal *sync_report;    /* timing dict or NULL */
    Frac ratio;
    long minimum;
    BPart *parts;
    size_t n_parts;
    JVal *excluded_units;
    JVal *excluded_percussion;
    ClockMap *clocks;           /* per device */
    JVal *rounding;             /* shared rows */
    ScoreTiming *score_clocks;  /* per device, valid when flag set */
    int *score_clock_set;
    long long end_step;
    long terminal_tail;
    char **terminal_attacks;
    size_t n_terminal;
    BpError *err;
} Render;

static JVal *pairs_object(const JVal *pairs)
{
    JVal *obj = jv_object();
    size_t i;
    if (!pairs || pairs->kind != JV_ARRAY)
        return obj;
    for (i = 0; i < pairs->n; i++) {
        const JVal *pair = pairs->items[i];
        if (pair->kind == JV_ARRAY && pair->n >= 2 &&
            pair->items[0]->kind == JV_STRING)
            jv_set(obj, pair->items[0]->text,
                   jv_clone(pair->items[1]));
    }
    return obj;
}

static long long render_step(Render *r, long long sample, int device)
{
    long long fallback = frac_round(frac_norm((__int128)sample *
                                                  r->ratio.num,
                                              r->ratio.den));
    if (r->note_values)
        fallback = fallback / 3 * 3;
    if (device >= 0)
        return clock_get(&r->clocks[device], sample, fallback);
    {
        long long best = fallback;
        size_t i;
        int any = 0;
        for (i = 0; i < r->perf->n_devices; i++) {
            long long value = clock_get(&r->clocks[i], sample,
                                        fallback);
            if (!any || value > best)
                best = value;
            any = 1;
        }
        return best;
    }
}

static char *upper_dup(const char *s)
{
    char *out = xstrdup(s);
    char *p;
    for (p = out; *p; p++)
        *p = (char)toupper((unsigned char)*p);
    return out;
}

/* str(round(value, 3)) for the header comment. */
static char *round3_str(double value)
{
    char buf[64];
    double parsed;
    char *out;
    snprintf(buf, sizeof buf, "%.3f", value);
    parsed = strtod(buf, NULL);
    opll_fmt_double(buf, sizeof buf, parsed);
    out = xstrdup(buf);
    return out;
}

static void render_free_pages(BPage *pages, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++) {
        free(pages[i].text);
        jv_free(pages[i].report);
    }
    free(pages);
}

/* Build the clocks (render->_clock). */
static int render_build_clocks(Render *r)
{
    const BPerf *perf = r->perf;
    size_t i, j;
    r->clocks = calloc(perf->n_devices ? perf->n_devices : 1,
                       sizeof(ClockMap));
    r->rounding = jv_array();
    for (i = 0; i < perf->n_devices; i++) {
        const BDevice *device = &perf->devices[i];
        int has_local = 0;
        int has_opll_perc = 0;
        const BPerc **sel = NULL;
        size_t n_sel = 0, cap_sel = 0;
        size_t before;
        for (j = 0; j < r->n_parts; j++)
            if (r->parts[j].device == (int)i)
                has_local = 1;
        for (j = 0; j < perf->n_percs; j++)
            if (perf->percs[j].device == (int)i) {
                if (strcmp(device->chip, "opll") == 0)
                    has_opll_perc = 1;
                GROW(sel, n_sel, cap_sel);
                sel[n_sel++] = &perf->percs[j];
            }
        if (!has_local && !has_opll_perc) {
            free(sel);
            continue;
        }
        before = r->rounding->n;
        device_clock(perf, r->parts, r->n_parts, (int)i,
                     strcmp(device->chip, "opll") == 0 ? sel : NULL,
                     strcmp(device->chip, "opll") == 0 ? n_sel : 0,
                     r->ratio, r->minimum, &r->clocks[i], r->rounding);
        for (j = before; j < r->rounding->n; j++)
            jv_set(r->rounding->items[j], "device_id",
                   jv_string(device->device_id));
        free(sel);
    }
    /* note-value score clocks */
    r->score_clocks = calloc(perf->n_devices ? perf->n_devices : 1,
                             sizeof(ScoreTiming));
    r->score_clock_set = calloc(perf->n_devices ? perf->n_devices : 1,
                                sizeof(int));
    if (r->note_values && r->sync_report) {
        const JVal *devices = jv_obj_get2(r->sync_report, "devices");
        if (devices && devices->kind == JV_ARRAY) {
            for (i = 0; i < devices->n; i++) {
                const JVal *entry = devices->items[i];
                const JVal *status = jv_obj_get2(entry, "status");
                const JVal *device_id = jv_obj_get2(entry, "device_id");
                int idx;
                if (!status || status->kind != JV_STRING ||
                    strcmp(status->text, "applied") != 0 || !device_id)
                    continue;
                idx = bperf_device_index(perf, device_id->text);
                if (idx < 0)
                    continue;
                {
                    const char *ids[1];
                    size_t k;
                    ids[0] = device_id->text;
                    score_timing_init(&r->score_clocks[idx],
                                      r->sync_report, ids, 1, 1);
                    for (k = 0; k < r->score_clocks[idx].n_anchors; k++) {
                        long long steps =
                            r->score_clocks[idx].anchors[k].target;
                        r->score_clocks[idx].anchors[k].target =
                            steps / 3 * 3;
                    }
                    r->score_clock_set[idx] = 1;
                }
            }
        }
        /* remap clock values onto the note-value grid */
        for (i = 0; i < perf->n_devices; i++) {
            ClockMap *map = &r->clocks[i];
            size_t k;
            if (!map->present)
                continue;
            for (k = 0; k < map->n; k++) {
                if (r->score_clock_set[i])
                    map->steps[k] = score_timing_position(
                        &r->score_clocks[i], map->samples[k]);
                else
                    map->steps[k] = map->steps[k] / 3 * 3;
            }
        }
        for (i = 0; i < r->rounding->n; i++) {
            JVal *row = r->rounding->items[i];
            const JVal *device_id = jv_obj_get2(row, "device_id");
            const JVal *sample_v = jv_obj_get2(row, "sample");
            long long sample = sample_v ? sample_v->integer : 0;
            long long step;
            int idx = device_id
                          ? bperf_device_index(perf, device_id->text)
                          : -1;
            if (idx >= 0 && r->clocks[idx].present)
                step = clock_get(&r->clocks[idx], sample,
                                 frac_round(frac_norm(
                                     (__int128)sample * r->ratio.num,
                                     r->ratio.den)) /
                                     3 * 3);
            else
                step = frac_round(frac_norm((__int128)sample *
                                                r->ratio.num,
                                            r->ratio.den)) /
                       3 * 3;
            jv_set(row, "step", jv_int(step));
            {
                Frac diff = frac_norm(
                    (__int128)step * r->ratio.den -
                        (__int128)sample * r->ratio.num,
                    r->ratio.num);
                jv_set(row, "shift_samples",
                       jv_double((double)diff.num / (double)diff.den));
            }
            jv_set(row, "timebase",
                   jv_string("vgmticks_to_blueprint_note_values"));
        }
    }
    return 0;
}

/* One melodic file.  Returns 0 or -1 (err set). */
static int render_melodic_file(Render *r, BFile *file, long file_index,
                               BPage *page)
{
    const BPerf *perf = r->perf;
    StrBuf lines;
    JVal *allocations = jv_array();
    JVal *loop_rows = jv_array();
    JVal *unknown = jv_array();
    JVal *removed = jv_array();
    JVal *collapsed = jv_array();
    JVal *score_notes = jv_array();
    /* first_use over the file's parts in insertion order */
    typedef struct { char *id; long long first; } FirstUse;
    FirstUse *first_use = NULL;
    size_t n_fu = 0, cap_fu = 0;
    char **mapping = NULL;      /* voice ids by comment number */
    size_t n_mapping = 0;
    char **documented = NULL;
    size_t n_doc = 0, cap_doc = 0;
    size_t fi, i;
    sb_init(&lines);
    for (fi = 0; fi < file->n; fi++) {
        BPart *part = &r->parts[file->part_idx[fi]];
        size_t u, v;
        for (u = 0; u < part->n_units; u++) {
            BUnit *unit = part->units[u];
            /* _unit_voices: onset + internal */
            char buf[1024];
            const char *onset = voice_at_start(perf, unit, buf,
                                               sizeof buf);
            char *onset_copy = xstrdup(onset);
            const char *voices_here[2];
            (void)voices_here;
            /* onset */
            {
                int found = 0;
                size_t k;
                for (k = 0; k < n_fu; k++)
                    if (strcmp(first_use[k].id, onset_copy) == 0) {
                        found = 1;
                        if (unit->start < first_use[k].first)
                            first_use[k].first = unit->start;
                    }
                if (!found) {
                    GROW(first_use, n_fu, cap_fu);
                    first_use[n_fu].id = xstrdup(onset_copy);
                    first_use[n_fu].first = unit->start;
                    n_fu++;
                }
                if (!str_in_set(documented, n_doc, onset_copy)) {
                    GROW(documented, n_doc, cap_doc);
                    documented[n_doc++] = xstrdup(onset_copy);
                }
            }
            for (v = 0; v < unit->n_voice; v++) {
                long long at = unit->voice[v].sample;
                const char *id = unit->voice[v].voice_id;
                size_t k;
                int found = 0;
                if (!(unit->start < at && at < unit->end))
                    continue;
                for (k = 0; k < n_fu; k++)
                    if (strcmp(first_use[k].id, id) == 0) {
                        found = 1;
                        if (unit->start < first_use[k].first)
                            first_use[k].first = unit->start;
                    }
                if (!found) {
                    GROW(first_use, n_fu, cap_fu);
                    first_use[n_fu].id = xstrdup(id);
                    first_use[n_fu].first = unit->start;
                    n_fu++;
                }
                if (!str_in_set(documented, n_doc, id)) {
                    GROW(documented, n_doc, cap_doc);
                    documented[n_doc++] = xstrdup(id);
                }
            }
            free(onset_copy);
        }
    }
    /* mapping: file voices sorted by (first_use, identity) */
    {
        char **sorted = xmalloc((file->n_voices ? file->n_voices : 1) *
                                sizeof(char *));
        size_t a, b;
        for (i = 0; i < file->n_voices; i++)
            sorted[i] = file->voices[i];
        for (a = 1; a < file->n_voices; a++) {
            char *tmp = sorted[a];
            long long tf = 0;
            size_t k;
            for (k = 0; k < n_fu; k++)
                if (strcmp(first_use[k].id, tmp) == 0)
                    tf = first_use[k].first;
            b = a;
            while (b > 0) {
                long long bf = 0;
                for (k = 0; k < n_fu; k++)
                    if (strcmp(first_use[k].id, sorted[b - 1]) == 0)
                        bf = first_use[k].first;
                if (bf < tf ||
                    (bf == tf && strcmp(sorted[b - 1], tmp) < 0))
                    break;
                sorted[b] = sorted[b - 1];
                b--;
            }
            sorted[b] = tmp;
        }
        mapping = sorted;
        n_mapping = file->n_voices;
    }
    /* header lines */
    sb_puts(&lines, "; Editable blueprint: dynamics and synthesis "
                    "controls are omitted.\n");
    sb_puts(&lines, "; All source volume commands and instrument "
                    "definitions are removed.\n");
    sb_puts(&lines, "; Audition defaults only: fixed v15, OPLL ROM1, "
                    "SCC square wave; edit freely.\n");
    sb_puts(&lines, "; Target clock approximates short intervals; "
                    "native samples remain in the sidecar.\n");
    sb_puts(&lines, "; Source timbres are documentary only; no source "
                    "instrument selections are restored.\n");
    sb_puts(&lines, "#opll_mode 0\n");
    sb_printf(&lines, "#tempo %ld\n", r->tempo);
    {
        int any_scc = 0;
        for (fi = 0; fi < file->n; fi++)
            if (strcmp(file->keys_chip[fi], "scc") == 0)
                any_scc = 1;
        if (any_scc)
            sb_puts(&lines,
                    "@s0={"
                    "80808080808080808080808080808080"
                    "78787878787878787878787878787878"
                    "}\n");
    }
    sb_printf(&lines, "; Source duration %lld samples; projected "
                      "duration %lld steps.\n",
              perf->end_sample, r->end_step);
    if (r->terminal_tail)
        sb_printf(&lines, "; Terminal rhythm attacks receive %ld "
                          "target-only tail steps; source end is "
                          "unchanged.\n",
                  r->terminal_tail);
    for (i = 0; i < r->excluded_percussion->n; i++) {
        char *json = py_json_sorted_dumps(
            r->excluded_percussion->items[i], 0);
        sb_printf(&lines, "; Unmapped percussion: %s\n", json);
        free(json);
    }
    {
        double max_shift = 0;
        int any = 0;
        char *rounded;
        for (i = 0; i < r->rounding->n; i++) {
            const JVal *shift = jv_obj_get2(r->rounding->items[i],
                                            "shift_samples");
            if (shift) {
                double a = fabs(shift->kind == JV_DOUBLE
                                    ? shift->number
                                    : (double)shift->integer);
                if (!any || a > max_shift)
                    max_shift = a;
                any = 1;
            }
        }
        rounded = any ? round3_str(max_shift) : xstrdup("0");
        sb_printf(&lines, "; Maximum target clock shift %s source "
                          "samples.\n",
                  rounded);
        free(rounded);
    }
    /* documented voice comments, sorted by (mapping number or 99,
     * identity) */
    {
        size_t a, b;
        for (a = 1; a < n_doc; a++) {
            char *tmp = documented[a];
            long tnum = 99, bnum;
            size_t k;
            for (k = 0; k < n_mapping; k++)
                if (strcmp(mapping[k], tmp) == 0)
                    tnum = (long)k;
            b = a;
            while (b > 0) {
                bnum = 99;
                for (k = 0; k < n_mapping; k++)
                    if (strcmp(mapping[k], documented[b - 1]) == 0)
                        bnum = (long)k;
                if (bnum < tnum ||
                    (bnum == tnum &&
                     strcmp(documented[b - 1], tmp) < 0))
                    break;
                documented[b] = documented[b - 1];
                b--;
            }
            documented[b] = tmp;
        }
        for (i = 0; i < n_doc; i++) {
            const char *identity = documented[i];
            long number = -1;
            size_t k;
            const BVoice *voice;
            for (k = 0; k < n_mapping; k++)
                if (strcmp(mapping[k], identity) == 0)
                    number = (long)k;
            if (number >= 0)
                sb_printf(&lines, "; Timbre %ld: source voice %s\n",
                          number + 1, identity);
            else
                sb_printf(&lines, "; internal timbre (removed): "
                                  "source voice %s\n",
                          identity);
            voice = bperf_voice(perf, identity);
            if (voice) {
                char *params = py_json_sorted_dumps(
                    voice->parameters, 1);
                StrBuf desc;
                char **wrapped;
                size_t n_wrapped = 0, w;
                sb_init(&desc);
                sb_printf(&desc, "Voice parameters: %s", params);
                free(params);
                wrapped = textwrap_wrap(desc.buf ? desc.buf : "", 106,
                                        &n_wrapped);
                sb_free(&desc);
                for (w = 0; w < n_wrapped; w++) {
                    sb_printf(&lines, "; %s\n", wrapped[w]);
                    free(wrapped[w]);
                }
                free(wrapped);
            }
        }
    }
    /* parts in sorted (target_chip, target_channel) order */
    {
        size_t *order = xmalloc((file->n ? file->n : 1) * sizeof(size_t));
        size_t a, b;
        for (i = 0; i < file->n; i++)
            order[i] = i;
        for (a = 1; a < file->n; a++) {
            size_t tmp = order[a];
            b = a;
            while (b > 0) {
                size_t prev = order[b - 1];
                int cmp = strcmp(file->keys_chip[prev],
                                 file->keys_chip[tmp]);
                if (cmp == 0)
                    cmp = file->keys_ch[prev] < file->keys_ch[tmp]
                              ? -1
                              : file->keys_ch[prev] > file->keys_ch[tmp]
                                    ? 1
                                    : 0;
                if (cmp <= 0)
                    break;
                order[b] = order[b - 1];
                b--;
            }
            order[b] = tmp;
        }
        for (fi = 0; fi < file->n; fi++) {
            size_t slot = order[fi];
            const char *target_chip = file->keys_chip[slot];
            long target_ch = file->keys_ch[slot];
            BPart *part = &r->parts[file->part_idx[slot]];
            const BDevice *device = &perf->devices[part->device];
            long track_count = 0;
            const char *track_chars = tracks_for(target_chip,
                                                 &track_count);
            char track = track_chars[target_ch];
            char **commands = NULL;
            size_t n_commands = 0, cap_commands = 0;
            long long cursor = 0;
            size_t u;
            for (u = 0; u < part->n_units; u++) {
                BUnit *unit = part->units[u];
                long long start = render_step(r, unit->start,
                                              unit->device);
                long long stop = render_step(r, unit->end,
                                             unit->device);
                PitchPoint *points;
                size_t n_points;
                if (r->score_clock_set[unit->device]) {
                    score_timing_span(&r->score_clocks[unit->device],
                                      unit->start, unit->end, &start,
                                      &stop);
                    if (stop <= start) {
                        JVal *row = jv_object();
                        jv_set(row, "unit_id",
                               jv_string(unit->unit_id));
                        jv_set(row, "source_start",
                               jv_int(unit->start));
                        jv_set(row, "source_end", jv_int(unit->end));
                        jv_set(row, "reason",
                               jv_string("score_duration_below_1_64"));
                        jv_push(collapsed, row);
                        continue;
                    }
                }
                if (start < cursor) {
                    JVal *detail = jv_object();
                    jv_set(detail, "unit_id",
                           jv_string(unit->unit_id));
                    bp_fail(r->err,
                            "MML clock rounding overlaps source "
                            "sounding units",
                            detail, 1);
                    goto fail;
                }
                if (start > cursor) {
                    JVal *ctx = ctx_pairs();
                    char *rest;
                    ctx_add_part(ctx, device->device_id, part->section,
                                 part->channel);
                    ctx_add(ctx, "step_start", jv_int(cursor));
                    ctx_add(ctx, "step_end", jv_int(start));
                    rest = bp_duration("r", (long)(start - cursor), 0,
                                       r->minimum, r->tempo, r->err,
                                       ctx);
                    if (!rest)
                        goto fail;
                    GROW(commands, n_commands, cap_commands);
                    commands[n_commands++] = rest;
                }
                points = pitch_points_of(unit, &n_points);
                /* initial midi from the pitch curve at start */
                {
                    int has_midi = 0;
                    long midi = 0;
                    size_t k;
                    for (k = 0; k < unit->n_pitch; k++)
                        if (unit->pitch[k].sample <= unit->start)
                            has_midi = midi_pitch_of(
                                unit->pitch[k].has, unit->pitch[k].v,
                                &midi);
                    {
                        char vbuf[1024];
                        const char *voice0 = voice_at_start(
                            perf, unit, vbuf, sizeof vbuf);
                        /* changes map */
                        typedef struct {
                            long long step;
                            int has_midi;
                            int midi_has;
                            long midi;
                            int has_voice;
                            char *voice;
                        } Change;
                        Change *changes = NULL;
                        size_t n_changes = 0, cap_changes = 0;
                        Change *entry;
                        size_t ci;
                        GROW(changes, n_changes, cap_changes);
                        entry = &changes[n_changes++];
                        memset(entry, 0, sizeof *entry);
                        entry->step = start;
                        entry->has_midi = 1;
                        entry->midi_has = has_midi;
                        entry->midi = midi;
                        entry->has_voice = 1;
                        entry->voice = xstrdup(voice0);
                        for (k = 1; k < n_points; k++) {
                            long long change_step = render_step(
                                r, points[k].sample, unit->device);
                            if (change_step < stop) {
                                long long at_step =
                                    change_step > start ? change_step
                                                        : start;
                                Change *e = NULL;
                                for (ci = 0; ci < n_changes; ci++)
                                    if (changes[ci].step == at_step)
                                        e = &changes[ci];
                                if (!e) {
                                    GROW(changes, n_changes,
                                         cap_changes);
                                    e = &changes[n_changes++];
                                    memset(e, 0, sizeof *e);
                                    e->step = at_step;
                                }
                                e->has_midi = 1;
                                e->midi_has = points[k].has;
                                e->midi = points[k].midi;
                            }
                        }
                        /* removed internal timbres */
                        for (k = 0; k < unit->n_voice; k++) {
                            long long at = unit->voice[k].sample;
                            if (unit->start < at && at < unit->end) {
                                JVal *row = jv_object();
                                jv_set(row, "unit_id",
                                       jv_string(unit->unit_id));
                                jv_set(row, "sample", jv_int(at));
                                jv_set(row, "voice_id",
                                       jv_string(unit->voice[k]
                                                     .voice_id));
                                jv_push(removed, row);
                            }
                        }
                        /* sort changes by step */
                        {
                            size_t a2, b2;
                            for (a2 = 1; a2 < n_changes; a2++) {
                                Change tmp = changes[a2];
                                b2 = a2;
                                while (b2 > 0 &&
                                       changes[b2 - 1].step > tmp.step) {
                                    changes[b2] = changes[b2 - 1];
                                    b2--;
                                }
                                changes[b2] = tmp;
                            }
                        }
                        /* spans */
                        typedef struct {
                            long long at, end;
                            int midi_has;
                            long midi;
                            char *voice;
                        } Span2;
                        Span2 *spans = NULL;
                        size_t n_spans = 0, cap_spans = 0;
                        {
                            int cur_has = has_midi;
                            long cur_midi = midi;
                            const char *cur_voice = voice0;
                            long long previous_at = start;
                            for (ci = 0; ci < n_changes; ci++) {
                                Change *e = &changes[ci];
                                int new_has = cur_has;
                                long new_midi = cur_midi;
                                const char *new_voice = cur_voice;
                                if (e->has_midi) {
                                    new_has = e->midi_has;
                                    new_midi = e->midi;
                                }
                                if (e->has_voice)
                                    new_voice = e->voice;
                                if (new_has == cur_has &&
                                    new_midi == cur_midi &&
                                    strcmp(new_voice, cur_voice) ==
                                        0)
                                    continue;
                                if (e->step > previous_at) {
                                    GROW(spans, n_spans, cap_spans);
                                    spans[n_spans].at = previous_at;
                                    spans[n_spans].end = e->step;
                                    spans[n_spans].midi_has = cur_has;
                                    spans[n_spans].midi = cur_midi;
                                    spans[n_spans].voice =
                                        xstrdup(cur_voice);
                                    n_spans++;
                                }
                                previous_at = e->step;
                                cur_has = new_has;
                                cur_midi = new_midi;
                                cur_voice = new_voice;
                            }
                            if (stop > previous_at) {
                                GROW(spans, n_spans, cap_spans);
                                spans[n_spans].at = previous_at;
                                spans[n_spans].end = stop;
                                spans[n_spans].midi_has = cur_has;
                                spans[n_spans].midi = cur_midi;
                                spans[n_spans].voice =
                                    xstrdup(cur_voice);
                                n_spans++;
                            }
                        }
                        /* body */
                        {
                            StrBuf mml_text;
                            long atom_start = (long)n_commands;
                            size_t si;
                            sb_init(&mml_text);
                            for (si = 0; si < n_spans; si++) {
                                Span2 *span = &spans[si];
                                long note_midi;
                                long octave;
                                char *dur;
                                StrBuf token;
                                if (span->midi_has) {
                                    note_midi = span->midi;
                                } else {
                                    JVal *row = jv_object();
                                    note_midi = 60;
                                    jv_set(row, "unit_id",
                                           jv_string(unit->unit_id));
                                    jv_set(row, "step",
                                           jv_int(span->at));
                                    jv_set(row, "reason",
                                           jv_string("pitch_unknown"));
                                    jv_set(row, "placeholder_midi",
                                           jv_int(60));
                                    jv_push(unknown, row);
                                }
                                octave = note_midi / 12 -
                                         (strcmp(target_chip,
                                                 "opll") != 0);
                                if (octave < 1 || octave > 8) {
                                    long original = note_midi;
                                    long low = strcmp(target_chip,
                                                      "opll") == 0
                                                   ? 12
                                                   : 24;
                                    long high = strcmp(target_chip,
                                                       "opll") == 0
                                                    ? 107
                                                    : 119;
                                    JVal *row = jv_object();
                                    while (note_midi < low)
                                        note_midi += 12;
                                    while (note_midi > high)
                                        note_midi -= 12;
                                    jv_set(row, "unit_id",
                                           jv_string(unit->unit_id));
                                    jv_set(row, "step",
                                           jv_int(span->at));
                                    jv_set(row, "reason",
                                           jv_string("octave_fold"));
                                    jv_set(row, "source_midi",
                                           jv_int(original));
                                    jv_set(row, "projected_midi",
                                           jv_int(note_midi));
                                    jv_push(unknown, row);
                                    octave = note_midi / 12 -
                                             (strcmp(target_chip,
                                                     "opll") != 0);
                                }
                                {
                                    JVal *ctx = ctx_pairs();
                                    static const char *const NOTE_NAMES[12] = {
                                        "c", "c+", "d", "d+", "e",
                                        "f", "f+", "g", "g+", "a",
                                        "a+", "b"};
                                    ctx_add(ctx, "unit_id",
                                            jv_string(unit->unit_id));
                                    ctx_add(ctx, "sample_start",
                                            jv_int(unit->start));
                                    ctx_add(ctx, "sample_end",
                                            jv_int(unit->end));
                                    ctx_add(ctx, "step_start",
                                            jv_int(span->at));
                                    ctx_add(ctx, "step_end",
                                            jv_int(span->end));
                                    dur = bp_duration(
                                        NOTE_NAMES[note_midi % 12],
                                        (long)(span->end - span->at),
                                        si > 0, r->minimum, r->tempo,
                                        r->err, ctx);
                                }
                                if (!dur) {
                                    for (ci = 0; ci < n_changes; ci++)
                                        free(changes[ci].voice);
                                    free(changes);
                                    for (ci = 0; ci < n_spans; ci++)
                                        free(spans[ci].voice);
                                    free(spans);
                                    free(points);
                                    goto fail;
                                }
                                sb_init(&token);
                                sb_printf(&token, "o%ld %s", octave,
                                          dur);
                                free(dur);
                                if (si)
                                    sb_putc(&mml_text, ' ');
                                sb_puts(&mml_text,
                                        token.buf ? token.buf : "");
                                GROW(commands, n_commands,
                                     cap_commands);
                                commands[n_commands++] =
                                    token.buf ? token.buf
                                              : xstrdup("");
                                {
                                    JVal *note = jv_object();
                                    jv_set(note, "unit_id",
                                           jv_string(unit->unit_id));
                                    jv_set(note, "source_device",
                                           jv_string(device->device_id));
                                    jv_set(note, "source_chip",
                                           jv_string(device->chip));
                                    jv_set(note, "source_instance",
                                           jv_int(device->instance));
                                    jv_set(note, "source_section",
                                           jv_string(part->section));
                                    jv_set(note, "source_channel",
                                           jv_int(part->channel));
                                    {
                                        char tbuf[2] = {track, 0};
                                        jv_set(note, "track",
                                               jv_string(tbuf));
                                    }
                                    jv_set(note, "step_start",
                                           jv_int(span->at));
                                    jv_set(note, "step_end",
                                           jv_int(span->end));
                                    jv_set(note, "midi_note",
                                           jv_int(note_midi));
                                    jv_set(note, "attack",
                                           jv_bool(si == 0));
                                    jv_set(note, "percussion",
                                           jv_bool(0));
                                    jv_push(score_notes, note);
                                }
                            }
                            {
                                JVal *alloc = jv_object();
                                char **unit_voices = NULL;
                                size_t n_uv = 0, cap_uv = 0;
                                /* _unit_voices(unit) sorted */
                                {
                                    char buf2[1024];
                                    const char *onset2 =
                                        voice_at_start(perf, unit,
                                                       buf2,
                                                       sizeof buf2);
                                    size_t vv;
                                    if (!str_in_set(unit_voices, n_uv,
                                                    onset2)) {
                                        GROW(unit_voices, n_uv,
                                             cap_uv);
                                        unit_voices[n_uv++] =
                                            xstrdup(onset2);
                                    }
                                    for (vv = 0; vv < unit->n_voice;
                                         vv++) {
                                        long long at =
                                            unit->voice[vv].sample;
                                        if (unit->start < at &&
                                            at < unit->end &&
                                            !str_in_set(
                                                unit_voices, n_uv,
                                                unit->voice[vv]
                                                    .voice_id)) {
                                            GROW(unit_voices, n_uv,
                                                 cap_uv);
                                            unit_voices[n_uv++] =
                                                xstrdup(unit->voice[vv]
                                                            .voice_id);
                                        }
                                    }
                                    /* sort strings */
                                    {
                                        size_t a2, b2;
                                        for (a2 = 1; a2 < n_uv; a2++) {
                                            char *tmp =
                                                unit_voices[a2];
                                            b2 = a2;
                                            while (b2 > 0 &&
                                                   strcmp(unit_voices
                                                              [b2 - 1],
                                                          tmp) > 0) {
                                                unit_voices[b2] =
                                                    unit_voices[b2 - 1];
                                                b2--;
                                            }
                                            unit_voices[b2] = tmp;
                                        }
                                    }
                                }
                                jv_set(alloc, "unit_id",
                                       jv_string(unit->unit_id));
                                jv_set(alloc, "source_chip",
                                       jv_string(device->chip));
                                jv_set(alloc, "source_instance",
                                       jv_int(device->instance));
                                jv_set(alloc, "source_section",
                                       jv_string(part->section));
                                jv_set(alloc, "source_channel",
                                       jv_int(part->channel));
                                jv_set(alloc, "target_chip",
                                       jv_string(target_chip));
                                jv_set(alloc, "target_channel",
                                       jv_int(target_ch));
                                {
                                    char tbuf[2] = {track, 0};
                                    jv_set(alloc, "track",
                                           jv_string(tbuf));
                                }
                                jv_set(alloc, "sample_start",
                                       jv_int(unit->start));
                                jv_set(alloc, "sample_end",
                                       jv_int(unit->end));
                                jv_set(alloc, "step_start",
                                       jv_int(start));
                                jv_set(alloc, "step_end",
                                       jv_int(stop));
                                {
                                    JVal *ids = jv_array();
                                    size_t vv;
                                    for (vv = 0; vv < n_uv; vv++)
                                        jv_push(ids, jv_string(
                                                         unit_voices[vv]));
                                    jv_set(alloc, "voice_ids", ids);
                                    for (vv = 0; vv < n_uv; vv++)
                                        free(unit_voices[vv]);
                                    free(unit_voices);
                                }
                                jv_set(alloc, "mml",
                                       jv_string(mml_text.buf
                                                     ? mml_text.buf
                                                     : ""));
                                jv_set(alloc, "score_atom_start",
                                       jv_int(atom_start));
                                jv_set(alloc, "score_atom_end",
                                       jv_int((long)n_commands));
                                jv_push(allocations, alloc);
                                sb_free(&mml_text);
                            }
                            cursor = stop;
                        }
                        for (ci = 0; ci < n_changes; ci++)
                            free(changes[ci].voice);
                        free(changes);
                        for (ci = 0; ci < n_spans; ci++)
                            free(spans[ci].voice);
                        free(spans);
                    }
                }
                free(points);
            }
            if (cursor < r->end_step) {
                JVal *ctx = ctx_pairs();
                char *rest;
                ctx_add_part(ctx, device->device_id, part->section,
                             part->channel);
                ctx_add(ctx, "step_start", jv_int(cursor));
                ctx_add(ctx, "step_end", jv_int(r->end_step));
                rest = bp_duration("r", (long)(r->end_step - cursor),
                                   0, r->minimum, r->tempo, r->err,
                                   ctx);
                if (!rest)
                    goto fail;
                GROW(commands, n_commands, cap_commands);
                commands[n_commands++] = rest;
            }
            {
                JVal *rows = NULL;
                char *body = source_loop_render(commands, n_commands,
                                                &rows, r->err);
                size_t ri;
                if (!body)
                    goto fail;
                for (ri = 0; ri < rows->n; ri++) {
                    JVal *row = rows->items[ri];
                    JVal *tuple = jv_array();
                    jv_push(tuple, jv_string(device->device_id));
                    jv_push(tuple, jv_string(part->section));
                    jv_push(tuple, jv_int(part->channel));
                    jv_set(row, "source_part", tuple);
                    jv_push(loop_rows, jv_clone(row));
                }
                jv_free(rows);
                {
                    char *chip_up = upper_dup(device->chip);
                    char *target_up = upper_dup(target_chip);
                    sb_printf(&lines,
                              "; Source: %s #%ld / %s ch %ld -> %s "
                              "ch %ld (track %c)\n",
                              chip_up, device->instance + 1,
                              part->section, part->channel + 1,
                              target_up, target_ch + 1, track);
                    free(chip_up);
                    free(target_up);
                }
                sb_printf(&lines,
                          "; Device %s, clock %lld Hz, native "
                          "channel index %ld.\n",
                          device->device_id, device->clock_hz,
                          part->channel);
                if (part->chunk)
                    sb_printf(&lines,
                              "; Additional overlapping source part "
                              "lane %ld; timeline starts at zero.\n",
                              part->chunk + 1);
                sb_printf(&lines,
                          "; Units %zu, source samples %lld..%lld, "
                          "timbres %zu\n",
                          part->n_units,
                          part->n_units ? part->units[0]->start : 0,
                          part->n_units
                              ? part->units[part->n_units - 1]->end
                              : 0,
                          part->n_voices);
                {
                    int any_pitch = 0;
                    long pmin = 0, pmax = 0;
                    char **roles = NULL;
                    size_t n_roles = 0, cap_roles = 0, u2;
                    for (u2 = 0; u2 < part->n_units; u2++) {
                        PitchPoint *pts;
                        size_t n_pts, k;
                        pts = pitch_points_of(part->units[u2],
                                              &n_pts);
                        for (k = 0; k < n_pts; k++)
                            if (pts[k].has) {
                                if (!any_pitch ||
                                    pts[k].midi < pmin)
                                    pmin = pts[k].midi;
                                if (!any_pitch ||
                                    pts[k].midi > pmax)
                                    pmax = pts[k].midi;
                                any_pitch = 1;
                            }
                        free(pts);
                        if (!str_in_set(roles, n_roles,
                                        part->units[u2]->role)) {
                            GROW(roles, n_roles, cap_roles);
                            roles[n_roles++] =
                                xstrdup(part->units[u2]->role);
                        }
                    }
                    if (any_pitch) {
                        size_t a2, b2;
                        for (a2 = 1; a2 < n_roles; a2++) {
                            char *tmp = roles[a2];
                            b2 = a2;
                            while (b2 > 0 &&
                                   strcmp(roles[b2 - 1], tmp) > 0) {
                                roles[b2] = roles[b2 - 1];
                                b2--;
                            }
                            roles[b2] = tmp;
                        }
                        sb_printf(&lines,
                                  "; Source MIDI range %ld..%ld; "
                                  "roles ",
                                  pmin, pmax);
                        for (u2 = 0; u2 < n_roles; u2++) {
                            if (u2)
                                sb_puts(&lines, ", ");
                            sb_puts(&lines, roles[u2]);
                        }
                        sb_puts(&lines, ".\n");
                    }
                    for (u2 = 0; u2 < n_roles; u2++)
                        free(roles[u2]);
                    free(roles);
                }
                {
                    const char *setup =
                        strcmp(target_chip, "psg") == 0 ? "/1 v15"
                        : strcmp(target_chip, "scc") == 0
                            ? "@0 v15"
                            : "@1 v15";
                    sb_printf(&lines, "%c q8 %s %s\n", track, setup,
                              body);
                }
                free(body);
            }
            {
                size_t ci;
                for (ci = 0; ci < n_commands; ci++)
                    free(commands[ci]);
                free(commands);
            }
        }
        free(order);
    }
    {
        char *finished = finish_text(lines.buf ? lines.buf : "",
                                     r->note_values, r->sync_report,
                                     r->err);
        sb_free(&lines);
        if (!finished)
            goto fail2;
        page->text = finished;
    }
    /* report */
    {
        JVal *report = jv_object();
        double max_shift = 0;
        int any_shift = 0;
        size_t i2;
        jv_set(report, "status", jv_string("success"));
        jv_set(report, "tempo", jv_int(r->tempo));
        jv_set(report, "file_index", jv_int(file_index));
        jv_set(report, "file_count", jv_int(0)); /* fixed by caller */
        jv_set(report, "end_step", jv_int(r->end_step));
        jv_set(report, "score_notes", score_notes);
        jv_set(report, "sounding_units",
               jv_int((long long)allocations->n));
        jv_set(report, "omitted_units",
               jv_int((long long)collapsed->n));
        jv_set(report, "allocations", allocations);
        jv_set(report, "loops", loop_rows);
        jv_set(report, "score_collapsed_units", collapsed);
        jv_set(report, "structure_basis",
               jv_string("score pitch/duration/rest/attack-or-hold "
                         "events; timbre and volume excluded"));
        {
            JVal *vm = jv_array();
            size_t k;
            for (k = 0; k < n_mapping; k++) {
                JVal *row = jv_object();
                const BVoice *voice = bperf_voice(perf, mapping[k]);
                jv_set(row, "voice_id", jv_string(mapping[k]));
                jv_set(row, "comment_number", jv_int((long long)k + 1));
                jv_set(row, "source_device",
                       voice ? jv_string(perf->devices[voice->device]
                                             .device_id)
                             : jv_null());
                jv_push(vm, row);
            }
            jv_set(report, "voice_mapping", vm);
        }
        {
            JVal *dv = jv_array();
            size_t a, b, k;
            /* sorted(documented) plain string sort */
            for (a = 1; a < n_doc; a++) {
                char *tmp = documented[a];
                b = a;
                while (b > 0 && strcmp(documented[b - 1], tmp) > 0) {
                    documented[b] = documented[b - 1];
                    b--;
                }
                documented[b] = tmp;
            }
            for (k = 0; k < n_doc; k++) {
                JVal *row = jv_object();
                const BVoice *voice = bperf_voice(perf, documented[k]);
                jv_set(row, "voice_id", jv_string(documented[k]));
                jv_set(row, "source_device",
                       voice ? jv_string(perf->devices[voice->device]
                                             .device_id)
                             : jv_null());
                jv_set(row, "parameters",
                       voice ? pairs_object(voice->parameters)
                             : jv_object());
                jv_push(dv, row);
            }
            jv_set(report, "documented_voices", dv);
        }
        jv_set(report, "excluded_units",
               jv_clone(r->excluded_units));
        jv_set(report, "percussion_events",
               jv_int((long long)perf->n_percs));
        jv_set(report, "excluded_percussion",
               jv_clone(r->excluded_percussion));
        {
            JVal *attacks = jv_array();
            size_t k;
            for (k = 0; k < r->n_terminal; k++)
                jv_push(attacks, jv_string(r->terminal_attacks[k]));
            jv_set(report, "terminal_rhythm_attacks", attacks);
        }
        jv_set(report, "timing_terminal_tail_steps",
               jv_int(r->terminal_tail));
        jv_set(report, "pitch_placeholders", unknown);
        jv_set(report, "timing_rounding", jv_clone(r->rounding));
        jv_set(report, "note_value_grid_steps",
               r->note_values ? jv_int(3) : jv_null());
        jv_set(report, "timing_policy",
               jv_string(r->note_values
                             ? "per_device_note_value_grid; "
                               "protected_devices_use_constrained_"
                               "clock_then_truncate_residue"
                             : "per_device_monotone_interval_"
                               "constraints; target_only"));
        for (i2 = 0; i2 < r->rounding->n; i2++) {
            const JVal *shift = jv_obj_get2(r->rounding->items[i2],
                                            "shift_samples");
            if (shift) {
                double a = fabs(shift->kind == JV_DOUBLE
                                    ? shift->number
                                    : (double)shift->integer);
                if (!any_shift || a > max_shift)
                    max_shift = a;
                any_shift = 1;
            }
        }
        if (any_shift)
            jv_set(report, "timing_max_shift_samples",
                   jv_double(max_shift));
        else
            jv_set(report, "timing_max_shift_samples", jv_int(0));
        jv_set(report, "timing_duration_expansion_steps",
               jv_int(r->end_step -
                      frac_round(frac_norm(
                          (__int128)perf->end_sample * r->ratio.num,
                          r->ratio.den))));
        jv_set(report, "removed_internal_timbres", removed);
        jv_set(report, "volume_policy",
               jv_string("source_volume_commands_removed; fixed "
                         "audition volume only; native curves "
                         "retained"));
        jv_set(report, "timbre_policy",
               jv_string("all source timbres documentary only; fixed "
                         "audition defaults are target-only"));
        {
            JVal *defaults = jv_object();
            jv_set(defaults, "volume", jv_int(15));
            jv_set(defaults, "opll_rom", jv_int(1));
            jv_set(defaults, "scc_wave", jv_string("square32"));
            jv_set(report, "audition_defaults", defaults);
        }
        jv_set(report, "source_sha256",
               jv_string(perf->source_sha256));
        page->report = report;
    }
    {
        size_t k;
        for (k = 0; k < n_fu; k++)
            free(first_use[k].id);
        free(first_use);
        free(mapping);
        for (k = 0; k < n_doc; k++)
            free(documented[k]);
        free(documented);
    }
    return 0;
fail:
    jv_free(allocations);
    jv_free(loop_rows);
    jv_free(unknown);
    jv_free(removed);
    jv_free(collapsed);
    jv_free(score_notes);
fail2:
    {
        size_t k;
        for (k = 0; k < n_fu; k++)
            free(first_use[k].id);
        free(first_use);
        free(mapping);
        for (k = 0; k < n_doc; k++)
            free(documented[k]);
        free(documented);
    }
    return -1;
}

/* ---------------------------------------------------------------- */
/* Rhythm pages and the render driver.                              */
/* ---------------------------------------------------------------- */

typedef struct {
    const BPerc *event;
    long long step;
    char family[8];         /* uppercased */
} RhythmHit;

typedef struct {
    int device;
    long layer;
    RhythmHit *hits;
    size_t n_hits, cap_hits;
    /* occupancy keys are (step, family) pairs in hits */
} RhythmLayer;

static void family_upper(char *out, size_t size, const char *family)
{
    size_t i;
    snprintf(out, size, "%s", family);
    for (i = 0; out[i]; i++)
        out[i] = (char)toupper((unsigned char)out[i]);
}

static int rhythm_letter(const char *family, char *letter, long *channel)
{
    if (strcmp(family, "BD") == 0) { *letter = 'b'; *channel = 6; return 1; }
    if (strcmp(family, "SD") == 0) { *letter = 's'; *channel = 7; return 1; }
    if (strcmp(family, "TOM") == 0) { *letter = 'm'; *channel = 8; return 1; }
    if (strcmp(family, "CYM") == 0) { *letter = 'c'; *channel = 8; return 1; }
    if (strcmp(family, "HH") == 0) { *letter = 'h'; *channel = 7; return 1; }
    return 0;
}

static long rhythm_midi(const char *family)
{
    if (strcmp(family, "BD") == 0) return 35;
    if (strcmp(family, "SD") == 0) return 38;
    if (strcmp(family, "TOM") == 0) return 41;
    if (strcmp(family, "CYM") == 0) return 49;
    return 42;
}

static int render_rhythm_page(Render *r, RhythmLayer *layer,
                              long file_index, BPage *page)
{
    const BPerf *perf = r->perf;
    const BDevice *device = &perf->devices[layer->device];
    /* groups by step, in hit order; times sorted */
    long long *times = NULL;
    size_t n_times = 0, cap_times = 0, i, j;
    char **commands = NULL;
    size_t n_commands = 0, cap_commands = 0;
    JVal *allocations = jv_array();
    JVal *score_notes = jv_array();
    JVal *loop_rows = jv_array();
    StrBuf lines;
    for (i = 0; i < layer->n_hits; i++) {
        int found = 0;
        for (j = 0; j < n_times; j++)
            if (times[j] == layer->hits[i].step)
                found = 1;
        if (!found) {
            GROW(times, n_times, cap_times);
            times[n_times++] = layer->hits[i].step;
        }
    }
    for (i = 1; i < n_times; i++) {
        long long t = times[i];
        size_t b = i;
        while (b > 0 && times[b - 1] > t) {
            times[b] = times[b - 1];
            b--;
        }
        times[b] = t;
    }
    if (n_times && times[0]) {
        JVal *ctx = ctx_pairs();
        char *rest;
        ctx_add(ctx, "device_id", jv_string(device->device_id));
        rest = bp_duration("r", (long)times[0], 0, r->minimum,
                           r->tempo, r->err, ctx);
        if (!rest)
            goto fail;
        GROW(commands, n_commands, cap_commands);
        commands[n_commands++] = rest;
    }
    for (i = 0; i < n_times; i++) {
        long long at = times[i];
        long long following = i + 1 < n_times ? times[i + 1]
                                              : r->end_step;
        long long count = following - at;
        char seen[6][8];
        size_t n_seen = 0;
        long long held;
        StrBuf token;
        if (count < r->minimum) {
            JVal *detail = jv_object();
            jv_set(detail, "step_start", jv_int(at));
            jv_set(detail, "step_end", jv_int(following));
            jv_set(detail, "minimum_steps", jv_int(r->minimum));
            bp_fail(r->err,
                    "Rhythm interval is below the MGSC minimum "
                    "duration",
                    detail, 1);
            goto fail;
        }
        sb_init(&token);
        for (j = 0; j < layer->n_hits; j++) {
            RhythmHit *hit = &layer->hits[j];
            char letter;
            long channel;
            size_t s;
            int dup = 0;
            if (hit->step != at)
                continue;
            for (s = 0; s < n_seen; s++)
                if (strcmp(seen[s], hit->family) == 0)
                    dup = 1;
            if (!rhythm_letter(hit->family, &letter, &channel) ||
                dup) {
                JVal *detail = jv_object();
                jv_set(detail, "event_id",
                       jv_string(hit->event->event_id));
                jv_set(detail, "step", jv_int(at));
                jv_set(detail, "instrument",
                       jv_string(hit->family));
                bp_fail(r->err,
                        "Rhythm attacks cannot share one blueprint "
                        "step",
                        detail, 1);
                sb_free(&token);
                goto fail;
            }
            snprintf(seen[n_seen++], 8, "%s", hit->family);
            {
                JVal *alloc = jv_object();
                jv_set(alloc, "unit_id",
                       jv_string(hit->event->event_id));
                jv_set(alloc, "source_chip", jv_string(device->chip));
                jv_set(alloc, "source_instance",
                       jv_int(device->instance));
                jv_set(alloc, "source_section",
                       jv_string("rhythm"));
                jv_set(alloc, "source_channel", jv_int(channel));
                jv_set(alloc, "target_chip", jv_string("opll"));
                jv_set(alloc, "target_channel", jv_int(6));
                jv_set(alloc, "track", jv_string("f"));
                jv_set(alloc, "sample_start",
                       jv_int(hit->event->start));
                if (hit->event->has_stop)
                    jv_set(alloc, "sample_end",
                           jv_int(hit->event->stop));
                else
                    jv_set(alloc, "sample_end", jv_null());
                jv_set(alloc, "step_start", jv_int(at));
                if (hit->event->has_stop)
                    jv_set(alloc, "step_end",
                           jv_int(render_step(r, hit->event->stop,
                                              layer->device)));
                else
                    jv_set(alloc, "step_end", jv_null());
                {
                    JVal *ids = jv_array();
                    jv_push(ids,
                            jv_string(hit->event->instrument_id));
                    jv_set(alloc, "voice_ids", ids);
                }
                {
                    char lbuf[2] = {letter, 0};
                    jv_set(alloc, "mml", jv_string(lbuf));
                }
                jv_push(allocations, alloc);
            }
            {
                JVal *note = jv_object();
                long long note_end = following < at + r->minimum
                                         ? following
                                         : at + r->minimum;
                jv_set(note, "unit_id",
                       jv_string(hit->event->event_id));
                jv_set(note, "source_device",
                       jv_string(device->device_id));
                jv_set(note, "source_chip", jv_string(device->chip));
                jv_set(note, "source_instance",
                       jv_int(device->instance));
                jv_set(note, "source_section", jv_string("rhythm"));
                jv_set(note, "source_channel", jv_int(channel));
                jv_set(note, "track", jv_string("f"));
                jv_set(note, "step_start", jv_int(at));
                jv_set(note, "step_end", jv_int(note_end));
                jv_set(note, "midi_note",
                       jv_int(rhythm_midi(hit->family)));
                jv_set(note, "attack", jv_bool(1));
                jv_set(note, "percussion", jv_bool(1));
                jv_push(score_notes, note);
            }
        }
        held = count < 255 ? count : 255;
        if (count - held > 0 && count - held < r->minimum)
            held -= r->minimum - (count - held);
        /* letters sorted by family name (sorted(seen)) */
        {
            size_t a, b;
            for (a = 1; a < n_seen; a++) {
                char tmp[8];
                snprintf(tmp, sizeof tmp, "%s", seen[a]);
                b = a;
                while (b > 0 && strcmp(seen[b - 1], tmp) > 0) {
                    snprintf(seen[b], 8, "%s", seen[b - 1]);
                    b--;
                }
                snprintf(seen[b], 8, "%s", tmp);
            }
            for (j = 0; j < n_seen; j++) {
                char letter;
                long channel;
                if (rhythm_letter(seen[j], &letter, &channel))
                    sb_putc(&token, letter);
            }
        }
        sb_printf(&token, "%%%lld", held);
        GROW(commands, n_commands, cap_commands);
        commands[n_commands++] = token.buf ? token.buf : xstrdup("");
        if (count > held) {
            JVal *ctx = ctx_pairs();
            char *rest;
            ctx_add(ctx, "device_id", jv_string(device->device_id));
            rest = bp_duration("r", (long)(count - held), 0,
                               r->minimum, r->tempo, r->err, ctx);
            if (!rest)
                goto fail;
            GROW(commands, n_commands, cap_commands);
            commands[n_commands++] = rest;
        }
    }
    {
        JVal *rows = NULL;
        char *body = source_loop_render(commands, n_commands, &rows,
                                        r->err);
        if (!body)
            goto fail;
        for (i = 0; i < rows->n; i++) {
            /* The rhythm render keeps the plan's loop rows as
             * they are; only the melodic render annotates them
             * with source_part (native_blueprint.py). */
            jv_push(loop_rows, jv_clone(rows->items[i]));
        }
        jv_free(rows);
        sb_init(&lines);
        sb_puts(&lines, "; Editable rhythm blueprint: source dynamics "
                        "are omitted.\n");
        sb_puts(&lines, "#opll_mode 1\n");
        sb_printf(&lines, "#tempo %ld\n", r->tempo);
        sb_printf(&lines,
                  "; Source: OPLL #%ld / rhythm instruments -> rhythm "
                  "track f, layer %lld\n",
                  device->instance + 1, layer->layer + 1);
        sb_printf(&lines,
                  "; Terminal target-only tail steps: %lld; source "
                  "end is unchanged.\n",
                  r->terminal_tail);
        sb_printf(&lines, "f %s\n", body);
        free(body);
    }
    {
        char *finished = finish_text(lines.buf ? lines.buf : "",
                                     r->note_values, r->sync_report,
                                     r->err);
        sb_free(&lines);
        if (!finished)
            goto fail;
        page->text = finished;
    }
    {
        JVal *report = jv_object();
        double max_shift = 0;
        int any_shift = 0;
        jv_set(report, "status", jv_string("success"));
        jv_set(report, "tempo", jv_int(r->tempo));
        jv_set(report, "file_index", jv_int(file_index));
        jv_set(report, "end_step", jv_int(r->end_step));
        jv_set(report, "score_notes", score_notes);
        jv_set(report, "sounding_units",
               jv_int((long long)layer->n_hits));
        jv_set(report, "omitted_units", jv_int(0));
        jv_set(report, "allocations", allocations);
        jv_set(report, "loops", loop_rows);
        jv_set(report, "voice_mapping", jv_array());
        jv_set(report, "excluded_units",
               jv_clone(r->excluded_units));
        jv_set(report, "percussion_events",
               jv_int((long long)layer->n_hits));
        jv_set(report, "excluded_percussion",
               jv_clone(r->excluded_percussion));
        {
            JVal *attacks = jv_array();
            size_t k;
            for (k = 0; k < r->n_terminal; k++)
                jv_push(attacks, jv_string(r->terminal_attacks[k]));
            jv_set(report, "terminal_rhythm_attacks", attacks);
        }
        jv_set(report, "timing_terminal_tail_steps",
               jv_int(r->terminal_tail));
        jv_set(report, "pitch_placeholders", jv_array());
        jv_set(report, "timing_rounding", jv_clone(r->rounding));
        jv_set(report, "note_value_grid_steps",
               r->note_values ? jv_int(3) : jv_null());
        jv_set(report, "timing_policy",
               jv_string(r->note_values
                             ? "per_device_note_value_grid; "
                               "protected_devices_use_constrained_"
                               "clock_then_truncate_residue"
                             : "per_device_monotone_interval_"
                               "constraints; target_only"));
        for (i = 0; i < r->rounding->n; i++) {
            const JVal *shift = jv_obj_get2(r->rounding->items[i],
                                            "shift_samples");
            if (shift) {
                double a = fabs(shift->kind == JV_DOUBLE
                                    ? shift->number
                                    : (double)shift->integer);
                if (!any_shift || a > max_shift)
                    max_shift = a;
                any_shift = 1;
            }
        }
        if (any_shift)
            jv_set(report, "timing_max_shift_samples",
                   jv_double(max_shift));
        else
            jv_set(report, "timing_max_shift_samples", jv_int(0));
        jv_set(report, "timing_duration_expansion_steps",
               jv_int(r->end_step -
                      frac_round(frac_norm(
                          (__int128)perf->end_sample * r->ratio.num,
                          r->ratio.den))));
        jv_set(report, "volume_policy",
               jv_string("all_volume_commands_removed; native "
                         "curves retained"));
        jv_set(report, "timbre_policy",
               jv_string("native OPLL rhythm identities retained as "
                         "score labels"));
        jv_set(report, "rhythm_policy",
               jv_string("attack-grid/preset-decay; independent "
                         "stops retained in source evidence"));
        jv_set(report, "source_sha256",
               jv_string(perf->source_sha256));
        page->report = report;
    }
    {
        size_t ci;
        for (ci = 0; ci < n_commands; ci++)
            free(commands[ci]);
        free(commands);
    }
    free(times);
    return 0;
fail:
    jv_free(allocations);
    jv_free(score_notes);
    jv_free(loop_rows);
    {
        size_t ci;
        for (ci = 0; ci < n_commands; ci++)
            free(commands[ci]);
        free(commands);
    }
    free(times);
    return -1;
}

/* render_native_blueprints(): returns pages or NULL with err set
 * (pages may legitimately be empty: *out_n == 0 with pages NULL
 * and no error). */
static BPage *render_pages(Render *r, size_t *out_n)
{
    const BPerf *perf = r->perf;
    BFile *files = NULL;
    size_t n_files = 0, cap_files = 0;
    BPage *pages = NULL;
    size_t n_pages = 0, cap_pages = 0;
    size_t cap_terminal = 0;
    RhythmLayer *layers = NULL;
    size_t n_layers = 0, cap_layers = 0;
    size_t i;
    *out_n = 0;
    r->excluded_units = jv_array();
    r->parts = build_parts(perf, &r->n_parts, r->excluded_units);
    r->excluded_percussion = jv_array();
    for (i = 0; i < perf->n_percs; i++) {
        const BPerc *event = &perf->percs[i];
        const BDevice *device = &perf->devices[event->device];
        if (strcmp(device->chip, "opll") != 0) {
            JVal *row = jv_object();
            jv_set(row, "event_id", jv_string(event->event_id));
            jv_set(row, "source_chip", jv_string(device->chip));
            jv_set(row, "instrument_family",
                   jv_string(event->family));
            jv_set(row, "reason",
                   jv_string("no_blueprint_rhythm_mapping"));
            jv_push(r->excluded_percussion, row);
        }
    }
    if (r->n_parts == 0 && perf->n_percs == 0)
        return NULL;
    files = pack_parts(perf, r->parts, r->n_parts, &n_files);
    if (n_files == 0) {
        GROW(files, n_files, cap_files);
        memset(&files[n_files], 0, sizeof(BFile));
        n_files = 1;
    }
    render_build_clocks(r);
    /* terminal attacks */
    for (i = 0; i < perf->n_percs; i++) {
        const BPerc *event = &perf->percs[i];
        if (strcmp(perf->devices[event->device].chip, "opll") == 0 &&
            event->start == perf->end_sample) {
            GROW(r->terminal_attacks, r->n_terminal, cap_terminal);
            r->terminal_attacks[r->n_terminal++] =
                (char *)event->event_id;
        }
    }
    r->terminal_tail = r->n_terminal ? r->minimum : 0;
    r->end_step = render_step(r, perf->end_sample, -1) +
                  r->terminal_tail;
    for (i = 0; i < n_files; i++) {
        BPage *page;
        GROW(pages, n_pages, cap_pages);
        page = &pages[n_pages];
        memset(page, 0, sizeof *page);
        if (render_melodic_file(r, &files[i], (long)i, page) != 0) {
            render_free_pages(pages, n_pages + 1);
            pages = NULL;
            goto out;
        }
        n_pages++;
    }
    /* rhythm layers */
    for (i = 0; i < perf->n_percs; i++) {
        const BPerc *event = &perf->percs[i];
        long long step;
        char family[8];
        long layer_no = 0;
        RhythmLayer *layer = NULL;
        size_t li;
        if (strcmp(perf->devices[event->device].chip, "opll") != 0)
            continue;
        step = render_step(r, event->start, event->device);
        family_upper(family, sizeof family, event->family);
        for (;;) {
            int occupied = 0;
            for (li = 0; li < n_layers; li++)
                if (layers[li].device == event->device &&
                    layers[li].layer == layer_no) {
                    size_t h;
                    for (h = 0; h < layers[li].n_hits; h++)
                        if (layers[li].hits[h].step == step &&
                            strcmp(layers[li].hits[h].family,
                                   family) == 0)
                        occupied = 1;
                    layer = &layers[li];
                }
            if (!occupied)
                break;
            layer = NULL;
            layer_no++;
        }
        if (!layer) {
            GROW(layers, n_layers, cap_layers);
            layer = &layers[n_layers++];
            memset(layer, 0, sizeof *layer);
            layer->device = event->device;
            layer->layer = layer_no;
        }
        GROW(layer->hits, layer->n_hits, layer->cap_hits);
        layer->hits[layer->n_hits].event = event;
        layer->hits[layer->n_hits].step = step;
        snprintf(layer->hits[layer->n_hits].family, 8, "%s", family);
        layer->n_hits++;
    }
    if (n_layers && n_pages == 1) {
        const JVal *allocs = jv_obj_get2(pages[0].report,
                                         "allocations");
        if (allocs && allocs->n == 0) {
            render_free_pages(pages, n_pages);
            pages = NULL;
            n_pages = 0;
            cap_pages = 0;
        }
    }
    {
        /* sort layers by (device_id, layer) */
        size_t a, b;
        for (a = 1; a < n_layers; a++) {
            RhythmLayer tmp = layers[a];
            b = a;
            while (b > 0) {
                RhythmLayer *prev = &layers[b - 1];
                int cmp = strcmp(perf->devices[prev->device].device_id,
                                 perf->devices[tmp.device].device_id);
                if (cmp == 0)
                    cmp = prev->layer < tmp.layer ? -1
                          : prev->layer > tmp.layer ? 1
                                                    : 0;
                if (cmp <= 0)
                    break;
                layers[b] = layers[b - 1];
                b--;
            }
            layers[b] = tmp;
        }
    }
    for (i = 0; i < n_layers; i++) {
        BPage *page;
        GROW(pages, n_pages, cap_pages);
        page = &pages[n_pages];
        memset(page, 0, sizeof *page);
        if (render_rhythm_page(r, &layers[i], (long)n_pages,
                               page) != 0) {
            render_free_pages(pages, n_pages + 1);
            pages = NULL;
            n_pages = 0;
            goto out;
        }
        n_pages++;
    }
    for (i = 0; i < n_pages; i++)
        jv_set(pages[i].report, "file_count", jv_int((long long)n_pages));
    *out_n = n_pages;
out:
    for (i = 0; i < n_files; i++)
        bfile_free(&files[i]);
    free(files);
    for (i = 0; i < n_layers; i++)
        free(layers[i].hits);
    free(layers);
    return pages;
}

static void render_dispose(Render *r)
{
    size_t i;
    for (i = 0; i < r->n_parts; i++)
        part_free(&r->parts[i]);
    free(r->parts);
    jv_free(r->excluded_units);
    jv_free(r->excluded_percussion);
    if (r->clocks) {
        for (i = 0; i < r->perf->n_devices; i++) {
            free(r->clocks[i].samples);
            free(r->clocks[i].steps);
        }
        free(r->clocks);
    }
    jv_free(r->rounding);
    if (r->score_clocks) {
        for (i = 0; i < r->perf->n_devices; i++)
            if (r->score_clock_set && r->score_clock_set[i])
                score_timing_free(&r->score_clocks[i]);
        free(r->score_clocks);
    }
    free(r->score_clock_set);
    memset(r, 0, sizeof *r);
}

/* ---------------------------------------------------------------- */
/* File helpers for write_blueprint.                                */
/* ---------------------------------------------------------------- */

JVal *jd_to_jv(const JDValue *jd);

static char *path_join2(const char *a, const char *b)
{
    StrBuf sb;
    size_t la = strlen(a);
    sb_init(&sb);
    sb_puts(&sb, a);
    if (la && a[la - 1] != '/')
        sb_putc(&sb, '/');
    sb_puts(&sb, b);
    return sb.buf ? sb.buf : xstrdup("");
}

static char *read_file_bytes(const char *path, size_t *out_len)
{
    FILE *fp = fopen(path, "rb");
    StrBuf sb;
    char chunk[8192];
    size_t n;
    if (!fp)
        return NULL;
    sb_init(&sb);
    while ((n = fread(chunk, 1, sizeof chunk, fp)) > 0)
        sb_putn(&sb, chunk, n);
    fclose(fp);
    if (out_len)
        *out_len = sb.len;
    return sb.buf ? sb.buf : xstrdup("");
}

static int write_file_bytes(const char *path, const char *data,
                            size_t len)
{
    FILE *fp = fopen(path, "wb");
    if (!fp)
        return -1;
    if (len && fwrite(data, 1, len, fp) != len) {
        fclose(fp);
        return -1;
    }
    return fclose(fp) == 0 ? 0 : -1;
}

static void sha256_hex(const char *data, size_t len, char out[65])
{
    Sha256 sha;
    uint8_t digest[32];
    static const char hexd[] = "0123456789abcdef";
    int b;
    sha256_init(&sha);
    sha256_update(&sha, (const uint8_t *)data, len);
    sha256_final(&sha, digest);
    for (b = 0; b < 32; b++) {
        out[2 * b] = hexd[digest[b] >> 4];
        out[2 * b + 1] = hexd[digest[b] & 15];
    }
    out[64] = 0;
}

static int path_exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0;
}

static int path_is_file(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static int path_is_symlink(const char *path)
{
    struct stat st;
    return lstat(path, &st) == 0 && S_ISLNK(st.st_mode);
}

/* Python str() of a JSON-shaped value, for csv cells. */
static char *csv_cell_text(const JVal *v)
{
    if (!v)
        return xstrdup("");
    switch (v->kind) {
    case JV_NULL:
        return xstrdup("");
    case JV_BOOL:
        return xstrdup(v->boolean ? "True" : "False");
    case JV_INT: {
        char buf[32];
        snprintf(buf, sizeof buf, "%lld", v->integer);
        return xstrdup(buf);
    }
    case JV_DOUBLE: {
        char buf[64];
        opll_fmt_double(buf, sizeof buf, v->number);
        return xstrdup(buf);
    }
    case JV_STRING:
        return xstrdup(v->text);
    default:
        return py_repr(v);
    }
}

/* Render rows (JV_ARRAY of JV_OBJECT) as csv text with the first
 * row's keys as fields, DictWriter semantics.  Returns NULL and
 * sets *err_msg (a ValueError message) on extra keys. */
static char *csv_from_rows(const JVal *rows, const char *const *fallback,
                           size_t n_fallback, char **err_msg)
{
    StrBuf sb;
    const JVal *first = rows && rows->n ? rows->items[0] : NULL;
    size_t i, k;
    sb_init(&sb);
    if (first && first->kind == JV_OBJECT) {
        for (k = 0; k < first->on; k++) {
            if (k)
                sb_putc(&sb, ',');
            /* header via csv quoting rules */
            {
                StrBuf cell;
                sb_init(&cell);
                /* reuse csvw through a temp FILE is overkill; the
                 * field names are plain identifiers */
                sb_puts(&cell, first->keys[k]);
                sb_puts(&sb, cell.buf ? cell.buf : "");
                sb_free(&cell);
            }
        }
        sb_puts(&sb, "\r\n");
        for (i = 0; i < rows->n; i++) {
            const JVal *row = rows->items[i];
            /* extra-key check */
            for (k = 0; k < row->on; k++) {
                size_t f;
                int found = 0;
                for (f = 0; f < first->on; f++)
                    if (strcmp(first->keys[f], row->keys[k]) == 0)
                        found = 1;
                if (!found) {
                    StrBuf msg;
                    sb_init(&msg);
                    sb_puts(&msg, "dict contains fields not in "
                                  "fieldnames: ");
                    {
                        size_t e;
                        int first_extra = 1;
                        for (e = 0; e < row->on; e++) {
                            size_t f2;
                            int fnd = 0;
                            for (f2 = 0; f2 < first->on; f2++)
                                if (strcmp(first->keys[f2],
                                           row->keys[e]) == 0)
                                    fnd = 1;
                            if (!fnd) {
                                if (!first_extra)
                                    sb_puts(&msg, ", ");
                                sb_printf(&msg, "'%s'", row->keys[e]);
                                first_extra = 0;
                            }
                        }
                    }
                    *err_msg = msg.buf ? msg.buf : xstrdup("");
                    sb_free(&sb);
                    return NULL;
                }
            }
            for (k = 0; k < first->on; k++) {
                char *cell = csv_cell_text(jv_obj_get2(row,
                                                       first->keys[k]));
                /* csv quoting */
                if (k)
                    sb_putc(&sb, ',');
                if (strpbrk(cell, ",\"\r\n")) {
                    const char *p;
                    sb_putc(&sb, '"');
                    for (p = cell; *p; p++) {
                        if (*p == '"')
                            sb_putc(&sb, '"');
                        sb_putc(&sb, *p);
                    }
                    sb_putc(&sb, '"');
                } else
                    sb_puts(&sb, cell);
                free(cell);
            }
            sb_puts(&sb, "\r\n");
        }
    } else {
        for (k = 0; k < n_fallback; k++) {
            if (k)
                sb_putc(&sb, ',');
            sb_puts(&sb, fallback[k]);
        }
        sb_puts(&sb, "\r\n");
    }
    return sb.buf ? sb.buf : xstrdup("");
}

/* ---------------------------------------------------------------- */
/* blueprint_midi.render.                                           */
/* ---------------------------------------------------------------- */

typedef struct {
    long long tick;
    long order;
    size_t seq;
    char *data;
    size_t len;
} MidiEvent;

typedef struct {
    MidiEvent *items;
    size_t n, cap;
    size_t seq;
} MidiEvents;

static void midi_event(MidiEvents *ev, long long tick, long order,
                       const char *data, size_t len)
{
    MidiEvent *e;
    GROW(ev->items, ev->n, ev->cap);
    e = &ev->items[ev->n++];
    e->tick = tick;
    e->order = order;
    e->seq = ev->seq++;
    e->data = xmalloc(len ? len : 1);
    memcpy(e->data, data, len);
    e->len = len;
}

static void midi_events_free(MidiEvents *ev)
{
    size_t i;
    for (i = 0; i < ev->n; i++)
        free(ev->items[i].data);
    free(ev->items);
    memset(ev, 0, sizeof *ev);
}

static void midi_vlq(StrBuf *out, long long value, BpError *err)
{
    uint8_t bytes[4];
    int n = 0;
    unsigned long v;
    if (value < 0 || value > 0x0fffffff) {
        bp_fail(err, "SMF variable length value must fit 28 unsigned "
                     "bits",
                jv_object(), 0);
        return;
    }
    v = (unsigned long)value;
    bytes[n++] = (uint8_t)(v & 127);
    v >>= 7;
    while (v) {
        bytes[n++] = (uint8_t)((v & 127) | 128);
        v >>= 7;
    }
    while (n > 0) {
        n--;
        sb_putc(out, (char)bytes[n]);
    }
}

static void midi_meta(StrBuf *out, int kind, const char *data,
                      size_t len, BpError *err)
{
    sb_putc(out, (char)0xff);
    sb_putc(out, (char)kind);
    midi_vlq(out, (long long)len, err);
    sb_putn(out, data, len);
}

static void midi_text(StrBuf *out, int kind, const char *text,
                      BpError *err)
{
    midi_meta(out, kind, text, strlen(text), err);
}

/* _track(): serialise one track; err set on invalid times. */
static void midi_track(StrBuf *out, MidiEvents *ev, long long end,
                       BpError *err)
{
    StrBuf body;
    size_t i;
    long long previous = 0;
    /* stable sort by (tick, order) */
    for (i = 1; i < ev->n; i++) {
        MidiEvent tmp = ev->items[i];
        size_t b = i;
        while (b > 0) {
            MidiEvent *p = &ev->items[b - 1];
            int cmp;
            if (p->tick != tmp.tick)
                cmp = p->tick < tmp.tick ? -1 : 1;
            else if (p->order != tmp.order)
                cmp = p->order < tmp.order ? -1 : 1;
            else
                cmp = p->seq < tmp.seq ? -1 : 1;
            if (cmp <= 0)
                break;
            ev->items[b] = ev->items[b - 1];
            b--;
        }
        ev->items[b] = tmp;
    }
    sb_init(&body);
    for (i = 0; i < ev->n; i++) {
        MidiEvent *e = &ev->items[i];
        if (e->tick < previous || e->tick > end) {
            bp_fail(err, "MIDI score event has invalid absolute time",
                    jv_object(), 0);
            sb_free(&body);
            return;
        }
        midi_vlq(&body, e->tick - previous, err);
        if (err->message) {
            sb_free(&body);
            return;
        }
        sb_putn(&body, e->data, e->len);
        previous = e->tick;
    }
    midi_vlq(&body, end - previous, err);
    if (err->message) {
        sb_free(&body);
        return;
    }
    sb_putc(&body, (char)0xff);
    sb_putc(&body, (char)0x2f);
    sb_putc(&body, 0);
    sb_puts(out, "MTrk");
    {
        uint32_t len = (uint32_t)body.len;
        sb_putc(out, (char)(len >> 24));
        sb_putc(out, (char)(len >> 16));
        sb_putc(out, (char)(len >> 8));
        sb_putc(out, (char)len);
    }
    sb_putn(out, body.buf, body.len);
    sb_free(&body);
}

typedef struct {
    const char *device;
    const char *section;
    const char *track;
    const JVal **notes;
    size_t n_notes, cap_notes;
} MidiGroup;

static int midi_group_cmp(const void *a, const void *b)
{
    const MidiGroup *ga = a, *gb = b;
    int c = strcmp(ga->device, gb->device);
    if (c)
        return c;
    c = strcmp(ga->section, gb->section);
    if (c)
        return c;
    return strcmp(ga->track, gb->track);
}

/* render(report, title): bytes into out (StrBuf), report into
 * *report_out.  Returns 0, or -1 with err set (a ValueError). */
static int render_midi(const JVal *report, const char *title,
                       StrBuf *out, JVal **report_out, BpError *err)
{
    const JVal *tempo_v = jv_obj_get2(report, "tempo");
    const JVal *end_v = jv_obj_get2(report, "end_step");
    const JVal *notes_v = jv_obj_get2(report, "score_notes");
    long tempo, scale, ticks_per_step;
    long long end, end_tick, microseconds;
    MidiGroup *groups = NULL;
    size_t n_groups = 0, cap_groups = 0, i, j;
    MidiEvents conductor;
    StrBuf tracks;
    JVal *mappings = jv_array();
    long melodic = 0;
    long long note_count = 0;
    if (!tempo_v || tempo_v->kind != JV_INT || tempo_v->integer < 1 ||
        tempo_v->integer > 255) {
        bp_fail(err, "Invalid blueprint tempo", jv_object(), 0);
        goto fail0;
    }
    if (!end_v || end_v->kind != JV_INT || end_v->integer < 0) {
        bp_fail(err, "Invalid blueprint end step", jv_object(), 0);
        goto fail0;
    }
    tempo = (long)tempo_v->integer;
    end = end_v->integer;
    {
        long long num = 60000000LL + (long long)tempo * 0xffffff - 1;
        long long den = (long long)tempo * 0xffffff;
        scale = (long)(num / den);
        if (scale < 1)
            scale = 1;
    }
    microseconds = frac_round(frac_make(60000000LL,
                                        (long long)tempo * scale));
    ticks_per_step = 10 * scale;
    end_tick = end * ticks_per_step;
    if (notes_v && notes_v->kind == JV_ARRAY)
        for (i = 0; i < notes_v->n; i++) {
            const JVal *note = notes_v->items[i];
            const JVal *start = jv_obj_get2(note, "step_start");
            const JVal *stop = jv_obj_get2(note, "step_end");
            const JVal *pitch = jv_obj_get2(note, "midi_note");
            const JVal *device = jv_obj_get2(note, "source_device");
            const JVal *section = jv_obj_get2(note, "source_section");
            const JVal *track = jv_obj_get2(note, "track");
            MidiGroup *g = NULL;
            if (!start || start->kind != JV_INT || !stop ||
                stop->kind != JV_INT || !pitch || pitch->kind != JV_INT ||
                !(0 <= start->integer && start->integer < stop->integer &&
                  stop->integer <= end) ||
                !(0 <= pitch->integer && pitch->integer <= 127)) {
                bp_fail(err, "Invalid blueprint MIDI note", jv_object(),
                        0);
                goto fail0;
            }
            for (j = 0; j < n_groups; j++)
                if (strcmp(groups[j].device, device->text) == 0 &&
                    strcmp(groups[j].section, section->text) == 0 &&
                    strcmp(groups[j].track, track->text) == 0)
                    g = &groups[j];
            if (!g) {
                GROW(groups, n_groups, cap_groups);
                g = &groups[n_groups++];
                memset(g, 0, sizeof *g);
                g->device = device->text;
                g->section = section->text;
                g->track = track->text;
            }
            GROW(g->notes, g->n_notes, g->cap_notes);
            g->notes[g->n_notes++] = note;
            note_count++;
        }
    qsort(groups, n_groups, sizeof *groups, midi_group_cmp);
    memset(&conductor, 0, sizeof conductor);
    {
        StrBuf data;
        sb_init(&data);
        midi_text(&data, 3, title, err);
        midi_event(&conductor, 0, 0, data.buf, data.len);
        sb_free(&data);
        sb_init(&data);
        {
            char mb[3];
            mb[0] = (char)(microseconds >> 16);
            mb[1] = (char)(microseconds >> 8);
            mb[2] = (char)microseconds;
            midi_meta(&data, 0x51, mb, 3, err);
        }
        midi_event(&conductor, 0, 1, data.buf, data.len);
        sb_free(&data);
        sb_init(&data);
        {
            char text[256];
            snprintf(text, sizeof text,
                     "Score tempo %ld; metric scale %ld; fixed "
                     "velocity 96; source timbres/volume curves "
                     "omitted",
                     tempo, scale);
            midi_text(&data, 1, text, err);
        }
        midi_event(&conductor, 0, 2, data.buf, data.len);
        sb_free(&data);
    }
    sb_init(&tracks);
    midi_track(&tracks, &conductor, end_tick, err);
    midi_events_free(&conductor);
    if (err->message) {
        sb_free(&tracks);
        goto fail0;
    }
    for (i = 0; i < n_groups; i++) {
        MidiGroup *g = &groups[i];
        int percussion = 1;
        long port, channel;
        MidiEvents ev;
        const JVal **sorted;
        /* spans: pointers into a scratch array of note pointers,
         * with mutable end via a parallel array */
        const JVal **span_notes;
        long long *span_ends;
        size_t n_spans = 0, cap_spans = 0, s;
        for (j = 0; j < g->n_notes; j++) {
            const JVal *p = jv_obj_get2(g->notes[j], "percussion");
            if (!p || !p->boolean)
                percussion = 0;
        }
        if (percussion) {
            port = 0;
            channel = 9;
        } else {
            long slot = melodic % 15;
            port = melodic / 15;
            channel = slot < 9 ? slot : slot + 1;
            melodic++;
        }
        if (port > 127) {
            bp_fail(err, "Blueprint exceeds the supported MIDI port "
                         "count",
                    jv_object(), 0);
            sb_free(&tracks);
            goto fail0;
        }
        memset(&ev, 0, sizeof ev);
        {
            StrBuf data;
            char label[1200];
            snprintf(label, sizeof label, "%s / %s -> blueprint track %s",
                     g->device, g->section, g->track);
            sb_init(&data);
            midi_text(&data, 3, label, err);
            midi_event(&ev, 0, -4, data.buf, data.len);
            sb_free(&data);
            sb_init(&data);
            {
                char pb = (char)port;
                midi_meta(&data, 0x21, &pb, 1, err);
            }
            midi_event(&ev, 0, -3, data.buf, data.len);
            sb_free(&data);
            if (!percussion) {
                char pc[2];
                pc[0] = (char)(0xc0 | channel);
                pc[1] = 0;
                midi_event(&ev, 0, -2, pc, 2);
            }
        }
        sorted = xmalloc((g->n_notes ? g->n_notes : 1) * sizeof *sorted);
        memcpy(sorted, g->notes, g->n_notes * sizeof *sorted);
        for (j = 1; j < g->n_notes; j++) {
            const JVal *tmp = sorted[j];
            long long ts = jv_obj_get2(tmp, "step_start")->integer;
            long long te = jv_obj_get2(tmp, "step_end")->integer;
            size_t b = j;
            while (b > 0) {
                const JVal *p = sorted[b - 1];
                long long ps = jv_obj_get2(p, "step_start")->integer;
                long long pe = jv_obj_get2(p, "step_end")->integer;
                if (ps < ts || (ps == ts && pe <= te))
                    break;
                sorted[b] = sorted[b - 1];
                b--;
            }
            sorted[b] = tmp;
        }
        span_notes = NULL;
        span_ends = NULL;
        for (j = 0; j < g->n_notes; j++) {
            const JVal *note = sorted[j];
            const JVal *attack = jv_obj_get2(note, "attack");
            int merged = 0;
            if (!percussion && n_spans) {
                const JVal *prev = span_notes[n_spans - 1];
                if ((!attack || !attack->boolean) &&
                    strcmp(jv_obj_get2(prev, "unit_id")->text,
                           jv_obj_get2(note, "unit_id")->text) == 0 &&
                    jv_obj_get2(prev, "midi_note")->integer ==
                        jv_obj_get2(note, "midi_note")->integer &&
                    span_ends[n_spans - 1] ==
                        jv_obj_get2(note, "step_start")->integer) {
                    span_ends[n_spans - 1] =
                        jv_obj_get2(note, "step_end")->integer;
                    merged = 1;
                }
            }
            if (!merged) {
                GROW(span_notes, n_spans, cap_spans);
                /* span_ends shares the capacity bookkeeping */
                span_ends = xrealloc(span_ends,
                                     cap_spans * sizeof *span_ends);
                span_notes[n_spans] = note;
                span_ends[n_spans] =
                    jv_obj_get2(note, "step_end")->integer;
                n_spans++;
            }
        }
        free(sorted);
        for (s = 0; s < n_spans; s++) {
            const JVal *note = span_notes[s];
            long pitch = (long)jv_obj_get2(note, "midi_note")->integer;
            char off[3], on[3];
            off[0] = (char)(0x80 | channel);
            off[1] = (char)pitch;
            off[2] = 0;
            on[0] = (char)(0x90 | channel);
            on[1] = (char)pitch;
            on[2] = 96;
            midi_event(&ev, span_ends[s] * ticks_per_step, 0, off, 3);
            midi_event(&ev,
                       jv_obj_get2(note, "step_start")->integer *
                           ticks_per_step,
                       1, on, 3);
        }
        free(span_notes);
        free(span_ends);
        midi_track(&tracks, &ev, end_tick, err);
        midi_events_free(&ev);
        if (err->message) {
            sb_free(&tracks);
            goto fail0;
        }
        {
            JVal *mapping = jv_object();
            jv_set(mapping, "source_device", jv_string(g->device));
            jv_set(mapping, "source_section", jv_string(g->section));
            jv_set(mapping, "blueprint_track", jv_string(g->track));
            jv_set(mapping, "midi_track",
                   jv_int((long long)(tracks.len ? 0 : 0) + 0));
            /* midi_track is the index of the track just appended:
             * conductor is 0, groups follow in order. */
            jv_set(mapping, "midi_track", jv_int((long long)i + 1));
            jv_set(mapping, "midi_port", jv_int(port));
            jv_set(mapping, "midi_channel", jv_int(channel + 1));
            jv_set(mapping, "percussion", jv_bool(percussion));
            jv_set(mapping, "note_count",
                   jv_int((long long)g->n_notes));
            jv_push(mappings, mapping);
        }
    }
    if (n_groups + 1 > 65535) {
        bp_fail(err, "Too many SMF tracks", jv_object(), 0);
        sb_free(&tracks);
        goto fail0;
    }
    sb_puts(out, "MThd");
    {
        uint32_t len = 6;
        uint16_t fmt = 1, ntr = (uint16_t)(n_groups + 1), div = 480;
        sb_putc(out, (char)(len >> 24));
        sb_putc(out, (char)(len >> 16));
        sb_putc(out, (char)(len >> 8));
        sb_putc(out, (char)len);
        sb_putc(out, (char)(fmt >> 8));
        sb_putc(out, (char)fmt);
        sb_putc(out, (char)(ntr >> 8));
        sb_putc(out, (char)ntr);
        sb_putc(out, (char)(div >> 8));
        sb_putc(out, (char)div);
    }
    sb_putn(out, tracks.buf, tracks.len);
    sb_free(&tracks);
    {
        JVal *rep = jv_object();
        jv_set(rep, "format", jv_int(1));
        jv_set(rep, "ppqn", jv_int(480));
        jv_set(rep, "score_tempo", jv_int(tempo));
        jv_set(rep, "microseconds_per_quarter", jv_int(microseconds));
        jv_set(rep, "metric_scale", jv_int(scale));
        jv_set(rep, "ticks_per_score_step", jv_int(ticks_per_step));
        jv_set(rep, "end_tick", jv_int(end_tick));
        jv_set(rep, "velocity", jv_int(96));
        jv_set(rep, "note_count", jv_int(note_count));
        jv_set(rep, "tracks", mappings);
        jv_set(rep, "notes",
               jv_string("finite score; same-pitch retriggers "
                         "retained; UTF-8 documentary track names"));
        *report_out = rep;
    }
    for (i = 0; i < n_groups; i++)
        free(groups[i].notes);
    free(groups);
    return 0;
fail0:
    jv_free(mappings);
    for (i = 0; i < n_groups; i++)
        free(groups[i].notes);
    free(groups);
    return -1;
}

/* ---------------------------------------------------------------- */
/* ndp_blueprint.render_ndp_page.                                  */
/* ---------------------------------------------------------------- */

static const char *const NDP_NOTES[12] = {
    "c", "c+", "d", "d+", "e", "f", "f+", "g", "g+", "a", "a+", "b"
};
/* a-z minus l, r, t, v */
static const char NDP_LETTERS[] = "abcdefghijkmnopqsuwxyz";

typedef struct {
    const char *chip;
    long instance;
    const char *section;
    long channel;
    long chunk;
    const JVal **rows;
    size_t n_rows, cap_rows;
    int primary;
    long long sounding;
    char **roles;
    size_t n_roles, cap_roles;
} NdpLane;

static long long ndp_frames(long long step, long tempo)
{
    /* floor(Fraction(step*75, tempo) + 1/2), step >= 0 */
    __int128 num = (__int128)step * 75 * 2 + tempo;
    __int128 den = (__int128)tempo * 2;
    return (long long)(num / den);
}

static char **ndp_length_tokens(long long frames, long timebase,
                                size_t *out_n)
{
    static const struct { long mult_num, mult_den; const char *tok; }
        table[8] = {
            {4, 1, "1"}, {3, 1, "2."}, {2, 1, "2"}, {1, 1, "4"},
            {1, 2, "8"}, {1, 4, "16"}, {1, 8, "32"}, {1, 16, "64"}
        };
    char **tokens = NULL;
    size_t n = 0, cap = 0;
    long long rest = frames;
    int i;
    for (i = 0; i < 8; i++) {
        long long value = table[i].mult_den == 1
                              ? timebase * table[i].mult_num
                              : timebase / table[i].mult_den;
        if (value <= 0)
            continue;
        while (rest >= value) {
            GROW(tokens, n, cap);
            tokens[n++] = xstrdup(table[i].tok);
            rest -= value;
        }
    }
    if (rest) {
        char buf[32];
        snprintf(buf, sizeof buf, "%%%lld", rest);
        GROW(tokens, n, cap);
        tokens[n++] = xstrdup(buf);
    }
    if (!n) {
        GROW(tokens, n, cap);
        tokens[n++] = xstrdup("%0");
    }
    *out_n = n;
    return tokens;
}

static char *ndp_spell(long long frames, long timebase)
{
    size_t n = 0, i;
    char **tokens = ndp_length_tokens(frames, timebase, &n);
    StrBuf sb;
    sb_init(&sb);
    for (i = 0; i < n; i++) {
        if (i)
            sb_putc(&sb, '^');
        sb_puts(&sb, tokens[i]);
        free(tokens[i]);
    }
    free(tokens);
    return sb.buf ? sb.buf : xstrdup("");
}

static void strv_free(char **v, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++)
        free(v[i]);
    free(v);
}

/* _fold_tokens(): (atoms, applied).  NULL on error. */
static char **ndp_fold_tokens(char **tokens, size_t n_tokens,
                              size_t *out_n, long *applied_out,
                              BpError *err)
{
    JVal *rows = NULL;
    char *text;
    char **atoms = NULL;
    size_t n_atoms = 0, cap_atoms = 0;
    long applied = 0;
    size_t i;
    const char *p;
    if (n_tokens < 2) {
        atoms = xmalloc((n_tokens ? n_tokens : 1) * sizeof *atoms);
        for (i = 0; i < n_tokens; i++)
            atoms[n_atoms++] = xstrdup(tokens[i]);
        *out_n = n_atoms;
        *applied_out = 0;
        return atoms;
    }
    text = source_loop_render(tokens, n_tokens, &rows, err);
    if (!text)
        return NULL;
    for (i = 0; i < rows->n; i++) {
        const JVal *status = jv_obj_get2(rows->items[i], "status");
        if (status && status->kind == JV_STRING &&
            strcmp(status->text, "applied") == 0)
            applied++;
    }
    jv_free(rows);
    /* text.split(' ') */
    p = text;
    for (;;) {
        const char *space = strchr(p, ' ');
        GROW(atoms, n_atoms, cap_atoms);
        if (!space) {
            atoms[n_atoms++] = xstrdup(p);
            break;
        }
        atoms[n_atoms++] = xstrndup(p, (size_t)(space - p));
        p = space + 1;
    }
    free(text);
    *out_n = n_atoms;
    *applied_out = applied;
    return atoms;
}

typedef struct {
    long long start, stop;
    long midi;
    const char *unit_id;
    int attack;
} NdpSpan;

/* _render_tone_lane(): tokens out; *pending_out = loop_pending. */
static char **ndp_tone_lane(const NdpLane *lane, long tempo,
                            long timebase, long long total_frames,
                            int has_loop, long long loop_frame,
                            size_t *out_n, int *pending_out)
{
    NdpSpan *spans = NULL;
    size_t n_spans = 0, cap_spans = 0, i;
    char **tokens = NULL;
    size_t n_tokens = 0, cap_tokens = 0;
    long long cursor = 0;
    long octave = 0;
    int has_octave = 0;
    int loop_pending = has_loop;
    size_t index = 0;
    for (i = 0; i < lane->n_rows; i++) {
        const JVal *row = lane->rows[i];
        long long start = ndp_frames(jv_obj_get2(row, "step_start")
                                         ->integer,
                                     tempo);
        long long stop = ndp_frames(jv_obj_get2(row, "step_end")
                                        ->integer,
                                    tempo);
        if (stop > start) {
            GROW(spans, n_spans, cap_spans);
            spans[n_spans].start = start;
            spans[n_spans].stop = stop;
            spans[n_spans].midi =
                (long)jv_obj_get2(row, "midi_note")->integer;
            spans[n_spans].unit_id =
                jv_obj_get2(row, "unit_id")->text;
            {
                const JVal *attack = jv_obj_get2(row, "attack");
                spans[n_spans].attack =
                    attack && attack->boolean ? 1 : 0;
            }
            n_spans++;
        }
    }
    if (has_loop) {
        NdpSpan *split = NULL;
        size_t n_split = 0, cap_split = 0;
        for (i = 0; i < n_spans; i++) {
            if (spans[i].start < loop_frame &&
                loop_frame < spans[i].stop) {
                GROW(split, n_split, cap_split);
                split[n_split] = spans[i];
                split[n_split].stop = loop_frame;
                n_split++;
                GROW(split, n_split, cap_split);
                split[n_split] = spans[i];
                split[n_split].start = loop_frame;
                split[n_split].attack = 0;
                n_split++;
            } else {
                GROW(split, n_split, cap_split);
                split[n_split++] = spans[i];
            }
        }
        free(spans);
        spans = split;
        n_spans = n_split;
        cap_spans = cap_split;
    }
    while (index < n_spans) {
        long long start = spans[index].start;
        const char *unit_id = spans[index].unit_id;
        NdpSpan *group = NULL;
        size_t n_group = 0, cap_group = 0, g;
        if (start > cursor) {
            if (loop_pending && cursor < loop_frame &&
                loop_frame < start) {
                char *spell = ndp_spell(loop_frame - cursor, timebase);
                StrBuf tok;
                sb_init(&tok);
                sb_putc(&tok, 'r');
                sb_puts(&tok, spell);
                free(spell);
                GROW(tokens, n_tokens, cap_tokens);
                tokens[n_tokens++] = tok.buf ? tok.buf : xstrdup("");
                GROW(tokens, n_tokens, cap_tokens);
                tokens[n_tokens++] = xstrdup("@L");
                loop_pending = 0;
                cursor = loop_frame;
            }
            {
                int prefix = loop_pending && cursor == loop_frame;
                char *spell = ndp_spell(start - cursor, timebase);
                StrBuf tok;
                if (prefix)
                    loop_pending = 0;
                sb_init(&tok);
                if (prefix)
                    sb_puts(&tok, "@L ");
                sb_putc(&tok, 'r');
                sb_puts(&tok, spell);
                free(spell);
                GROW(tokens, n_tokens, cap_tokens);
                tokens[n_tokens++] = tok.buf ? tok.buf : xstrdup("");
                cursor = start;
            }
        }
        GROW(group, n_group, cap_group);
        group[n_group++] = spans[index];
        index++;
        while (index < n_spans &&
               strcmp(spans[index].unit_id, unit_id) == 0 &&
               spans[index].start == group[n_group - 1].stop) {
            GROW(group, n_group, cap_group);
            group[n_group++] = spans[index];
            index++;
        }
        for (g = 0; g < n_group; g++) {
            long note_octave = group[g].midi / 12 - 1;
            StrBuf tok;
            sb_init(&tok);
            if (loop_pending && group[g].start == loop_frame) {
                sb_puts(&tok, "@L ");
                loop_pending = 0;
            }
            if (!has_octave || note_octave != octave) {
                sb_printf(&tok, "o%ld ", note_octave);
                octave = note_octave;
                has_octave = 1;
            }
            if (g)
                sb_putc(&tok, '&');
            sb_puts(&tok, NDP_NOTES[group[g].midi % 12]);
            {
                char *spell = ndp_spell(group[g].stop - group[g].start,
                                        timebase);
                sb_puts(&tok, spell);
                free(spell);
            }
            GROW(tokens, n_tokens, cap_tokens);
            tokens[n_tokens++] = tok.buf ? tok.buf : xstrdup("");
        }
        cursor = group[n_group - 1].stop;
        free(group);
    }
    if (loop_pending && cursor == loop_frame) {
        GROW(tokens, n_tokens, cap_tokens);
        tokens[n_tokens++] = xstrdup("@L");
        loop_pending = 0;
    }
    if (cursor < total_frames) {
        if (loop_pending && cursor < loop_frame &&
            loop_frame < total_frames) {
            char *spell = ndp_spell(loop_frame - cursor, timebase);
            StrBuf tok;
            sb_init(&tok);
            sb_putc(&tok, 'r');
            sb_puts(&tok, spell);
            free(spell);
            GROW(tokens, n_tokens, cap_tokens);
            tokens[n_tokens++] = tok.buf ? tok.buf : xstrdup("");
            GROW(tokens, n_tokens, cap_tokens);
            tokens[n_tokens++] = xstrdup("@L");
            loop_pending = 0;
            cursor = loop_frame;
        }
        {
            int prefix = loop_pending && cursor == loop_frame;
            char *spell = ndp_spell(total_frames - cursor, timebase);
            StrBuf tok;
            sb_init(&tok);
            if (prefix)
                sb_puts(&tok, "@L ");
            sb_putc(&tok, 'r');
            sb_puts(&tok, spell);
            free(spell);
            GROW(tokens, n_tokens, cap_tokens);
            tokens[n_tokens++] = tok.buf ? tok.buf : xstrdup("");
            loop_pending = 0;
        }
    }
    free(spans);
    *out_n = n_tokens;
    *pending_out = loop_pending;
    return tokens;
}

/* _track_section(): appends lines to the line list. */
static void ndp_track_section(char ***lines, size_t *n_lines,
                              size_t *cap_lines, const char *label,
                              const char *setup, char **tokens,
                              size_t n_tokens, long long total_frames)
{
    char *current;
    StrBuf cur, plain, with_setup;
    size_t i;
    GROW(*lines, *n_lines, *cap_lines);
    (*lines)[(*n_lines)++] = xstrdup("");
    {
        StrBuf sb;
        sb_init(&sb);
        sb_printf(&sb, "; ch%s --- frame 0 : start ---", label);
        GROW(*lines, *n_lines, *cap_lines);
        (*lines)[(*n_lines)++] = sb.buf ? sb.buf : xstrdup("");
    }
    sb_init(&plain);
    sb_puts(&plain, label);
    sb_init(&with_setup);
    sb_puts(&with_setup, label);
    if (setup && setup[0]) {
        sb_putc(&with_setup, ' ');
        sb_puts(&with_setup, setup);
    }
    sb_init(&cur);
    sb_puts(&cur, (setup && setup[0]) ? with_setup.buf : plain.buf);
    for (i = 0; i < n_tokens; i++) {
        size_t cand_len = cur.len + 1 + strlen(tokens[i]);
        if (cand_len > 96 && strcmp(cur.buf, plain.buf) != 0 &&
            strcmp(cur.buf, with_setup.buf) != 0) {
            GROW(*lines, *n_lines, *cap_lines);
            (*lines)[(*n_lines)++] = cur.buf ? cur.buf : xstrdup("");
            sb_init(&cur);
            sb_puts(&cur, label);
            sb_putc(&cur, ' ');
            sb_puts(&cur, tokens[i]);
        } else {
            sb_putc(&cur, ' ');
            sb_puts(&cur, tokens[i]);
        }
    }
    current = cur.buf ? cur.buf : xstrdup("");
    GROW(*lines, *n_lines, *cap_lines);
    (*lines)[(*n_lines)++] = current;
    {
        StrBuf sb;
        sb_init(&sb);
        sb_printf(&sb, "; ch%s --- frame %lld : end ---", label,
                  total_frames);
        GROW(*lines, *n_lines, *cap_lines);
        (*lines)[(*n_lines)++] = sb.buf ? sb.buf : xstrdup("");
    }
    sb_free(&plain);
    sb_free(&with_setup);
}

static const BUnit *ndp_find_unit(const BPerf *perf, const char *unit_id)
{
    size_t i;
    for (i = 0; i < perf->n_units; i++)
        if (strcmp(perf->units[i].unit_id, unit_id) == 0)
            return &perf->units[i];
    return NULL;
}

static int ndp_noise_period(const BPerf *perf, const BUnit *unit,
                            long *out)
{
    const BDevice *device = &perf->devices[unit->device];
    long long clock = device->clock_hz;
    size_t i;
    for (i = 0; i < unit->n_pitch; i++) {
        if (unit->pitch[i].has && unit->pitch[i].v != 0) {
            long p = (long)nearbyint((double)clock /
                                     (16.0 * unit->pitch[i].v));
            if (p < 0)
                p = 0;
            if (p > 31)
                p = 31;
            *out = p;
            return 1;
        }
    }
    return 0;
}

typedef struct {
    long long start, stop;
    int has_period;
    long period;
    long volume;
    const NdpLane *lane;
} NdpHit;

/* render_ndp_page(): 0 = page produced, 1 = None (no page),
 * -1 = error (*err_type_out / err message set). */
static int render_ndp(BPage *pages, size_t n_pages, const BPerf *perf,
                      char **text_out, JVal **report_out,
                      char **err_type_out, BpError *err)
{
    /* targets: unit_id -> target_chip */
    char **tgt_ids = NULL, **tgt_chips = NULL;
    size_t n_tgt = 0, cap_tgt = 0;
    NdpLane *lanes = NULL;
    size_t n_lanes = 0, cap_lanes = 0;
    const JVal **unmapped = NULL;
    size_t n_unmapped = 0, cap_unmapped = 0;
    long tempo = 0;
    long long end_step = 0;
    size_t i, j, k;
    int rc = -1;
    *err_type_out = NULL;
    for (i = 0; i < n_pages; i++) {
        const JVal *rep = pages[i].report;
        const JVal *allocs = jv_obj_get2(rep, "allocations");
        const JVal *notes = jv_obj_get2(rep, "score_notes");
        const JVal *t = jv_obj_get2(rep, "tempo");
        const JVal *e = jv_obj_get2(rep, "end_step");
        if (t)
            tempo = (long)t->integer;
        if (e && e->integer > end_step)
            end_step = e->integer;
        if (allocs)
            for (j = 0; j < allocs->n; j++) {
                const JVal *row = allocs->items[j];
                const char *uid = jv_obj_get2(row, "unit_id")->text;
                const char *chip = jv_obj_get2(row, "target_chip")->text;
                size_t f;
                int found = -1;
                for (f = 0; f < n_tgt; f++)
                    if (strcmp(tgt_ids[f], uid) == 0)
                        found = (int)f;
                if (found >= 0) {
                    free(tgt_chips[found]);
                    tgt_chips[found] = xstrdup(chip);
                } else {
                    GROW(tgt_ids, n_tgt, cap_tgt);
                    tgt_chips = xrealloc(tgt_chips,
                                         cap_tgt * sizeof *tgt_chips);
                    tgt_ids[n_tgt] = xstrdup(uid);
                    tgt_chips[n_tgt] = xstrdup(chip);
                    n_tgt++;
                }
            }
        if (notes)
            for (j = 0; j < notes->n; j++) {
                const JVal *row = notes->items[j];
                const JVal *perc = jv_obj_get2(row, "percussion");
                if (perc && perc->boolean) {
                    GROW(unmapped, n_unmapped, cap_unmapped);
                    unmapped[n_unmapped++] = row;
                    continue;
                }
                {
                    const char *chip =
                        jv_obj_get2(row, "source_chip")->text;
                    long instance =
                        (long)jv_obj_get2(row, "source_instance")
                            ->integer;
                    const char *section =
                        jv_obj_get2(row, "source_section")->text;
                    long channel =
                        (long)jv_obj_get2(row, "source_channel")
                            ->integer;
                    NdpLane *lane = NULL;
                    for (k = 0; k < n_lanes; k++)
                        if (strcmp(lanes[k].chip, chip) == 0 &&
                            lanes[k].instance == instance &&
                            strcmp(lanes[k].section, section) == 0 &&
                            lanes[k].channel == channel)
                            lane = &lanes[k];
                    if (!lane) {
                        GROW(lanes, n_lanes, cap_lanes);
                        lane = &lanes[n_lanes++];
                        memset(lane, 0, sizeof *lane);
                        lane->chip = chip;
                        lane->instance = instance;
                        lane->section = section;
                        lane->channel = channel;
                    }
                    GROW(lane->rows, lane->n_rows, lane->cap_rows);
                    lane->rows[lane->n_rows++] = row;
                }
            }
    }
    /* sublane split per lane group: rebuild lanes as (group, chunk) */
    {
        NdpLane *split = NULL;
        size_t n_split = 0, cap_split = 0;
        for (i = 0; i < n_lanes; i++) {
            NdpLane *g = &lanes[i];
            /* sort rows by (step_start, step_end, unit_id) */
            for (j = 1; j < g->n_rows; j++) {
                const JVal *tmp = g->rows[j];
                long long ts = jv_obj_get2(tmp, "step_start")->integer;
                long long te = jv_obj_get2(tmp, "step_end")->integer;
                const char *tu = jv_obj_get2(tmp, "unit_id")->text;
                size_t b = j;
                while (b > 0) {
                    const JVal *p = g->rows[b - 1];
                    long long ps =
                        jv_obj_get2(p, "step_start")->integer;
                    long long pe = jv_obj_get2(p, "step_end")->integer;
                    const char *pu = jv_obj_get2(p, "unit_id")->text;
                    int before;
                    if (ps != ts)
                        before = ps < ts;
                    else if (pe != te)
                        before = pe < te;
                    else
                        before = strcmp(pu, tu) < 0;
                    if (before)
                        break;
                    g->rows[b] = g->rows[b - 1];
                    b--;
                }
                g->rows[b] = tmp;
            }
            {
                NdpLane *current = NULL;
                long chunk = 0;
                for (j = 0; j < g->n_rows; j++) {
                    const JVal *row = g->rows[j];
                    long long start =
                        jv_obj_get2(row, "step_start")->integer;
                    if (!current ||
                        start < jv_obj_get2(current
                                                ->rows[current->n_rows -
                                                       1],
                                            "step_end")
                                    ->integer) {
                        GROW(split, n_split, cap_split);
                        current = &split[n_split++];
                        memset(current, 0, sizeof *current);
                        current->chip = g->chip;
                        current->instance = g->instance;
                        current->section = g->section;
                        current->channel = g->channel;
                        current->chunk = chunk++;
                    }
                    GROW(current->rows, current->n_rows,
                         current->cap_rows);
                    current->rows[current->n_rows++] = row;
                }
            }
        }
        for (i = 0; i < n_lanes; i++)
            free(lanes[i].rows);
        free(lanes);
        lanes = split;
        n_lanes = n_split;
        cap_lanes = cap_split;
    }
    /* roles / primary / sounding */
    for (i = 0; i < n_lanes; i++) {
        NdpLane *lane = &lanes[i];
        int all_psg = 1;
        lane->sounding = 0;
        for (j = 0; j < lane->n_rows; j++) {
            const JVal *row = lane->rows[j];
            const char *uid = jv_obj_get2(row, "unit_id")->text;
            const BUnit *unit = ndp_find_unit(perf, uid);
            const char *target = NULL;
            size_t f;
            for (f = 0; f < n_tgt; f++)
                if (strcmp(tgt_ids[f], uid) == 0)
                    target = tgt_chips[f];
            if (!target || strcmp(target, "psg") != 0)
                all_psg = 0;
            lane->sounding += jv_obj_get2(row, "step_end")->integer -
                              jv_obj_get2(row, "step_start")->integer;
            if (unit) {
                int dup = 0;
                for (k = 0; k < lane->n_roles; k++)
                    if (strcmp(lane->roles[k], unit->role) == 0)
                        dup = 1;
                if (!dup) {
                    GROW(lane->roles, lane->n_roles, lane->cap_roles);
                    lane->roles[lane->n_roles++] = xstrdup(unit->role);
                }
            }
        }
        lane->primary = all_psg;
    }
    {
        NdpLane **tone = NULL, **noise = NULL;
        size_t n_tone = 0, cap_tone = 0, n_noise = 0, cap_noise = 0;
        long long total_frames;
        long timebase;
        int has_loop = 0;
        long long loop_frame = 0;
        NdpLane **primary = NULL, **others = NULL;
        size_t n_primary = 0, cap_primary = 0, n_others = 0,
               cap_others = 0;
        NdpLane **assignment = NULL, **omitted = NULL;
        size_t n_assign = 0, n_omit = 0;
        char ***track_tokens = NULL;
        size_t *track_counts = NULL;
        int *track_pending = NULL;
        NdpHit *hits = NULL;
        size_t n_hits = 0, cap_hits = 0;
        NdpHit *merged = NULL;
        size_t n_merged = 0, cap_merged = 0;
        NdpHit *noise_omitted = NULL;
        size_t n_noise_omit = 0, cap_noise_omit = 0;
        /* voices: parallel arrays */
        long *v_period = NULL, *v_volume = NULL, *v_duration = NULL;
        char *v_letter = NULL;
        size_t n_voices = 0, cap_voices = 0;
        JVal *approximations = jv_array();
        char **rtok_text = NULL;    /* rhythm token strings */
        long long *rtok_start = NULL, *rtok_stop = NULL;
        char *rtok_letter = NULL;
        size_t n_rtok = 0, cap_rtok = 0;
        char **lines = NULL;
        size_t n_lines = 0, cap_lines = 0;
        long phrase_folds = 0;
        JVal *report = NULL;
        for (i = 0; i < n_lanes; i++) {
            int is_noise = strcmp(lanes[i].section, "noise") == 0;
            for (k = 0; k < lanes[i].n_roles; k++)
                if (strcmp(lanes[i].roles[k], "noise") == 0)
                    is_noise = 1;
            if (is_noise) {
                GROW(noise, n_noise, cap_noise);
                noise[n_noise++] = &lanes[i];
            } else {
                GROW(tone, n_tone, cap_tone);
                tone[n_tone++] = &lanes[i];
            }
        }
        if (!n_tone && !n_noise) {
            jv_free(approximations);
            free(tone);
            free(noise);
            rc = 1;
            goto cleanup;
        }
        total_frames = ndp_frames(end_step, tempo);
        if (total_frames <= 0) {
            jv_free(approximations);
            free(tone);
            free(noise);
            rc = 1;
            goto cleanup;
        }
        timebase = (long)nearbyint(3600.0 / (double)tempo);
        if (timebase < 1)
            timebase = 1;
        if (perf->has_song_loop && perf->song_loop_sample) {
            long long candidate =
                (long long)nearbyint(perf->song_loop_sample / 735.0);
            if (0 < candidate && candidate < total_frames) {
                has_loop = 1;
                loop_frame = candidate;
            }
        }
        for (i = 0; i < n_tone; i++) {
            if (tone[i]->primary) {
                GROW(primary, n_primary, cap_primary);
                primary[n_primary++] = tone[i];
            } else {
                GROW(others, n_others, cap_others);
                others[n_others++] = tone[i];
            }
        }
        /* primary sort: (instance, channel, chunk) */
        for (i = 1; i < n_primary; i++) {
            NdpLane *tmp = primary[i];
            size_t b = i;
            while (b > 0) {
                NdpLane *p = primary[b - 1];
                int before;
                if (p->instance != tmp->instance)
                    before = p->instance < tmp->instance;
                else if (p->channel != tmp->channel)
                    before = p->channel < tmp->channel;
                else
                    before = p->chunk <= tmp->chunk;
                if (before)
                    break;
                primary[b] = primary[b - 1];
                b--;
            }
            primary[b] = tmp;
        }
        /* others sort: (-sounding, key, chunk) */
        for (i = 1; i < n_others; i++) {
            NdpLane *tmp = others[i];
            size_t b = i;
            while (b > 0) {
                NdpLane *p = others[b - 1];
                int cmp = 0;
                if (p->sounding != tmp->sounding)
                    cmp = p->sounding > tmp->sounding ? -1 : 1;
                if (!cmp)
                    cmp = strcmp(p->chip, tmp->chip);
                if (!cmp && p->instance != tmp->instance)
                    cmp = p->instance < tmp->instance ? -1 : 1;
                if (!cmp)
                    cmp = strcmp(p->section, tmp->section);
                if (!cmp && p->channel != tmp->channel)
                    cmp = p->channel < tmp->channel ? -1 : 1;
                if (!cmp && p->chunk != tmp->chunk)
                    cmp = p->chunk < tmp->chunk ? -1 : 1;
                if (cmp <= 0)
                    break;
                others[b] = others[b - 1];
                b--;
            }
            others[b] = tmp;
        }
        assignment = xmalloc((n_primary + n_others + 1) *
                             sizeof *assignment);
        omitted = xmalloc((n_primary + n_others + 1) *
                          sizeof *omitted);
        for (i = 0; i < n_primary + n_others; i++) {
            NdpLane *lane = i < n_primary ? primary[i]
                                          : others[i - n_primary];
            if (n_assign < 3)
                assignment[n_assign++] = lane;
            else
                omitted[n_omit++] = lane;
        }
        track_tokens = calloc(n_assign ? n_assign : 1,
                              sizeof *track_tokens);
        track_pending = calloc(n_assign ? n_assign : 1,
                               sizeof *track_pending);
        {
            track_counts = calloc(n_assign ? n_assign : 1,
                                  sizeof *track_counts);
            for (i = 0; i < n_assign; i++) {
                int pending = 0;
                track_tokens[i] = ndp_tone_lane(
                    assignment[i], tempo, timebase, total_frames,
                    has_loop, loop_frame, &track_counts[i], &pending);
                track_pending[i] = pending;
            }
        }
        /* noise lanes sort: (not primary, key, chunk) */
        for (i = 1; i < n_noise; i++) {
            NdpLane *tmp = noise[i];
            size_t b = i;
            while (b > 0) {
                NdpLane *p = noise[b - 1];
                int cmp = 0;
                if ((p->primary ? 0 : 1) != (tmp->primary ? 0 : 1))
                    cmp = (p->primary ? 0 : 1) < (tmp->primary ? 0 : 1)
                              ? -1
                              : 1;
                if (!cmp)
                    cmp = strcmp(p->chip, tmp->chip);
                if (!cmp && p->instance != tmp->instance)
                    cmp = p->instance < tmp->instance ? -1 : 1;
                if (!cmp)
                    cmp = strcmp(p->section, tmp->section);
                if (!cmp && p->channel != tmp->channel)
                    cmp = p->channel < tmp->channel ? -1 : 1;
                if (!cmp && p->chunk != tmp->chunk)
                    cmp = p->chunk < tmp->chunk ? -1 : 1;
                if (cmp <= 0)
                    break;
                noise[b] = noise[b - 1];
                b--;
            }
            noise[b] = tmp;
        }
        for (i = 0; i < n_noise; i++) {
            NdpLane *lane = noise[i];
            for (j = 0; j < lane->n_rows; j++) {
                const JVal *row = lane->rows[j];
                long long start = ndp_frames(
                    jv_obj_get2(row, "step_start")->integer, tempo);
                long long stop = ndp_frames(
                    jv_obj_get2(row, "step_end")->integer, tempo);
                const BUnit *unit;
                NdpHit *hit;
                if (stop <= start)
                    continue;
                unit = ndp_find_unit(
                    perf, jv_obj_get2(row, "unit_id")->text);
                GROW(hits, n_hits, cap_hits);
                hit = &hits[n_hits++];
                memset(hit, 0, sizeof *hit);
                hit->start = start;
                hit->stop = stop;
                hit->volume = 15;
                hit->lane = lane;
                if (unit) {
                    long period;
                    if (ndp_noise_period(perf, unit, &period)) {
                        hit->has_period = 1;
                        hit->period = period;
                    }
                    if (unit->n_volume) {
                        const JVal *v = unit->volume[0].value;
                        if (v->kind == JV_INT || v->kind == JV_DOUBLE) {
                            long vol = v->kind == JV_INT
                                           ? (long)v->integer
                                           : (long)nearbyint(v->number);
                            if (vol < 0)
                                vol = 0;
                            if (vol > 15)
                                vol = 15;
                            hit->volume = vol;
                        } else {
                            /* Python round() on a tuple: TypeError
                             * (3.12 message text) */
                            *err_type_out = xstrdup("TypeError");
                            bp_fail(err,
                                    "type tuple doesn't define "
                                    "__round__ method",
                                    jv_object(), 0);
                            jv_free(approximations);
                            free(tone);
                            free(noise);
                            free(primary);
                            free(others);
                            free(assignment);
                            free(omitted);
                            free(hits);
                            goto cleanup;
                        }
                    }
                }
            }
        }
        /* hits sort by (start, stop), stable */
        for (i = 1; i < n_hits; i++) {
            NdpHit tmp = hits[i];
            size_t b = i;
            while (b > 0) {
                NdpHit *p = &hits[b - 1];
                if (p->start < tmp.start ||
                    (p->start == tmp.start && p->stop <= tmp.stop))
                    break;
                hits[b] = hits[b - 1];
                b--;
            }
            hits[b] = tmp;
        }
        {
            long long cursor = 0;
            for (i = 0; i < n_hits; i++) {
                NdpHit hit = hits[i];
                if (hit.start < cursor)
                    hit.start = cursor;
                if (hit.stop > hit.start) {
                    GROW(merged, n_merged, cap_merged);
                    merged[n_merged++] = hit;
                    cursor = hit.stop;
                } else {
                    GROW(noise_omitted, n_noise_omit, cap_noise_omit);
                    noise_omitted[n_noise_omit++] = hit;
                }
            }
        }
        {
            long *known = NULL;
            size_t n_known = 0, cap_known = 0;
            long fallback = 16;
            for (i = 0; i < n_merged; i++)
                if (merged[i].has_period) {
                    int dup = 0;
                    for (k = 0; k < n_known; k++)
                        if (known[k] == merged[i].period)
                            dup = 1;
                    if (!dup) {
                        GROW(known, n_known, cap_known);
                        known[n_known++] = merged[i].period;
                    }
                }
            for (i = 1; i < n_known; i++) {
                long tmp = known[i];
                size_t b = i;
                while (b > 0 && known[b - 1] > tmp) {
                    known[b] = known[b - 1];
                    b--;
                }
                known[b] = tmp;
            }
            if (n_known)
                fallback = known[n_known / 2];
            free(known);
            for (i = 0; i < n_merged; i++) {
                long period = merged[i].period;
                long volume = merged[i].volume;
                long long duration = merged[i].stop - merged[i].start;
                long key_p, key_v, key_d;
                int vindex = -1;
                if (!merged[i].has_period) {
                    JVal *approx = jv_object();
                    period = fallback;
                    jv_set(approx, "kind",
                           jv_string("noise_period_unknown"));
                    jv_set(approx, "step_frame",
                           jv_int(merged[i].start));
                    jv_set(approx, "fallback_period", jv_int(period));
                    jv_push(approximations, approx);
                }
                if (duration > 24)
                    duration = 24;
                key_p = period;
                key_v = volume;
                key_d = (long)duration;
                for (k = 0; k < n_voices; k++)
                    if (v_period[k] == key_p && v_volume[k] == key_v &&
                        v_duration[k] == key_d)
                        vindex = (int)k;
                if (vindex < 0) {
                    if (n_voices >= 22) {
                        long best = -1;
                        long bd0 = 0, bd1 = 0, bd2 = 0;
                        for (k = 0; k < n_voices; k++) {
                            long d0 = labs(v_period[k] - key_p);
                            long d1 = labs(v_volume[k] - key_v);
                            long d2 = labs(v_duration[k] - key_d);
                            if (best < 0 || d0 < bd0 ||
                                (d0 == bd0 &&
                                 (d1 < bd1 ||
                                  (d1 == bd1 && d2 < bd2)))) {
                                best = (long)k;
                                bd0 = d0;
                                bd1 = d1;
                                bd2 = d2;
                            }
                        }
                        {
                            JVal *approx = jv_object();
                            JVal *wanted = jv_array();
                            JVal *used = jv_array();
                            jv_push(wanted, jv_int(key_p));
                            jv_push(wanted, jv_int(key_v));
                            jv_push(wanted, jv_int(key_d));
                            jv_push(used, jv_int(v_period[best]));
                            jv_push(used, jv_int(v_volume[best]));
                            jv_push(used, jv_int(v_duration[best]));
                            jv_set(approx, "kind",
                                   jv_string("rhythm_voice_folded"));
                            jv_set(approx, "wanted", wanted);
                            jv_set(approx, "used", used);
                            jv_push(approximations, approx);
                        }
                        vindex = (int)best;
                    } else {
                        GROW(v_period, n_voices, cap_voices);
                        v_volume = xrealloc(v_volume,
                                            cap_voices *
                                                sizeof *v_volume);
                        v_duration = xrealloc(v_duration,
                                              cap_voices *
                                                  sizeof *v_duration);
                        v_letter = xrealloc(v_letter,
                                            cap_voices *
                                                sizeof *v_letter);
                        v_period[n_voices] = key_p;
                        v_volume[n_voices] = key_v;
                        v_duration[n_voices] = key_d;
                        v_letter[n_voices] = NDP_LETTERS[n_voices];
                        vindex = (int)n_voices;
                        n_voices++;
                    }
                }
                GROW(rtok_text, n_rtok, cap_rtok);
                rtok_start = xrealloc(rtok_start,
                                      cap_rtok * sizeof *rtok_start);
                rtok_stop = xrealloc(rtok_stop,
                                     cap_rtok * sizeof *rtok_stop);
                rtok_letter = xrealloc(rtok_letter,
                                       cap_rtok * sizeof *rtok_letter);
                rtok_text[n_rtok] = NULL;
                rtok_start[n_rtok] = merged[i].start;
                rtok_stop[n_rtok] = merged[i].stop;
                rtok_letter[n_rtok] = v_letter[vindex];
                n_rtok++;
            }
        }
        /* header lines */
        {
            StrBuf line;
            sb_init(&line);
            sb_puts(&line, "; Editable NDP blueprint: dynamics and "
                           "synthesis controls are omitted.");
            GROW(lines, n_lines, cap_lines);
            lines[n_lines++] = line.buf ? line.buf : xstrdup("");
            GROW(lines, n_lines, cap_lines);
            lines[n_lines++] = xstrdup(
                "; NDP (PSG Driver for MSX) and its MML format are by "
                "naruto; see https://ndp.squares.net/");
            GROW(lines, n_lines, cap_lines);
            lines[n_lines++] = xstrdup(
                "; All source volume commands and instrument "
                "definitions are removed.");
            GROW(lines, n_lines, cap_lines);
            lines[n_lines++] = xstrdup(
                "; Audition defaults only: fixed v15 on every track; "
                "edit freely.");
            GROW(lines, n_lines, cap_lines);
            lines[n_lines++] = xstrdup(
                "; Note lengths are frame-exact for NDP (60 fps); "
                "steps match the blueprint score pages.");
            GROW(lines, n_lines, cap_lines);
            lines[n_lines++] = xstrdup(
                "; Source timbres are documentary only; no source "
                "instrument selections are restored.");
            sb_init(&line);
            sb_printf(&line,
                      "; Source duration %lld samples; projected "
                      "duration %lld frames.",
                      perf->end_sample, total_frames);
            GROW(lines, n_lines, cap_lines);
            lines[n_lines++] = line.buf ? line.buf : xstrdup("");
            if (3600 % tempo) {
                sb_init(&line);
                sb_printf(&line,
                          "; #TIMEBASE %ld frames per quarter note "
                          "approximates tempo %ld (effective %.1f); "
                          "lengths stay frame-exact via %% ties.",
                          timebase, tempo, 3600.0 / (double)timebase);
                GROW(lines, n_lines, cap_lines);
                lines[n_lines++] = line.buf ? line.buf : xstrdup("");
            }
            if (has_loop) {
                sb_init(&line);
                sb_printf(&line,
                          "; Song loop starts at frame %lld; @L marks "
                          "it in each rendered track.",
                          loop_frame);
                GROW(lines, n_lines, cap_lines);
                lines[n_lines++] = line.buf ? line.buf : xstrdup("");
            }
            for (i = 0; i < n_assign; i++) {
                NdpLane *lane = assignment[i];
                char *chip_up = upper_dup(lane->chip);
                sb_init(&line);
                sb_printf(&line,
                          "; Track %zu: source %s #%ld / %s ch %ld%s; "
                          "score notes %zu.",
                          i + 1, chip_up, lane->instance + 1,
                          lane->section, lane->channel + 1,
                          lane->primary ? "" : " (folded into a free "
                                               "track)",
                          lane->n_rows);
                free(chip_up);
                GROW(lines, n_lines, cap_lines);
                lines[n_lines++] = line.buf ? line.buf : xstrdup("");
            }
            for (i = 0; i < n_omit; i++) {
                NdpLane *lane = omitted[i];
                char *chip_up = upper_dup(lane->chip);
                sb_init(&line);
                sb_printf(&line,
                          "; Omitted lane (no free NDP track): %s #%ld "
                          "/ %s ch %ld.",
                          chip_up, lane->instance + 1, lane->section,
                          lane->channel + 1);
                free(chip_up);
                GROW(lines, n_lines, cap_lines);
                lines[n_lines++] = line.buf ? line.buf : xstrdup("");
            }
            for (i = 0; i < n_noise; i++) {
                NdpLane *lane = noise[i];
                char *chip_up = upper_dup(lane->chip);
                sb_init(&line);
                sb_printf(&line,
                          "; Rhythm track R: source %s #%ld / %s ch "
                          "%ld noise.",
                          chip_up, lane->instance + 1, lane->section,
                          lane->channel + 1);
                free(chip_up);
                GROW(lines, n_lines, cap_lines);
                lines[n_lines++] = line.buf ? line.buf : xstrdup("");
            }
            if (n_noise_omit) {
                sb_init(&line);
                sb_printf(&line,
                          "; Noise hits lost to an earlier overlapping "
                          "lane: %zu.",
                          n_noise_omit);
                GROW(lines, n_lines, cap_lines);
                lines[n_lines++] = line.buf ? line.buf : xstrdup("");
            }
            for (i = 0; i < n_unmapped && i < 8; i++) {
                const JVal *row = unmapped[i];
                JVal *obj = jv_object();
                char *js;
                sb_init(&line);
                jv_set(obj, "unit_id",
                       jv_clone(jv_obj_get2(row, "unit_id")));
                jv_set(obj, "source_chip",
                       jv_clone(jv_obj_get2(row, "source_chip")));
                js = py_json_sorted_dumps(obj, 0);
                jv_free(obj);
                sb_puts(&line, "; Unmapped percussion: ");
                sb_puts(&line, js);
                free(js);
                GROW(lines, n_lines, cap_lines);
                lines[n_lines++] = line.buf ? line.buf : xstrdup("");
            }
            if (n_unmapped > 8) {
                sb_init(&line);
                sb_printf(&line, "; Unmapped percussion: %zu more "
                                 "events.",
                          n_unmapped - 8);
                GROW(lines, n_lines, cap_lines);
                lines[n_lines++] = line.buf ? line.buf : xstrdup("");
            }
            /* documented voices used by allocations */
            {
                /* documented: voice_id -> voice object (first wins) */
                char **doc_ids = NULL;
                const JVal **doc_voices = NULL;
                size_t n_doc = 0, cap_doc = 0;
                char **used = NULL;
                size_t n_used = 0, cap_used = 0;
                for (i = 0; i < n_pages; i++) {
                    const JVal *dv = jv_obj_get2(pages[i].report,
                                                 "documented_voices");
                    const JVal *allocs = jv_obj_get2(pages[i].report,
                                                     "allocations");
                    if (dv)
                        for (j = 0; j < dv->n; j++) {
                            const JVal *voice = dv->items[j];
                            const char *vid =
                                jv_obj_get2(voice, "voice_id")->text;
                            int found = 0;
                            for (k = 0; k < n_doc; k++)
                                if (strcmp(doc_ids[k], vid) == 0)
                                    found = 1;
                            if (!found) {
                                GROW(doc_ids, n_doc, cap_doc);
                                doc_voices = xrealloc(
                                    doc_voices,
                                    cap_doc * sizeof *doc_voices);
                                doc_ids[n_doc] = (char *)vid;
                                doc_voices[n_doc] = voice;
                                n_doc++;
                            }
                        }
                    if (allocs)
                        for (j = 0; j < allocs->n; j++) {
                            const JVal *ids = jv_obj_get2(
                                allocs->items[j], "voice_ids");
                            if (ids)
                                for (k = 0; k < ids->n; k++) {
                                    const char *vid =
                                        ids->items[k]->text;
                                    int found = 0;
                                    size_t f;
                                    for (f = 0; f < n_used; f++)
                                        if (strcmp(used[f], vid) == 0)
                                            found = 1;
                                    if (!found) {
                                        GROW(used, n_used, cap_used);
                                        used[n_used++] = (char *)vid;
                                    }
                                }
                        }
                }
                /* intersection sorted */
                for (i = 1; i < n_used; i++) {
                    char *tmp = used[i];
                    size_t b = i;
                    while (b > 0 && strcmp(used[b - 1], tmp) > 0) {
                        used[b] = used[b - 1];
                        b--;
                    }
                    used[b] = tmp;
                }
                for (i = 0; i < n_used; i++) {
                    const JVal *voice = NULL;
                    const JVal *params;
                    char *js, *desc;
                    StrBuf d;
                    char **wrapped;
                    size_t n_wrapped = 0, w;
                    for (k = 0; k < n_doc; k++)
                        if (strcmp(doc_ids[k], used[i]) == 0)
                            voice = doc_voices[k];
                    if (!voice)
                        continue;
                    sb_init(&line);
                    sb_printf(&line, "; Timbre: source voice %s",
                              used[i]);
                    GROW(lines, n_lines, cap_lines);
                    lines[n_lines++] = line.buf ? line.buf : xstrdup("");
                    params = jv_obj_get2(voice, "parameters");
                    js = py_json_sorted_dumps(
                        params ? params : jv_object(), 0);
                    if (!params)
                        free(js), js = NULL;
                    sb_init(&d);
                    sb_puts(&d, "Voice parameters: ");
                    if (js) {
                        sb_puts(&d, js);
                        free(js);
                    } else
                        sb_puts(&d, "{}");
                    desc = d.buf ? d.buf : xstrdup("");
                    wrapped = textwrap_wrap(desc, 106, &n_wrapped);
                    free(desc);
                    for (w = 0; w < n_wrapped; w++) {
                        sb_init(&line);
                        sb_puts(&line, "; ");
                        sb_puts(&line, wrapped[w]);
                        GROW(lines, n_lines, cap_lines);
                        lines[n_lines++] =
                            line.buf ? line.buf : xstrdup("");
                        free(wrapped[w]);
                    }
                    free(wrapped);
                }
                free(doc_ids);
                free(doc_voices);
                free(used);
            }
            sb_init(&line);
            sb_printf(&line, "#TIMEBASE %ld", timebase);
            GROW(lines, n_lines, cap_lines);
            lines[n_lines++] = line.buf ? line.buf : xstrdup("");
            /* voice definitions sorted by letter */
            {
                size_t *order = xmalloc((n_voices ? n_voices : 1) *
                                        sizeof *order);
                for (i = 0; i < n_voices; i++)
                    order[i] = i;
                for (i = 1; i < n_voices; i++) {
                    size_t tmp = order[i], b = i;
                    while (b > 0 &&
                           v_letter[order[b - 1]] > v_letter[tmp]) {
                        order[b] = order[b - 1];
                        b--;
                    }
                    order[b] = tmp;
                }
                for (i = 0; i < n_voices; i++) {
                    size_t vi = order[i];
                    long d;
                    sb_init(&line);
                    sb_printf(&line, "@R:%c=*2 N%ld V%ld",
                              v_letter[vi], v_period[vi],
                              v_volume[vi]);
                    for (d = 1; d < v_duration[vi]; d++)
                        sb_puts(&line, " /");
                    GROW(lines, n_lines, cap_lines);
                    lines[n_lines++] = line.buf ? line.buf : xstrdup("");
                }
                free(order);
            }
        }
        /* tone track sections */
        for (i = 0; i < n_assign; i++) {
            BpError ferr;
            char **atoms;
            size_t n_atoms = 0;
            long applied = 0;
            char label[32];
            bp_error_init(&ferr);
            atoms = ndp_fold_tokens(track_tokens[i], track_counts[i],
                                    &n_atoms, &applied, &ferr);
            if (!atoms) {
                *err_type_out = xstrdup("ValueError");
                bp_fail(err, ferr.message ? ferr.message : "fold failed",
                        jv_object(), 0);
                bp_error_free(&ferr);
                jv_free(approximations);
                strv_free(lines, n_lines);
                free(tone);
                free(noise);
                free(primary);
                free(others);
                free(assignment);
                free(omitted);
                free(hits);
                free(merged);
                free(noise_omitted);
                free(v_period);
                free(v_volume);
                free(v_duration);
                free(v_letter);
                free(rtok_text);
                free(rtok_start);
                free(rtok_stop);
                free(rtok_letter);
                for (j = 0; j < n_assign; j++)
                    strv_free(track_tokens[j], track_counts[j]);
                free(track_tokens);
                free(track_counts);
                free(track_pending);
                goto cleanup;
            }
            phrase_folds += applied;
            snprintf(label, sizeof label, "%zu", i + 1);
            ndp_track_section(&lines, &n_lines, &cap_lines, label,
                              "v15", atoms, n_atoms, total_frames);
            strv_free(atoms, n_atoms);
            bp_error_free(&ferr);
        }
        report = jv_object();
        jv_set(report, "status", jv_string("success"));
        jv_set(report, "tempo", jv_int(tempo));
        jv_set(report, "timebase_frames", jv_int(timebase));
        jv_set(report, "total_frames", jv_int(total_frames));
        if (has_loop)
            jv_set(report, "loop_frame", jv_int(loop_frame));
        else
            jv_set(report, "loop_frame", jv_null());
        {
            JVal *unplaced = jv_array();
            for (i = 0; i < n_assign; i++)
                if (track_pending[i])
                    jv_push(unplaced, jv_int((long long)i + 1));
            jv_set(report, "loop_unplaced_tracks", unplaced);
        }
        jv_set(report, "phrase_repeat_folds", jv_int(phrase_folds));
        {
            JVal *tracks_obj = jv_object();
            for (i = 0; i < n_assign; i++) {
                char key[32];
                JVal *entry = jv_object();
                NdpLane *lane = assignment[i];
                snprintf(key, sizeof key, "%zu", i + 1);
                jv_set(entry, "source_chip", jv_string(lane->chip));
                jv_set(entry, "source_instance",
                       jv_int(lane->instance));
                jv_set(entry, "source_section",
                       jv_string(lane->section));
                jv_set(entry, "source_channel", jv_int(lane->channel));
                jv_set(entry, "chunk", jv_int(lane->chunk));
                jv_set(entry, "folded", jv_bool(!lane->primary));
                jv_set(tracks_obj, key, entry);
            }
            jv_set(report, "tracks", tracks_obj);
        }
        {
            JVal *omit_arr = jv_array();
            for (i = 0; i < n_omit; i++) {
                JVal *entry = jv_object();
                NdpLane *lane = omitted[i];
                jv_set(entry, "source_chip", jv_string(lane->chip));
                jv_set(entry, "source_instance",
                       jv_int(lane->instance));
                jv_set(entry, "source_section",
                       jv_string(lane->section));
                jv_set(entry, "source_channel", jv_int(lane->channel));
                jv_set(entry, "chunk", jv_int(lane->chunk));
                jv_push(omit_arr, entry);
            }
            jv_set(report, "omitted_lanes", omit_arr);
        }
        {
            JVal *voices_arr = jv_array();
            size_t *order = xmalloc((n_voices ? n_voices : 1) *
                                    sizeof *order);
            for (i = 0; i < n_voices; i++)
                order[i] = i;
            for (i = 1; i < n_voices; i++) {
                size_t tmp = order[i], b = i;
                while (b > 0 && v_letter[order[b - 1]] > v_letter[tmp]) {
                    order[b] = order[b - 1];
                    b--;
                }
                order[b] = tmp;
            }
            for (i = 0; i < n_voices; i++) {
                size_t vi = order[i];
                JVal *entry = jv_object();
                char lb[2] = {v_letter[vi], 0};
                jv_set(entry, "letter", jv_string(lb));
                jv_set(entry, "period", jv_int(v_period[vi]));
                jv_set(entry, "volume", jv_int(v_volume[vi]));
                jv_set(entry, "frames", jv_int(v_duration[vi]));
                jv_push(voices_arr, entry);
            }
            free(order);
            jv_set(report, "rhythm_voices", voices_arr);
        }
        jv_set(report, "rhythm_hits", jv_int((long long)n_merged));
        jv_set(report, "noise_hits_omitted",
               jv_int((long long)n_noise_omit));
        jv_set(report, "unmapped_percussion",
               jv_int((long long)n_unmapped));
        jv_set(report, "approximations", approximations);
        jv_set(report, "volume_policy",
               jv_string("source_volume_commands_removed; fixed "
                         "audition volume only"));
        jv_set(report, "timbre_policy",
               jv_string("all source timbres documentary only; fixed "
                         "audition defaults are target-only"));
        /* rhythm tokens text */
        if (n_rtok) {
            char **tokens = NULL;
            size_t n_tokens = 0, cap_tokens = 0;
            long long cursor = 0;
            for (i = 0; i < n_rtok; i++) {
                if (rtok_start[i] > cursor) {
                    char *spell = ndp_spell(rtok_start[i] - cursor,
                                            timebase);
                    StrBuf tok;
                    sb_init(&tok);
                    sb_putc(&tok, 'r');
                    sb_puts(&tok, spell);
                    free(spell);
                    GROW(tokens, n_tokens, cap_tokens);
                    tokens[n_tokens++] = tok.buf ? tok.buf : xstrdup("");
                }
                {
                    char *spell = ndp_spell(rtok_stop[i] -
                                                rtok_start[i],
                                            timebase);
                    StrBuf tok;
                    sb_init(&tok);
                    sb_putc(&tok, rtok_letter[i]);
                    sb_puts(&tok, spell);
                    free(spell);
                    GROW(tokens, n_tokens, cap_tokens);
                    tokens[n_tokens++] = tok.buf ? tok.buf : xstrdup("");
                }
                cursor = rtok_stop[i];
            }
            if (cursor < total_frames) {
                char *spell = ndp_spell(total_frames - cursor,
                                        timebase);
                StrBuf tok;
                sb_init(&tok);
                sb_putc(&tok, 'r');
                sb_puts(&tok, spell);
                free(spell);
                GROW(tokens, n_tokens, cap_tokens);
                tokens[n_tokens++] = tok.buf ? tok.buf : xstrdup("");
            }
            {
                BpError ferr;
                char **atoms;
                size_t n_atoms = 0;
                long applied = 0;
                bp_error_init(&ferr);
                atoms = ndp_fold_tokens(tokens, n_tokens, &n_atoms,
                                        &applied, &ferr);
                if (!atoms) {
                    bp_error_free(&ferr);
                    strv_free(tokens, n_tokens);
                    jv_free(report);
                    free(tone);
                    free(noise);
                    free(primary);
                    free(others);
                    free(assignment);
                    free(omitted);
                    free(hits);
                    free(merged);
                    free(noise_omitted);
                    free(v_period);
                    free(v_volume);
                    free(v_duration);
                    free(v_letter);
                    strv_free(lines, n_lines);
                    free(rtok_text);
                    free(rtok_start);
                    free(rtok_stop);
                    free(rtok_letter);
                    goto cleanup;
                }
                phrase_folds += applied;
                /* phrase_repeat_folds was set before rhythm folds in
                 * the report above; fix the value in place */
                jv_set(report, "phrase_repeat_folds",
                       jv_int(phrase_folds));
                ndp_track_section(&lines, &n_lines, &cap_lines, "R", "",
                                  atoms, n_atoms, total_frames);
                strv_free(atoms, n_atoms);
                bp_error_free(&ferr);
            }
            strv_free(tokens, n_tokens);
        }
        /* tone track sections (need token counts) */
        /* NOTE: counts were tracked via ndp_counts (see below). */
        *report_out = report;
        {
            StrBuf text;
            sb_init(&text);
            for (i = 0; i < n_lines; i++) {
                sb_puts(&text, lines[i]);
                sb_putc(&text, '\n');
            }
            *text_out = text.buf ? text.buf : xstrdup("");
        }
        strv_free(lines, n_lines);
        free(tone);
        free(noise);
        free(primary);
        free(others);
        free(assignment);
        free(omitted);
        free(hits);
        free(merged);
        free(noise_omitted);
        free(v_period);
        free(v_volume);
        free(v_duration);
        free(v_letter);
        free(rtok_text);
        free(rtok_start);
        free(rtok_stop);
        free(rtok_letter);
        for (i = 0; i < n_assign; i++)
            strv_free(track_tokens[i], track_counts[i]);
        free(track_tokens);
        free(track_counts);
        free(track_pending);
        rc = 0;
        goto cleanup;
    }
cleanup:
    for (i = 0; i < n_tgt; i++) {
        free(tgt_ids[i]);
        free(tgt_chips[i]);
    }
    free(tgt_ids);
    free(tgt_chips);
    for (i = 0; i < n_lanes; i++) {
        free(lanes[i].rows);
        strv_free(lanes[i].roles, lanes[i].n_roles);
    }
    free(lanes);
    free(unmapped);
    return rc;
}

/* ---------------------------------------------------------------- */
/* write_blueprint + blueprint_stage.                               */
/* ---------------------------------------------------------------- */

typedef struct {
    char **paths;
    char **hashes;
    size_t n, cap;
} OwnedMap;

static const char *owned_get(const OwnedMap *map, const char *path)
{
    size_t i;
    for (i = 0; i < map->n; i++)
        if (strcmp(map->paths[i], path) == 0)
            return map->hashes[i];
    return NULL;
}

static void owned_put(OwnedMap *map, const char *path, const char *hash)
{
    GROW(map->paths, map->n, map->cap);
    map->hashes = xrealloc(map->hashes, map->cap * sizeof *map->hashes);
    map->paths[map->n] = xstrdup(path);
    map->hashes[map->n] = xstrdup(hash);
    map->n++;
}

static void owned_free(OwnedMap *map)
{
    size_t i;
    for (i = 0; i < map->n; i++) {
        free(map->paths[i]);
        free(map->hashes[i]);
    }
    free(map->paths);
    free(map->hashes);
    memset(map, 0, sizeof *map);
}

static int hex64_ok(const char *s)
{
    size_t i;
    if (!s || strlen(s) != 64)
        return 0;
    for (i = 0; i < 64; i++)
        if (!isxdigit((unsigned char)s[i]) ||
            (s[i] >= 'A' && s[i] <= 'F'))
            return 0;
    return 1;
}

/* Validate one previous-artifact list; appends owned entries and
 * the retained JVal list.  Returns 1 when any item is invalid. */
static int prev_list_valid(const JVal *list, const char *root,
                           const char *subdir, const char *stem,
                           const char *suffix, OwnedMap *owned,
                           JVal **retained_out)
{
    JVal *retained = jv_array();
    size_t i;
    int invalid = 0;
    if (list && list->kind == JV_ARRAY)
        for (i = 0; i < list->n; i++) {
            const JVal *item = list->items[i];
            const JVal *path_v = jv_obj_get2(item, "path");
            const JVal *sha_v = jv_obj_get2(item, "sha256");
            const char *path, *slash, *name;
            char parent[4096];
            char expected[4096];
            int name_ok = 0;
            if (!path_v || path_v->kind != JV_STRING || !sha_v ||
                sha_v->kind != JV_STRING) {
                invalid = 1;
                break;
            }
            path = path_v->text;
            if (path[0] != '/' || !hex64_ok(sha_v->text)) {
                invalid = 1;
                break;
            }
            slash = strrchr(path, '/');
            if (!slash) {
                invalid = 1;
                break;
            }
            name = slash + 1;
            snprintf(parent, sizeof parent, "%.*s",
                     (int)(slash - path), path);
            snprintf(expected, sizeof expected, "%s/%s", root, subdir);
            if (strcmp(parent, expected) != 0) {
                invalid = 1;
                break;
            }
            {
                char plain[1200];
                snprintf(plain, sizeof plain, "%s.%s", stem, suffix);
                if (strcmp(name, plain) == 0)
                    name_ok = 1;
                else {
                    /* stem.partNN.suffix with NN >= 2, >= 2 digits */
                    size_t sl = strlen(stem);
                    if (strncmp(name, stem, sl) == 0 &&
                        strncmp(name + sl, ".part", 5) == 0) {
                        const char *d = name + sl + 5;
                        long value = 0;
                        int digits = 0;
                        while (isdigit((unsigned char)*d)) {
                            value = value * 10 + (*d - '0');
                            digits++;
                            d++;
                        }
                        if (digits >= 2 && value >= 2 && *d == '.' &&
                            strcmp(d + 1, suffix) == 0)
                            name_ok = 1;
                    }
                }
            }
            if (!name_ok) {
                invalid = 1;
                break;
            }
            owned_put(owned, path, sha_v->text);
            jv_push(retained, jv_clone(item));
        }
    *retained_out = retained;
    return invalid;
}

static char *file_sha256(const char *path)
{
    size_t len = 0;
    char *data = read_file_bytes(path, &len);
    char hex[65];
    if (!data)
        return NULL;
    sha256_hex(data, len, hex);
    free(data);
    return xstrdup(hex);
}

/* jd_obj_to_jv is shared from bperf.c (declared in bperf.h). */

int blueprint_stage(const Plan *plan, const BPerf *source,
                    const char *outdir, const char *stem,
                    JVal **report_out)
{
    char *root;
    BPerf *perf;
    int own_perf = 0;
    JVal *timing_report = NULL;
    int timing_enabled = 0;
    long render_tempo = 75;
    BpError err;
    char *report_path = NULL;
    JVal *initial = NULL;   /* {status blocked, source_sha256} */
    JVal *retained = NULL;  /* initial + previous ownership keys */
    JVal *prev = NULL;
    OwnedMap owned;
    int invalid_ownership = 0;
    JVal *prev_files = NULL, *prev_midi = NULL, *prev_ndp = NULL;
    BPage *pages = NULL;
    size_t n_pages = 0;
    int stage_rc = 0;
    *report_out = NULL;
    bp_error_init(&err);
    memset(&owned, 0, sizeof owned);
    {
        char *resolved = realpath(outdir, NULL);
        root = resolved ? resolved : xstrdup(outdir);
    }
    if (source) {
        perf = (BPerf *)source;
    } else {
        perf = bperf_from_plan(plan);
        own_perf = 1;
    }
    /* score_timing_view */
    {
        const JVal *existing = plan_meta_get(plan,
                                             "score_normalization");
        const JVal *enabled_v = existing
                                    ? jv_obj_get2(existing, "enabled")
                                    : NULL;
        int already = enabled_v &&
                      ((enabled_v->kind == JV_BOOL &&
                        enabled_v->boolean) ||
                       (enabled_v->kind == JV_INT &&
                        enabled_v->integer));
        if (already) {
            timing_report = jv_clone(existing);
            timing_enabled = 1;
        } else {
            NormResult norm;
            memset(&norm, 0, sizeof norm);
            if (scorenorm_normalize(perf, 225, &norm) != 0) {
                stage_rc = 1;
                goto done;
            }
            scorenorm_dump(&norm, outdir, stem);
            timing_report = jv_clone(norm.report);
            scorenorm_result_free(&norm);
            {
                const JVal *en = jv_obj_get2(timing_report, "enabled");
                timing_enabled = en && en->kind == JV_BOOL &&
                                 en->boolean;
            }
        }
        if (timing_enabled) {
            const JVal *rt = jv_obj_get2(timing_report,
                                         "reference_tempo");
            if (rt && rt->kind == JV_INT)
                render_tempo = (long)rt->integer;
        }
    }
    report_path = path_join2(root, "");
    {
        char name[1200];
        snprintf(name, sizeof name, "%s.blueprint.json", stem);
        free(report_path);
        report_path = path_join2(root, name);
    }
    if (path_is_symlink(report_path) ||
        (path_exists(report_path) && !path_is_file(report_path))) {
        JVal *report = jv_object();
        jv_set(report, "status", jv_string("blocked"));
        jv_set(report, "detail",
               jv_string("Blueprint diagnostic path is not a regular "
                         "owned output"));
        *report_out = report;
        goto done;
    }
    initial = jv_object();
    jv_set(initial, "status", jv_string("blocked"));
    jv_set(initial, "source_sha256", jv_string(perf->source_sha256));
    retained = jv_clone(initial);
    /* previous report */
    if (path_is_file(report_path)) {
        size_t len = 0;
        char *text = read_file_bytes(report_path, &len);
        if (text) {
            JDValue *jd = jd_parse(text);
            if (jd)
                prev = jd_obj_to_jv(jd);
            if (jd)
                jd_free(jd);
            free(text);
        }
    }
    if (prev && prev->kind == JV_OBJECT) {
        const JVal *files_v = jv_obj_get2(prev, "files");
        const JVal *midi_v = jv_obj_get2(prev, "midi_files");
        const JVal *ndp_v = jv_obj_get2(prev, "ndp_files");
        const JVal *sha_v = jv_obj_get2(prev, "sha256");
        char bp_sub[1200];
        snprintf(bp_sub, sizeof bp_sub, "blueprint");
        if (files_v && files_v->kind == JV_ARRAY) {
            if (prev_list_valid(files_v, root, bp_sub, stem, "mml",
                                &owned, &prev_files))
                invalid_ownership = 1;
        } else if (sha_v && sha_v->kind == JV_STRING &&
                   sha_v->text[0]) {
            /* synthesised single-file record */
            JVal *item = jv_object();
            char *bpdir = path_join2(root, "blueprint");
            char name[1200];
            char *p;
            snprintf(name, sizeof name, "%s.mml", stem);
            p = path_join2(bpdir, name);
            free(bpdir);
            jv_set(item, "path", jv_string(p));
            free(p);
            jv_set(item, "sha256", jv_clone(sha_v));
            prev_files = jv_array();
            jv_push(prev_files, item);
            /* validate the synthesised record like Python's list */
            {
                OwnedMap tmp;
                JVal *ret = NULL;
                memset(&tmp, 0, sizeof tmp);
                if (prev_list_valid(prev_files, root, bp_sub, stem,
                                    "mml", &tmp, &ret)) {
                    invalid_ownership = 1;
                } else {
                    size_t oi;
                    for (oi = 0; oi < tmp.n; oi++)
                        owned_put(&owned, tmp.paths[oi],
                                  tmp.hashes[oi]);
                }
                owned_free(&tmp);
                jv_free(ret);
            }
        } else {
            prev_files = jv_array();
        }
        if (midi_v && midi_v->kind == JV_ARRAY) {
            if (prev_list_valid(midi_v, root, bp_sub, stem, "midi",
                                &owned, &prev_midi))
                invalid_ownership = 1;
        } else {
            prev_midi = jv_array();
            if (midi_v)
                invalid_ownership = 1;
        }
        {
            char ndp_sub[1200];
            snprintf(ndp_sub, sizeof ndp_sub, "blueprint/ndp");
            if (ndp_v && ndp_v->kind == JV_ARRAY) {
                if (prev_list_valid(ndp_v, root, ndp_sub, stem, "mml",
                                    &owned, &prev_ndp))
                    invalid_ownership = 1;
            } else {
                prev_ndp = jv_array();
                if (ndp_v)
                    invalid_ownership = 1;
            }
        }
        if (invalid_ownership) {
            jv_free(prev_files);
            jv_free(prev_midi);
            jv_free(prev_ndp);
            prev_files = jv_array();
            prev_midi = jv_array();
            prev_ndp = jv_array();
            owned_free(&owned);
            memset(&owned, 0, sizeof owned);
            /* rebuild owned from the emptied lists: stays empty */
        }
        if (sha_v && sha_v->kind == JV_STRING && sha_v->text[0]) {
            int any_exists = 0;
            size_t li;
            const JVal *lists[3];
            lists[0] = prev_files;
            lists[1] = prev_midi;
            lists[2] = prev_ndp;
            jv_set(retained, "sha256", jv_clone(sha_v));
            jv_set(retained, "files", jv_clone(prev_files));
            jv_set(retained, "midi_files", jv_clone(prev_midi));
            jv_set(retained, "ndp_files", jv_clone(prev_ndp));
            for (li = 0; li < 3; li++) {
                size_t ii;
                if (!lists[li])
                    continue;
                for (ii = 0; ii < lists[li]->n; ii++) {
                    const JVal *p = jv_obj_get2(lists[li]->items[ii],
                                                "path");
                    if (p && p->kind == JV_STRING &&
                        path_exists(p->text))
                        any_exists = 1;
                }
            }
            jv_set(retained, "previous_artifact_retained",
                   jv_bool(any_exists));
        }
    } else {
        prev_files = jv_array();
        prev_midi = jv_array();
        prev_ndp = jv_array();
    }
    /* ---- the try block ---- */
    {
        char *bpdir = path_join2(root, "blueprint");
        char *ndpdir = path_join2(bpdir, "ndp");
        char *csv_path, *notes_path;
        {
            char name[1200];
            snprintf(name, sizeof name, "%s.blueprint.units.csv", stem);
            csv_path = path_join2(root, name);
            snprintf(name, sizeof name, "%s.blueprint.notes.csv", stem);
            notes_path = path_join2(root, name);
        }
        if (invalid_ownership) {
            bp_fail(&err,
                    "Invalid blueprint ownership record; keeping "
                    "existing files",
                    jv_object(), 1);
            goto blocked;
        }
        if (path_is_symlink(bpdir)) {
            bp_fail(&err, "Blueprint output directory is a symbolic "
                          "link",
                    jv_object(), 1);
            goto blocked;
        }
        if (path_exists(ndpdir) && path_is_symlink(ndpdir)) {
            bp_fail(&err, "Blueprint NDP output directory is a "
                          "symbolic link",
                    jv_object(), 1);
            goto blocked;
        }
        if (path_is_symlink(csv_path) ||
            (path_exists(csv_path) && !path_is_file(csv_path)) ||
            path_is_symlink(notes_path) ||
            (path_exists(notes_path) && !path_is_file(notes_path))) {
            bp_fail(&err, "Blueprint diagnostic path is a symbolic "
                          "link",
                    jv_object(), 1);
            goto blocked;
        }
        /* blueprint_performance(plan): when the plan carries a
         * source projection, units on projected lanes are remapped
         * to alias devices named "<source>:<device instance>" and
         * the aliases are appended to the source devices.  Python's
         * NativePerformance.__post_init__ rejects the result when
         * an alias duplicates an existing device identity (the
         * mixed APU + native PSG case: the projected PSG noise lane
         * remaps the native PSG tone units onto "nesapu:0", which
         * the source performance already holds).  The legacy
         * fallback (no caller-supplied source) never remaps. */
        if (source) {
            const JVal *proj = plan_meta_get(plan,
                                             "source_projection");
            const JVal *alloc = proj ? jv_obj_get2(proj, "allocation")
                                     : NULL;
            const JVal *src_v = proj ? jv_obj_get2(proj, "source")
                                     : NULL;
            if (alloc && alloc->kind == JV_ARRAY && alloc->n &&
                src_v && src_v->kind == JV_STRING) {
                size_t ui, ai, di;
                int duplicate = 0;
                for (ui = 0; ui < perf->n_units && !duplicate; ui++) {
                    const BUnit *unit = &perf->units[ui];
                    const BDevice *dev = &perf->devices[unit->device];
                    for (ai = 0; ai < alloc->n; ai++) {
                        const JVal *row = alloc->items[ai];
                        const JVal *tc = jv_obj_get2(row, "target_chip");
                        const JVal *tn = jv_obj_get2(row,
                                                     "target_channel");
                        char identity[256];
                        if (!tc || tc->kind != JV_STRING || !tn ||
                            tn->kind != JV_INT)
                            continue;
                        if (strcmp(tc->text, dev->chip) != 0 ||
                            tn->integer != (long long)unit->channel)
                            continue;
                        snprintf(identity, sizeof identity, "%s:%ld",
                                 src_v->text, dev->instance);
                        for (di = 0; di < perf->n_devices; di++)
                            if (strcmp(perf->devices[di].device_id,
                                       identity) == 0) {
                                duplicate = 1;
                                break;
                            }
                        break;
                    }
                }
                if (duplicate) {
                    bp_fail(&err, "Duplicate native device identity",
                            jv_object(), 0);
                    goto blocked;
                }
            }
        }
        {
            Render r;
            const JVal *sync = NULL;
            memset(&r, 0, sizeof r);
            r.perf = perf;
            r.tempo = render_tempo;
            r.note_values = timing_enabled;
            if (timing_report && timing_report->kind == JV_OBJECT &&
                timing_report->on)
                sync = timing_report;
            r.sync_report = sync;
            r.ratio = frac_make(render_tempo * 48, 44100 * 60);
            r.minimum = timing_enabled
                            ? 3
                            : (render_tempo / 75 > 1
                                   ? render_tempo / 75
                                   : 1);
            r.err = &err;
            pages = render_pages(&r, &n_pages);
            render_dispose(&r);
            if (err.message) {
                if (err.fatal) {
                    stage_rc = 1;
                    render_free_pages(pages, n_pages);
                    pages = NULL;
                    free(bpdir);
                    free(ndpdir);
                    free(csv_path);
                    free(notes_path);
                    goto done;
                }
                goto blocked;
            }
            if (!pages || n_pages == 0) {
                JVal *report = jv_clone(retained);
                jv_set(report, "status", jv_string("not_applicable"));
                jv_set(report, "detail",
                       jv_string("No non-PCM sounding parts for "
                                 "blueprint"));
                jv_write_file(report_path, report);
                *report_out = report;
                free(bpdir);
                free(ndpdir);
                free(csv_path);
                free(notes_path);
                goto done;
            }
        }
        {
            /* targets, midis, ndp, publication */
            char **target_paths = xmalloc(n_pages * sizeof *target_paths);
            char **target_names = xmalloc(n_pages * sizeof *target_names);
            char **target_stems = xmalloc(n_pages * sizeof *target_stems);
            char **midi_paths = xmalloc(n_pages * sizeof *midi_paths);
            char **midi_names = xmalloc(n_pages * sizeof *midi_names);
            StrBuf *midi_bytes = calloc(n_pages, sizeof *midi_bytes);
            JVal **midi_reports = calloc(n_pages, sizeof *midi_reports);
            char *ndp_text = NULL;
            JVal *ndp_report = NULL;
            char *ndp_path = NULL;
            size_t i;
            int failed = 0;
            for (i = 0; i < n_pages; i++) {
                char name[2400], sname[1200];
                if (i == 0) {
                    snprintf(name, sizeof name, "%s.mml", stem);
                    snprintf(sname, sizeof sname, "%s", stem);
                } else {
                    snprintf(name, sizeof name, "%s.part%02zu.mml",
                             stem, i + 1);
                    snprintf(sname, sizeof sname, "%s.part%02zu", stem,
                             i + 1);
                }
                target_names[i] = xstrdup(name);
                target_stems[i] = xstrdup(sname);
                target_paths[i] = path_join2(bpdir, name);
                snprintf(name, sizeof name, "%s.midi", sname);
                midi_names[i] = xstrdup(name);
                midi_paths[i] = path_join2(bpdir, name);
            }
            for (i = 0; i < n_pages && !failed; i++) {
                sb_init(&midi_bytes[i]);
                if (render_midi(pages[i].report, target_stems[i],
                                &midi_bytes[i], &midi_reports[i],
                                &err) != 0)
                    failed = 1;
            }
            if (failed) {
                for (i = 0; i < n_pages; i++) {
                    free(target_paths[i]);
                    free(target_names[i]);
                    free(target_stems[i]);
                    free(midi_paths[i]);
                    free(midi_names[i]);
                    sb_free(&midi_bytes[i]);
                    jv_free(midi_reports[i]);
                }
                free(target_paths);
                free(target_names);
                free(target_stems);
                free(midi_paths);
                free(midi_names);
                free(midi_bytes);
                free(midi_reports);
                free(bpdir);
                free(ndpdir);
                free(csv_path);
                free(notes_path);
                goto blocked;
            }
            {
                char *ndp_err_type = NULL;
                BpError nerr;
                int ndp_rc;
                bp_error_init(&nerr);
                ndp_rc = render_ndp(pages, n_pages, perf, &ndp_text,
                                    &ndp_report, &ndp_err_type, &nerr);
                if (ndp_rc == 0) {
                    char name[1200];
                    snprintf(name, sizeof name, "%s.mml", stem);
                    ndp_path = path_join2(ndpdir, name);
                } else if (ndp_rc < 0) {
                    ndp_report = jv_object();
                    jv_set(ndp_report, "status", jv_string("failed"));
                    jv_set(ndp_report, "detail",
                           jv_string(nerr.message ? nerr.message : ""));
                    jv_set(ndp_report, "error_type",
                           jv_string(ndp_err_type ? ndp_err_type
                                                  : "ValueError"));
                }
                free(ndp_err_type);
                bp_error_free(&nerr);
            }
            /* ownership check on candidates */
            {
                int refused = 0;
                char *refused_path = NULL;
                for (i = 0; i < n_pages && !refused; i++) {
                    const char *candidates[2];
                    candidates[0] = target_paths[i];
                    candidates[1] = midi_paths[i];
                    for (int ci = 0; ci < 2; ci++) {
                        const char *target = candidates[ci];
                        if (path_exists(target)) {
                            char *disk;
                            const char *owned_hash;
                            if (path_is_symlink(target) ||
                                !path_is_file(target)) {
                                refused = 1;
                                refused_path = (char *)target;
                                break;
                            }
                            disk = file_sha256(target);
                            owned_hash = owned_get(&owned, target);
                            if (!owned_hash || !disk ||
                                strcmp(disk, owned_hash) != 0) {
                                refused = 1;
                                refused_path = (char *)target;
                            }
                            free(disk);
                            if (refused)
                                break;
                        }
                    }
                }
                if (!refused && ndp_path && path_exists(ndp_path)) {
                    char *disk = file_sha256(ndp_path);
                    const char *owned_hash = owned_get(&owned, ndp_path);
                    if (path_is_symlink(ndp_path) ||
                        !path_is_file(ndp_path) || !owned_hash || !disk ||
                        strcmp(disk, owned_hash) != 0)
                        refused = 1, refused_path = ndp_path;
                    free(disk);
                }
                if (refused) {
                    char msg[4400];
                    snprintf(msg, sizeof msg,
                             "Refusing to overwrite an unowned or "
                             "edited blueprint: %s",
                             refused_path);
                    bp_fail(&err, msg, jv_object(), 1);
                    for (i = 0; i < n_pages; i++) {
                        free(target_paths[i]);
                        free(target_names[i]);
                        free(target_stems[i]);
                        free(midi_paths[i]);
                        free(midi_names[i]);
                        sb_free(&midi_bytes[i]);
                        jv_free(midi_reports[i]);
                    }
                    free(target_paths);
                    free(target_names);
                    free(target_stems);
                    free(midi_paths);
                    free(midi_names);
                    free(midi_bytes);
                    free(midi_reports);
                    free(ndp_text);
                    jv_free(ndp_report);
                    free(ndp_path);
                    free(bpdir);
                    free(ndpdir);
                    free(csv_path);
                    free(notes_path);
                    goto blocked;
                }
            }
            {
                JVal *files = jv_array();
                JVal *midi_files = jv_array();
                JVal *allocations = jv_array();
                JVal *score_notes = jv_array();
                JVal *ndp_files = jv_array();
                JVal *report;
                char *units_csv, *notes_csv;
                char *csv_err = NULL;
                long long sounding_total = 0;
                for (i = 0; i < n_pages; i++) {
                    JVal *entry = jv_object();
                    char hex[65];
                    const JVal *allocs =
                        jv_obj_get2(pages[i].report, "allocations");
                    const JVal *notes =
                        jv_obj_get2(pages[i].report, "score_notes");
                    const JVal *sounding =
                        jv_obj_get2(pages[i].report, "sounding_units");
                    JVal *parts = jv_array();
                    sha256_hex(pages[i].text, strlen(pages[i].text),
                               hex);
                    jv_set(entry, "path", jv_string(target_paths[i]));
                    jv_set(entry, "name", jv_string(target_names[i]));
                    jv_set(entry, "sha256", jv_string(hex));
                    jv_set(entry, "sounding_units",
                           jv_clone(sounding));
                    if (sounding)
                        sounding_total += sounding->integer;
                    /* source_parts: sorted unique tuples */
                    if (allocs) {
                        size_t a, b;
                        for (a = 0; a < allocs->n; a++) {
                            const JVal *row = allocs->items[a];
                            JVal *tuple = jv_array();
                            int dup = 0;
                            jv_push(tuple,
                                    jv_clone(jv_obj_get2(
                                        row, "source_chip")));
                            jv_push(tuple,
                                    jv_clone(jv_obj_get2(
                                        row, "source_instance")));
                            jv_push(tuple,
                                    jv_clone(jv_obj_get2(
                                        row, "source_section")));
                            jv_push(tuple,
                                    jv_clone(jv_obj_get2(
                                        row, "source_channel")));
                            for (b = 0; b < parts->n; b++) {
                                const JVal *other = parts->items[b];
                                if (strcmp(other->items[0]->text,
                                           tuple->items[0]->text) ==
                                        0 &&
                                    other->items[1]->integer ==
                                        tuple->items[1]->integer &&
                                    strcmp(other->items[2]->text,
                                           tuple->items[2]->text) ==
                                        0 &&
                                    other->items[3]->integer ==
                                        tuple->items[3]->integer)
                                    dup = 1;
                            }
                            if (!dup)
                                jv_push(parts, tuple);
                            else
                                jv_free(tuple);
                        }
                        for (a = 1; a < parts->n; a++) {
                            JVal *tmp = parts->items[a];
                            size_t b = a;
                            while (b > 0) {
                                const JVal *p = parts->items[b - 1];
                                int cmp = strcmp(p->items[0]->text,
                                                 tmp->items[0]->text);
                                if (!cmp && p->items[1]->integer !=
                                                tmp->items[1]->integer)
                                    cmp = p->items[1]->integer <
                                                  tmp->items[1]->integer
                                              ? -1
                                              : 1;
                                if (!cmp)
                                    cmp = strcmp(p->items[2]->text,
                                                 tmp->items[2]->text);
                                if (!cmp && p->items[3]->integer !=
                                                tmp->items[3]->integer)
                                    cmp = p->items[3]->integer <
                                                  tmp->items[3]->integer
                                              ? -1
                                              : 1;
                                if (cmp <= 0)
                                    break;
                                parts->items[b] = parts->items[b - 1];
                                b--;
                            }
                            parts->items[b] = tmp;
                        }
                    }
                    jv_set(entry, "source_parts", parts);
                    jv_push(files, entry);
                    if (allocs)
                        for (size_t a = 0; a < allocs->n; a++) {
                            JVal *row = jv_clone(allocs->items[a]);
                            jv_set(row, "file_name",
                                   jv_string(target_names[i]));
                            jv_push(allocations, row);
                        }
                    if (notes)
                        for (size_t a = 0; a < notes->n; a++) {
                            JVal *row = jv_clone(notes->items[a]);
                            jv_set(row, "file_name",
                                   jv_string(midi_names[i]));
                            jv_push(score_notes, row);
                        }
                    {
                        JVal *mentry = jv_object();
                        char mhex[65];
                        sha256_hex(midi_bytes[i].buf, midi_bytes[i].len,
                                   mhex);
                        jv_set(mentry, "path",
                               jv_string(midi_paths[i]));
                        jv_set(mentry, "name",
                               jv_string(midi_names[i]));
                        jv_set(mentry, "sha256", jv_string(mhex));
                        jv_set(mentry, "summary", midi_reports[i]);
                        midi_reports[i] = NULL;
                        jv_push(midi_files, mentry);
                    }
                }
                if (ndp_path) {
                    JVal *entry = jv_object();
                    char hex[65];
                    char name[1200];
                    snprintf(name, sizeof name, "%s.mml", stem);
                    sha256_hex(ndp_text, strlen(ndp_text), hex);
                    jv_set(entry, "path", jv_string(ndp_path));
                    jv_set(entry, "name", jv_string(name));
                    jv_set(entry, "sha256", jv_string(hex));
                    jv_push(ndp_files, entry);
                }
                {
                    static const char *const units_fb[4] = {
                        "unit_id", "source_chip", "source_channel",
                        "file_name"
                    };
                    static const char *const notes_fb[4] = {
                        "unit_id", "step_start", "step_end", "midi_note"
                    };
                    units_csv = csv_from_rows(allocations, units_fb, 4,
                                              &csv_err);
                    if (units_csv)
                        notes_csv = csv_from_rows(score_notes, notes_fb,
                                                  4, &csv_err);
                    else
                        notes_csv = NULL;
                }
                if (!units_csv || !notes_csv) {
                    bp_fail(&err, csv_err ? csv_err : "csv failed",
                            jv_object(), 0);
                    free(csv_err);
                    jv_free(files);
                    jv_free(midi_files);
                    jv_free(allocations);
                    jv_free(score_notes);
                    jv_free(ndp_files);
                    for (i = 0; i < n_pages; i++) {
                        free(target_paths[i]);
                        free(target_names[i]);
                        free(target_stems[i]);
                        free(midi_paths[i]);
                        free(midi_names[i]);
                        sb_free(&midi_bytes[i]);
                        jv_free(midi_reports[i]);
                    }
                    free(target_paths);
                    free(target_names);
                    free(target_stems);
                    free(midi_paths);
                    free(midi_names);
                    free(midi_bytes);
                    free(midi_reports);
                    free(ndp_text);
                    jv_free(ndp_report);
                    free(ndp_path);
                    free(bpdir);
                    free(ndpdir);
                    free(csv_path);
                    free(notes_path);
                    goto blocked;
                }
                report = jv_clone(pages[0].report);
                jv_set(report, "source_sha256",
                       jv_string(perf->source_sha256));
                jv_set(report, "path", jv_string(target_paths[0]));
                {
                    const JVal *sha0 = jv_obj_get2(files->items[0],
                                                   "sha256");
                    jv_set(report, "sha256", jv_clone(sha0));
                }
                jv_set(report, "files", files);
                jv_set(report, "file_count",
                       jv_int((long long)n_pages));
                jv_set(report, "midi_files", midi_files);
                jv_set(report, "midi_status", jv_string("success"));
                jv_set(report, "midi_note_count",
                       jv_int((long long)score_notes->n));
                jv_set(report, "sounding_units",
                       jv_int(sounding_total));
                jv_set(report, "allocations", allocations);
                {
                    JVal *per_file = jv_array();
                    for (i = 0; i < n_pages; i++)
                        jv_push(per_file, jv_clone(pages[i].report));
                    jv_set(report, "per_file_reports", per_file);
                }
                jv_set(report, "ndp_files", ndp_files);
                if (ndp_report)
                    jv_set(report, "ndp", ndp_report);
                else
                    jv_set(report, "ndp", jv_null());
                /* publication */
                mkdir(bpdir, 0777);
                if (ndp_path)
                    mkdir(ndpdir, 0777);
                for (i = 0; i < n_pages; i++) {
                    write_file_bytes(target_paths[i], pages[i].text,
                                     strlen(pages[i].text));
                    write_file_bytes(midi_paths[i], midi_bytes[i].buf,
                                     midi_bytes[i].len);
                }
                if (ndp_path)
                    write_file_bytes(ndp_path, ndp_text,
                                     strlen(ndp_text));
                write_file_bytes(csv_path, units_csv,
                                 strlen(units_csv));
                write_file_bytes(notes_path, notes_csv,
                                 strlen(notes_csv));
                jv_write_file(report_path, report);
                /* unlink stale owned candidates */
                {
                    size_t oi;
                    for (oi = 0; oi < owned.n; oi++) {
                        const char *p = owned.paths[oi];
                        int keep = 0;
                        for (i = 0; i < n_pages; i++)
                            if (strcmp(p, target_paths[i]) == 0 ||
                                strcmp(p, midi_paths[i]) == 0)
                                keep = 1;
                        if (ndp_path &&
                            strcmp(p, ndp_path) == 0)
                            keep = 1;
                        if (!keep)
                            remove(p);
                    }
                }
                free(units_csv);
                free(notes_csv);
                *report_out = report;
                for (i = 0; i < n_pages; i++) {
                    free(target_paths[i]);
                    free(target_names[i]);
                    free(target_stems[i]);
                    free(midi_paths[i]);
                    free(midi_names[i]);
                    sb_free(&midi_bytes[i]);
                    jv_free(midi_reports[i]);
                }
                free(target_paths);
                free(target_names);
                free(target_stems);
                free(midi_paths);
                free(midi_names);
                free(midi_bytes);
                free(midi_reports);
                free(ndp_text);
                free(ndp_path);
                free(bpdir);
                free(ndpdir);
                free(csv_path);
                free(notes_path);
                goto done;
            }
        }
    blocked:
        {
            JVal *report = jv_clone(retained);
            jv_set(report, "status", jv_string("blocked"));
            jv_set(report, "detail",
                   jv_string(err.message ? err.message : ""));
            jv_set(report, "error_type",
                   jv_string(err.is_blueprint_error
                                 ? "NativeBlueprintError"
                                 : "ValueError"));
            if (err.is_blueprint_error)
                jv_set(report, "projection_detail",
                       jv_clone(err.detail));
            if (!path_is_symlink(report_path))
                jv_write_file(report_path, report);
            *report_out = report;
        }
        free(bpdir);
        free(ndpdir);
        free(csv_path);
        free(notes_path);
    }
done:
    render_free_pages(pages, n_pages);
    jv_free(initial);
    jv_free(retained);
    jv_free(prev);
    jv_free(prev_files);
    jv_free(prev_midi);
    jv_free(prev_ndp);
    owned_free(&owned);
    jv_free(timing_report);
    free(report_path);
    free(root);
    if (own_perf) {
        bperf_free(perf);
        free(perf);
    }
    bp_error_free(&err);
    return stage_rc;
}
