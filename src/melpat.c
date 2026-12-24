#include "melpat.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "csvw.h"
#include "jsonw.h"
#include "pyfmt.h"

/* ---- find_patterns ---- */

static int window_eq(Key **keys, size_t base, size_t offset, size_t size,
                     size_t n)
{
    size_t i;
    if (offset + size > n)
        return 0;
    for (i = 0; i < size; i++)
        if (!key_eq(keys[offset + i], keys[base + i]))
            return 0;
    return 1;
}

static long intern_pattern(MelPatterns *out, Key **keys, size_t start,
                           size_t width)
{
    size_t p, i;
    for (p = 0; p < out->npatterns; p++) {
        if (out->pattern_len[p] != width)
            continue;
        for (i = 0; i < width; i++)
            if (!key_eq(out->patterns[p][i], keys[start + i]))
                break;
        if (i == width)
            return (long)p;
    }
    if (out->npatterns == out->cappatterns) {
        out->cappatterns = out->cappatterns ? out->cappatterns * 2 : 16;
        out->patterns = (Key ***)xrealloc(
            out->patterns, out->cappatterns * sizeof *out->patterns);
        out->pattern_len = (size_t *)xrealloc(
            out->pattern_len, out->cappatterns * sizeof *out->pattern_len);
    }
    out->patterns[out->npatterns] = (Key **)xmalloc(
        (width ? width : 1) * sizeof *out->patterns[out->npatterns]);
    for (i = 0; i < width; i++)
        out->patterns[out->npatterns][i] = keys[start + i];
    out->pattern_len[out->npatterns] = width;
    return (long)out->npatterns++;
}

void mel_find_patterns(Key **signatures, size_t n, MelPatterns *out)
{
    size_t start = 0;
    memset(out, 0, sizeof *out);
    while (start < n) {
        size_t width = 1, repeats = 1, size;
        long saving = 0;
        for (size = 1; size <= (n - start) / 2; size++) {
            size_t count = 1;
            long benefit;
            if (!key_eq(signatures[start], signatures[start + size]))
                continue;
            while (window_eq(signatures, start, start + count * size,
                             size, n))
                count++;
            benefit = (long)(size * (count - 1));
            if (benefit > saving) {
                width = size;
                repeats = count;
                saving = benefit;
            }
        }
        {
            long id = intern_pattern(out, signatures, start, width);
            MelOccurrence *occ;
            if (out->noccurrences == out->capoccurrences) {
                out->capoccurrences =
                    out->capoccurrences ? out->capoccurrences * 2 : 16;
                out->occurrences = (MelOccurrence *)xrealloc(
                    out->occurrences,
                    out->capoccurrences * sizeof *out->occurrences);
            }
            occ = &out->occurrences[out->noccurrences++];
            occ->pattern_id = id;
            occ->group_start = (long)start;
            occ->repeats = (long)repeats;
        }
        start += width * repeats;
    }
}

void mel_patterns_free(MelPatterns *patterns)
{
    size_t p;
    for (p = 0; p < patterns->npatterns; p++)
        free(patterns->patterns[p]);
    free(patterns->patterns);
    free(patterns->pattern_len);
    free(patterns->occurrences);
    memset(patterns, 0, sizeof *patterns);
}

/* ---- shared dump writer ---- */

typedef struct {
    long duration, advance;
    double source_time;
    long tick;
    Key *state;         /* borrowed */
    const char *patch;  /* borrowed, NULL for None */
    Key *changes;       /* borrowed tuple of (offset, hex) */
} DumpItem;

static const char *const PSG_FIELDS[] = {
    "ev_type", "tone_period", "volume", "octave", "scale", "mode",
    "noise_period", "envelope_enabled", "envelope_period",
    "envelope_shape", "mixer", "amplitude_register"
};
static const char *const SCC_FIELDS[] = {
    "ev_type", "tone_period", "volume", "octave", "scale", "enabled",
    "waveform_hex", "enable_register"
};
static const char *const OPLL_FIELDS[] = {
    "ev_type", "keyon", "key_on_edge", "onset", "is_legato",
    "is_vibrato", "is_portamento", "is_envelope", "fnum", "block",
    "inst", "vol", "sus"
};

static char *payload_json(const DumpItem *item, const char *const *fields,
                          size_t nfields)
{
    JVal *obj = jv_object();
    size_t i;
    char *text;
    for (i = 0; i < nfields; i++)
        jv_set(obj, fields[i], key_to_jval(item->state->items[i]));
    if (item->patch)
        jv_set(obj, "user_patch", jv_string(item->patch));
    else
        jv_set(obj, "user_patch", jv_null());
    jv_set(obj, "patch_changes", key_to_jval(item->changes));
    text = jv_dumps(obj, -1, 1);
    jv_free(obj);
    return text;
}

/* Per-channel metadata for the segments.csv annotation. */
typedef struct {
    long pattern_id, occurrence_id, repeat, step, width, repeats;
    int has;
} AnnotCell;

static void annotate_melody(const char *path, long nch_channels,
                            const int *channels, const DumpItem **items_v,
                            const size_t *nitems_v,
                            const MelPatterns **patterns_v)
{
    CsvTable table;
    AnnotCell **cells;
    size_t r;
    int ci;
    static const char *const columns[] = {
        "segment_index", "pattern_id", "occurrence_id", "repeat_index",
        "pattern_step", "pattern_segments", "pattern_repeats"
    };
    long colidx[7];
    size_t c;
    (void)items_v;
    if (csvtab_read(path, &table) != 0)
        return;
    cells = (AnnotCell **)xmalloc(
        (size_t)(nch_channels ? nch_channels : 1) * sizeof *cells);
    for (ci = 0; ci < nch_channels; ci++) {
        const MelPatterns *patterns = patterns_v[ci];
        size_t nitems = nitems_v[ci];
        size_t o;
        cells[ci] = (AnnotCell *)xmalloc(
            (nitems ? nitems : 1) * sizeof *cells[ci]);
        memset(cells[ci], 0, (nitems ? nitems : 1) * sizeof *cells[ci]);
        for (o = 0; o < patterns->noccurrences; o++) {
            const MelOccurrence *occ = &patterns->occurrences[o];
            long width = (long)patterns->pattern_len[occ->pattern_id];
            long repeat, step;
            for (repeat = 0; repeat < occ->repeats; repeat++)
                for (step = 0; step < width; step++) {
                    size_t idx = (size_t)(occ->group_start +
                                          repeat * width + step);
                    AnnotCell *cell = &cells[ci][idx];
                    cell->pattern_id = occ->pattern_id;
                    cell->occurrence_id = (long)o;
                    cell->repeat = repeat;
                    cell->step = step;
                    cell->width = width;
                    cell->repeats = occ->repeats;
                    cell->has = 1;
                }
        }
    }
    for (c = 0; c < 7; c++)
        colidx[c] = csvtab_ensure_col(&table, columns[c]);
    {
        long chcol = csvtab_col(&table, "ch");
        long counters[16];
        memset(counters, 0, sizeof counters);
        for (r = 0; r < table.nrows; r++) {
            long ch = strtol(csvtab_get(&table, r, chcol), NULL, 10);
            long index = (ch >= 0 && ch < 16) ? counters[ch]++ : 0;
            const AnnotCell *cell = NULL;
            char buf[32];
            for (ci = 0; ci < nch_channels; ci++)
                if (channels[ci] == ch && index < (long)nitems_v[ci])
                    cell = &cells[ci][index];
            snprintf(buf, sizeof buf, "%ld", index);
            csvtab_set(&table, r, colidx[0], buf);
            if (cell && cell->has) {
                snprintf(buf, sizeof buf, "%ld", cell->pattern_id);
                csvtab_set(&table, r, colidx[1], buf);
                snprintf(buf, sizeof buf, "%ld", cell->occurrence_id);
                csvtab_set(&table, r, colidx[2], buf);
                snprintf(buf, sizeof buf, "%ld", cell->repeat);
                csvtab_set(&table, r, colidx[3], buf);
                snprintf(buf, sizeof buf, "%ld", cell->step);
                csvtab_set(&table, r, colidx[4], buf);
                snprintf(buf, sizeof buf, "%ld", cell->width);
                csvtab_set(&table, r, colidx[5], buf);
                snprintf(buf, sizeof buf, "%ld", cell->repeats);
                csvtab_set(&table, r, colidx[6], buf);
            }
        }
    }
    csvtab_write(path, &table);
    csvtab_free(&table);
    for (ci = 0; ci < nch_channels; ci++)
        free(cells[ci]);
    free(cells);
}

/* Write the three melody CSVs for all channels at once (the Python
 * dump accumulates rows across channels before writing). */
static void dump_melody(const char *outdir, const char *stem,
                        const char *chip, long nchannels,
                        const int *channels, const DumpItem **items_v,
                        const size_t *nitems_v,
                        const MelPatterns **patterns_v,
                        const char *const *fields, size_t nfields)
{
    char path[1200];
    FILE *fp;
    int ci;
    size_t p, o;
    /* patterns */
    snprintf(path, sizeof path, "%s/%s.%s.melody.patterns.csv",
             outdir, stem, chip);
    fp = fopen(path, "wb");
    if (fp) {
        csvw_field(fp, "ch", 1);
        csvw_field(fp, "pattern_id", 0);
        csvw_field(fp, "step", 0);
        csvw_field(fp, "offset_ticks", 0);
        csvw_field(fp, "duration_ticks", 0);
        csvw_field(fp, "advance_ticks", 0);
        csvw_field(fp, "state", 0);
        csvw_endl(fp);
        for (ci = 0; ci < nchannels; ci++) {
            const MelPatterns *patterns = patterns_v[ci];
            for (p = 0; p < patterns->npatterns; p++) {
                long offset = 0;
                size_t s;
                for (s = 0; s < patterns->pattern_len[p]; s++) {
                    Key *sig = patterns->patterns[p][s];
                    DumpItem item;
                    char *payload;
                    memset(&item, 0, sizeof item);
                    item.duration = sig->items[0]->i;
                    item.advance = sig->items[1]->i;
                    item.state = sig->items[2];
                    item.patch = sig->items[3]->kind == KEY_STR
                        ? sig->items[3]->s : NULL;
                    item.changes = sig->items[4];
                    payload = payload_json(&item, fields, nfields);
                    csvw_int(fp, channels[ci], 1);
                    csvw_int(fp, (long)p, 0);
                    csvw_int(fp, (long)s, 0);
                    csvw_int(fp, offset, 0);
                    csvw_int(fp, item.duration, 0);
                    csvw_int(fp, item.advance, 0);
                    csvw_field(fp, payload, 0);
                    csvw_endl(fp);
                    free(payload);
                    offset += item.advance;
                }
            }
        }
        fclose(fp);
    }
    /* occurrences */
    snprintf(path, sizeof path, "%s/%s.%s.melody.occurrences.csv",
             outdir, stem, chip);
    fp = fopen(path, "wb");
    if (fp) {
        csvw_field(fp, "ch", 1);
        csvw_field(fp, "occurrence_id", 0);
        csvw_field(fp, "pattern_id", 0);
        csvw_field(fp, "segment_start", 0);
        csvw_field(fp, "tick_start", 0);
        csvw_field(fp, "tick_end", 0);
        csvw_field(fp, "unit_segments", 0);
        csvw_field(fp, "repeats", 0);
        csvw_endl(fp);
        for (ci = 0; ci < nchannels; ci++) {
            const MelPatterns *patterns = patterns_v[ci];
            const DumpItem *items = items_v[ci];
            for (o = 0; o < patterns->noccurrences; o++) {
                const MelOccurrence *occ = &patterns->occurrences[o];
                long width = (long)patterns->pattern_len[occ->pattern_id];
                const DumpItem *first = &items[occ->group_start];
                const DumpItem *last =
                    &items[occ->group_start + width * occ->repeats - 1];
                csvw_int(fp, channels[ci], 1);
                csvw_int(fp, (long)o, 0);
                csvw_int(fp, occ->pattern_id, 0);
                csvw_int(fp, occ->group_start, 0);
                csvw_int(fp, first->tick, 0);
                csvw_int(fp, last->tick + last->duration, 0);
                csvw_int(fp, width, 0);
                csvw_int(fp, occ->repeats, 0);
                csvw_endl(fp);
            }
        }
        fclose(fp);
    }
    /* markings */
    snprintf(path, sizeof path, "%s/%s.%s.melody.markings.csv",
             outdir, stem, chip);
    fp = fopen(path, "wb");
    if (fp) {
        csvw_field(fp, "ch", 1);
        csvw_field(fp, "segment_index", 0);
        csvw_field(fp, "source_time", 0);
        csvw_field(fp, "tick_start", 0);
        csvw_field(fp, "tick_end", 0);
        csvw_field(fp, "occurrence_id", 0);
        csvw_field(fp, "pattern_id", 0);
        csvw_field(fp, "repeat_index", 0);
        csvw_field(fp, "step", 0);
        csvw_endl(fp);
        for (ci = 0; ci < nchannels; ci++) {
            const MelPatterns *patterns = patterns_v[ci];
            const DumpItem *items = items_v[ci];
            for (o = 0; o < patterns->noccurrences; o++) {
                const MelOccurrence *occ = &patterns->occurrences[o];
                long width = (long)patterns->pattern_len[occ->pattern_id];
                long repeat, step;
                for (repeat = 0; repeat < occ->repeats; repeat++)
                    for (step = 0; step < width; step++) {
                        long idx = occ->group_start + repeat * width + step;
                        const DumpItem *item = &items[idx];
                        csvw_int(fp, channels[ci], 1);
                        csvw_int(fp, idx, 0);
                        csvw_double(fp, item->source_time, 0);
                        csvw_int(fp, item->tick, 0);
                        csvw_int(fp, item->tick + item->duration, 0);
                        csvw_int(fp, (long)o, 0);
                        csvw_int(fp, occ->pattern_id, 0);
                        csvw_int(fp, repeat, 0);
                        csvw_int(fp, step, 0);
                        csvw_endl(fp);
                    }
            }
        }
        fclose(fp);
    }
    /* annotate the segments dump when it exists */
    snprintf(path, sizeof path, "%s/%s.%s.segments.csv",
             outdir, stem, chip);
    {
        FILE *probe = fopen(path, "rb");
        if (probe) {
            fclose(probe);
            annotate_melody(path, nchannels, channels, items_v, nitems_v,
                            patterns_v);
        }
    }
}

/* ---- PSG/SCC ---- */

static Key *chip_state(const ChipSeg *seg, int is_scc)
{
    Key **items;
    if (is_scc) {
        items = (Key **)xmalloc(8 * sizeof *items);
        items[0] = key_str(seg->ev_type);
        items[1] = key_int(seg->tone_period);
        items[2] = key_int(seg->volume);
        items[3] = key_int(seg->octave);
        items[4] = key_str(seg->scale);
        items[5] = key_int(seg->enabled);
        items[6] = key_str(seg->waveform_hex);
        items[7] = key_int(seg->enable_register);
        return key_tup(items, 8);
    }
    items = (Key **)xmalloc(12 * sizeof *items);
    items[0] = key_str(seg->ev_type);
    items[1] = key_int(seg->tone_period);
    items[2] = key_int(seg->volume);
    items[3] = key_int(seg->octave);
    items[4] = key_str(seg->scale);
    items[5] = key_int(seg->mode);
    items[6] = key_int(seg->noise_period);
    items[7] = key_int(seg->envelope_enabled);
    items[8] = key_int(seg->envelope_period);
    items[9] = key_int(seg->envelope_shape);
    items[10] = key_int(seg->mixer);
    items[11] = key_int(seg->amplitude_register);
    return key_tup(items, 12);
}

int melpat_dump_psg_scc(const ChipSegSet *segs, int is_scc,
                        const char *outdir, const char *stem,
                        char *err, size_t err_size)
{
    const char *chip = is_scc ? "scc" : "psg";
    int channels[5];
    const DumpItem *items_v[5];
    size_t nitems_v[5];
    const MelPatterns *patterns_v[5];
    DumpItem *all_items[5];
    MelPatterns all_patterns[5];
    Key **all_sigs[5];
    int sorted_order[5];
    int nch = 0, ci;
    int rc = 0;
    memset(channels, 0, sizeof channels);
    memset(nitems_v, 0, sizeof nitems_v);
    memset(items_v, 0, sizeof items_v);
    memset(patterns_v, 0, sizeof patterns_v);
    memset(all_items, 0, sizeof all_items);
    memset(all_sigs, 0, sizeof all_sigs);
    memset(all_patterns, 0, sizeof all_patterns);
    /* analyze() validates every channel's timing before any
     * pattern work happens. */
    for (ci = 0; ci < segs->nch && rc == 0; ci++) {
        const ChipSegVec *rows = &segs->per[ci];
        size_t i;
        for (i = 0; i < rows->n; i++) {
            long start = rows->v[i].ticks, end = start + rows->v[i].l;
            long following = i + 1 < rows->n ? rows->v[i + 1].ticks : end;
            if (end < start || following < start) {
                snprintf(err, err_size,
                         "%s ch%d: invalid Segment timing at %zu",
                         chip, segs->chs[ci], i);
                rc = -1;
                break;
            }
        }
    }
    if (rc != 0)
        return rc;
    /* Python analyze() iterates sorted(segments.items()): dump rows
     * are grouped by ascending channel number, not by the segset's
     * first-appearance order. */
    {
        int order[5];
        int oi, oj;
        for (oi = 0; oi < segs->nch; oi++)
            order[oi] = oi;
        for (oi = 1; oi < segs->nch; oi++) {
            int key = order[oi];
            oj = oi - 1;
            while (oj >= 0 && segs->chs[order[oj]] > segs->chs[key]) {
                order[oj + 1] = order[oj];
                oj--;
            }
            order[oj + 1] = key;
        }
        for (ci = 0; ci < segs->nch; ci++)
            sorted_order[ci] = order[ci];
    }
    for (ci = 0; ci < segs->nch; ci++) {
        const ChipSegVec *rows = &segs->per[sorted_order[ci]];
        size_t i;
        DumpItem *items = (DumpItem *)xmalloc(
            (rows->n ? rows->n : 1) * sizeof *items);
        Key **sigs = (Key **)xmalloc(
            (rows->n ? rows->n : 1) * sizeof *sigs);
        for (i = 0; i < rows->n; i++) {
            const ChipSeg *seg = &rows->v[i];
            long start = seg->ticks, end = seg->ticks + seg->l;
            long following = i + 1 < rows->n ? rows->v[i + 1].ticks : end;
            Key **sig_items;
            items[i].duration = end - start;
            items[i].advance = following - start;
            items[i].source_time = seg->time;
            items[i].tick = start;
            items[i].state = chip_state(seg, is_scc);
            items[i].patch = NULL;
            items[i].changes = key_tup(NULL, 0);
            sig_items = (Key **)xmalloc(5 * sizeof *sig_items);
            sig_items[0] = key_int(items[i].duration);
            sig_items[1] = key_int(items[i].advance);
            sig_items[2] = key_clone(items[i].state);
            sig_items[3] = key_none();
            sig_items[4] = key_tup(NULL, 0);
            sigs[i] = key_tup(sig_items, 5);
        }
        mel_find_patterns(sigs, rows->n, &all_patterns[nch]);
        channels[nch] = segs->chs[sorted_order[ci]];
        items_v[nch] = all_items[nch] = items;
        nitems_v[nch] = rows->n;
        patterns_v[nch] = &all_patterns[nch];
        all_sigs[nch] = sigs;
        nch++;
    }
    if (rc == 0)
        dump_melody(outdir, stem, chip, nch, channels, items_v, nitems_v,
                    patterns_v, is_scc ? SCC_FIELDS : PSG_FIELDS,
                    is_scc ? 8 : 12);
    for (ci = 0; ci < nch; ci++) {
        size_t k;
        for (k = 0; k < nitems_v[ci]; k++) {
            key_free(all_items[ci][k].state);
            key_free(all_items[ci][k].changes);
            key_free(all_sigs[ci][k]);
        }
        free(all_items[ci]);
        free(all_sigs[ci]);
        mel_patterns_free(&all_patterns[ci]);
    }
    return rc;
}

/* ---- OPLL melody ---- */

int melpat_dump_opll(const OSegSet *segs, const MelAnalysis *an,
                     const char *outdir, const char *stem,
                     char *err, size_t err_size)
{
    int channels[9];
    const DumpItem *items_v[9];
    size_t nitems_v[9];
    const MelPatterns *patterns_v[9];
    DumpItem *all_items[9];
    MelPatterns all_patterns[9];
    Key **all_sigs[9];
    int nch = 0, ch;
    (void)err;
    (void)err_size;
    memset(channels, 0, sizeof channels);
    memset(nitems_v, 0, sizeof nitems_v);
    memset(items_v, 0, sizeof items_v);
    memset(patterns_v, 0, sizeof patterns_v);
    memset(all_items, 0, sizeof all_items);
    memset(all_sigs, 0, sizeof all_sigs);
    memset(all_patterns, 0, sizeof all_patterns);
    for (ch = 0; ch < 9; ch++) {
        size_t i, n;
        DumpItem *items;
        Key **sigs;
        if (!an->present[ch])
            continue;
        n = an->n[ch];
        items = (DumpItem *)xmalloc((n ? n : 1) * sizeof *items);
        sigs = (Key **)xmalloc((n ? n : 1) * sizeof *sigs);
        for (i = 0; i < n; i++) {
            const MelItem *item = &an->items[ch][i];
            const OSeg *seg = &segs->rows[ch][i];
            items[i].duration = item->duration;
            items[i].advance = item->advance;
            items[i].source_time = seg->time;
            items[i].tick = seg->tick_start;
            items[i].state = item->state;
            items[i].patch = item->patch;
            items[i].changes = item->changes;
            sigs[i] = ot_item_signature(item);
        }
        mel_find_patterns(sigs, n, &all_patterns[nch]);
        channels[nch] = ch;
        items_v[nch] = all_items[nch] = items;
        nitems_v[nch] = n;
        patterns_v[nch] = &all_patterns[nch];
        all_sigs[nch] = sigs;
        nch++;
    }
    dump_melody(outdir, stem, "opll", nch, channels, items_v, nitems_v,
                patterns_v, OPLL_FIELDS, 13);
    for (ch = 0; ch < nch; ch++) {
        size_t k;
        for (k = 0; k < nitems_v[ch]; k++)
            key_free(all_sigs[ch][k]);
        free(all_items[ch]);
        free(all_sigs[ch]);
        mel_patterns_free(&all_patterns[ch]);
    }
    return 0;
}

/* ---- OPLL rhythm ---- */

static const char *const RHYTHM_STATE_FIELDS[] = {
    "vol", "fnum", "block", "sus", "fnum_ch6", "block_ch6",
    "fnum_ch7", "block_ch7", "fnum_ch8", "block_ch8"
};

int melpat_dump_rhythm(const OSegSet *segs, const char *outdir,
                       const char *stem)
{
    size_t ngroups = 0, g;
    RGroup *groups = rhythm_group_segments(segs, &ngroups);
    Key **sigs = (Key **)xmalloc((ngroups ? ngroups : 1) * sizeof *sigs);
    MelPatterns patterns;
    char path[1200];
    FILE *fp;
    size_t p, o;
    for (g = 0; g < ngroups; g++)
        sigs[g] = rhythm_group_signature(&groups[g]);
    mel_find_patterns(sigs, ngroups, &patterns);
    /* groups */
    snprintf(path, sizeof path, "%s/%s.opll.rhythm.groups.csv",
             outdir, stem);
    fp = fopen(path, "wb");
    if (fp) {
        csvw_field(fp, "group_id", 1);
        csvw_field(fp, "tick", 0);
        csvw_field(fp, "gap_ticks", 0);
        csvw_field(fp, "hits", 0);
        csvw_endl(fp);
        for (g = 0; g < ngroups; g++) {
            JVal *arr = jv_array();
            char *hits;
            size_t h;
            for (h = 0; h < groups[g].nhits; h++) {
                JVal *obj = jv_object();
                size_t i;
                const RHit *hit = &groups[g].hits[h];
                jv_set(obj, "instrument", jv_string(hit->instrument));
                jv_set(obj, "channel", jv_int(hit->channel));
                jv_set(obj, "segment_index",
                       jv_int((long long)hit->segment_index));
                jv_set(obj, "source_time", jv_double(hit->source_time));
                jv_set(obj, "interval_ticks", jv_int(hit->interval));
                for (i = 0; i < 10; i++)
                    jv_set(obj, RHYTHM_STATE_FIELDS[i],
                           key_to_jval(hit->state->items[i]));
                jv_push(arr, obj);
            }
            hits = jv_dumps(arr, -1, 1);
            jv_free(arr);
            csvw_int(fp, (long)g, 1);
            csvw_int(fp, groups[g].tick, 0);
            if (groups[g].has_gap)
                csvw_int(fp, groups[g].gap, 0);
            else
                csvw_field(fp, "", 0);
            csvw_field(fp, hits, 0);
            csvw_endl(fp);
            free(hits);
        }
        fclose(fp);
    }
    /* patterns */
    snprintf(path, sizeof path, "%s/%s.opll.rhythm.patterns.csv",
             outdir, stem);
    fp = fopen(path, "wb");
    if (fp) {
        csvw_field(fp, "pattern_id", 1);
        csvw_field(fp, "step", 0);
        csvw_field(fp, "offset_ticks", 0);
        csvw_field(fp, "gap_ticks", 0);
        csvw_field(fp, "hits", 0);
        csvw_endl(fp);
        for (p = 0; p < patterns.npatterns; p++) {
            long offset = 0;
            size_t s;
            for (s = 0; s < patterns.pattern_len[p]; s++) {
                Key *sig = patterns.patterns[p][s];
                /* signature: (gap, ((instrument, interval, state), ...)) */
                const Key *gap = sig->items[0];
                const Key *hits = sig->items[1];
                JVal *arr = jv_array();
                char *text;
                size_t h;
                for (h = 0; h < hits->n; h++) {
                    const Key *hsig = hits->items[h];
                    JVal *obj = jv_object();
                    size_t i;
                    jv_set(obj, "instrument",
                           jv_string(hsig->items[0]->s));
                    jv_set(obj, "interval_ticks",
                           jv_int(hsig->items[1]->i));
                    for (i = 0; i < 10; i++)
                        jv_set(obj, RHYTHM_STATE_FIELDS[i],
                               key_to_jval(hsig->items[2]->items[i]));
                    jv_push(arr, obj);
                }
                text = jv_dumps(arr, -1, 1);
                jv_free(arr);
                csvw_int(fp, (long)p, 1);
                csvw_int(fp, (long)s, 0);
                csvw_int(fp, offset, 0);
                if (gap->kind == KEY_NONE)
                    csvw_field(fp, "", 0);
                else
                    csvw_int(fp, gap->i, 0);
                csvw_field(fp, text, 0);
                csvw_endl(fp);
                free(text);
                offset += gap->kind == KEY_NONE ? 0 : gap->i;
            }
        }
        fclose(fp);
    }
    /* occurrences */
    snprintf(path, sizeof path, "%s/%s.opll.rhythm.occurrences.csv",
             outdir, stem);
    fp = fopen(path, "wb");
    if (fp) {
        csvw_field(fp, "pattern_id", 1);
        csvw_field(fp, "group_start", 0);
        csvw_field(fp, "tick_start", 0);
        csvw_field(fp, "group_count", 0);
        csvw_field(fp, "repeats", 0);
        csvw_endl(fp);
        for (o = 0; o < patterns.noccurrences; o++) {
            const MelOccurrence *occ = &patterns.occurrences[o];
            csvw_int(fp, occ->pattern_id, 1);
            csvw_int(fp, occ->group_start, 0);
            csvw_int(fp, groups[occ->group_start].tick, 0);
            csvw_int(fp, (long)patterns.pattern_len[occ->pattern_id], 0);
            csvw_int(fp, occ->repeats, 0);
            csvw_endl(fp);
        }
        fclose(fp);
    }
    for (g = 0; g < ngroups; g++)
        key_free(sigs[g]);
    free(sigs);
    mel_patterns_free(&patterns);
    rhythm_groups_free(groups, ngroups);
    return 0;
}
