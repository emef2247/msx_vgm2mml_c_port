/*
 * legacy.c - see legacy.h.  The stage order mirrors
 * py/vgm2mml.py's _convert_mgs under the production arguments
 * (output-format both, normalization on at 8.0/24.0 ms with the
 * accepted decision mapper, software volume curves on, macro/loop
 * mode v110, tempo 225): SCC then PSG legacy pipelines, the
 * deferred envelope-bank flush over the accepted performances, the
 * rhythm-layout check, the OPLL pipeline, normalize_outputs over
 * the accepted mapper, the envelope-tie compensation (with the
 * base-performance partition fallback), and the merged MML.
 */

#include "legacy.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bank.h"
#include "csvw.h"
#include "melpat.h"
#include "merge.h"
#include "mml.h"
#include "oplltarget.h"
#include "perfdump.h"
#include "planbuild.h"
#include "pyfmt.h"
#include "segment.h"
#include "ties.h"
#include "timing.h"
#include "util.h"

/* ---------------------------------------------------------------- */
/* small helpers                                                     */
/* ---------------------------------------------------------------- */

typedef struct {
    const uint8_t *data;
    size_t size;
    const VgmHeader *header;
    const char *outdir;
    const char *stem;
    AccPlan *acc;
    const Plan *shared;
    const PlanMapper *mapper;   /* borrowed; may be NULL */
    JVal *norm_report;          /* owned; set by the normalize stage */
    long decision_tempo;        /* the last run's applied tempo,
                                 * -1 when normalization did not
                                 * apply (the merged header tempo) */
    int dump_passes;
    int has_psg, has_scc, has_opll;
    int opll_mode;
    long trace_end;
    char *title;
    char error_type[32];
    char detail[1024];
} LC;

static int lc_fail(LC *lc, const char *type, const char *detail)
{
    snprintf(lc->error_type, sizeof lc->error_type, "%s", type);
    snprintf(lc->detail, sizeof lc->detail, "%s", detail ? detail : "");
    return -1;
}

static char *lc_name(const LC *lc, const char *suffix)
{
    StrBuf sb;
    sb_init(&sb);
    sb_puts(&sb, lc->stem);
    sb_puts(&sb, suffix);
    return sb_steal(&sb);
}

static char *lc_path(const LC *lc, const char *name)
{
    StrBuf sb;
    sb_init(&sb);
    sb_puts(&sb, lc->outdir);
    sb_putc(&sb, '/');
    sb_puts(&sb, name);
    return sb_steal(&sb);
}

static int write_text(const char *path, const char *text)
{
    FILE *fp = fopen(path, "wb");
    size_t len;
    int rc = 0;
    if (!fp)
        return -1;
    len = strlen(text);
    if (len && fwrite(text, 1, len, fp) != len)
        rc = -1;
    if (fclose(fp) != 0)
        rc = -1;
    return rc;
}

static int lc_write_named(const LC *lc, const char *suffix,
                          const char *text)
{
    char *name = lc_name(lc, suffix);
    char *path = lc_path(lc, name);
    int rc = write_text(path, text);
    free(name);
    free(path);
    return rc;
}

static char *read_text(const char *path)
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
    return sb_steal(&sb);
}

/* ---------------------------------------------------------------- */
/* minimal JSON reader (machine-generated files only) -> JVal        */
/* ---------------------------------------------------------------- */

typedef struct {
    const char *p;
    int failed;
} JParse;

static void jp_ws(JParse *jp)
{
    while (*jp->p == ' ' || *jp->p == '\t' || *jp->p == '\n' ||
           *jp->p == '\r')
        jp->p++;
}

static JVal *jp_value(JParse *jp);

static void jp_string_raw(JParse *jp, StrBuf *out)
{
    /* jp->p at the opening quote. */
    jp->p++;
    while (*jp->p && *jp->p != '"') {
        unsigned char c = (unsigned char)*jp->p;
        if (c == '\\') {
            jp->p++;
            switch (*jp->p) {
            case 'n': sb_putc(out, '\n'); jp->p++; break;
            case 't': sb_putc(out, '\t'); jp->p++; break;
            case 'r': sb_putc(out, '\r'); jp->p++; break;
            case 'b': sb_putc(out, '\b'); jp->p++; break;
            case 'f': sb_putc(out, '\f'); jp->p++; break;
            case '/': sb_putc(out, '/'); jp->p++; break;
            case '"': sb_putc(out, '"'); jp->p++; break;
            case '\\': sb_putc(out, '\\'); jp->p++; break;
            case 'u': {
                unsigned long cp = 0;
                int i;
                jp->p++;
                for (i = 0; i < 4 && isxdigit((unsigned char)*jp->p);
                     i++, jp->p++)
                    cp = cp * 16 + (unsigned long)(
                        isdigit((unsigned char)*jp->p)
                            ? *jp->p - '0'
                            : (tolower((unsigned char)*jp->p) - 'a' + 10));
                if (cp >= 0xD800 && cp <= 0xDBFF &&
                    jp->p[0] == '\\' && jp->p[1] == 'u') {
                    unsigned long lo = 0;
                    const char *save = jp->p;
                    jp->p += 2;
                    for (i = 0; i < 4 &&
                         isxdigit((unsigned char)*jp->p); i++, jp->p++)
                        lo = lo * 16 + (unsigned long)(
                            isdigit((unsigned char)*jp->p)
                                ? *jp->p - '0'
                                : (tolower((unsigned char)*jp->p) -
                                   'a' + 10));
                    if (lo >= 0xDC00 && lo <= 0xDFFF)
                        cp = 0x10000 + ((cp - 0xD800) << 10) +
                             (lo - 0xDC00);
                    else
                        jp->p = save;
                }
                /* UTF-8 encode. */
                if (cp < 0x80) {
                    sb_putc(out, (char)cp);
                } else if (cp < 0x800) {
                    sb_putc(out, (char)(0xC0 | (cp >> 6)));
                    sb_putc(out, (char)(0x80 | (cp & 0x3F)));
                } else if (cp < 0x10000) {
                    sb_putc(out, (char)(0xE0 | (cp >> 12)));
                    sb_putc(out, (char)(0x80 | ((cp >> 6) & 0x3F)));
                    sb_putc(out, (char)(0x80 | (cp & 0x3F)));
                } else {
                    sb_putc(out, (char)(0xF0 | (cp >> 18)));
                    sb_putc(out, (char)(0x80 | ((cp >> 12) & 0x3F)));
                    sb_putc(out, (char)(0x80 | ((cp >> 6) & 0x3F)));
                    sb_putc(out, (char)(0x80 | (cp & 0x3F)));
                }
                break;
            }
            default:
                jp->failed = 1;
                return;
            }
        } else {
            sb_putc(out, (char)c);
            jp->p++;
        }
    }
    if (*jp->p != '"')
        jp->failed = 1;
    else
        jp->p++;
}

static JVal *jp_value(JParse *jp)
{
    jp_ws(jp);
    if (jp->failed)
        return NULL;
    if (*jp->p == '{') {
        JVal *obj = jv_object();
        jp->p++;
        jp_ws(jp);
        if (*jp->p == '}') {
            jp->p++;
            return obj;
        }
        for (;;) {
            StrBuf key;
            JVal *val;
            jp_ws(jp);
            if (*jp->p != '"') {
                jp->failed = 1;
                jv_free(obj);
                return NULL;
            }
            sb_init(&key);
            jp_string_raw(jp, &key);
            if (jp->failed) {
                sb_free(&key);
                jv_free(obj);
                return NULL;
            }
            jp_ws(jp);
            if (*jp->p != ':') {
                jp->failed = 1;
                sb_free(&key);
                jv_free(obj);
                return NULL;
            }
            jp->p++;
            val = jp_value(jp);
            if (jp->failed) {
                sb_free(&key);
                jv_free(obj);
                if (val)
                    jv_free(val);
                return NULL;
            }
            jv_set(obj, key.buf ? key.buf : "", val);
            sb_free(&key);
            jp_ws(jp);
            if (*jp->p == ',') {
                jp->p++;
                continue;
            }
            if (*jp->p == '}') {
                jp->p++;
                return obj;
            }
            jp->failed = 1;
            jv_free(obj);
            return NULL;
        }
    }
    if (*jp->p == '[') {
        JVal *arr = jv_array();
        jp->p++;
        jp_ws(jp);
        if (*jp->p == ']') {
            jp->p++;
            return arr;
        }
        for (;;) {
            JVal *val = jp_value(jp);
            if (jp->failed) {
                jv_free(arr);
                if (val)
                    jv_free(val);
                return NULL;
            }
            jv_push(arr, val);
            jp_ws(jp);
            if (*jp->p == ',') {
                jp->p++;
                continue;
            }
            if (*jp->p == ']') {
                jp->p++;
                return arr;
            }
            jp->failed = 1;
            jv_free(arr);
            return NULL;
        }
    }
    if (*jp->p == '"') {
        StrBuf sb;
        sb_init(&sb);
        jp_string_raw(jp, &sb);
        if (jp->failed) {
            sb_free(&sb);
            return NULL;
        }
        return jv_string_owned(sb_steal(&sb));
    }
    if (strncmp(jp->p, "true", 4) == 0) {
        jp->p += 4;
        return jv_bool(1);
    }
    if (strncmp(jp->p, "false", 5) == 0) {
        jp->p += 5;
        return jv_bool(0);
    }
    if (strncmp(jp->p, "null", 4) == 0) {
        jp->p += 4;
        return jv_null();
    }
    {
        const char *start = jp->p;
        char *end = NULL;
        long long iv;
        double dv;
        int is_double = 0;
        const char *q;
        for (q = start; *q && (isdigit((unsigned char)*q) || *q == '-' ||
                                *q == '+' || *q == '.' || *q == 'e' ||
                                *q == 'E');
             q++)
            if (*q == '.' || *q == 'e' || *q == 'E')
                is_double = 1;
        if (q == start) {
            jp->failed = 1;
            return NULL;
        }
        if (is_double) {
            dv = strtod(start, &end);
            jp->p = end;
            return jv_double(dv);
        }
        iv = strtoll(start, &end, 10);
        jp->p = end;
        return jv_int(iv);
    }
}

static JVal *read_json_file(const char *path)
{
    char *text = read_text(path);
    JParse jp;
    JVal *value;
    if (!text)
        return NULL;
    jp.p = text;
    jp.failed = 0;
    value = jp_value(&jp);
    free(text);
    if (jp.failed) {
        if (value)
            jv_free(value);
        return NULL;
    }
    return value;
}

static const JVal *obj_get(const JVal *obj, const char *key)
{
    size_t i;
    if (!obj || obj->kind != JV_OBJECT)
        return NULL;
    for (i = 0; i < obj->on; i++)
        if (strcmp(obj->keys[i], key) == 0)
            return obj->vals[i];
    return NULL;
}

/* json.dumps(value, indent=2) + '\n', ensure_ascii (Python default). */
static int write_json_nl(const char *path, const JVal *value)
{
    char *text = jv_dumps(value, 2, 1);
    StrBuf sb;
    int rc;
    if (!text)
        return -1;
    sb_init(&sb);
    sb_puts(&sb, text);
    sb_putc(&sb, '\n');
    free(text);
    rc = write_text(path, sb.buf ? sb.buf : "");
    sb_free(&sb);
    return rc;
}

/* ---------------------------------------------------------------- */
/* trace CSV facts (mode_from_trace / _has_chip_data / trace end)    */
/* ---------------------------------------------------------------- */

/* vgm2mml._has_chip_data over the trace CSV accplan wrote. */
static int trace_has_data(const LC *lc, const char *suffix)
{
    char *name = lc_name(lc, suffix);
    char *path = lc_path(lc, name);
    FILE *fp = fopen(path, "rb");
    int found = 0;
    free(name);
    free(path);
    if (!fp)
        return 0;
    for (;;) {
        char line[8192];
        size_t i;
        if (!fgets(line, sizeof line, fp))
            break;
        if (line[0] == '#' || line[0] == '\0')
            continue;
        for (i = 0; line[i]; i++)
            if (!isspace((unsigned char)line[i])) {
                found = 1;
                break;
            }
        if (found)
            break;
    }
    fclose(fp);
    return found;
}

/* opll_mode.mode_from_trace + the rhythm trace end, both over the
 * OPLL trace CSV on disk. */
static void trace_facts(LC *lc)
{
    char *name = lc_name(lc, "_trace.opll.csv");
    char *path = lc_path(lc, name);
    CsvTable t;
    long c_type, c_isryt, c_ticks, c_hit[5];
    static const char *const hit_names[5] = {"bd", "sd", "tom", "tc", "hh"};
    int enabled = 0, rhythm_used = 0;
    size_t r;
    int i;
    memset(&t, 0, sizeof t);
    csvtab_read(path, &t);
    free(name);
    free(path);
    c_type = csvtab_col(&t, "#type");
    c_isryt = csvtab_col(&t, "is_ryt");
    c_ticks = csvtab_col(&t, "ticks");
    for (i = 0; i < 5; i++)
        c_hit[i] = csvtab_col(&t, hit_names[i]);
    lc->trace_end = 0;
    for (r = 0; r < t.nrows; r++) {
        const char *ticks = c_ticks >= 0 ? csvtab_get(&t, r, c_ticks) : "";
        if (ticks && *ticks) {
            long v = strtol(ticks, NULL, 10);
            if (v > lc->trace_end)
                lc->trace_end = v;
        }
        if (c_type >= 0 &&
            strcmp(csvtab_get(&t, r, c_type), "rhythm") == 0) {
            const char *isryt = c_isryt >= 0
                                    ? csvtab_get(&t, r, c_isryt) : "";
            enabled = isryt && *isryt ? atoi(isryt) != 0 : 0;
            if (enabled) {
                for (i = 0; i < 5; i++) {
                    const char *h = c_hit[i] >= 0
                                        ? csvtab_get(&t, r, c_hit[i])
                                        : "";
                    if (h && *h && atoi(h) != 0) {
                        rhythm_used = 1;
                        break;
                    }
                }
            }
        }
    }
    lc->opll_mode = rhythm_used || enabled;
    csvtab_free(&t);
}

/* ---------------------------------------------------------------- */
/* candidate curve counting (mml_envelopes.candidate_curves)         */
/* ---------------------------------------------------------------- */

typedef struct {
    Key **curves;
    long *counts;
    size_t n, cap;
} CurveCounter;

static void counter_add(CurveCounter *counter, Key *curve)
{
    size_t i;
    for (i = 0; i < counter->n; i++)
        if (key_eq(counter->curves[i], curve)) {
            counter->counts[i]++;
            key_free(curve);
            return;
        }
    if (counter->n == counter->cap) {
        counter->cap = counter->cap ? counter->cap * 2 : 16;
        counter->curves = (Key **)xrealloc(
            counter->curves, counter->cap * sizeof *counter->curves);
        counter->counts = (long *)xrealloc(
            counter->counts, counter->cap * sizeof *counter->counts);
    }
    counter->curves[counter->n] = curve;
    counter->counts[counter->n] = 1;
    counter->n++;
}

static long counter_get(const CurveCounter *counter, const Key *curve)
{
    size_t i;
    for (i = 0; i < counter->n; i++)
        if (key_eq(counter->curves[i], curve))
            return counter->counts[i];
    return 0;
}

static void counter_free(CurveCounter *counter)
{
    size_t i;
    for (i = 0; i < counter->n; i++)
        key_free(counter->curves[i]);
    free(counter->curves);
    free(counter->counts);
    memset(counter, 0, sizeof *counter);
}

static Key *curve_of_note(const PerfNote *note)
{
    Key **items = (Key **)xmalloc((note->nruns ? note->nruns : 1) *
                                  sizeof *items);
    size_t i;
    for (i = 0; i < note->nruns; i++) {
        Key **pair = (Key **)xmalloc(2 * sizeof *pair);
        pair[0] = key_int(note->runs[i].volume);
        pair[1] = key_int(note->runs[i].length);
        items[i] = key_tup(pair, 2);
    }
    return key_tup(items, note->nruns);
}

static int chip_channel_index(const ChipSegSet *segs, int ch)
{
    int i;
    for (i = 0; i < segs->nch; i++)
        if (segs->chs[i] == ch)
            return i;
    return -1;
}

static const PerfChannel *perf_channel(const Perf *perf, int ch)
{
    size_t i;
    for (i = 0; i < perf->nchs; i++)
        if (perf->chs[i].ch == ch)
            return &perf->chs[i];
    return NULL;
}

/* Count candidate curves over one channel's notes.  reps /
 * reps restrict to representative note indices when non-NULL. */
static void count_channel_curves(const Perf *perf,
                                 const PerfChannel *channel,
                                 const size_t *reps, size_t nreps,
                                 CurveCounter *counter)
{
    int cidx = chip_channel_index(perf->segs, channel->ch);
    size_t i;
    if (cidx < 0)
        return;
    for (i = 0; i < channel->nnotes; i++) {
        const PerfNote *note = &channel->notes[i];
        const ChipSeg *seg;
        if (note->rest || note->nruns <= 1)
            continue;
        if (reps) {
            size_t r;
            int found = 0;
            for (r = 0; r < nreps; r++)
                if (reps[r] == i) {
                    found = 1;
                    break;
                }
            if (!found)
                continue;
        }
        seg = &perf->segs->per[cidx].v[note->seg_index];
        if (seg->envelope_enabled)
            continue;
        counter_add(counter, curve_of_note(note));
    }
}

static void count_perf_curves(const Perf *perf, CurveCounter *counter)
{
    size_t c;
    for (c = 0; c < perf->nchs; c++)
        count_channel_curves(perf, &perf->chs[c], NULL, 0, counter);
}

/* Python tuple ordering over curve keys (tuples of int pairs). */
static int curve_key_cmp(const Key *a, const Key *b)
{
    size_t i, n;
    if (a->kind != b->kind)
        return a->kind < b->kind ? -1 : 1;
    switch (a->kind) {
    case KEY_INT:
    case KEY_BOOL:
        if (a->i != b->i)
            return a->i < b->i ? -1 : 1;
        return 0;
    case KEY_DBL:
        if (a->d != b->d)
            return a->d < b->d ? -1 : 1;
        return 0;
    case KEY_STR:
        return strcmp(a->s ? a->s : "", b->s ? b->s : "");
    case KEY_TUP:
        n = a->n < b->n ? a->n : b->n;
        for (i = 0; i < n; i++) {
            int c = curve_key_cmp(a->items[i], b->items[i]);
            if (c)
                return c;
        }
        if (a->n != b->n)
            return a->n < b->n ? -1 : 1;
        return 0;
    default:
        return 0;
    }
}

static int curve_qsort_cmp(const void *pa, const void *pb)
{
    return curve_key_cmp(*(Key *const *)pa, *(Key *const *)pb);
}

/* ---------------------------------------------------------------- */
/* _curve_timeline equality (fallback safety check)                  */
/* ---------------------------------------------------------------- */

typedef struct {
    long long start, end;
    Key *state;                 /* owned; NULL marks a rest */
    long volume;
} Hold;

typedef struct {
    Hold *v;
    size_t n, cap;
} HoldVec;

static void holds_push(HoldVec *hv, long long start, long long end,
                       Key *state, long volume)
{
    if (hv->n && hv->v[hv->n - 1].end == start &&
        hv->v[hv->n - 1].volume == volume &&
        ((hv->v[hv->n - 1].state == NULL && state == NULL) ||
         (hv->v[hv->n - 1].state && state &&
          key_eq(hv->v[hv->n - 1].state, state)))) {
        hv->v[hv->n - 1].end = end;
        key_free(state);
        return;
    }
    if (hv->n == hv->cap) {
        hv->cap = hv->cap ? hv->cap * 2 : 16;
        hv->v = (Hold *)xrealloc(hv->v, hv->cap * sizeof *hv->v);
    }
    hv->v[hv->n].start = start;
    hv->v[hv->n].end = end;
    hv->v[hv->n].state = state;
    hv->v[hv->n].volume = volume;
    hv->n++;
}

static void holds_free(HoldVec *hv)
{
    size_t i;
    for (i = 0; i < hv->n; i++)
        key_free(hv->v[i].state);
    free(hv->v);
    memset(hv, 0, sizeof *hv);
}

static void perf_timeline(const Perf *perf, const PerfChannel *channel,
                          HoldVec *out)
{
    int cidx = chip_channel_index(perf->segs, channel->ch);
    size_t i;
    memset(out, 0, sizeof *out);
    if (cidx < 0)
        return;
    for (i = 0; i < channel->nnotes; i++) {
        const PerfNote *note = &channel->notes[i];
        long long cursor = note->start;
        if (note->rest) {
            if (note->length > 0)
                holds_push(out, cursor, cursor + note->length, NULL, 0);
            continue;
        }
        {
            const ChipSeg *seg =
                &perf->segs->per[cidx].v[note->seg_index];
            size_t r;
            for (r = 0; r < note->nruns; r++) {
                long length = note->runs[r].length;
                Key *state;
                if (length <= 0)
                    continue;
                state = perf_settings(seg, perf->is_scc);
                holds_push(out, cursor, cursor + length, state,
                           note->runs[r].volume);
                cursor += length;
            }
        }
    }
}

static int curve_timeline_equal(const Perf *a, const Perf *b)
{
    size_t c, i;
    if (a->nchs != b->nchs)
        return 0;
    for (c = 0; c < a->nchs; c++) {
        HoldVec ha, hb;
        int equal = 1;
        if (a->chs[c].ch != b->chs[c].ch)
            return 0;
        perf_timeline(a, &a->chs[c], &ha);
        perf_timeline(b, &b->chs[c], &hb);
        if (ha.n != hb.n)
            equal = 0;
        for (i = 0; equal && i < ha.n; i++) {
            if (ha.v[i].start != hb.v[i].start ||
                ha.v[i].end != hb.v[i].end ||
                ha.v[i].volume != hb.v[i].volume ||
                ((ha.v[i].state == NULL) != (hb.v[i].state == NULL)) ||
                (ha.v[i].state && !key_eq(ha.v[i].state, hb.v[i].state)))
                equal = 0;
        }
        holds_free(&ha);
        holds_free(&hb);
        if (!equal)
            return 0;
    }
    return 1;
}

/* ---------------------------------------------------------------- */
/* the per-chip legacy pipelines and the bank flush                  */
/* ---------------------------------------------------------------- */

/* process_scc_csv / process_psg_csv up to the bank submit: the
 * pattern dump, the compress + debug MML variants and the plain
 * performance dump submit() writes from the native performance. */
static int process_chip(LC *lc, int is_scc)
{
    char err[512];
    AccPlan *acc = lc->acc;
    err[0] = '\0';
    if (is_scc) {
        if (melpat_dump_psg_scc(&acc->scc_segs, 1, lc->outdir, lc->stem,
                                err, sizeof err) != 0)
            return lc_fail(lc, "ValueError", err);
        if (mml_write_scc_compress(lc->outdir, lc->stem,
                                   &acc->scc_segs) != 0 ||
            mml_write_scc_debug(lc->outdir, lc->stem,
                                &acc->scc_segs) != 0)
            return lc_fail(lc, "ValueError", "SCC MML write failed");
        if (perfdump_dump(lc->outdir, lc->stem, NULL, acc->native_scc,
                          &acc->scc_gates) != 0)
            return lc_fail(lc, "ValueError", "performance dump failed");
    } else {
        if (melpat_dump_psg_scc(&acc->psg_segs, 0, lc->outdir, lc->stem,
                                err, sizeof err) != 0)
            return lc_fail(lc, "ValueError", err);
        if (mml_write_psg_compress(lc->outdir, lc->stem,
                                   &acc->psg_segs) != 0 ||
            mml_write_psg_debug(lc->outdir, lc->stem,
                                &acc->psg_segs) != 0)
            return lc_fail(lc, "ValueError", "PSG MML write failed");
        if (perfdump_dump(lc->outdir, lc->stem, NULL, acc->native_psg,
                          &acc->psg_gates) != 0)
            return lc_fail(lc, "ValueError", "performance dump failed");
    }
    return 0;
}

/* One chip's pre_envelope_counts.csv at flush time. */
static int write_pre_envelope_counts(LC *lc, const Perf *perf,
                                     const PreparedPerf *prepared,
                                     EnvBank *bank, const char *chip)
{
    CurveCounter expanded, structural;
    CsvTable t;
    Key **sorted;
    size_t c, i, n;
    char *name, *path;
    int rc = 0;
    memset(&expanded, 0, sizeof expanded);
    memset(&structural, 0, sizeof structural);
    memset(&t, 0, sizeof t);
    count_perf_curves(perf, &expanded);
    for (c = 0; c < prepared->nchs; c++) {
        const PerfChannel *channel = perf_channel(perf, prepared->chs[c].ch);
        if (channel)
            count_channel_curves(perf, channel,
                                 prepared->chs[c].representatives,
                                 prepared->chs[c].nrepresentatives,
                                 &structural);
    }
    t.nfields = 4;
    t.fields = (char **)xmalloc(4 * sizeof *t.fields);
    t.fields[0] = xstrdup("volume_runs");
    t.fields[1] = xstrdup("expanded_count");
    t.fields[2] = xstrdup("structural_count");
    t.fields[3] = xstrdup("envelope_id");
    n = expanded.n;
    sorted = (Key **)xmalloc((n ? n : 1) * sizeof *sorted);
    for (i = 0; i < n; i++)
        sorted[i] = expanded.curves[i];
    qsort(sorted, n, sizeof *sorted, curve_qsort_cmp);
    for (i = 0; i < n; i++) {
        char **row = (char **)xmalloc(4 * sizeof *row);
        char num[32];
        long env_id;
        row[0] = py_str_key(sorted[i]);
        snprintf(num, sizeof num, "%ld", counter_get(&expanded, sorted[i]));
        row[1] = xstrdup(num);
        snprintf(num, sizeof num, "%ld",
                 counter_get(&structural, sorted[i]));
        row[2] = xstrdup(num);
        if (bank_curve_lookup(bank, sorted[i], &env_id)) {
            snprintf(num, sizeof num, "%ld", env_id);
            row[3] = xstrdup(num);
        } else {
            row[3] = xstrdup("");
        }
        if (t.nrows == t.caprows) {
            t.caprows = t.caprows ? t.caprows * 2 : 16;
            t.rows = (char ***)xrealloc(t.rows,
                                        t.caprows * sizeof *t.rows);
        }
        t.rows[t.nrows++] = row;
    }
    free(sorted);
    {
        StrBuf sb;
        sb_init(&sb);
        sb_puts(&sb, ".");
        sb_puts(&sb, chip);
        sb_puts(&sb, ".pre_envelope_counts.csv");
        name = lc_name(lc, sb.buf);
        sb_free(&sb);
    }
    path = lc_path(lc, name);
    if (csvtab_write(path, &t) != 0)
        rc = -1;
    free(name);
    free(path);
    csvtab_free(&t);
    counter_free(&expanded);
    counter_free(&structural);
    return rc;
}

/* The LoopFirstEnvelopeBank flush over the two pending chips
 * (submission order: scc, psg).  texts[] receives the target MML
 * texts ([0]=psg, [1]=scc). */
static int flush_bank(LC *lc, Perf *psg_perf, Perf *scc_perf,
                      char *texts[2])
{
    EnvBank bank;
    PreparedPerf prepared[2];
    Perf *perfs[2];
    CurveCounter counts;
    int order[2];
    int i, rc = -1;
    perfs[0] = scc_perf;
    perfs[1] = psg_perf;
    order[0] = 0;               /* scc index in perfs */
    order[1] = 1;               /* psg index in perfs */
    memset(prepared, 0, sizeof prepared);
    memset(&counts, 0, sizeof counts);
    bank_init(&bank);
    for (i = 0; i < 2; i++) {
        size_t c;
        if (bank_prepare(perfs[i], &prepared[i]) != 0)
            goto done;
        for (c = 0; c < prepared[i].nchs; c++) {
            const PerfChannel *channel =
                perf_channel(perfs[i], prepared[i].chs[c].ch);
            if (!channel)
                goto done;
            count_channel_curves(perfs[i], channel,
                                 prepared[i].chs[c].representatives,
                                 prepared[i].chs[c].nrepresentatives,
                                 &counts);
        }
    }
    bank_select(&bank, counts.curves, counts.counts, counts.n);
    counter_free(&counts);
    for (i = 0; i < 2; i++) {
        int is_scc = i == 0;
        BankDump dump;
        char *text;
        dump.outdir = lc->outdir;
        dump.stem = lc->stem;
        dump.chip = is_scc ? "scc" : "psg";
        dump.segments = is_scc ? &lc->acc->scc_segs : &lc->acc->psg_segs;
        if (write_pre_envelope_counts(lc, perfs[i], &prepared[i], &bank,
                                      dump.chip) != 0)
            goto done;
        text = bank_render_d(perfs[i], &prepared[i], &bank,
                             is_scc ? perfs[i]->segs->waveforms : NULL,
                             is_scc ? perfs[i]->segs->n_waveforms : 0,
                             &dump);
        bank_prepared_free(&prepared[i]);
        if (!text)
            goto done;
        if (lc_write_named(lc, is_scc ? ".scc.target.mml"
                                      : ".psg.target.mml",
                           text) != 0) {
            free(text);
            goto done;
        }
        texts[is_scc ? 1 : 0] = text;
    }
    rc = 0;
done:
    if (rc != 0) {
        bank_prepared_free(&prepared[0]);
        bank_prepared_free(&prepared[1]);
    }
    counter_free(&counts);
    bank_free(&bank);
    if (rc != 0)
        lc_fail(lc, "ValueError", "envelope bank flush failed");
    (void)order;
    return rc;
}

/* ---------------------------------------------------------------- */
/* the OPLL legacy pipeline (opll_mml.process_opll_csv)              */
/* ---------------------------------------------------------------- */

static size_t non_ws_count(const char *text)
{
    size_t n = 0;
    for (; *text; text++)
        if (!isspace((unsigned char)*text))
            n++;
    return n;
}

static int process_opll(LC *lc, char **opll_text_out)
{
    AccPlan *acc = lc->acc;
    int num_channels = lc->opll_mode ? 6 : 9;
    char err[1024];
    char *melody = NULL, *rhythm_before = NULL, *rhythm_after = NULL;
    int rc = -1;
    err[0] = '\0';
    /* dump_segments */
    {
        char *name = lc_name(lc, ".opll.segments.csv");
        char *path = lc_path(lc, name);
        FILE *fp = fopen(path, "wb");
        free(name);
        if (!fp) {
            free(path);
            return lc_fail(lc, "ValueError", "segments dump failed");
        }
        segments_write_csv(fp, &acc->opll_segs);
        fclose(fp);
        free(path);
    }
    if (melpat_dump_rhythm(&acc->opll_osegs, lc->outdir, lc->stem) != 0)
        return lc_fail(lc, "ValueError", "rhythm pattern dump failed");
    {
        PatchUpdates sorted;
        MelAnalysis an;
        size_t i;
        memset(&sorted, 0, sizeof sorted);
        memset(&an, 0, sizeof an);
        sorted.n = sorted.cap = acc->opll_updates_ticks.n;
        sorted.v = (PatchUpdate *)xmalloc(
            (sorted.n ? sorted.n : 1) * sizeof *sorted.v);
        for (i = 0; i < sorted.n; i++)
            sorted.v[i] = acc->opll_updates_ticks.v[i];
        patch_updates_sort(&sorted);
        if (ot_mel_analyze(&acc->opll_osegs, &sorted, &an) != 0) {
            patch_updates_free(&sorted);
            return lc_fail(lc, "ValueError",
                           "melody analysis failed");
        }
        if (melpat_dump_opll(&acc->opll_osegs, &an, lc->outdir, lc->stem,
                             err, sizeof err) != 0) {
            ot_mel_analysis_free(&an);
            patch_updates_free(&sorted);
            return lc_fail(lc, "ValueError", err);
        }
        ot_mel_analysis_free(&an);
        patch_updates_free(&sorted);
    }
    if (mml_write_opll_pass0(lc->outdir, lc->stem, &acc->opll_segs,
                             &acc->opll_state, lc->opll_mode) != 0 ||
        mml_write_opll_compress(lc->outdir, lc->stem, &acc->opll_segs,
                                &acc->opll_state, lc->opll_mode) != 0)
        return lc_fail(lc, "ValueError", "OPLL MML write failed");
    melody = opll_target_render_d(&acc->opll_osegs,
                                  &acc->opll_updates_ticks,
                                  num_channels, lc->outdir, lc->stem);
    if (!melody)
        return lc_fail(lc, "ValueError", "OPLL target render failed");
    {
        char *name = lc_name(lc, ".opll.rhythm.collisions.csv");
        char *path = lc_path(lc, name);
        int crc = rhythm_collisions_write(&acc->opll_osegs, path, err,
                                          sizeof err);
        free(name);
        free(path);
        if (crc != 0) {
            free(melody);
            return lc_fail(lc, "ValueError", err);
        }
    }
    rhythm_before = rhythm_render(&acc->opll_osegs, 0, lc->trace_end, 1);
    if (!rhythm_before) {
        free(melody);
        return lc_fail(lc, "ValueError", "rhythm render failed");
    }
    rhythm_after = rhythm_optimize(rhythm_before, 0);
    if (!rhythm_after)
        goto done;
    {
        StrBuf header;
        sb_init(&header);
        sb_printf(&header, "#opll_mode %d\n#tempo 225\n", lc->opll_mode);
        {
            StrBuf text;
            sb_init(&text);
            sb_puts(&text, header.buf ? header.buf : "");
            sb_puts(&text, rhythm_before);
            if (lc_write_named(lc, ".opll.rhythm.before.target.mml",
                               text.buf ? text.buf : "") != 0) {
                sb_free(&text);
                sb_free(&header);
                goto done;
            }
            sb_free(&text);
        }
        {
            StrBuf text;
            sb_init(&text);
            sb_puts(&text, header.buf ? header.buf : "");
            sb_puts(&text, rhythm_after);
            if (lc_write_named(lc, ".opll.rhythm.after.target.mml",
                               text.buf ? text.buf : "") != 0) {
                sb_free(&text);
                sb_free(&header);
                goto done;
            }
            sb_free(&text);
        }
        sb_free(&header);
    }
    {
        CsvTable t;
        char num[32];
        char **row;
        memset(&t, 0, sizeof t);
        t.nfields = 3;
        t.fields = (char **)xmalloc(3 * sizeof *t.fields);
        t.fields[0] = xstrdup("stage");
        t.fields[1] = xstrdup("characters");
        t.fields[2] = xstrdup("non_whitespace_characters");
        t.rows = (char ***)xmalloc(2 * sizeof *t.rows);
        t.caprows = 2;
        row = (char **)xmalloc(3 * sizeof *row);
        row[0] = xstrdup("before");
        snprintf(num, sizeof num, "%zu", strlen(rhythm_before));
        row[1] = xstrdup(num);
        snprintf(num, sizeof num, "%zu", non_ws_count(rhythm_before));
        row[2] = xstrdup(num);
        t.rows[t.nrows++] = row;
        row = (char **)xmalloc(3 * sizeof *row);
        row[0] = xstrdup("after");
        snprintf(num, sizeof num, "%zu", strlen(rhythm_after));
        row[1] = xstrdup(num);
        snprintf(num, sizeof num, "%zu", non_ws_count(rhythm_after));
        row[2] = xstrdup(num);
        t.rows[t.nrows++] = row;
        {
            char *name = lc_name(lc, ".opll.rhythm.optimization.csv");
            char *path = lc_path(lc, name);
            if (csvtab_write(path, &t) != 0) {
                free(name);
                free(path);
                csvtab_free(&t);
                goto done;
            }
            free(name);
            free(path);
        }
        csvtab_free(&t);
    }
    {
        StrBuf text;
        sb_init(&text);
        sb_puts(&text, melody);
        sb_puts(&text, rhythm_after);
        if (lc_write_named(lc, ".opll.target.mml",
                           text.buf ? text.buf : "") != 0) {
            sb_free(&text);
            goto done;
        }
        *opll_text_out = sb_steal(&text);
    }
    if (mml_write_opll_debug(lc->outdir, lc->stem, &acc->opll_segs,
                             &acc->opll_state, lc->opll_mode) != 0)
        goto done;
    rc = 0;
done:
    free(melody);
    free(rhythm_before);
    free(rhythm_after);
    if (rc != 0 && lc->error_type[0] == '\0')
        lc_fail(lc, "ValueError", "OPLL pipeline failed");
    return rc;
}

/* ---------------------------------------------------------------- */
/* normalize_outputs (py/note_normalization.py)                      */
/* ---------------------------------------------------------------- */

/* CPython repr() of a float, via the JSON writer. */
static char *dbl_repr(double value)
{
    JVal *v = jv_double(value);
    char *text = jv_dumps(v, 0, 1);
    jv_free(v);
    return text;
}

/* asdict(TimingPlan), serialized as plan_mapper_choose does. */
static JVal *timing_plan_jval(const TimingPlan *plan)
{
    JVal *timing = jv_object();
    jv_set(timing, "tempo", jv_int(plan->tempo));
    jv_set(timing, "grid", jv_int(plan->grid));
    jv_set(timing, "samples_per_grid", jv_double(plan->samples_per_grid));
    jv_set(timing, "phase_samples", jv_double(plan->phase_samples));
    jv_set(timing, "coverage", jv_double(plan->coverage));
    /* sample_threshold() returns an int in Python. */
    jv_set(timing, "tolerance_samples",
           jv_int((long long)plan->tolerance_samples));
    return timing;
}

/* json.dumps() of one FM state tuple. */
static char *state_tuple_json(long octave, const char *note, long voice,
                              long volume, long sus, const char *patch_hex)
{
    JVal *arr = jv_array();
    char *text;
    jv_push(arr, jv_int(octave));
    jv_push(arr, jv_string(note));
    jv_push(arr, jv_int(voice));
    jv_push(arr, jv_int(volume));
    jv_push(arr, jv_int(sus));
    jv_push(arr, jv_string(patch_hex));
    text = jv_dumps(arr, 0, 1);
    jv_free(arr);
    return text;
}

/* json.dumps() of one evidence row's target_state_runs. */
static char *kept_runs_json(const NEvidence *row)
{
    JVal *arr = jv_array();
    size_t i;
    char *text;
    for (i = 0; i < row->nkept; i++) {
        const NKeptRun *kept = &row->kept[i];
        JVal *entry = jv_array();
        JVal *value = jv_array();
        jv_push(entry, jv_int(kept->offset));
        if (kept->gate_offset_is_int)
            jv_push(entry, jv_int((long long)kept->gate_offset));
        else
            jv_push(entry, jv_double(kept->gate_offset));
        jv_push(value, jv_int(kept->octave));
        jv_push(value, jv_string(kept->note));
        jv_push(value, jv_int(kept->voice));
        jv_push(value, jv_int(kept->volume));
        jv_push(value, jv_int(kept->sus));
        jv_push(value, jv_string(kept->patch_hex));
        jv_push(entry, value);
        jv_push(arr, entry);
    }
    text = jv_dumps(arr, 0, 1);
    jv_free(arr);
    return text;
}

static void csv_header(FILE *fp, const char *const *cols, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++)
        csvw_field(fp, cols[i], i == 0);
    csvw_endl(fp);
}

static void write_normalized_notes(LC *lc, const NEvidenceVec *evidence)
{
    static const char *const cols[] = {
        "ch", "note_index", "segment_indices", "source_start_samples",
        "source_end_samples", "target_start_step", "target_gate_end_step",
        "target_end_step", "onset_delta_samples", "gate_delta_samples",
        "terminal_unclosed", "quantized_state_runs", "target_state_runs"
    };
    char *name = lc_name(lc, ".opll.normalized.notes.csv");
    char *path = lc_path(lc, name);
    FILE *fp = fopen(path, "wb");
    size_t i;
    free(name);
    free(path);
    if (!fp)
        return;
    csv_header(fp, cols, sizeof cols / sizeof *cols);
    for (i = 0; i < evidence->n; i++) {
        const NEvidence *row = &evidence->v[i];
        JVal *dropped = jv_array();
        char *dropped_text, *kept_text, *num;
        size_t k;
        for (k = 0; k < row->ndropped; k++)
            jv_push(dropped, jv_int(row->dropped[k]));
        dropped_text = jv_dumps(dropped, 0, 1);
        jv_free(dropped);
        kept_text = kept_runs_json(row);
        csvw_int(fp, row->channel, 1);
        csvw_int(fp, row->note_index, 0);
        csvw_field(fp, row->segment_indices, 0);
        csvw_int(fp, row->source_start, 0);
        if (row->has_source_end)
            csvw_int(fp, row->source_end, 0);
        else
            csvw_field(fp, "", 0);
        csvw_int(fp, row->target_start_step, 0);
        if (row->gate_end_is_int)
            csvw_int(fp, (long long)row->target_gate_end_step, 0);
        else {
            num = dbl_repr(row->target_gate_end_step);
            csvw_field(fp, num, 0);
            free(num);
        }
        csvw_int(fp, row->target_end_step, 0);
        num = dbl_repr(row->onset_delta);
        csvw_field(fp, num, 0);
        free(num);
        if (row->has_gate_delta) {
            num = dbl_repr(row->gate_delta);
            csvw_field(fp, num, 0);
            free(num);
        } else {
            csvw_field(fp, "", 0);
        }
        csvw_field(fp, row->terminal_unclosed ? "True" : "False", 0);
        csvw_field(fp, dropped_text, 0);
        csvw_field(fp, kept_text, 0);
        csvw_endl(fp);
        free(dropped_text);
        free(kept_text);
    }
    fclose(fp);
}

static void write_normalized_loops(LC *lc, const NLoopRows *loops)
{
    static const char *const cols[] = {
        "ch", "occurrence_id", "parent_id", "depth", "pattern_id",
        "unit_start", "unit_end", "unit_width", "repeats",
        "emitted_repeats", "status", "strategy", "candidate_status"
    };
    char *name = lc_name(lc, ".opll.normalized.loops.csv");
    char *path = lc_path(lc, name);
    FILE *fp = fopen(path, "wb");
    size_t i;
    free(name);
    free(path);
    if (!fp)
        return;
    csv_header(fp, cols, sizeof cols / sizeof *cols);
    for (i = 0; i < loops->n; i++) {
        const PlanRow *row = &loops->v[i].row;
        csvw_int(fp, loops->v[i].ch, 1);
        csvw_int(fp, row->occurrence_id, 0);
        if (row->parent_id >= 0)
            csvw_int(fp, row->parent_id, 0);
        else
            csvw_field(fp, "", 0);
        csvw_int(fp, row->depth, 0);
        csvw_int(fp, row->pattern_id, 0);
        csvw_int(fp, row->unit_start, 0);
        csvw_int(fp, row->unit_end, 0);
        csvw_int(fp, row->unit_width, 0);
        csvw_int(fp, row->repeats, 0);
        csvw_int(fp, row->emitted_repeats, 0);
        csvw_field(fp, row->applied ? "applied"
                                    : "expanded_different_commands", 0);
        csvw_field(fp, "source_plan", 0);
        /* both Python loop-report producers (SourceLoopPlan.render
         * and performed_patterns.compress) copy the final status
         * into candidate_status after rendering */
        csvw_field(fp, row->applied ? "applied"
                                    : "expanded_different_commands", 0);
        csvw_endl(fp);
    }
    fclose(fp);
}

static void write_short_states_csv(LC *lc, const NStateEvidenceVec *rows,
                                   int applied)
{
    static const char *const cols[] = {
        "ch", "note_index", "run_index", "source_start_samples",
        "source_end_samples", "duration_samples",
        "source_segment_indices", "state", "action", "protected",
        "threshold_samples", "applied"
    };
    char *name = lc_name(lc, ".fm.short_states.csv");
    char *path = lc_path(lc, name);
    FILE *fp = fopen(path, "wb");
    size_t i;
    free(name);
    free(path);
    if (!fp)
        return;
    csv_header(fp, cols, sizeof cols / sizeof *cols);
    for (i = 0; i < rows->n; i++) {
        const NStateEvidence *row = &rows->v[i];
        char *state = state_tuple_json(row->octave, row->note, row->voice,
                                       row->volume, row->sus,
                                       row->patch_hex);
        csvw_int(fp, row->channel, 1);
        csvw_int(fp, row->note_index, 0);
        csvw_int(fp, row->run_index, 0);
        csvw_int(fp, row->start, 0);
        csvw_int(fp, row->stop, 0);
        csvw_int(fp, row->stop - row->start, 0);
        csvw_field(fp, row->segment_indices, 0);
        csvw_field(fp, state, 0);
        csvw_field(fp, row->omitted ? "omit_internal_state" : "retain", 0);
        csvw_field(fp, row->protected_ ? "True" : "False", 0);
        csvw_int(fp, row->threshold, 0);
        csvw_field(fp, applied ? "True" : "False", 0);
        csvw_endl(fp);
        free(state);
    }
    fclose(fp);
}

/* normalize_outputs() over the accepted decision mapper.  texts[]
 * and *opll_text hold the current target texts (already written to
 * their target.mml files).  Returns 0 with the report stored in
 * lc->norm_report and the applied tempo in *tempo_out (-1 when
 * unchanged); returns -1 after lc_fail when the stage itself raises
 * (an accepted shared clock the backend rejected, or a
 * non-ValueError from the no-mapper plan_melody). */
static int normalize_stage(LC *lc, char *texts[2], char **opll_text,
                           long *tempo_out)
{
    const PlanMapper *mapper = lc->mapper;
    const OSegSet *segments = &lc->acc->opll_osegs;
    int num_channels = lc->opll_mode ? 6 : 9;
    JVal *report = jv_object();
    if (lc->norm_report) {
        jv_free(lc->norm_report);
        lc->norm_report = NULL;
    }
    const TimingPlan *plan = NULL;
    const NMelody *melody_plan = NULL;
    const NEvidenceVec *evidence = NULL;
    const NStateEvidenceVec *state_rows = NULL;
    TimingPlan *own_plan = NULL;
    NMelody *own_melody = NULL;
    NEvidenceVec own_evidence;
    NStateEvidenceVec own_states;
    const char *fail_reason = NULL;
    char *melody = NULL, *expanded = NULL, *compacted = NULL;
    char *rhythm_text = NULL, *repl_psg = NULL, *repl_scc = NULL;
    NLoopRows loops;
    double maximum_rhythm = 0;
    int applied = 0, rejected = 0;
    size_t i;
    memset(&own_evidence, 0, sizeof own_evidence);
    memset(&own_states, 0, sizeof own_states);
    memset(&loops, 0, sizeof loops);
    *tempo_out = -1;

    /* Stale diagnostics from an earlier run are unlinked first. */
    {
        static const char *const stale[] = {
            ".opll.normalized.expanded.mml", ".opll.normalized.notes.csv",
            ".opll.normalized.loops.csv", ".opll.before.normalize.mml",
            ".psg.before.normalize.mml", ".scc.before.normalize.mml",
            ".fm.short_states.csv"
        };
        for (i = 0; i < sizeof stale / sizeof *stale; i++) {
            char *name = lc_name(lc, stale[i]);
            char *path = lc_path(lc, name);
            remove(path);
            free(name);
            free(path);
        }
    }

    jv_set(report, "status", jv_string("unchanged"));
    jv_set(report, "reason", jv_string("no confident shared clock"));
    jv_set(report, "source_segments_unchanged", jv_bool(1));
    jv_set(report, "enabled", jv_bool(1));
    jv_set(report, "applied", jv_bool(0));
    jv_set(report, "normalization_ms", jv_double(8.0));
    jv_set(report, "configured_threshold_samples", jv_int(352));
    jv_set(report, "fm_state_ms", jv_double(24.0));
    jv_set(report, "fm_state_samples", jv_int(1058));
    jv_set(report, "whole_gate_omission", jv_bool(0));
    jv_set(report, "fm_state_scope", jv_string("OPLL melody only"));
    jv_set(report, "psg_scc_curves_filtered", jv_bool(0));

    if (mapper) {
        plan = mapper->plan;
        melody_plan = mapper->melody;
        evidence = &mapper->evidence;
        state_rows = &mapper->state_evidence;
        jv_set(report, "shared_musical_decisions", jv_bool(1));
        jv_set(report, "shared_clock_applied", jv_bool(plan != NULL));
        if (!plan) {
            const JVal *reason = mapper->report
                                     ? obj_get(mapper->report, "reason")
                                     : NULL;
            if (reason && reason->kind == JV_STRING)
                jv_set(report, "reason", jv_string(reason->text));
            else if (reason && reason->kind == JV_NULL)
                jv_set(report, "reason", jv_null());
        }
    } else {
        /* decision_mapper=None: infer_timing + plan_melody run
         * inside normalize_outputs' try in Python. */
        own_plan = infer_timing(segments, 352);
        plan = own_plan;
        if (plan) {
            own_melody = plan_melody_ex(segments,
                                        &lc->acc->opll_updates_vg, plan,
                                        num_channels, 1058, &own_evidence,
                                        &own_states);
            if (!own_melody) {
                if (!plan_melody_error_is_value()) {
                    lc_fail(lc, "TypeError", plan_melody_error());
                    jv_free(report);
                    free(own_plan);
                    return -1;
                }
                fail_reason = plan_melody_error();
            }
            melody_plan = own_melody;
            evidence = &own_evidence;
            state_rows = &own_states;
        }
    }

    if (plan) {
        jv_set(report, "timing", timing_plan_jval(plan));
        if (!fail_reason && melody_plan) {
            for (i = 0; i < melody_plan->npatches && !fail_reason; i++)
                if (melody_plan->patches[i].voice > 255)
                    fail_reason = "Normalized custom voices exceed the "
                                  "MGSDRV voice range";
            for (i = 0; i < melody_plan->ntracks && !fail_reason; i++)
                if (melody_plan->tracks[i].channel >= num_channels &&
                    melody_plan->tracks[i].nnotes)
                    fail_reason = "Accepted melodic voices exceed the "
                                  "selected MGSDRV OPLL layout";
        }
        if (!fail_reason && melody_plan &&
            render_melody_r(melody_plan, plan, num_channels, &melody,
                            &expanded, &loops) != 0) {
            /* The remaining render failure is the source-plan
             * expanded-token assertion, which Python does not catch
             * as a ValueError here. */
            lc_fail(lc, "AssertionError",
                    "source loop render changed the expanded commands");
            jv_free(report);
            free(own_plan);
            if (own_melody)
                nmelody_free(own_melody);
            nevidence_free(&own_evidence);
            nstate_evidence_free(&own_states);
            return -1;
        }
        if (!fail_reason && melody) {
            OSegSet proxies;
            memset(&proxies, 0, sizeof proxies);
            if (retime_rhythm(segments, plan, &proxies,
                              &maximum_rhythm) != 0) {
                fail_reason = retime_rhythm_error();
            } else {
                long minimum = plan->tempo / 75 > 1 ? plan->tempo / 75 : 1;
                long end = 0;
                int ch;
                size_t ri;
                for (ch = 0; ch < OSEG_MAX_CH; ch++)
                    for (ri = 0; ri < segments->n[ch]; ri++) {
                        const OSeg *row = &segments->rows[ch][ri];
                        if (row->has_vgmticks_end) {
                            long cand = py_round(plan_position(
                                plan, (double)row->vgmticks_end));
                            if (cand > end)
                                end = cand;
                        }
                    }
                for (ch = 9; ch <= 13; ch++)
                    for (ri = 0; ri < proxies.n[ch]; ri++) {
                        long cand = proxies.rows[ch][ri].tick_start +
                                    minimum;
                        if (cand > end)
                            end = cand;
                    }
                {
                    RGroup *groups;
                    size_t ngroups = 0;
                    char *rendered;
                    groups = rhythm_group_segments(&proxies, &ngroups);
                    rendered = rhythm_render_groups(groups, ngroups, 1,
                                                    end, minimum);
                    rhythm_groups_free(groups, ngroups);
                    if (!rendered) {
                        fail_reason = "rhythm render failed";
                    } else {
                        rhythm_text = rhythm_optimize(rendered, 0);
                        free(rendered);
                        if (!rhythm_text)
                            fail_reason = "rhythm render failed";
                    }
                }
                retime_proxies_free(&proxies);
            }
        }
        if (!fail_reason && melody) {
            if (lc->has_psg) {
                repl_psg = retime_controls(texts[0], plan,
                                           &lc->acc->psg_segs);
                if (!repl_psg)
                    fail_reason = "A PSG/SCC boundary would exceed "
                                  "the correction tolerance";
            }
            if (!fail_reason && lc->has_scc) {
                repl_scc = retime_controls(texts[1], plan,
                                           &lc->acc->scc_segs);
                if (!repl_scc)
                    fail_reason = "A PSG/SCC boundary would exceed "
                                  "the correction tolerance";
            }
        }
        if (!fail_reason && melody) {
            if (!text_timeline_equal(melody, expanded)) {
                fail_reason = "Normalized loop projection changed "
                              "expanded commands/times";
            } else {
                compacted = compact_melody(melody);
                if (!compacted ||
                    !melodic_timeline_equal(compacted, melody))
                    fail_reason = "Normalized notation optimization "
                                  "changed effective note states";
            }
        }
        if (!fail_reason && melody) {
            double max_onset = 0, max_gate = 0;
            long applied_loops = 0;
            int any_gate = 0;
            size_t k;
            for (k = 0; k < evidence->n; k++) {
                double d = evidence->v[k].onset_delta;
                if (d < 0)
                    d = -d;
                if (d > max_onset)
                    max_onset = d;
                if (evidence->v[k].has_gate_delta) {
                    double g = evidence->v[k].gate_delta;
                    any_gate = 1;
                    if (g < 0)
                        g = -g;
                    if (g > max_gate)
                        max_gate = g;
                }
            }
            for (k = 0; k < loops.n; k++)
                if (loops.v[k].row.applied)
                    applied_loops++;
            applied = 1;
            jv_set(report, "status", jv_string("applied"));
            jv_set(report, "applied", jv_bool(1));
            jv_set(report, "reason", jv_string(""));
            jv_set(report, "target_note_count",
                   jv_int((long long)evidence->n));
            if (maximum_rhythm > 0)
                jv_set(report, "maximum_rhythm_shift_samples",
                       jv_double(maximum_rhythm));
            else
                jv_set(report, "maximum_rhythm_shift_samples", jv_int(0));
            jv_set(report, "applied_loops", jv_int(applied_loops));
            jv_set(report, "compression_preserves_expanded_timeline",
                   jv_bool(1));
            jv_set(report, "notation_preserves_effective_states",
                   jv_bool(1));
            jv_set(report, "melody_characters_before_notation",
                   jv_int((long long)strlen(melody)));
            jv_set(report, "melody_characters_after_notation",
                   jv_int((long long)strlen(compacted)));
            if (evidence->n)
                jv_set(report, "maximum_onset_shift_samples",
                       jv_double(max_onset));
            else
                jv_set(report, "maximum_onset_shift_samples", jv_int(0));
            if (any_gate)
                jv_set(report, "maximum_gate_shift_samples",
                       jv_double(max_gate));
            else
                jv_set(report, "maximum_gate_shift_samples", jv_int(0));
            /* Replace the target files (before-images first). */
            {
                char *new_opll;
                StrBuf sb;
                sb_init(&sb);
                sb_puts(&sb, compacted);
                sb_puts(&sb, rhythm_text);
                new_opll = sb_steal(&sb);
                lc_write_named(lc, ".opll.before.normalize.mml",
                               *opll_text);
                lc_write_named(lc, ".opll.target.mml", new_opll);
                free(*opll_text);
                *opll_text = new_opll;
            }
            if (repl_psg) {
                lc_write_named(lc, ".psg.before.normalize.mml", texts[0]);
                lc_write_named(lc, ".psg.target.mml", repl_psg);
                free(texts[0]);
                texts[0] = repl_psg;
                repl_psg = NULL;
            }
            if (repl_scc) {
                lc_write_named(lc, ".scc.before.normalize.mml", texts[1]);
                lc_write_named(lc, ".scc.target.mml", repl_scc);
                free(texts[1]);
                texts[1] = repl_scc;
                repl_scc = NULL;
            }
            lc_write_named(lc, ".opll.normalized.expanded.mml", expanded);
            if (evidence->n)
                write_normalized_notes(lc, evidence);
            if (loops.n)
                write_normalized_loops(lc, &loops);
            *tempo_out = plan->tempo;
        }
        if (fail_reason) {
            jv_set(report, "reason", jv_string(fail_reason));
            if (mapper && mapper->plan) {
                jv_set(report, "backend_rejected_shared_clock",
                       jv_bool(1));
                rejected = 1;
            }
        }
    }

    {
        long candidate = 0;
        size_t k;
        if (state_rows)
            for (k = 0; k < state_rows->n; k++)
                if (state_rows->v[k].omitted)
                    candidate++;
        jv_set(report, "candidate_omitted_states", jv_int(candidate));
        jv_set(report, "omitted_states",
               jv_int(applied ? candidate : 0));
        jv_set(report, "state_decisions_applied", jv_bool(applied));
        if (state_rows && state_rows->n)
            write_short_states_csv(lc, state_rows, applied);
        {
            JVal *shorts = jv_object();
            char *text;
            jv_set(shorts, "enabled", jv_bool(1));
            jv_set(shorts, "applied", jv_bool(applied));
            {
                const JVal *reason = obj_get(report, "reason");
                jv_set(shorts, "reason",
                       reason ? jv_clone(reason) : jv_null());
            }
            jv_set(shorts, "threshold_ms", jv_double(24.0));
            jv_set(shorts, "threshold_samples", jv_int(1058));
            jv_set(shorts, "scope", jv_string("OPLL melody only"));
            jv_set(shorts, "source_unchanged", jv_bool(1));
            jv_set(shorts, "omitted_states",
                   jv_int(applied ? candidate : 0));
            jv_set(shorts, "candidate_omitted_states", jv_int(candidate));
            if (state_rows && state_rows->n) {
                char *name = lc_name(lc, ".fm.short_states.csv");
                char *path = lc_path(lc, name);
                jv_set(shorts, "state_decisions_csv", jv_string(path));
                free(name);
                free(path);
            } else {
                jv_set(shorts, "state_decisions_csv", jv_null());
            }
            text = jv_dumps(shorts, 2, 1);
            if (text) {
                lc_write_named(lc, ".fm.short_states.json", text);
                free(text);
            }
            jv_free(shorts);
        }
        {
            char *text = jv_dumps(report, 2, 1);
            if (text) {
                lc_write_named(lc, ".normalization.json", text);
                free(text);
            }
        }
    }
    lc->norm_report = report;
    free(melody);
    free(expanded);
    free(compacted);
    free(rhythm_text);
    free(repl_psg);
    free(repl_scc);
    nloop_rows_free(&loops);
    free(own_plan);
    if (own_melody)
        nmelody_free(own_melody);
    nevidence_free(&own_evidence);
    nstate_evidence_free(&own_states);
    if (rejected) {
        StrBuf sb;
        sb_init(&sb);
        sb_puts(&sb, "MML backend cannot lower the accepted shared "
                     "clock: ");
        sb_puts(&sb, fail_reason ? fail_reason : "");
        lc_fail(lc, "ValueError", sb.buf ? sb.buf : "");
        sb_free(&sb);
        return -1;
    }
    return 0;
}

/* ---------------------------------------------------------------- */
/* volume_curves.json updates and the tie report                     */
/* ---------------------------------------------------------------- */

static char *vc_json_path(const LC *lc, const char *chip)
{
    StrBuf name;
    char *path;
    sb_init(&name);
    sb_puts(&name, lc->stem);
    sb_putc(&name, '.');
    sb_puts(&name, chip);
    sb_puts(&name, ".volume_curves.json");
    path = lc_path(lc, name.buf ? name.buf : "");
    sb_free(&name);
    return path;
}

/* summary.update(applied=True, backend_tie_compensation=True). */
static void vc_json_mark_applied(const LC *lc, const char *chip)
{
    char *path = vc_json_path(lc, chip);
    JVal *summary = read_json_file(path);
    if (summary) {
        jv_set(summary, "applied", jv_bool(1));
        jv_set(summary, "backend_tie_compensation", jv_bool(1));
        write_json_nl(path, summary);
        jv_free(summary);
    }
    free(path);
}

/* The fallback's summary rewrite: candidate_* retain the accepted
 * projection's numbers, the headline counters reset to the base. */
static void vc_json_mark_fallback(const LC *lc, const char *chip,
                                  const char *reason)
{
    char *path = vc_json_path(lc, chip);
    JVal *summary = read_json_file(path);
    if (summary) {
        const JVal *projected = obj_get(summary, "projected_units");
        const JVal *joined = obj_get(summary, "joined_boundaries");
        const JVal *inactive = obj_get(summary, "inactive_reset_joins");
        const JVal *unchanged = obj_get(summary, "unchanged_period_joins");
        const JVal *original = obj_get(summary, "original_units");
        jv_set(summary, "applied", jv_bool(0));
        jv_set(summary, "reason", jv_string(reason));
        jv_set(summary, "candidate_projected_units",
               projected ? jv_clone(projected) : jv_null());
        jv_set(summary, "candidate_joined_boundaries",
               joined ? jv_clone(joined) : jv_null());
        jv_set(summary, "candidate_inactive_reset_joins",
               inactive ? jv_clone(inactive) : jv_null());
        jv_set(summary, "candidate_unchanged_period_joins",
               unchanged ? jv_clone(unchanged) : jv_null());
        jv_set(summary, "projected_units",
               original ? jv_clone(original) : jv_null());
        jv_set(summary, "joined_boundaries", jv_int(0));
        jv_set(summary, "inactive_reset_joins", jv_int(0));
        jv_set(summary, "unchanged_period_joins", jv_int(0));
        write_json_nl(path, summary);
        jv_free(summary);
    }
    free(path);
}

static JVal *curve_pairs_jval(const long *pairs, size_t nruns)
{
    JVal *arr = jv_array();
    size_t i;
    for (i = 0; i < nruns; i++) {
        JVal *pair = jv_array();
        jv_push(pair, jv_int(pairs[2 * i]));
        jv_push(pair, jv_int(pairs[2 * i + 1]));
        jv_push(arr, pair);
    }
    return arr;
}

/* The compensate() report dict as main() reads it back from
 * volume_curves.target.json (status fields already updated). */
static JVal *tie_report_jval(const TieReport *report)
{
    static const char *const chip_names[2] = {"psg", "scc"};
    JVal *rep = jv_object();
    JVal *defs = jv_array();
    size_t r;
    jv_set(rep, "tempo", jv_int(225));
    for (r = 0; r < report->nrows; r++) {
        const TieDefRow *row = &report->rows[r];
        JVal *d = jv_object();
        JVal *usages = jv_array();
        size_t u;
        jv_set(d, "envelope_id", jv_int(row->number));
        jv_set(d, "original_curve",
               curve_pairs_jval(row->original, row->nruns));
        jv_set(d, "encoded_curve",
               curve_pairs_jval(row->encoded, row->nruns));
        jv_set(d, "tie_interval_frames", jv_int(255 / (225 / 75)));
        jv_set(d, "tie_interval_steps", jv_int(255));
        jv_set(d, "padded_holds", jv_int(row->padded_holds));
        for (u = 0; u < row->nusages; u++) {
            const TieUsage *usage = &row->usages[u];
            JVal *uj = jv_object();
            JVal *frames = jv_array();
            size_t f;
            char chname[2];
            chname[0] = usage->channel;
            chname[1] = '\0';
            jv_set(uj, "text",
                   jv_string(chip_names[usage->text_index == 1 ? 1 : 0]));
            jv_set(uj, "channel", jv_string(chname));
            jv_set(uj, "start_step", jv_int(usage->start_step));
            jv_set(uj, "duration_frames",
                   jv_int(usage->duration_frames));
            for (f = 0; f < usage->ntie; f++)
                jv_push(frames, jv_int(usage->tie_frames[f]));
            jv_set(uj, "tie_frames", frames);
            jv_push(usages, uj);
        }
        jv_set(d, "affected_usages", usages);
        jv_push(defs, d);
    }
    jv_set(rep, "definitions", defs);
    jv_set(rep, "affected_usages", jv_int(report->affected_usages));
    jv_set(rep, "compensated_definitions", jv_int((long)report->nrows));
    jv_set(rep, "status", jv_string("applied"));
    jv_set(rep, "applied", jv_bool(1));
    jv_set(rep, "source_segments_unchanged", jv_bool(1));
    return rep;
}

/* The fallback report: status/reason/packaging + the base
 * performances' source-unit mapping. */
static JVal *fallback_report_jval(const LC *lc, const char *reason)
{
    JVal *rep = jv_object();
    JVal *mapping = jv_array();
    Perf *bases[2];
    int i;
    bases[0] = lc->acc->native_psg;
    bases[1] = lc->acc->native_scc;
    jv_set(rep, "status", jv_string("fallback"));
    jv_set(rep, "applied", jv_bool(0));
    jv_set(rep, "reason", jv_string(reason));
    jv_set(rep, "source_segments_unchanged", jv_bool(1));
    jv_set(rep, "fallback",
           jv_string("ordinary complete MGS pipeline"));
    for (i = 0; i < 2; i++) {
        const Perf *perf = bases[i];
        size_t c, n;
        if (!perf)
            continue;
        for (c = 0; c < perf->nchs; c++) {
            const PerfChannel *channel = &perf->chs[c];
            for (n = 0; n < channel->nnotes; n++) {
                const PerfNote *note = &channel->notes[n];
                JVal *entry = jv_object();
                JVal *indices = jv_array();
                size_t k;
                jv_set(entry, "chip",
                       jv_string(perf->is_scc ? "scc" : "psg"));
                jv_set(entry, "channel", jv_int(channel->ch));
                jv_set(entry, "backend_note", jv_int((long)n));
                for (k = 0; k < note->nindices; k++)
                    jv_push(indices, jv_int(note->indices[k]));
                jv_set(entry, "source_segment_indices", indices);
                jv_set(entry, "start_tick", jv_int(note->start));
                jv_set(entry, "end_tick",
                       jv_int(note->start + note->length));
                jv_push(mapping, entry);
            }
        }
    }
    jv_set(rep, "backend_partition_fallback", jv_bool(1));
    jv_set(rep, "semantic_volume_timeline_unchanged", jv_bool(1));
    jv_set(rep, "shared_clock_preserved", jv_bool(1));
    jv_set(rep, "source_unit_mapping", mapping);
    return rep;
}

/* ---------------------------------------------------------------- */
/* one _convert_mgs run                                              */
/* ---------------------------------------------------------------- */

/* Returns 0 on success, 2 when the tie compensation raised (the
 * caller runs the fallback), -1 on a conversion failure.  On tie
 * success *tie_report receives the report JVal. */
static int run_once(LC *lc, Perf *psg_perf, Perf *scc_perf,
                    int with_ties, JVal **tie_report)
{
    char *texts[2] = {NULL, NULL};      /* [0]=psg, [1]=scc */
    char *opll_text = NULL;
    long normalized_tempo = -1;
    int rc = -1;
    *tie_report = NULL;
    if (process_chip(lc, 1) != 0)
        return -1;
    if (process_chip(lc, 0) != 0)
        return -1;
    if (flush_bank(lc, psg_perf, scc_perf, texts) != 0)
        goto done;
    if (lc->opll_mode && lc->shared) {
        size_t u;
        for (u = 0; u < lc->shared->n_units; u++) {
            const PlanUnit *unit = &lc->shared->units[u];
            if (unit->chip && strcmp(unit->chip, "opll") == 0 &&
                unit->channel >= 6 && !unit->rest &&
                !(unit->articulation &&
                  strcmp(unit->articulation, "inferred_percussion") == 0)) {
                lc_fail(lc, "ValueError",
                        "MGSDRV rhythm layout cannot also represent "
                        "accepted melodic channels 7-9; direct VGM "
                        "remains available");
                goto done;
            }
        }
    }
    if (process_opll(lc, &opll_text) != 0)
        goto done;
    if (normalize_stage(lc, texts, &opll_text, &normalized_tempo) != 0)
        goto done;
    lc->decision_tempo = normalized_tempo;
    if (with_ties) {
        char *pair[2];
        TieReport treport;
        int trc;
        if (lc_write_named(lc, ".psg.before.envelope_ties.mml",
                           texts[0]) != 0 ||
            lc_write_named(lc, ".scc.before.envelope_ties.mml",
                           texts[1]) != 0)
            goto done;
        if (normalized_tempo >= 0) {
            lc_fail(lc, "ValueError",
                    "normalized note splitting requires separately "
                    "validated envelope timing");
            rc = 2;
            goto done;
        }
        pair[0] = xstrdup(texts[0]);
        pair[1] = xstrdup(texts[1]);
        memset(&treport, 0, sizeof treport);
        trc = ties_compensate_r(pair, 2, 225, &treport);
        if (trc != 0) {
            free(pair[0]);
            free(pair[1]);
            ties_report_free(&treport);
            lc_fail(lc, "ValueError", ties_error());
            rc = 2;
            goto done;
        }
        free(texts[0]);
        free(texts[1]);
        texts[0] = pair[0];
        texts[1] = pair[1];
        if (lc_write_named(lc, ".psg.target.mml", texts[0]) != 0 ||
            lc_write_named(lc, ".scc.target.mml", texts[1]) != 0) {
            ties_report_free(&treport);
            goto done;
        }
        vc_json_mark_applied(lc, "psg");
        vc_json_mark_applied(lc, "scc");
        *tie_report = tie_report_jval(&treport);
        ties_report_free(&treport);
        {
            char *name = lc_name(lc, ".volume_curves.target.json");
            char *path = lc_path(lc, name);
            write_json_nl(path, *tie_report);
            free(name);
            free(path);
        }
    }
    {
        char *merged = merge_build(lc->stem, lc->title, lc->opll_mode,
                                   texts[0], texts[1], opll_text,
                                   lc->has_psg, lc->has_scc,
                                   lc->has_opll, lc->decision_tempo);
        char *enhanced, *formatted, *budgeted, *final_text;
        StrBuf prefix;
        if (!merged)
            goto done;
        sb_init(&prefix);
        sb_puts(&prefix, lc->outdir);
        sb_putc(&prefix, '/');
        sb_puts(&prefix, lc->stem);
        enhanced = merge_enhance_macros_d(merged, prefix.buf);
        sb_free(&prefix);
        free(merged);
        if (!enhanced)
            goto done;
        formatted = merge_format_mml(enhanced);
        free(enhanced);
        if (!formatted)
            goto done;
        budgeted = merge_enforce_budget(formatted, 5500);
        free(formatted);
        if (!budgeted)
            goto done;
        final_text = merge_format_loops(budgeted);
        free(budgeted);
        if (!final_text)
            goto done;
        if (lc_write_named(lc, ".mml", final_text) != 0) {
            free(final_text);
            goto done;
        }
        free(final_text);
    }
    rc = 0;
done:
    free(texts[0]);
    free(texts[1]);
    free(opll_text);
    if (rc == -1 && lc->error_type[0] == '\0')
        lc_fail(lc, "ValueError", "conversion failed");
    return rc;
}

/* ---------------------------------------------------------------- */
/* entry point                                                       */
/* ---------------------------------------------------------------- */

static JVal *disabled_record(void)
{
    JVal *record = jv_object();
    jv_set(record, "enabled", jv_bool(0));
    jv_set(record, "applied", jv_bool(0));
    jv_set(record, "status", jv_string("disabled"));
    jv_set(record, "reason",
           jv_string("optional normalization not requested"));
    jv_set(record, "source_segments_unchanged", jv_bool(1));
    jv_set(record, "normalization_ms", jv_double(8.0));
    jv_set(record, "fm_state_ms", jv_double(24.0));
    jv_set(record, "whole_gate_omission", jv_bool(0));
    jv_set(record, "fm_state_scope",
           jv_string("OPLL melody within accepted normalization only"));
    jv_set(record, "psg_scc_curves_filtered", jv_bool(0));
    jv_set(record, "omitted_states", jv_int(0));
    return record;
}

int legacy_convert(const uint8_t *data, size_t size,
                   const VgmHeader *header, const char *outdir,
                   const char *stem, AccPlan *acc, const Plan *shared,
                   const PlanMapper *mapper, int dump_passes,
                   LegacyResult *result)
{
    LC lc;
    JVal *record;
    int rc;
    memset(&lc, 0, sizeof lc);
    memset(result, 0, sizeof *result);
    lc.decision_tempo = -1;
    lc.data = data;
    lc.size = size;
    lc.header = header;
    lc.outdir = outdir;
    lc.stem = stem;
    lc.acc = acc;
    lc.shared = shared;
    lc.mapper = mapper;
    lc.dump_passes = dump_passes;
    lc.has_psg = trace_has_data(&lc, "_trace.psg.csv");
    lc.has_scc = trace_has_data(&lc, "_trace.scc.csv");
    lc.has_opll = trace_has_data(&lc, "_trace.opll.csv");
    trace_facts(&lc);
    lc.title = gd3_title(data, size, header, stem);
    /* main() writes the two disabled-normalization records before
     * _convert_mgs runs. */
    record = disabled_record();
    {
        char *text = jv_dumps(record, 2, 1);
        if (text) {
            lc_write_named(&lc, ".normalization.json", text);
            lc_write_named(&lc, ".fm.short_states.json", text);
            free(text);
        }
    }
    result->normalization = record;
    rc = run_once(&lc, acc->accepted_psg, acc->accepted_scc, 1,
                  &result->volume_curve_target);
    if (lc.norm_report) {
        /* normalize_outputs overwrote both disabled records. */
        jv_free(record);
        result->normalization = lc.norm_report;
        lc.norm_report = NULL;
    }
    if (rc == 2) {
        /* Envelope-tie fallback on the base performances. */
        const char *reason = lc.detail;
        char reason_buf[1024];
        snprintf(reason_buf, sizeof reason_buf, "%s", reason);
        if (!curve_timeline_equal(acc->native_psg, acc->accepted_psg) ||
            !curve_timeline_equal(acc->native_scc, acc->accepted_scc)) {
            result->failed = 1;
            result->error_type = xstrdup("ValueError");
            result->detail = xstrdup(
                "MML partition fallback would change the accepted "
                "volume timeline");
            free(lc.title);
            return 0;
        }
        memset(lc.error_type, 0, sizeof lc.error_type);
        lc.detail[0] = '\0';
        rc = run_once(&lc, acc->native_psg, acc->native_scc, 0,
                      &result->volume_curve_target);
        if (lc.norm_report) {
            jv_free(result->normalization);
            result->normalization = lc.norm_report;
            lc.norm_report = NULL;
        }
        if (rc == 0) {
            JVal *report = fallback_report_jval(&lc, reason_buf);
            char *name = lc_name(&lc, ".volume_curves.target.json");
            char *path = lc_path(&lc, name);
            vc_json_mark_fallback(&lc, "psg", reason_buf);
            vc_json_mark_fallback(&lc, "scc", reason_buf);
            write_json_nl(path, report);
            free(name);
            free(path);
            result->volume_curve_target = report;
        }
    }
    if (rc != 0) {
        result->failed = 1;
        result->error_type = xstrdup(lc.error_type[0] ? lc.error_type
                                                      : "ValueError");
        result->detail = xstrdup(lc.detail);
        if (result->volume_curve_target) {
            jv_free(result->volume_curve_target);
            result->volume_curve_target = NULL;
        }
    }
    free(lc.title);
    return 0;
}

void legacy_result_free(LegacyResult *result)
{
    free(result->error_type);
    free(result->detail);
    if (result->normalization)
        jv_free(result->normalization);
    if (result->volume_curve_target)
        jv_free(result->volume_curve_target);
    memset(result, 0, sizeof *result);
}
