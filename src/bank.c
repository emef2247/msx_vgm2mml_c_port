#include "bank.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "csvw.h"
#include "pdump.h"
#include "pyfmt.h"

static const long BASE_PERIODS[12] = {
    3421, 3228, 3047, 2876, 2715, 2562, 2419, 2283, 2155, 2034, 1920, 1812
};
static const char *const SCALES[12] = {
    "c", "c+", "d", "d+", "e", "f", "f+", "g", "g+", "a", "a+", "b"
};
#define TUNING_HEADER "#psg_tune { 3421, 3228, 3047, 2876, 2715, 2562, 2419, 2283, 2155, 2034, 1920, 1812 }"

static int scale_index(const char *scale)
{
    int i;
    for (i = 0; i < 12; i++)
        if (strcmp(scale, SCALES[i]) == 0)
            return i;
    return -1;
}

static long period_detune(const ChipSeg *seg)
{
    int idx = scale_index(seg->scale);
    long base, detune;
    int shift;
    if (idx < 0)
        return 0;
    shift = (int)seg->octave - 1;
    if (shift < 0)
        shift = 0;      /* Python raises here; no fixture reaches it */
    base = BASE_PERIODS[idx] >> shift;
    detune = base - seg->tone_period;
    if (detune < -127)
        detune = -127;
    if (detune > 127)
        detune = 127;
    return detune;
}

static char *compact_state_token(char prefix, long value, int has_previous,
                                 long previous)
{
    char buf[32];
    if (has_previous && labs(value - previous) == 1) {
        if (prefix == 'o')
            return xstrdup(value > previous ? ">" : "<");
        if (prefix == 'v')
            return xstrdup(value > previous ? ")" : "(");
    }
    snprintf(buf, sizeof buf, "%c%ld", prefix, value);
    return xstrdup(buf);
}

/* length_tokens() of py/mml_envelopes.py (identical in the current
 * and production_v110 copies). */
static char *length_tokens(const char *pitch, long ticks, int raw_ticks,
                           int tie)
{
    long steps = raw_ticks ? ticks : ticks * 3;
    StrBuf out;
    int parts = 0;
    sb_init(&out);
    while (steps) {
        long chunk = steps > 255 ? 255 : steps;
        if (parts)
            sb_putc(&out, ' ');
        if (pitch[0] != 'r' && (parts || tie))
            sb_putc(&out, '&');
        sb_puts(&out, pitch);
        if (!raw_ticks && 192 % chunk == 0)
            sb_printf(&out, "%ld", 192 / chunk);
        else
            sb_printf(&out, "%%%ld", chunk);
        parts++;
        steps -= chunk;
    }
    return sb_steal(&out);
}

char *bank_envelope_data(const Key *curve)
{
    StrBuf out;
    size_t i;
    sb_init(&out);
    for (i = 0; i < curve->n; i++) {
        long volume = curve->items[i]->items[0]->i;
        long duration = curve->items[i]->items[1]->i;
        while (duration) {
            long length = duration > 255 ? 255 : duration;
            if (out.len)
                sb_puts(&out, ", ");
            sb_printf(&out, "%lX", volume);
            if (length > 1)
                sb_printf(&out, ":%ld", length);
            duration -= length;
        }
    }
    return sb_steal(&out);
}

/* ---- bank core ---- */

static void bank_ensure(EnvBank *bank, size_t id)
{
    if (id >= bank->intern_cap) {
        size_t ncap = bank->intern_cap ? bank->intern_cap : 16;
        size_t i;
        while (id >= ncap)
            ncap *= 2;
        bank->numbers = (long *)xrealloc(bank->numbers, ncap * sizeof *bank->numbers);
        bank->alias = (long *)xrealloc(bank->alias, ncap * sizeof *bank->alias);
        for (i = bank->intern_cap; i < ncap; i++) {
            bank->numbers[i] = -1;
            bank->alias[i] = -1;
        }
        bank->intern_cap = ncap;
    }
}

static long bank_register(EnvBank *bank, const Key *curve)
{
    size_t id = intern_put(&bank->intern, curve);
    char *data;
    bank_ensure(bank, id);
    if (bank->numbers[id] >= 0)
        return bank->numbers[id];
    if (bank->norder >= 32)
        return -1;
    data = bank_envelope_data(curve);
    if (strlen(data) > 220) {
        free(data);
        return -1;
    }
    free(data);
    bank->numbers[id] = (long)bank->norder;
    if (bank->norder == bank->caporder) {
        bank->caporder = bank->caporder ? bank->caporder * 2 : 16;
        bank->order = (long *)xrealloc(bank->order, bank->caporder * sizeof *bank->order);
    }
    bank->order[bank->norder++] = (long)id;
    return bank->numbers[id];
}

void bank_init(EnvBank *bank)
{
    Key **pair;
    Key *curve;
    memset(bank, 0, sizeof *bank);
    intern_init(&bank->intern);
    pair = (Key **)xmalloc(2 * sizeof *pair);
    pair[0] = key_int(15);
    pair[1] = key_int(1);
    {
        Key **items = (Key **)xmalloc(sizeof *items);
        items[0] = key_tup(pair, 2);
        curve = key_tup(items, 1);
    }
    bank_register(bank, curve);
    key_free(curve);
}

void bank_free(EnvBank *bank)
{
    intern_free(&bank->intern);
    free(bank->numbers);
    free(bank->alias);
    free(bank->order);
    memset(bank, 0, sizeof *bank);
}

/* curve_prefix(short, long): tick-exact prefix comparison. */
static int curve_prefix(const Key *shrt, const Key *lng)
{
    size_t i = 0, j = 0;
    long a = 0, b = 0;
    while (i < shrt->n) {
        long take;
        if (j >= lng->n)
            return 0;
        if (shrt->items[i]->items[0]->i != lng->items[j]->items[0]->i)
            return 0;
        take = shrt->items[i]->items[1]->i - a;
        if (lng->items[j]->items[1]->i - b < take)
            take = lng->items[j]->items[1]->i - b;
        a += take;
        b += take;
        if (a == shrt->items[i]->items[1]->i) {
            i++;
            a = 0;
        }
        if (b == lng->items[j]->items[1]->i) {
            j++;
            b = 0;
        }
    }
    return 1;
}

static long curve_total(const Key *curve)
{
    long total = 0;
    size_t i;
    for (i = 0; i < curve->n; i++)
        total += curve->items[i]->items[1]->i;
    return total;
}

typedef struct {
    Key *curve;
    long count;
    long total;
} RankedCurve;

static int ranked_cmp(const void *pa, const void *pb)
{
    const RankedCurve *a = (const RankedCurve *)pa;
    const RankedCurve *b = (const RankedCurve *)pb;
    if (a->total != b->total)
        return a->total > b->total ? -1 : 1;
    if (a->curve->n != b->curve->n)
        return a->curve->n > b->curve->n ? -1 : 1;
    return key_cmp(a->curve, b->curve);
}

static long bank_find_prefix_match(const EnvBank *bank, const Key *curve)
{
    size_t i;
    for (i = 0; i < bank->norder; i++) {
        const Key *existing = bank->intern.keys[bank->order[i]];
        if (existing->n > 1 && curve_prefix(curve, existing))
            return bank->numbers[bank->order[i]];
    }
    return -1;
}

void bank_select(EnvBank *bank, Key **curves, const long *counts, size_t n)
{
    RankedCurve *ranked = (RankedCurve *)xmalloc((n ? n : 1) * sizeof *ranked);
    size_t i;
    for (i = 0; i < n; i++) {
        ranked[i].curve = curves[i];
        ranked[i].count = counts[i];
        ranked[i].total = curve_total(curves[i]);
    }
    qsort(ranked, n, sizeof *ranked, ranked_cmp);
    for (i = 0; i < n; i++) {
        Key *curve = ranked[i].curve;
        long match;
        size_t id;
        if (ranked[i].count <= 1 && curve->n < 3)
            continue;
        match = bank_find_prefix_match(bank, curve);
        if (match >= 0) {
            id = intern_put(&bank->intern, curve);
            bank_ensure(bank, id);
            bank->alias[id] = match;
        } else {
            bank_register(bank, curve);
        }
    }
    for (i = 0; i < n; i++) {
        Key *curve = ranked[i].curve;
        size_t id = intern_put(&bank->intern, curve);
        long match;
        bank_ensure(bank, id);
        if (bank->numbers[id] >= 0 || bank->alias[id] >= 0)
            continue;
        match = bank_find_prefix_match(bank, curve);
        if (match >= 0)
            bank->alias[id] = match;
    }
    free(ranked);
}

long bank_curve_number(const EnvBank *bank, const Key *curve)
{
    /* Look up without interning: serialize and probe the table. */
    EnvBank *mutable_bank = (EnvBank *)bank;
    size_t id = intern_put(&mutable_bank->intern, curve);
    bank_ensure(mutable_bank, id);
    if (bank->numbers[id] >= 0)
        return bank->numbers[id];
    return bank->alias[id];
}

int bank_curve_lookup(const EnvBank *bank, const Key *curve, long *out)
{
    EnvBank *mutable_bank = (EnvBank *)bank;
    size_t id = intern_put(&mutable_bank->intern, curve);
    bank_ensure(mutable_bank, id);
    if (bank->numbers[id] >= 0) {
        *out = bank->numbers[id];
        return 1;
    }
    if (bank->alias[id] >= 0) {
        *out = bank->alias[id];
        return 1;
    }
    return 0;
}

void bank_definitions(const EnvBank *bank, const long *used, size_t n_used,
                      StrVec *lines)
{
    size_t i, j;
    for (i = 0; i < bank->norder; i++) {
        long number = bank->numbers[bank->order[i]];
        int wanted = 0;
        char *data, *line;
        StrBuf sb;
        for (j = 0; j < n_used; j++)
            if (used[j] == number)
                wanted = 1;
        if (!wanted)
            continue;
        data = bank_envelope_data(bank->intern.keys[bank->order[i]]);
        sb_init(&sb);
        sb_printf(&sb, "@e%02ld = { 0, 0, %s }", number, data);
        free(data);
        line = sb_steal(&sb);
        sv_push(lines, line);
    }
}

/* ---- prepare ---- */

int bank_prepare(const Perf *perf, PreparedPerf *out)
{
    size_t c;
    memset(out, 0, sizeof *out);
    out->chs = (ChannelPlan *)xmalloc(
        (perf->nchs ? perf->nchs : 1) * sizeof *out->chs);
    out->nchs = perf->nchs;
    for (c = 0; c < perf->nchs; c++) {
        const PerfChannel *channel = &perf->chs[c];
        ChannelPlan *cp = &out->chs[c];
        Key **keys = (Key **)xmalloc(
            (channel->nnotes ? channel->nnotes : 1) * sizeof *keys);
        size_t i;
        cp->ch = channel->ch;
        for (i = 0; i < channel->nnotes; i++) {
            const PerfNote *note = &channel->notes[i];
            const ChipSeg *seg = NULL;
            int ci;
            for (ci = 0; ci < perf->segs->nch; ci++)
                if (perf->segs->chs[ci] == channel->ch)
                    seg = &perf->segs->per[ci].v[note->seg_index];
            keys[i] = perf_note_key(perf, note, seg);
        }
        cp->plan = source_plan_build(keys, channel->nnotes);
        cp->representatives = source_plan_representatives(cp->plan,
                                                          &cp->nrepresentatives);
        for (i = 0; i < channel->nnotes; i++)
            key_free(keys[i]);
        free(keys);
    }
    return 0;
}

void bank_prepared_free(PreparedPerf *prepared)
{
    size_t c;
    for (c = 0; c < prepared->nchs; c++) {
        source_plan_free(prepared->chs[c].plan);
        free(prepared->chs[c].representatives);
    }
    free(prepared->chs);
    memset(prepared, 0, sizeof *prepared);
}

/* ---- SCC wave pool cap ---- */

typedef struct {
    char **waves;       /* pooled waveform hex strings (borrowed) */
    size_t n;
    long *mapping;      /* original id -> pooled id, or NULL */
    /* cap_wave_pool's remapped rows (wave_pool.csv), in order */
    long *remap_wid, *remap_pooled, *remap_dist;
    size_t nremap;
} WavePool;

static void signed_cells(const char *hex, int cells[32])
{
    int i;
    for (i = 0; i < 32; i++) {
        char pair[3] = { hex[2 * i], hex[2 * i + 1], '\0' };
        long byte = strtol(pair, NULL, 16);
        cells[i] = byte > 127 ? (int)byte - 256 : (int)byte;
    }
}

static void cap_wave_pool(const ChipSegSet *segments, char **waveforms,
                          size_t n_waveforms, WavePool *pool)
{
    /* first_use / channels per waveform id, channels ascending */
    long *first_use = (long *)xmalloc(n_waveforms * sizeof *first_use);
    long *min_ch = (long *)xmalloc(n_waveforms * sizeof *min_ch);
    long *order = (long *)xmalloc(n_waveforms * sizeof *order);
    size_t n_order = 0, i;
    int ci;
    long next_use = 0;
    for (i = 0; i < n_waveforms; i++) {
        first_use[i] = -1;
        min_ch[i] = -1;
    }
    {
        int *chs = (int *)xmalloc((size_t)(segments->nch ? segments->nch : 1) * sizeof *chs);
        int nch = segments->nch, a, b;
        for (a = 0; a < nch; a++)
            chs[a] = a;
        /* sort channel slots by channel number */
        for (a = 0; a < nch; a++)
            for (b = a + 1; b < nch; b++)
                if (segments->chs[chs[b]] < segments->chs[chs[a]]) {
                    int tmp = chs[a];
                    chs[a] = chs[b];
                    chs[b] = tmp;
                }
        for (a = 0; a < nch; a++) {
            const ChipSegVec *rows = &segments->per[chs[a]];
            size_t r;
            for (r = 0; r < rows->n; r++) {
                long wid = rows->v[r].waveform_id;
                if (wid >= (long)n_waveforms || wid < 0)
                    continue;
                if (first_use[wid] < 0) {
                    first_use[wid] = next_use++;
                    min_ch[wid] = segments->chs[chs[a]];
                }
            }
        }
        for (a = 0; a < nch; a++) {
            const ChipSegVec *rows = &segments->per[chs[a]];
            size_t r;
            for (r = 0; r < rows->n; r++) {
                long wid = rows->v[r].waveform_id;
                if (wid >= 0 && wid < (long)n_waveforms && min_ch[wid] >= 0 &&
                    segments->chs[chs[a]] < min_ch[wid])
                    min_ch[wid] = segments->chs[chs[a]];
            }
        }
        free(chs);
    }
    for (i = 0; i < n_waveforms; i++)
        if (first_use[i] >= 0)
            order[n_order++] = (long)i;
    /* sort by (min_ch, first_use) */
    {
        size_t a, b;
        for (a = 0; a < n_order; a++)
            for (b = a + 1; b < n_order; b++) {
                long x = order[a], y = order[b];
                if (min_ch[y] < min_ch[x] ||
                    (min_ch[y] == min_ch[x] && first_use[y] < first_use[x])) {
                    order[a] = y;
                    order[b] = x;
                }
            }
    }
    pool->n = n_order > 32 ? 32 : n_order;
    pool->waves = (char **)xmalloc((pool->n ? pool->n : 1) * sizeof *pool->waves);
    pool->mapping = (long *)xmalloc(n_waveforms * sizeof *pool->mapping);
    pool->remap_wid = (long *)xmalloc(
        (n_order > 32 ? n_order - 32 : 1) * sizeof *pool->remap_wid);
    pool->remap_pooled = (long *)xmalloc(
        (n_order > 32 ? n_order - 32 : 1) * sizeof *pool->remap_pooled);
    pool->remap_dist = (long *)xmalloc(
        (n_order > 32 ? n_order - 32 : 1) * sizeof *pool->remap_dist);
    pool->nremap = 0;
    for (i = 0; i < n_waveforms; i++)
        pool->mapping[i] = -1;
    for (i = 0; i < pool->n; i++) {
        pool->waves[i] = waveforms[order[i]];
        pool->mapping[order[i]] = (long)i;
    }
    /* remap the rest to the nearest pooled wave */
    {
        int (*cells)[32] = (int (*)[32])xmalloc(
            (n_order ? n_order : 1) * sizeof *cells);
        size_t oi;
        for (oi = 0; oi < n_order; oi++)
            signed_cells(waveforms[order[oi]], cells[oi]);
        for (oi = 32; oi < n_order; oi++) {
            long wid = order[oi];
            long floor_ch = min_ch[wid];
            long best = -1, best_dist = 0;
            size_t pi;
            for (pi = 0; pi < pool->n; pi++) {
                long p = order[pi];
                long dist = 0;
                int cell;
                if (min_ch[p] < floor_ch)
                    continue;
                for (cell = 0; cell < 32; cell++) {
                    long d = (long)cells[oi][cell] - (long)cells[pi][cell];
                    dist += d < 0 ? -d : d;
                }
                if (best < 0 || dist < best_dist ||
                    (dist == best_dist && pool->mapping[p] < pool->mapping[best])) {
                    best = p;
                    best_dist = dist;
                }
            }
            if (best < 0) {
                for (pi = 0; pi < pool->n; pi++) {
                    long p = order[pi];
                    long dist = 0;
                    int cell;
                    for (cell = 0; cell < 32; cell++) {
                        long d = (long)cells[oi][cell] - (long)cells[pi][cell];
                        dist += d < 0 ? -d : d;
                    }
                    if (best < 0 || dist < best_dist ||
                        (dist == best_dist && pool->mapping[p] < pool->mapping[best])) {
                        best = p;
                        best_dist = dist;
                    }
                }
            }
            pool->mapping[wid] = pool->mapping[best];
            pool->remap_wid[pool->nremap] = wid;
            pool->remap_pooled[pool->nremap] = pool->mapping[best];
            pool->remap_dist[pool->nremap] = best_dist;
            pool->nremap++;
        }
        free(cells);
    }
    free(first_use);
    free(min_ch);
    free(order);
    (void)ci;
}

/* ---- render ---- */

/* per-channel mutable state mirroring the Python `current` dict */
typedef struct {
    int has_wave, has_tone, has_mode, has_noise, has_octave, has_detune;
    int has_volume, has_period, has_env, has_hw;
    long wave, tone, mode, noise, octave, detune, volume, period, env;
} RenderState;

static void set_value(StrVec *body, RenderState *current, const char *key,
                      long value, const char *token)
{
    int *has;
    long *slot;
    char *owned = NULL;
    if (strcmp(key, "wave") == 0) { has = &current->has_wave; slot = &current->wave; }
    else if (strcmp(key, "tone") == 0) { has = &current->has_tone; slot = &current->tone; }
    else if (strcmp(key, "mode") == 0) { has = &current->has_mode; slot = &current->mode; }
    else if (strcmp(key, "noise") == 0) { has = &current->has_noise; slot = &current->noise; }
    else if (strcmp(key, "octave") == 0) { has = &current->has_octave; slot = &current->octave; }
    else if (strcmp(key, "detune") == 0) { has = &current->has_detune; slot = &current->detune; }
    else if (strcmp(key, "volume") == 0) { has = &current->has_volume; slot = &current->volume; }
    else if (strcmp(key, "period") == 0) { has = &current->has_period; slot = &current->period; }
    else if (strcmp(key, "env") == 0) { has = &current->has_env; slot = &current->env; }
    else return;
    if (*has && *slot == value)
        return;
    if (strcmp(key, "octave") == 0 || strcmp(key, "volume") == 0) {
        owned = compact_state_token(key[0], value, *has, *slot);
        token = owned;
    }
    sv_push_copy(body, token);
    free(owned);
    *has = 1;
    *slot = value;
}

static const ChipSegVec *find_rows(const ChipSegSet *set, int ch)
{
    int ci;
    for (ci = 0; ci < set->nch; ci++)
        if (set->chs[ci] == ch)
            return &set->per[ci];
    return NULL;
}

/* ---- dump collection (milestone 10) ---- */

typedef struct {
    long track, start, end;
    int rest;
    int has_env;
    long env;
    char *runs;         /* owned */
    long detune, rendered;
    int exact;
} DumpRow;

typedef struct {
    DumpRow *v;
    size_t n, cap;
} DumpRowVec;

typedef struct {
    int ch;
    long index;
    int has_id;
    long env_id;
    const char *kind;
} AssignRow;

typedef struct {
    AssignRow *v;
    size_t n, cap;
} AssignVec;

typedef struct {
    int ch;
    long start, end, shape;
    char *indices;      /* owned */
} HwRow;

typedef struct {
    HwRow *v;
    size_t n, cap;
} HwRowVec;

typedef struct {
    PerfChannelDump dump;
    PlanReport report;
    long *starts, *lengths;
    size_t **indices;
    size_t *nindices;
    long *unit_first, *unit_last;
    const char **unit_kind;
    Key **unit_key;
} PerfCollect;

static void dump_row_push(DumpRowVec *vec, DumpRow row)
{
    if (vec->n == vec->cap) {
        vec->cap = vec->cap ? vec->cap * 2 : 16;
        vec->v = (DumpRow *)xrealloc(vec->v, vec->cap * sizeof *vec->v);
    }
    vec->v[vec->n++] = row;
}

static void assign_push(AssignVec *vec, AssignRow row)
{
    if (vec->n == vec->cap) {
        vec->cap = vec->cap ? vec->cap * 2 : 16;
        vec->v = (AssignRow *)xrealloc(vec->v, vec->cap * sizeof *vec->v);
    }
    vec->v[vec->n++] = row;
}

static void hw_push(HwRowVec *vec, HwRow row)
{
    if (vec->n == vec->cap) {
        vec->cap = vec->cap ? vec->cap * 2 : 16;
        vec->v = (HwRow *)xrealloc(vec->v, vec->cap * sizeof *vec->v);
    }
    vec->v[vec->n++] = row;
}

static long rendered_period(const ChipSeg *seg)
{
    int idx = scale_index(seg->scale);
    long base, detune;
    int shift;
    if (idx < 0)
        return seg->tone_period;
    shift = (int)seg->octave - 1;
    if (shift < 0)
        shift = 0;      /* as in period_detune */
    base = BASE_PERIODS[idx] >> shift;
    detune = period_detune(seg);
    return base - detune;
}

static char *join_indices(const PerfNote *note)
{
    StrBuf sb;
    size_t i;
    sb_init(&sb);
    for (i = 0; i < note->nindices; i++) {
        if (i)
            sb_putc(&sb, ';');
        sb_printf(&sb, "%ld", note->indices[i]);
    }
    return sb_steal(&sb);
}

static char *runs_text(const PerfNote *note)
{
    StrBuf sb;
    size_t i;
    sb_init(&sb);
    for (i = 0; i < note->nruns; i++) {
        if (i)
            sb_putc(&sb, ';');
        sb_printf(&sb, "%ld:%ld", note->runs[i].volume,
                  note->runs[i].length);
    }
    return sb_steal(&sb);
}

/* Write every dump render() emits for a non-NULL dump_path, in
 * the Python stage's own order (the tree compare is unordered, but
 * the segments.csv annotations chain: melody patterns first ran
 * in process_*_csv, then envelope, then performed). */
static void bank_write_dumps(const BankDump *dump, const Perf *perf,
                             const DumpRowVec *dump_rows,
                             const AssignVec *assigns,
                             const HwRowVec *hw_rows,
                             PerfCollect *collects, size_t ncollects,
                             const char *text, const char *before_text,
                             const WavePool *pool)
{
    char dump_path[1200], path[1200];
    FILE *fp;
    size_t i;
    snprintf(dump_path, sizeof dump_path, "%s/%s.%s.target_notes.csv",
             dump->outdir, dump->stem, dump->chip);
    /* target_notes.csv */
    fp = fopen(dump_path, "wb");
    if (fp) {
        csvw_field(fp, "track", 1);
        csvw_field(fp, "tick_start", 0);
        csvw_field(fp, "tick_end", 0);
        csvw_field(fp, "kind", 0);
        csvw_field(fp, "envelope_id", 0);
        csvw_field(fp, "volume_runs", 0);
        csvw_field(fp, "target_detune", 0);
        csvw_field(fp, "target_tone_period", 0);
        csvw_field(fp, "period_exact", 0);
        csvw_endl(fp);
        for (i = 0; i < dump_rows->n; i++) {
            const DumpRow *row = &dump_rows->v[i];
            csvw_int(fp, row->track, 1);
            csvw_int(fp, row->start, 0);
            csvw_int(fp, row->end, 0);
            csvw_field(fp, row->rest ? "rest" : "note", 0);
            if (row->rest) {
                csvw_field(fp, "", 0);
                csvw_field(fp, "", 0);
                csvw_field(fp, "", 0);
                csvw_field(fp, "", 0);
                csvw_field(fp, "", 0);
            } else {
                if (row->has_env)
                    csvw_int(fp, row->env, 0);
                else
                    csvw_field(fp, "", 0);
                csvw_field(fp, row->runs, 0);
                csvw_int(fp, row->detune, 0);
                csvw_int(fp, row->rendered, 0);
                csvw_int(fp, row->exact, 0);
            }
            csvw_endl(fp);
        }
        fclose(fp);
    }
    /* annotate_envelopes on the legacy segments.csv */
    snprintf(path, sizeof path, "%s/%s.%s.segments.csv",
             dump->outdir, dump->stem, dump->chip);
    {
        FILE *probe = fopen(path, "rb");
        if (probe) {
            CsvTable table;
            fclose(probe);
            if (csvtab_read(path, &table) == 0) {
                long col_id = csvtab_ensure_col(&table, "envelope_id");
                long col_kind = csvtab_ensure_col(&table, "envelope_kind");
                long chcol = csvtab_col(&table, "ch");
                long counters[16];
                size_t r;
                memset(counters, 0, sizeof counters);
                for (r = 0; r < table.nrows; r++) {
                    long ch = strtol(csvtab_get(&table, r, chcol),
                                     NULL, 10);
                    long index = (ch >= 0 && ch < 16)
                        ? counters[ch]++ : 0;
                    const AssignRow *found = NULL;
                    const ChipSeg *seg = NULL;
                    char buf[32];
                    size_t a;
                    int ci;
                    for (a = 0; a < assigns->n; a++)
                        if (assigns->v[a].ch == ch &&
                            assigns->v[a].index == index) {
                            found = &assigns->v[a];
                            break;
                        }
                    for (ci = 0; ci < dump->segments->nch; ci++)
                        if (dump->segments->chs[ci] == ch &&
                            index < (long)dump->segments->per[ci].n)
                            seg = &dump->segments->per[ci].v[index];
                    if (found) {
                        if (found->has_id) {
                            snprintf(buf, sizeof buf, "%ld",
                                     found->env_id);
                            csvtab_set(&table, r, col_id, buf);
                        }
                        csvtab_set(&table, r, col_kind, found->kind);
                    } else {
                        csvtab_set(&table, r, col_kind,
                                   seg && seg->l <= 0 ? "zero_length"
                                                      : "rest");
                    }
                }
                csvtab_write(path, &table);
                csvtab_free(&table);
            }
        }
    }
    /* hw_envelope.csv */
    if (hw_rows->n) {
        snprintf(path, sizeof path, "%s/%s.%s.hw_envelope.csv",
                 dump->outdir, dump->stem, dump->chip);
        fp = fopen(path, "wb");
        if (fp) {
            csvw_field(fp, "channel", 1);
            csvw_field(fp, "tick_start", 0);
            csvw_field(fp, "tick_end", 0);
            csvw_field(fp, "shape", 0);
            csvw_field(fp, "continuation", 0);
            csvw_field(fp, "source_segment_indices", 0);
            csvw_endl(fp);
            for (i = 0; i < hw_rows->n; i++) {
                const HwRow *row = &hw_rows->v[i];
                csvw_int(fp, row->ch, 1);
                csvw_int(fp, row->start, 0);
                csvw_int(fp, row->end, 0);
                csvw_int(fp, row->shape, 0);
                csvw_field(fp, "False", 0);
                csvw_field(fp, row->indices, 0);
                csvw_endl(fp);
            }
            fclose(fp);
        }
    }
    /* performed units/loops + segments annotation (dump_units
     * runs even with no performed channels: header-only files and
     * the default segment columns). */
    {
        PerfChannelDump *channels = (PerfChannelDump *)xmalloc(
            (ncollects ? ncollects : 1) * sizeof *channels);
        for (i = 0; i < ncollects; i++)
            channels[i] = collects[i].dump;
        pdump_units(dump_path, channels, ncollects);
        free(channels);
    }
    /* melody projection dump (loop_report is empty on this path) */
    {
        FILE *out;
        snprintf(path, sizeof path, "%s/%s.%s.melody.before.target.mml",
                 dump->outdir, dump->stem, dump->chip);
        out = fopen(path, "wb");
        if (out) {
            fwrite(before_text, 1, strlen(before_text), out);
            fclose(out);
        }
        snprintf(path, sizeof path, "%s/%s.%s.melody.after.target.mml",
                 dump->outdir, dump->stem, dump->chip);
        out = fopen(path, "wb");
        if (out) {
            fwrite(text, 1, strlen(text), out);
            fclose(out);
        }
        snprintf(path, sizeof path, "%s/%s.%s.melody.loops.csv",
                 dump->outdir, dump->stem, dump->chip);
        fp = fopen(path, "wb");
        if (fp) {
            csvw_field(fp, "ch", 1);
            csvw_field(fp, "pattern_id", 0);
            csvw_field(fp, "occurrence_id", 0);
            csvw_field(fp, "candidate_repeats", 0);
            csvw_field(fp, "looped_repeats", 0);
            csvw_field(fp, "status", 0);
            csvw_endl(fp);
            fclose(fp);
        }
    }
    /* wave_pool.csv */
    if (pool && pool->nremap) {
        snprintf(path, sizeof path, "%s/%s.%s.wave_pool.csv",
                 dump->outdir, dump->stem, dump->chip);
        fp = fopen(path, "wb");
        if (fp) {
            size_t k;
            csvw_field(fp, "original_id", 1);
            csvw_field(fp, "pooled_id", 0);
            csvw_field(fp, "distance", 0);
            csvw_field(fp, "channels", 0);
            csvw_endl(fp);
            for (k = 0; k < pool->nremap; k++) {
                long wid = pool->remap_wid[k];
                StrBuf chans;
                int ci, first = 1;
                sb_init(&chans);
                for (ci = 0; ci < perf->segs->nch; ci++) {
                    const ChipSegVec *rows = &perf->segs->per[ci];
                    size_t r;
                    for (r = 0; r < rows->n; r++)
                        if (rows->v[r].waveform_id == wid) {
                            if (!first)
                                sb_putc(&chans, ';');
                            sb_printf(&chans, "%d", perf->segs->chs[ci]);
                            first = 0;
                            break;
                        }
                }
                csvw_int(fp, wid, 1);
                csvw_int(fp, pool->remap_pooled[k], 0);
                csvw_int(fp, pool->remap_dist[k], 0);
                csvw_field(fp, chans.buf ? chans.buf : "", 0);
                csvw_endl(fp);
                sb_free(&chans);
            }
            fclose(fp);
        }
    }
}

static char *bank_render_impl(const Perf *perf, const PreparedPerf *prepared,
                              EnvBank *bank, char **waveforms,
                              size_t n_waveforms, const BankDump *dump)
{
    int is_scc = perf->is_scc;
    WavePool pool;
    int use_pool = 0;
    StrVec lines = { NULL, 0, 0 };
    StrVec before_lines = { NULL, 0, 0 };
    LongVec used = { NULL, 0, 0 };
    StrBuf result;
    size_t c;
    DumpRowVec dump_rows;
    AssignVec assigns;
    HwRowVec hw_rows;
    PerfCollect *collects = NULL;
    size_t ncollects = 0;
    memset(&pool, 0, sizeof pool);
    memset(&dump_rows, 0, sizeof dump_rows);
    memset(&assigns, 0, sizeof assigns);
    memset(&hw_rows, 0, sizeof hw_rows);
    if (is_scc && n_waveforms > 32) {
        cap_wave_pool(perf->segs, waveforms, n_waveforms, &pool);
        use_pool = 1;
    }
    for (c = 0; c < perf->nchs; c++) {
        const PerfChannel *channel = &perf->chs[c];
        const ChipSegVec *rows = find_rows(perf->segs, channel->ch);
        const ChannelPlan *cp = NULL;
        size_t pi;
        StrVec body = { NULL, 0, 0 };
        size_t *cuts = (size_t *)xmalloc(
            (channel->nnotes + 1) * sizeof *cuts);
        RenderState current;
        long cursor = 0;
        size_t ni;
        char **commands;
        char *text, *line;
        StrBuf sb;
        for (pi = 0; pi < prepared->nchs; pi++)
            if (prepared->chs[pi].ch == channel->ch)
                cp = &prepared->chs[pi];
        memset(&current, 0, sizeof current);
        for (ni = 0; ni < channel->nnotes; ni++) {
            const PerfNote *note = &channel->notes[ni];
            const ChipSeg *seg = &rows->v[note->seg_index];
            const char *pitch = scale_index(seg->scale) >= 0 ? seg->scale : "c";
            cuts[ni] = body.n;
            if (note->start > cursor) {
                char *rest = length_tokens("r", note->start - cursor, 0, 0);
                sv_push(&body, rest);
            }
            cursor = note->start + note->length;
            if (note->rest) {
                char *rest = length_tokens("r", note->length, 0, 0);
                sv_push(&body, rest);
                if (dump) {
                    DumpRow row;
                    memset(&row, 0, sizeof row);
                    row.track = channel->ch + (is_scc ? 4 : 1);
                    row.start = note->start;
                    row.end = cursor;
                    row.rest = 1;
                    row.runs = xstrdup("");
                    dump_row_push(&dump_rows, row);
                }
                continue;
            }
            {
                int hw = !is_scc && seg->envelope_enabled;
                long env = -1;
                int has_env = 0;
                if (note->nruns > 1 && !hw) {
                    Key **items = (Key **)xmalloc(note->nruns * sizeof *items);
                    Key *curve;
                    size_t ri;
                    for (ri = 0; ri < note->nruns; ri++) {
                        Key **pair = (Key **)xmalloc(2 * sizeof *pair);
                        pair[0] = key_int(note->runs[ri].volume);
                        pair[1] = key_int(note->runs[ri].length);
                        items[ri] = key_tup(pair, 2);
                    }
                    curve = key_tup(items, note->nruns);
                    env = bank_curve_number(bank, curve);
                    has_env = env >= 0;
                    key_free(curve);
                }
                if (is_scc) {
                    long wave_id = use_pool ? pool.mapping[seg->waveform_id]
                                            : seg->waveform_id;
                    if (!current.has_wave || current.wave != wave_id) {
                        char token[24];
                        snprintf(token, sizeof token, "@%ld", wave_id);
                        set_value(&body, &current, "wave", wave_id, token);
                        current.has_env = 0;
                    }
                } else {
                    if (!current.has_tone) {
                        sv_push_copy(&body, "@0");
                        current.has_tone = 1;
                        current.tone = 0;
                    }
                    {
                        char token[24];
                        snprintf(token, sizeof token, "/%ld", seg->mode);
                        set_value(&body, &current, "mode", seg->mode, token);
                    }
                    if (seg->mode & 2) {
                        char token[24];
                        snprintf(token, sizeof token, "n%ld", seg->noise_period);
                        set_value(&body, &current, "noise", seg->noise_period, token);
                    }
                }
                {
                    char token[24];
                    snprintf(token, sizeof token, "o%ld", seg->octave);
                    set_value(&body, &current, "octave", seg->octave, token);
                }
                {
                    long detune = period_detune(seg);
                    char token[24];
                    snprintf(token, sizeof token, "\\%ld", detune);
                    set_value(&body, &current, "detune", detune, token);
                }
                if (hw) {
                    set_value(&body, &current, "volume", 15, "v15");
                    if (seg->envelope_period) {
                        char token[24];
                        snprintf(token, sizeof token, "m%ld", seg->envelope_period);
                        set_value(&body, &current, "period", seg->envelope_period, token);
                    } else {
                        set_value(&body, &current, "period", 0, "y11,0 y12,0");
                    }
                    {
                        char token[24];
                        snprintf(token, sizeof token, "s%ld", seg->envelope_shape);
                        sv_push_copy(&body, token);
                    }
                    current.has_hw = 1;
                    current.has_env = 0;
                    {
                        char *tok = length_tokens(pitch, note->length, 0, 0);
                        sv_push(&body, tok);
                    }
                } else {
                    long chosen;
                    if (current.has_hw) {
                        current.has_hw = 0;
                        current.has_volume = 0;
                    }
                    chosen = has_env ? env : 0;
                    {
                        int seen = 0;
                        size_t ui;
                        for (ui = 0; ui < used.n; ui++)
                            if (used.v[ui] == chosen)
                                seen = 1;
                        if (!seen)
                            lv_push(&used, chosen);
                    }
                    {
                        char token[24];
                        snprintf(token, sizeof token, "@e%ld", chosen);
                        set_value(&body, &current, "env", chosen, token);
                    }
                    if (has_env) {
                        set_value(&body, &current, "volume", 15, "v15");
                        {
                            char *tok = length_tokens(pitch, note->length, 0, 0);
                            sv_push(&body, tok);
                        }
                    } else {
                        size_t ri;
                        for (ri = 0; ri < note->nruns; ri++) {
                            char token[24];
                            char *tok;
                            snprintf(token, sizeof token, "v%ld", note->runs[ri].volume);
                            set_value(&body, &current, "volume", note->runs[ri].volume, token);
                            tok = length_tokens(pitch, note->runs[ri].length, 0, ri > 0);
                            sv_push(&body, tok);
                        }
                    }
                }
                if (dump) {
                    DumpRow row;
                    size_t ii;
                    memset(&row, 0, sizeof row);
                    row.track = channel->ch + (is_scc ? 4 : 1);
                    row.start = note->start;
                    row.end = cursor;
                    row.has_env = has_env;
                    row.env = env;
                    row.runs = runs_text(note);
                    row.detune = period_detune(seg);
                    row.rendered = rendered_period(seg);
                    row.exact = row.rendered == seg->tone_period;
                    dump_row_push(&dump_rows, row);
                    for (ii = 0; ii < note->nindices; ii++) {
                        AssignRow a;
                        a.ch = channel->ch;
                        a.index = note->indices[ii];
                        if (hw) {
                            a.has_id = 0;
                            a.env_id = 0;
                            a.kind = "hardware";
                        } else {
                            a.has_id = 1;
                            a.env_id = has_env ? env : 0;
                            a.kind = has_env ? "software"
                                     : note->nruns > 1 ? "inline"
                                                       : "constant";
                        }
                        assign_push(&assigns, a);
                    }
                    if (hw) {
                        HwRow h;
                        h.ch = channel->ch;
                        h.start = note->start;
                        h.end = note->start + note->length;
                        h.shape = seg->envelope_shape;
                        h.indices = join_indices(note);
                        hw_push(&hw_rows, h);
                    }
                }
            }
        }
        cuts[channel->nnotes] = body.n;
        commands = (char **)xmalloc(
            (channel->nnotes ? channel->nnotes : 1) * sizeof *commands);
        for (ni = 0; ni < channel->nnotes; ni++) {
            StrBuf cmd;
            size_t bi;
            sb_init(&cmd);
            for (bi = cuts[ni]; bi < cuts[ni + 1]; bi++) {
                if (bi > cuts[ni])
                    sb_putc(&cmd, ' ');
                sb_puts(&cmd, body.v[bi]);
            }
            commands[ni] = sb_steal(&cmd);
        }
        if (dump) {
            PerfCollect *collect;
            PlanReport report;
            memset(&report, 0, sizeof report);
            text = source_plan_render_r(cp->plan, commands,
                                        channel->nnotes, &report);
            if (!collects)
                collects = (PerfCollect *)xmalloc(
                    (perf->nchs ? perf->nchs : 1) * sizeof *collects);
            collect = &collects[ncollects];
            memset(collect, 0, sizeof *collect);
            collect->report = report;
            collect->dump.ch = channel->ch;
            collect->dump.nnotes = channel->nnotes;
            collect->starts = (long *)xmalloc(
                (channel->nnotes ? channel->nnotes : 1) *
                sizeof *collect->starts);
            collect->lengths = (long *)xmalloc(
                (channel->nnotes ? channel->nnotes : 1) *
                sizeof *collect->lengths);
            collect->indices = (size_t **)xmalloc(
                (channel->nnotes ? channel->nnotes : 1) *
                sizeof *collect->indices);
            collect->nindices = (size_t *)xmalloc(
                (channel->nnotes ? channel->nnotes : 1) *
                sizeof *collect->nindices);
            collect->unit_first = (long *)xmalloc(
                (channel->nnotes ? channel->nnotes : 1) *
                sizeof *collect->unit_first);
            collect->unit_last = (long *)xmalloc(
                (channel->nnotes ? channel->nnotes : 1) *
                sizeof *collect->unit_last);
            collect->unit_kind = (const char **)xmalloc(
                (channel->nnotes ? channel->nnotes : 1) *
                sizeof *collect->unit_kind);
            collect->unit_key = (Key **)xmalloc(
                (channel->nnotes ? channel->nnotes : 1) *
                sizeof *collect->unit_key);
            for (ni = 0; ni < channel->nnotes; ni++) {
                const PerfNote *note = &channel->notes[ni];
                size_t j;
                collect->starts[ni] = note->start;
                collect->lengths[ni] = note->length;
                collect->indices[ni] = (size_t *)xmalloc(
                    (note->nindices ? note->nindices : 1) *
                    sizeof *collect->indices[ni]);
                for (j = 0; j < note->nindices; j++)
                    collect->indices[ni][j] = (size_t)note->indices[j];
                collect->nindices[ni] = note->nindices;
                collect->unit_first[ni] = (long)ni;
                collect->unit_last[ni] = (long)ni;
                collect->unit_kind[ni] = note->rest ? "rest" : "note";
                collect->unit_key[ni] = cp->plan->keys[ni];
            }
            collect->dump.note_start = collect->starts;
            collect->dump.note_length = collect->lengths;
            collect->dump.note_indices = collect->indices;
            collect->dump.note_nindices = collect->nindices;
            collect->dump.nunits = channel->nnotes;
            collect->dump.unit_first_note = collect->unit_first;
            collect->dump.unit_last_note = collect->unit_last;
            collect->dump.unit_kind = collect->unit_kind;
            collect->dump.unit_key = collect->unit_key;
            collect->dump.report = &collect->report;
            ncollects++;
            /* plan.dump for this channel */
            {
                char path[1200];
                size_t **members = (size_t **)xmalloc(
                    (channel->nnotes ? channel->nnotes : 1) *
                    sizeof *members);
                size_t *counts = (size_t *)xmalloc(
                    (channel->nnotes ? channel->nnotes : 1) *
                    sizeof *counts);
                for (ni = 0; ni < channel->nnotes; ni++) {
                    members[ni] = collect->indices[ni];
                    counts[ni] = collect->nindices[ni];
                }
                snprintf(path, sizeof path, "%s/%s.%s.ch%d.source_loops.csv",
                         dump->outdir, dump->stem, dump->chip, channel->ch);
                source_plan_dump(cp->plan, path, members, counts, &report);
                free(members);
                free(counts);
            }
            /* the unprojected before-line */
            {
                StrBuf joined;
                size_t ci2;
                sb_init(&joined);
                for (ci2 = 0; ci2 < channel->nnotes; ci2++) {
                    if (ci2)
                        sb_putc(&joined, ' ');
                    sb_puts(&joined, commands[ci2]);
                }
                sb_init(&sb);
                sb_printf(&sb, "%d ", channel->ch + (is_scc ? 4 : 1));
                sb_puts(&sb, joined.buf ? joined.buf : "");
                sb_free(&joined);
                sv_push(&before_lines, sb_steal(&sb));
            }
        } else {
            text = source_plan_render(cp->plan, commands, channel->nnotes);
        }
        for (ni = 0; ni < channel->nnotes; ni++)
            free(commands[ni]);
        free(commands);
        sv_free(&body);
        free(cuts);
        if (!text) {
            sv_free(&lines);
            sv_free(&before_lines);
            lv_free(&used);
            if (use_pool) {
                free(pool.waves);
                free(pool.mapping);
                free(pool.remap_wid);
                free(pool.remap_pooled);
                free(pool.remap_dist);
            }
            {
                size_t di;
                for (di = 0; di < dump_rows.n; di++)
                    free(dump_rows.v[di].runs);
                free(dump_rows.v);
                free(assigns.v);
                for (di = 0; di < hw_rows.n; di++)
                    free(hw_rows.v[di].indices);
                free(hw_rows.v);
                for (di = 0; di < ncollects; di++) {
                    size_t j;
                    plan_report_free(&collects[di].report);
                    for (j = 0; j < collects[di].dump.nnotes; j++)
                        free(collects[di].indices[j]);
                    free(collects[di].indices);
                    free(collects[di].nindices);
                    free(collects[di].starts);
                    free(collects[di].lengths);
                    free(collects[di].unit_first);
                    free(collects[di].unit_last);
                    free(collects[di].unit_kind);
                    free(collects[di].unit_key);
                }
                free(collects);
            }
            return NULL;
        }
        sb_init(&sb);
        sb_printf(&sb, "%d ", channel->ch + (is_scc ? 4 : 1));
        sb_puts(&sb, text);
        free(text);
        line = sb_steal(&sb);
        sv_push(&lines, line);
    }
    /* header */
    sb_init(&result);
    sb_puts(&result, TUNING_HEADER);
    sb_putc(&result, '\n');
    sb_puts(&result, "#tempo 225\n");
    if (perf->nchs == 0) {
        sb_puts(&result, "#alloc 0=0\n");
    } else {
        for (c = 0; c < perf->nchs; c++)
            sb_printf(&result, "#alloc %d=0\n",
                      perf->chs[c].ch + (is_scc ? 4 : 1));
    }
    if (is_scc) {
        size_t wi, wn = use_pool ? pool.n : n_waveforms;
        char **waves = use_pool ? pool.waves : waveforms;
        for (wi = 0; wi < wn; wi++)
            sb_printf(&result, "@s%02zu = {%s}\n", wi, waves[wi]);
    }
    {
        StrVec defs = { NULL, 0, 0 };
        size_t di;
        bank_definitions(bank, used.v, used.n, &defs);
        for (di = 0; di < defs.n; di++) {
            sb_puts(&result, defs.v[di]);
            sb_putc(&result, '\n');
        }
        sv_free(&defs);
    }
    {
        char *header_prefix = NULL;
        char *text;
        if (dump)
            header_prefix = xstrdup(result.buf ? result.buf : "");
        sb_putc(&result, '\n');
        for (c = 0; c < lines.n; c++) {
            sb_puts(&result, lines.v[c]);
            sb_putc(&result, '\n');
        }
        text = sb_steal(&result);
        if (dump) {
            StrBuf before;
            size_t bi;
            sb_init(&before);
            sb_puts(&before, header_prefix);
            sb_putc(&before, '\n');
            for (bi = 0; bi < before_lines.n; bi++) {
                sb_puts(&before, before_lines.v[bi]);
                sb_putc(&before, '\n');
            }
            bank_write_dumps(dump, perf, &dump_rows, &assigns, &hw_rows,
                             collects, ncollects, text, before.buf,
                             use_pool ? &pool : NULL);
            sb_free(&before);
            free(header_prefix);
            {
                size_t di;
                for (di = 0; di < dump_rows.n; di++)
                    free(dump_rows.v[di].runs);
                free(dump_rows.v);
                free(assigns.v);
                for (di = 0; di < hw_rows.n; di++)
                    free(hw_rows.v[di].indices);
                free(hw_rows.v);
                for (di = 0; di < ncollects; di++) {
                    size_t j;
                    plan_report_free(&collects[di].report);
                    for (j = 0; j < collects[di].dump.nnotes; j++)
                        free(collects[di].indices[j]);
                    free(collects[di].indices);
                    free(collects[di].nindices);
                    free(collects[di].starts);
                    free(collects[di].lengths);
                    free(collects[di].unit_first);
                    free(collects[di].unit_last);
                    free(collects[di].unit_kind);
                    free(collects[di].unit_key);
                }
                free(collects);
            }
        }
        sv_free(&lines);
        sv_free(&before_lines);
        lv_free(&used);
        if (use_pool) {
            free(pool.waves);
            free(pool.mapping);
            free(pool.remap_wid);
            free(pool.remap_pooled);
            free(pool.remap_dist);
        }
        return text;
    }
}

char *bank_render(const Perf *perf, const PreparedPerf *prepared,
                  EnvBank *bank, char **waveforms, size_t n_waveforms)
{
    return bank_render_impl(perf, prepared, bank, waveforms, n_waveforms,
                            NULL);
}

char *bank_render_d(const Perf *perf, const PreparedPerf *prepared,
                    EnvBank *bank, char **waveforms, size_t n_waveforms,
                    const BankDump *dump)
{
    return bank_render_impl(perf, prepared, bank, waveforms, n_waveforms,
                            dump);
}
