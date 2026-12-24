/*
 * perfdump.c - Performance evidence dumps and the volume-curve
 * projection evidence (milestone 9).  See perfdump.h.
 *
 * The CSV dumps follow py/psg_scc_performance.py's dump(): tuple
 * and list values are json.dumps text (ensure_ascii=False), None
 * is the empty field, booleans render as True/False, and rows use
 * the csv module's CRLF terminator except the segments dump, which
 * chip_segments.dump_segments writes with LF.
 */
#include "perfdump.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "csvw.h"
#include "jsonw.h"
#include "opll.h"
#include "util.h"

/* ---------------------------------------------------------------- */
/* Small JSON text helpers (json.dumps with ", " separators).        */
/* ---------------------------------------------------------------- */

static void js_string(StrBuf *sb, const char *s, int ensure_ascii)
{
    const unsigned char *p = (const unsigned char *)s;
    sb_putc(sb, '"');
    for (; *p; p++) {
        unsigned char c = *p;
        switch (c) {
        case '"': sb_puts(sb, "\\\""); break;
        case '\\': sb_puts(sb, "\\\\"); break;
        case '\n': sb_puts(sb, "\\n"); break;
        case '\r': sb_puts(sb, "\\r"); break;
        case '\t': sb_puts(sb, "\\t"); break;
        case '\b': sb_puts(sb, "\\b"); break;
        case '\f': sb_puts(sb, "\\f"); break;
        default:
            if (c < 0x20) {
                sb_printf(sb, "\\u%04x", c);
            } else if (ensure_ascii && c >= 0x80) {
                /* Encode one UTF-8 sequence as \uXXXX (with a
                 * surrogate pair above the BMP). */
                unsigned long cp = 0;
                int extra = 0, i;
                if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; extra = 1; }
                else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; extra = 2; }
                else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; extra = 3; }
                for (i = 0; i < extra && p[1]; i++) {
                    p++;
                    cp = (cp << 6) | (*p & 0x3F);
                }
                if (cp > 0xFFFF) {
                    cp -= 0x10000;
                    sb_printf(sb, "\\u%04x\\u%04x",
                              0xD800 + (int)(cp >> 10),
                              0xDC00 + (int)(cp & 0x3FF));
                } else {
                    sb_printf(sb, "\\u%04x", (int)cp);
                }
            } else {
                sb_putc(sb, (char)c);
            }
        }
    }
    sb_putc(sb, '"');
}

static void js_long_list(StrBuf *sb, const long *v, size_t n)
{
    size_t i;
    sb_putc(sb, '[');
    for (i = 0; i < n; i++) {
        if (i) sb_puts(sb, ", ");
        sb_printf(sb, "%ld", v[i]);
    }
    sb_putc(sb, ']');
}

static void js_str_list(StrBuf *sb, char *const *v, size_t n,
                        int ensure_ascii)
{
    size_t i;
    sb_putc(sb, '[');
    for (i = 0; i < n; i++) {
        if (i) sb_puts(sb, ", ");
        js_string(sb, v[i], ensure_ascii);
    }
    sb_putc(sb, ']');
}

static void js_runs(StrBuf *sb, const PerfRun *runs, size_t n)
{
    size_t i;
    sb_putc(sb, '[');
    for (i = 0; i < n; i++) {
        if (i) sb_puts(sb, ", ");
        sb_printf(sb, "[%ld, %ld]", runs[i].volume, runs[i].length);
    }
    sb_putc(sb, ']');
}

static void js_gate_ids(StrBuf *sb, const char *chip, long channel,
                        const long *ords, size_t n, int ensure_ascii)
{
    size_t i;
    sb_putc(sb, '[');
    for (i = 0; i < n; i++) {
        char id[64];
        if (i) sb_puts(sb, ", ");
        snprintf(id, sizeof id, "%s:%ld:gate%ld", chip, channel, ords[i]);
        js_string(sb, id, ensure_ascii);
    }
    sb_putc(sb, ']');
}

static void js_key(StrBuf *sb, const Key *k, int ensure_ascii)
{
    size_t i;
    char num[64];
    switch (k->kind) {
    case KEY_NONE:
        sb_puts(sb, "null");
        break;
    case KEY_INT:
        sb_printf(sb, "%lld", k->i);
        break;
    case KEY_BOOL:
        sb_puts(sb, k->i ? "true" : "false");
        break;
    case KEY_DBL:
        opll_fmt_double(num, sizeof num, k->d);
        sb_puts(sb, num);
        break;
    case KEY_STR:
        js_string(sb, k->s, ensure_ascii);
        break;
    case KEY_TUP:
        sb_putc(sb, '[');
        for (i = 0; i < k->n; i++) {
            if (i) sb_puts(sb, ", ");
            js_key(sb, k->items[i], ensure_ascii);
        }
        sb_putc(sb, ']');
        break;
    }
}

/* ---------------------------------------------------------------- */
/* File plumbing.                                                    */
/* ---------------------------------------------------------------- */

static FILE *open_dump(const char *outdir, const char *stem,
                       const char *suffix)
{
    char name[1024], path[1200];
    snprintf(name, sizeof name, "%s%s", stem, suffix);
    csvw_join(path, sizeof path, outdir, name);
    return fopen(path, "wb");
}

static void field_str(FILE *fp, const char *s, int first)
{
    csvw_field(fp, s ? s : "", first);
}

static void field_json(FILE *fp, char *json, int first)
{
    csvw_field(fp, json, first);
    free(json);
}

/* ---------------------------------------------------------------- */
/* Performance dump (py/psg_scc_performance.py dump()).              */
/* ---------------------------------------------------------------- */

static const ChipSegVec *rows_for(const Perf *perf, long channel)
{
    int ci;
    for (ci = 0; ci < perf->segs->nch; ci++)
        if (perf->segs->chs[ci] == channel)
            return &perf->segs->per[ci];
    return NULL;
}

static int silence_split(const ChipSeg *sg, int is_scc)
{
    if (perf_audible(sg, is_scc))
        return 0;
    if (sg->has_vgmticks && sg->has_vgmticks_end)
        return sg->vgmticks_end > sg->vgmticks;
    return sg->l > 0;
}

/* The boundary_reason _gates stored on gate k: the transition that
 * was in effect when the gate finished, reconstructed from the
 * segment stream around the gate partition. */
static const char *gate_reason(const ChipSegVec *rows, const GateVec *gv,
                               size_t k, int is_scc)
{
    if (k == 0) {
        long f0 = gv->v[0].idx[0], i;
        for (i = 0; i < f0; i++)
            if (silence_split(&rows->v[i], is_scc))
                return "audibility_after_silence";
        return "initial_audibility";
    }
    {
        const GateIdx *prev = &gv->v[k - 1];
        const GateIdx *cur = &gv->v[k];
        long L = prev->idx[prev->n - 1], F = cur->idx[0], i;
        const ChipSeg *ps, *ns;
        for (i = L + 1; i < F; i++)
            if (silence_split(&rows->v[i], is_scc))
                return "audibility_after_silence";
        ps = &rows->v[L];
        ns = &rows->v[F];
        if (ps->has_vgmticks_end && ns->has_vgmticks &&
            ns->vgmticks > ps->vgmticks_end)
            return "audibility_after_source_gap";
        return "audibility_after_tick_gap";
    }
}

struct StrCount {
    char **names;
    long  *counts;
    size_t n, cap;
};

static void str_count_add(struct StrCount *sc, const char *name)
{
    size_t i;
    for (i = 0; i < sc->n; i++)
        if (strcmp(sc->names[i], name) == 0) {
            sc->counts[i]++;
            return;
        }
    if (sc->n == sc->cap) {
        sc->cap = sc->cap ? sc->cap * 2 : 8;
        sc->names = (char **)xrealloc(sc->names, sc->cap * sizeof *sc->names);
        sc->counts = (long *)xrealloc(sc->counts, sc->cap * sizeof *sc->counts);
    }
    sc->names[sc->n] = xstrdup(name);
    sc->counts[sc->n] = 1;
    sc->n++;
}

static void str_count_free(struct StrCount *sc)
{
    size_t i;
    for (i = 0; i < sc->n; i++)
        free(sc->names[i]);
    free(sc->names);
    free(sc->counts);
}

/* The per-segment control values of _values(), in emission order. */
struct CVal {
    const char *kind;
    StrBuf value;   /* JSON text of the (name, value) pair list */
};

static void cval_pair_long(StrBuf *sb, const char *name, long value,
                           int first)
{
    if (!first) sb_puts(sb, ", ");
    sb_putc(sb, '[');
    js_string(sb, name, 0);
    sb_printf(sb, ", %ld]", value);
}

static void cval_pair_str(StrBuf *sb, const char *name, const char *value,
                          int first)
{
    if (!first) sb_puts(sb, ", ");
    sb_putc(sb, '[');
    js_string(sb, name, 0);
    sb_puts(sb, ", ");
    js_string(sb, value, 0);
    sb_putc(sb, ']');
}

static void cval_pair_bool(StrBuf *sb, const char *name, int value,
                           int first)
{
    if (!first) sb_puts(sb, ", ");
    sb_putc(sb, '[');
    js_string(sb, name, 0);
    sb_printf(sb, ", %s]", value ? "true" : "false");
}

static int seg_controls(const ChipSeg *sg, int is_scc, struct CVal *out)
{
    int n = 0;
    /* pitch */
    out[n].kind = "pitch";
    sb_init(&out[n].value);
    sb_putc(&out[n].value, '[');
    cval_pair_long(&out[n].value, "tone_period", sg->tone_period, 1);
    cval_pair_long(&out[n].value, "octave", sg->octave, 0);
    cval_pair_str(&out[n].value, "scale", sg->scale, 0);
    sb_putc(&out[n].value, ']');
    n++;
    /* volume */
    out[n].kind = "volume";
    sb_init(&out[n].value);
    sb_putc(&out[n].value, '[');
    cval_pair_long(&out[n].value, "volume", sg->volume, 1);
    cval_pair_long(&out[n].value, "volume_delta", sg->volume_delta, 0);
    sb_putc(&out[n].value, ']');
    n++;
    if (is_scc) {
        out[n].kind = "timbre";
        sb_init(&out[n].value);
        sb_putc(&out[n].value, '[');
        cval_pair_long(&out[n].value, "waveform_id", sg->waveform_id, 1);
        cval_pair_str(&out[n].value, "waveform_hex", sg->waveform_hex, 0);
        sb_putc(&out[n].value, ']');
        n++;
        out[n].kind = "mode_noise";
        sb_init(&out[n].value);
        sb_putc(&out[n].value, '[');
        cval_pair_long(&out[n].value, "enabled", sg->enabled, 1);
        cval_pair_long(&out[n].value, "enable_register", sg->enable_register, 0);
        sb_putc(&out[n].value, ']');
        n++;
    } else {
        out[n].kind = "mode_noise";
        sb_init(&out[n].value);
        sb_putc(&out[n].value, '[');
        cval_pair_long(&out[n].value, "mode", sg->mode, 1);
        cval_pair_long(&out[n].value, "noise_period", sg->noise_period, 0);
        cval_pair_long(&out[n].value, "mixer", sg->mixer, 0);
        sb_putc(&out[n].value, ']');
        n++;
        out[n].kind = "hardware_envelope";
        sb_init(&out[n].value);
        sb_putc(&out[n].value, '[');
        cval_pair_long(&out[n].value, "enabled",
                       sg->envelope_enabled, 1);
        cval_pair_long(&out[n].value, "period",
                       sg->envelope_period, 0);
        cval_pair_long(&out[n].value, "shape", sg->envelope_shape, 0);
        cval_pair_long(&out[n].value, "amplitude_register",
                       sg->amplitude_register, 0);
        cval_pair_bool(&out[n].value, "reset_event",
                       sg->ev_type && strcmp(sg->ev_type, "evS") == 0, 0);
        sb_putc(&out[n].value, ']');
        n++;
    }
    return n;
}

int perfdump_dump(const char *outdir, const char *stem, const char *kind,
                  const Perf *perf, const GateSet *gates)
{
    const char *chip = perf->is_scc ? "scc" : "psg";
    char kindpart[128];
    char suffix[256];
    /* kind NULL selects the legacy plain dump names (milestone
     * 10): <stem>.<chip>.performance.* without a kind infix. */
    if (kind)
        snprintf(kindpart, sizeof kindpart, ".%s", kind);
    else
        kindpart[0] = '\0';
    FILE *fp;
    int rc = 0;
    long note_count = 0, rest_count = 0, gate_count = 0;
    long segment_count = 0, control_count = 0;
    struct StrCount kind_counts = {0}, reason_counts = {0};
    size_t c;
    int ci;

    for (ci = 0; ci < perf->segs->nch; ci++) {
        segment_count += (long)perf->segs->per[ci].n;
        gate_count += (long)gates->per[ci].n;
    }
    for (c = 0; c < perf->nchs; c++) {
        note_count += (long)perf->chs[c].nnotes;
        for (size_t i = 0; i < perf->chs[c].nnotes; i++)
            if (perf->chs[c].notes[i].rest)
                rest_count++;
    }

    /* ---- notes.csv ---- */
    snprintf(suffix, sizeof suffix, ".%s%s.performance.notes.csv",
             chip, kindpart);
    fp = open_dump(outdir, stem, suffix);
    if (!fp) return -1;
    {
        static const char *hdr[] = {
            "chip", "channel", "note_id", "tick_start", "tick_end",
            "rest", "source_sample_start", "source_sample_end",
            "segment_indices", "volume_runs", "gate_ids",
            "gate_ambiguity", "boundary_reasons", "structural_key"
        };
        size_t h;
        for (h = 0; h < sizeof hdr / sizeof *hdr; h++)
            csvw_field(fp, hdr[h], h == 0);
        csvw_endl(fp);
    }
    {
        for (c = 0; c < perf->nchs; c++) {
            const PerfChannel *channel = &perf->chs[c];
            const ChipSegVec *rows = rows_for(perf, channel->ch);
            size_t i;
            for (i = 0; i < channel->nnotes; i++) {
                const PerfNote *note = &channel->notes[i];
                StrBuf sb;
                char note_id[32];
                snprintf(note_id, sizeof note_id, "%d:%zu",
                         channel->ch, i);
                field_str(fp, chip, 1);
                csvw_int(fp, channel->ch, 0);
                field_str(fp, note_id, 0);
                csvw_int(fp, note->start, 0);
                csvw_int(fp, note->start + note->length, 0);
                field_str(fp, note->rest ? "True" : "False", 0);
                if (note->nindices && rows) {
                    const ChipSeg *first = &rows->v[note->indices[0]];
                    const ChipSeg *last =
                        &rows->v[note->indices[note->nindices - 1]];
                    if (first->has_vgmticks)
                        csvw_int(fp, first->vgmticks, 0);
                    else
                        field_str(fp, "", 0);
                    if (last->has_vgmticks_end)
                        csvw_int(fp, last->vgmticks_end, 0);
                    else
                        field_str(fp, "", 0);
                } else {
                    field_str(fp, "", 0);
                    field_str(fp, "", 0);
                }
                sb_init(&sb);
                js_long_list(&sb, note->indices, note->nindices);
                field_json(fp, sb_steal(&sb), 0);
                sb_init(&sb);
                js_runs(&sb, note->runs, note->nruns);
                field_json(fp, sb_steal(&sb), 0);
                sb_init(&sb);
                js_gate_ids(&sb, chip, channel->ch, note->gate_ids,
                            note->ngates, 0);
                field_json(fp, sb_steal(&sb), 0);
                field_str(fp, note->ngates > 1 ? "True" : "False", 0);
                sb_init(&sb);
                js_str_list(&sb, note->reasons, note->nreasons, 0);
                field_json(fp, sb_steal(&sb), 0);
                /* structural_key: (length, rest, settings-or-(), runs) */
                sb_init(&sb);
                sb_putc(&sb, '[');
                sb_printf(&sb, "%ld, %s, ", note->length,
                          note->rest ? "true" : "false");
                if (note->rest || !note->nindices || !rows) {
                    sb_puts(&sb, "[]");
                } else {
                    Key *settings = perf_settings(
                        &rows->v[note->indices[0]], perf->is_scc);
                    js_key(&sb, settings, 0);
                    key_free(settings);
                }
                sb_puts(&sb, ", ");
                js_runs(&sb, note->runs, note->nruns);
                sb_putc(&sb, ']');
                field_json(fp, sb_steal(&sb), 0);
                csvw_endl(fp);
            }
        }
    }
    fclose(fp);

    /* ---- gates.csv ---- */
    snprintf(suffix, sizeof suffix, ".%s%s.performance.gates.csv",
             chip, kindpart);
    fp = open_dump(outdir, stem, suffix);
    if (!fp) return -1;
    {
        static const char *hdr[] = {
            "gate_id", "chip", "channel", "segment_indices",
            "source_sample_start", "source_sample_end", "tick_start",
            "tick_end", "boundary_reason", "interpretation"
        };
        size_t h;
        for (h = 0; h < sizeof hdr / sizeof *hdr; h++)
            csvw_field(fp, hdr[h], h == 0);
        csvw_endl(fp);
    }
    for (ci = 0; ci < perf->segs->nch; ci++) {
        const ChipSegVec *rows = &perf->segs->per[ci];
        const GateVec *gv = &gates->per[ci];
        long channel = perf->segs->chs[ci];
        size_t g;
        for (g = 0; g < gv->n; g++) {
            const GateIdx *gate = &gv->v[g];
            const ChipSeg *first = &rows->v[gate->idx[0]];
            const ChipSeg *last = &rows->v[gate->idx[gate->n - 1]];
            char id[64];
            StrBuf sb;
            snprintf(id, sizeof id, "%s:%ld:gate%zu", chip, channel, g);
            field_str(fp, id, 1);
            field_str(fp, chip, 0);
            csvw_int(fp, channel, 0);
            sb_init(&sb);
            {
                size_t j;
                sb_putc(&sb, '[');
                for (j = 0; j < gate->n; j++) {
                    if (j) sb_puts(&sb, ", ");
                    sb_printf(&sb, "%zu", gate->idx[j]);
                }
                sb_putc(&sb, ']');
            }
            field_json(fp, sb_steal(&sb), 0);
            if (first->has_vgmticks)
                csvw_int(fp, first->vgmticks, 0);
            else
                field_str(fp, "", 0);
            if (last->has_vgmticks_end)
                csvw_int(fp, last->vgmticks_end, 0);
            else
                field_str(fp, "", 0);
            csvw_int(fp, first->ticks, 0);
            csvw_int(fp, last->ticks + last->l, 0);
            field_str(fp, gate_reason(rows, gv, g, perf->is_scc), 0);
            field_str(fp, "source_audibility", 0);
            csvw_endl(fp);
        }
    }
    fclose(fp);

    /* ---- controls.csv + boundaries.csv ---- */
    {
        char suffix2[256];
        FILE *bfp;
        snprintf(suffix, sizeof suffix,
                 ".%s%s.performance.controls.csv", chip, kindpart);
        fp = open_dump(outdir, stem, suffix);
        if (!fp) return -1;
        snprintf(suffix2, sizeof suffix2,
                 ".%s%s.performance.boundaries.csv", chip, kindpart);
        bfp = open_dump(outdir, stem, suffix2);
        if (!bfp) { fclose(fp); return -1; }
        {
            static const char *hdr[] = {
                "chip", "channel", "segment_index", "source_event",
                "kind", "native_value", "source_sample",
                "relative_source_sample", "tick", "relative_tick",
                "gate_id"
            };
            static const char *bhdr[] = {
                "chip", "channel", "segment_index", "source_sample",
                "tick", "reasons", "interpretation"
            };
            size_t h;
            for (h = 0; h < sizeof hdr / sizeof *hdr; h++)
                csvw_field(fp, hdr[h], h == 0);
            csvw_endl(fp);
            for (h = 0; h < sizeof bhdr / sizeof *bhdr; h++)
                csvw_field(bfp, bhdr[h], h == 0);
            csvw_endl(bfp);
        }
        for (ci = 0; ci < perf->segs->nch; ci++) {
            const ChipSegVec *rows = &perf->segs->per[ci];
            const GateVec *gv = &gates->per[ci];
            long channel = perf->segs->chs[ci];
            long *gate_of = NULL;
            size_t i, g;
            if (rows->n) {
                gate_of = (long *)xmalloc(rows->n * sizeof *gate_of);
                for (i = 0; i < rows->n; i++) gate_of[i] = -1;
                for (g = 0; g < gv->n; g++) {
                    size_t j;
                    for (j = 0; j < gv->v[g].n; j++)
                        gate_of[gv->v[g].idx[j]] = (long)g;
                }
            }
            for (i = 0; i < rows->n; i++) {
                const ChipSeg *sg = &rows->v[i];
                struct CVal vals[4];
                int nv = seg_controls(sg, perf->is_scc, vals), v;
                long gate = gate_of ? gate_of[i] : -1;
                const ChipSeg *gfirst = gate >= 0
                    ? &rows->v[gv->v[gate].idx[0]] : NULL;
                for (v = 0; v < nv; v++) {
                    field_str(fp, chip, 1);
                    csvw_int(fp, channel, 0);
                    csvw_int(fp, (long)i, 0);
                    field_str(fp, sg->ev_type, 0);
                    field_str(fp, vals[v].kind, 0);
                    csvw_field(fp, vals[v].value.buf, 0);
                    if (sg->has_vgmticks)
                        csvw_int(fp, sg->vgmticks, 0);
                    else
                        field_str(fp, "", 0);
                    if (gate >= 0 && sg->has_vgmticks &&
                        gfirst->has_vgmticks)
                        csvw_int(fp, sg->vgmticks - gfirst->vgmticks, 0);
                    else
                        field_str(fp, "", 0);
                    csvw_int(fp, sg->ticks, 0);
                    if (gate >= 0)
                        csvw_int(fp, sg->ticks - gfirst->ticks, 0);
                    else
                        field_str(fp, "", 0);
                    if (gate >= 0) {
                        char id[64];
                        snprintf(id, sizeof id, "%s:%ld:gate%ld",
                                 chip, channel, gate);
                        field_str(fp, id, 0);
                    } else {
                        field_str(fp, "", 0);
                    }
                    csvw_endl(fp);
                    control_count++;
                    str_count_add(&kind_counts, vals[v].kind);
                }
                for (v = 0; v < nv; v++)
                    sb_free(&vals[v].value);
            }
            free(gate_of);
        }
        /* boundaries: the analyze-time list retained on the
         * performance, in channel order (performance.boundaries
         * in Python, not the projected notes). */
        {
            size_t bi;
            for (bi = 0; bi < perf->nbounds; bi++) {
                const PerfBoundary *b = &perf->bounds[bi];
                StrBuf sb;
                size_t r;
                field_str(bfp, chip, 1);
                csvw_int(bfp, b->channel, 0);
                csvw_int(bfp, b->segment_index, 0);
                if (b->has_source)
                    csvw_int(bfp, b->source_sample, 0);
                else
                    field_str(bfp, "", 0);
                csvw_int(bfp, b->tick, 0);
                sb_init(&sb);
                js_str_list(&sb, b->reasons, b->nreasons, 0);
                field_json(bfp, sb_steal(&sb), 0);
                field_str(bfp, "inferred_score_partition", 0);
                csvw_endl(bfp);
                for (r = 0; r < b->nreasons; r++)
                    str_count_add(&reason_counts, b->reasons[r]);
            }
        }
        fclose(fp);
        fclose(bfp);
    }

    /* ---- segments.csv: (channel, segment_index, **asdict(seg))
     * through the same generic writer as the other dumps. ---- */
    snprintf(suffix, sizeof suffix, ".%s%s.performance.segments.csv",
             chip, kindpart);
    fp = open_dump(outdir, stem, suffix);
    if (!fp) return -1;
    {
        static const char *base[] = {
            "ev_type", "time", "ch", "ticks", "l", "tone_period",
            "volume", "octave", "scale", "volume_delta", "pass3_row",
            "vgmticks", "vgmticks_end"
        };
        static const char *psg_extra[] = {
            "mode", "noise_period", "envelope_enabled",
            "envelope_period", "envelope_shape", "mixer",
            "amplitude_register"
        };
        static const char *scc_extra[] = {
            "previous_tone_period", "enabled", "volume_run_count",
            "waveform_id", "waveform_hex", "enable_register"
        };
        const char **extra = perf->is_scc ? scc_extra : psg_extra;
        size_t h, ne = perf->is_scc ? 6 : 7;
        csvw_field(fp, "channel", 1);
        csvw_field(fp, "segment_index", 0);
        if (segment_count) {
            for (h = 0; h < sizeof base / sizeof *base; h++)
                csvw_field(fp, base[h], 0);
            for (h = 0; h < ne; h++)
                csvw_field(fp, extra[h], 0);
        }
        csvw_endl(fp);
    }
    for (ci = 0; ci < perf->segs->nch; ci++) {
        const ChipSegVec *rows = &perf->segs->per[ci];
        size_t i;
        for (i = 0; i < rows->n; i++) {
            const ChipSeg *sg = &rows->v[i];
            StrBuf sb;
            int j;
            csvw_int(fp, perf->segs->chs[ci], 1);
            csvw_int(fp, (long)i, 0);
            field_str(fp, sg->ev_type, 0);
            csvw_double(fp, sg->time, 0);
            csvw_int(fp, sg->ch, 0);
            csvw_int(fp, sg->ticks, 0);
            csvw_int(fp, sg->l, 0);
            csvw_int(fp, sg->tone_period, 0);
            csvw_int(fp, sg->volume, 0);
            csvw_int(fp, sg->octave, 0);
            field_str(fp, sg->scale, 0);
            csvw_int(fp, sg->volume_delta, 0);
            sb_init(&sb);
            sb_putc(&sb, '[');
            for (j = 0; j < sg->pass3_n; j++) {
                if (j) sb_puts(&sb, ", ");
                js_string(&sb, sg->pass3_row[j], 0);
            }
            sb_putc(&sb, ']');
            field_json(fp, sb_steal(&sb), 0);
            if (sg->has_vgmticks)
                csvw_int(fp, sg->vgmticks, 0);
            else
                field_str(fp, "", 0);
            if (sg->has_vgmticks_end)
                csvw_int(fp, sg->vgmticks_end, 0);
            else
                field_str(fp, "", 0);
            if (perf->is_scc) {
                csvw_int(fp, sg->previous_tone_period, 0);
                csvw_int(fp, sg->enabled, 0);
                csvw_int(fp, sg->volume_run_count, 0);
                csvw_int(fp, sg->waveform_id, 0);
                field_str(fp, sg->waveform_hex, 0);
                csvw_int(fp, sg->enable_register, 0);
            } else {
                csvw_int(fp, sg->mode, 0);
                csvw_int(fp, sg->noise_period, 0);
                csvw_int(fp, sg->envelope_enabled, 0);
                csvw_int(fp, sg->envelope_period, 0);
                csvw_int(fp, sg->envelope_shape, 0);
                csvw_int(fp, sg->mixer, 0);
                csvw_int(fp, sg->amplitude_register, 0);
            }
            csvw_endl(fp);
        }
    }
    fclose(fp);

    /* ---- performance.json ---- */
    snprintf(suffix, sizeof suffix, ".%s%s.performance.json", chip, kindpart);
    {
        char name[1024], path[1200];
        JVal *report = jv_object();
        JVal *kinds = jv_object();
        JVal *reasons = jv_object();
        size_t i;
        snprintf(name, sizeof name, "%s%s", stem, suffix);
        csvw_join(path, sizeof path, outdir, name);
        jv_set(report, "chip", jv_string(chip));
        jv_set(report, "source_clock_hz", jv_int(44100));
        jv_set(report, "tick_clock_hz", jv_int(60));
        jv_set(report, "validation_scope", jv_string(
            "retained native Segment state/order; not raw VGM replay"));
        {
            long unknown = 0;
            int cj;
            for (cj = 0; cj < perf->segs->nch; cj++) {
                size_t si;
                for (si = 0; si < perf->segs->per[cj].n; si++) {
                    const ChipSeg *sg = &perf->segs->per[cj].v[si];
                    if (!sg->has_vgmticks || !sg->has_vgmticks_end)
                        unknown++;
                }
            }
            jv_set(report, "source_samples_unknown", jv_int(unknown));
        }
        jv_set(report, "segments", jv_int(segment_count));
        jv_set(report, "gates", jv_int(gate_count));
        jv_set(report, "notes", jv_int(note_count));
        jv_set(report, "controls", jv_int(control_count));
        for (i = 0; i < kind_counts.n; i++)
            jv_set(kinds, kind_counts.names[i],
                   jv_int(kind_counts.counts[i]));
        jv_set(report, "control_kind_counts", kinds);
        for (i = 0; i < reason_counts.n; i++)
            jv_set(reasons, reason_counts.names[i],
                   jv_int(reason_counts.counts[i]));
        jv_set(report, "boundary_reason_counts", reasons);
        {
            long ambiguous = 0;
            for (c = 0; c < perf->nchs; c++) {
                size_t ni;
                for (ni = 0; ni < perf->chs[c].nnotes; ni++)
                    if (perf->chs[c].notes[ni].ngates > 1)
                        ambiguous++;
            }
            jv_set(report, "ambiguous_score_partitions",
                   jv_int(ambiguous));
        }
        jv_set(report, "valid", jv_bool(1));
        if (jv_write_file(path, report) != 0)
            rc = -1;
        jv_free(report);
    }
    str_count_free(&kind_counts);
    str_count_free(&reason_counts);
    return rc;
}

/* ---------------------------------------------------------------- */
/* Volume-curve projection with evidence.                            */
/* ---------------------------------------------------------------- */

static void note_clone(PerfNote *dst, const PerfNote *src)
{
    memset(dst, 0, sizeof *dst);
    dst->seg_index = src->seg_index;
    dst->start = src->start;
    dst->length = src->length;
    dst->rest = src->rest;
    if (src->nruns) {
        dst->runs = (PerfRun *)xmalloc(src->nruns * sizeof *dst->runs);
        memcpy(dst->runs, src->runs, src->nruns * sizeof *dst->runs);
        dst->nruns = dst->capruns = src->nruns;
    }
    if (src->nindices) {
        dst->indices = (long *)xmalloc(src->nindices * sizeof *dst->indices);
        memcpy(dst->indices, src->indices,
               src->nindices * sizeof *dst->indices);
        dst->nindices = dst->capindices = src->nindices;
    }
    if (src->ngates) {
        dst->gate_ids = (long *)xmalloc(src->ngates * sizeof *dst->gate_ids);
        memcpy(dst->gate_ids, src->gate_ids,
               src->ngates * sizeof *dst->gate_ids);
        dst->ngates = dst->capgates = src->ngates;
    }
    if (src->nreasons) {
        size_t i;
        dst->reasons = (char **)xmalloc(src->nreasons * sizeof *dst->reasons);
        for (i = 0; i < src->nreasons; i++)
            dst->reasons[i] = xstrdup(src->reasons[i]);
        dst->nreasons = dst->capreasons = src->nreasons;
    }
}

static void note_dispose(PerfNote *note)
{
    size_t i;
    free(note->runs);
    free(note->indices);
    free(note->gate_ids);
    for (i = 0; i < note->nreasons; i++)
        free(note->reasons[i]);
    free(note->reasons);
    memset(note, 0, sizeof *note);
}

/* _runs() over a note array: merged volume runs with coalescing. */
static PerfRun *merged_runs(const PerfNote *notes, size_t n, size_t *out_n)
{
    PerfRun *runs = NULL;
    size_t nr = 0, cap = 0, i, r;
    for (i = 0; i < n; i++) {
        for (r = 0; r < notes[i].nruns; r++) {
            long v = notes[i].runs[r].volume;
            long d = notes[i].runs[r].length;
            if (nr && runs[nr - 1].volume == v) {
                runs[nr - 1].length += d;
            } else {
                if (nr == cap) {
                    cap = cap ? cap * 2 : 8;
                    runs = (PerfRun *)xrealloc(runs, cap * sizeof *runs);
                }
                runs[nr].volume = v;
                runs[nr].length = d;
                nr++;
            }
        }
    }
    *out_n = nr;
    return runs;
}

static int single_attack(const PerfRun *runs, size_t n)
{
    int falling = 0, rise = 0, fall = 0;
    size_t i;
    for (i = 1; i < n; i++) {
        if (runs[i].volume > runs[i - 1].volume) {
            if (falling)
                return 0;
            rise = 1;
        } else if (runs[i].volume < runs[i - 1].volume) {
            falling = 1;
            fall = 1;
        }
    }
    return rise && fall;
}

static void cand_push(Curves *c, CurveCand cand)
{
    if (c->ncands == c->capcands) {
        c->capcands = c->capcands ? c->capcands * 2 : 8;
        c->cands = (CurveCand *)xrealloc(c->cands,
                                         c->capcands * sizeof *c->cands);
    }
    c->cands[c->ncands++] = cand;
}

static void dec_push(Curves *c, long channel, long left, long right,
                     const char *action, const char *reason)
{
    CurveDec *d;
    if (c->ndecs == c->capdecs) {
        c->capdecs = c->capdecs ? c->capdecs * 2 : 8;
        c->decs = (CurveDec *)xrealloc(c->decs, c->capdecs * sizeof *c->decs);
    }
    d = &c->decs[c->ndecs++];
    d->channel = channel;
    d->left_note = left;
    d->right_note = right;
    d->action = action;
    d->reason = xstrdup(reason);
}

/* A working channel: projected notes plus their original-note
 * groups (the lineage project() tracks per channel). */
struct WorkCh {
    long      channel;
    PerfNote *notes;
    size_t    nnotes, capnotes;
    long    **groups;
    size_t   *group_n;
    size_t    ngroups, capgroups;
};

static void workch_push_note(struct WorkCh *w, PerfNote *note,
                             const long *group, size_t group_n)
{
    if (w->nnotes == w->capnotes) {
        w->capnotes = w->capnotes ? w->capnotes * 2 : 8;
        w->notes = (PerfNote *)xrealloc(w->notes,
                                        w->capnotes * sizeof *w->notes);
        w->groups = (long **)xrealloc(w->groups,
                                      w->capnotes * sizeof *w->groups);
        w->group_n = (size_t *)xrealloc(w->group_n,
                                        w->capnotes * sizeof *w->group_n);
    }
    w->notes[w->nnotes] = *note;
    w->groups[w->nnotes] = (long *)xmalloc((group_n ? group_n : 1) *
                                           sizeof **w->groups);
    memcpy(w->groups[w->nnotes], group, group_n * sizeof **w->groups);
    w->group_n[w->nnotes] = group_n;
    w->nnotes++;
    w->ngroups = w->nnotes;
}

static void workch_free(struct WorkCh *w)
{
    size_t i;
    for (i = 0; i < w->nnotes; i++) {
        note_dispose(&w->notes[i]);
        free(w->groups[i]);
    }
    free(w->notes);
    free(w->groups);
    free(w->group_n);
    memset(w, 0, sizeof *w);
}

int curves_project(const Perf *src, Perf **out, Curves *curves)
{
    Perf *coalesced = (Perf *)xmalloc(sizeof *coalesced);
    Perf *result = (Perf *)xmalloc(sizeof *result);
    struct WorkCh *work = NULL;
    size_t c;

    memset(coalesced, 0, sizeof *coalesced);
    memset(result, 0, sizeof *result);
    coalesced->is_scc = src->is_scc;
    coalesced->segs = src->segs;
    result->is_scc = src->is_scc;
    result->segs = src->segs;
    memset(curves, 0, sizeof *curves);
    if (src->nchs) {
        work = (struct WorkCh *)xmalloc(src->nchs * sizeof *work);
        memset(work, 0, src->nchs * sizeof *work);
        coalesced->chs = (PerfChannel *)xmalloc(
            src->nchs * sizeof *coalesced->chs);
        coalesced->capchs = coalesced->nchs = src->nchs;
        result->chs = (PerfChannel *)xmalloc(src->nchs * sizeof *result->chs);
        result->capchs = result->nchs = src->nchs;
    }

    /* Phase 1: fixed-tone coalescing (PSG only) plus lineage. */
    for (c = 0; c < src->nchs; c++) {
        const PerfChannel *channel = &src->chs[c];
        struct WorkCh *w = &work[c];
        size_t i;
        w->channel = channel->ch;
        for (i = 0; i < channel->nnotes; i++) {
            const PerfNote *note = &channel->notes[i];
            int pure_reset = note->nreasons == 1 &&
                strcmp(note->reasons[0], "hardware_envelope_reset") == 0;
            int pure_period = note->nreasons == 1 &&
                strcmp(note->reasons[0], "pitch_write") == 0;
            int joined = 0;
            if (!src->is_scc && w->nnotes && (pure_reset || pure_period)) {
                PerfNote *previous = &w->notes[w->nnotes - 1];
                const char *reason = perf_barrier(
                    src, channel, previous, note, pure_reset, pure_period);
                PerfRun *runs;
                size_t nruns;
                PerfNote pair[2];
                pair[0] = *previous;
                pair[1] = *note;
                runs = merged_runs(pair, 2, &nruns);
                if (!reason && pure_period) {
                    size_t r;
                    for (r = 1; r < nruns; r++)
                        if (runs[r].volume > runs[r - 1].volume) {
                            reason = "volume_rise";
                            break;
                        }
                }
                dec_push(curves, channel->ch,
                         w->groups[w->nnotes - 1][w->group_n[w->nnotes - 1] - 1],
                         (long)i, reason ? "protect" : "join",
                         reason ? reason
                                : (pure_reset
                                       ? "inactive_hardware_envelope_reset"
                                       : "unchanged_period_write_release_continuation"));
                if (!reason) {
                    /* replace(previous, length=..., runs=...,
                     * segment_indices=concat) */
                    long *indices = (long *)xmalloc(
                        (previous->nindices + note->nindices) *
                        sizeof *indices);
                    memcpy(indices, previous->indices,
                           previous->nindices * sizeof *indices);
                    memcpy(indices + previous->nindices, note->indices,
                           note->nindices * sizeof *indices);
                    free(previous->indices);
                    previous->indices = indices;
                    previous->nindices = previous->capindices =
                        previous->nindices + note->nindices;
                    free(previous->runs);
                    previous->runs = runs;
                    previous->nruns = previous->capruns = nruns;
                    previous->length += note->length;
                    /* extend the group */
                    {
                        size_t gn = w->group_n[w->nnotes - 1];
                        w->groups[w->nnotes - 1] = (long *)xrealloc(
                            w->groups[w->nnotes - 1],
                            (gn + 1) * sizeof **w->groups);
                        w->groups[w->nnotes - 1][gn] = (long)i;
                        w->group_n[w->nnotes - 1] = gn + 1;
                    }
                    joined = 1;
                } else {
                    free(runs);
                }
            }
            if (!joined) {
                PerfNote clone;
                long group[1];
                note_clone(&clone, note);
                group[0] = (long)i;
                workch_push_note(w, &clone, group, 1);
            }
        }
        /* Candidates for groups of more than one original note. */
        for (i = 0; i < w->nnotes; i++) {
            if (w->group_n[i] > 1) {
                CurveCand cand;
                const PerfNote *note = &w->notes[i];
                memset(&cand, 0, sizeof cand);
                cand.channel = channel->ch;
                cand.original_note_ids = (long *)xmalloc(
                    w->group_n[i] * sizeof *cand.original_note_ids);
                memcpy(cand.original_note_ids, w->groups[i],
                       w->group_n[i] * sizeof *cand.original_note_ids);
                cand.nids = w->group_n[i];
                cand.segment_indices = (long *)xmalloc(
                    (note->nindices ? note->nindices : 1) *
                    sizeof *cand.segment_indices);
                memcpy(cand.segment_indices, note->indices,
                       note->nindices * sizeof *cand.segment_indices);
                cand.nseg = note->nindices;
                cand.tick_start = note->start;
                cand.tick_end = note->start + note->length;
                if (note->nruns) {
                    cand.runs = (PerfRun *)xmalloc(
                        note->nruns * sizeof *cand.runs);
                    memcpy(cand.runs, note->runs,
                           note->nruns * sizeof *cand.runs);
                    cand.nruns = note->nruns;
                }
                cand.action = "join";
                cand.reason = "fixed_tone_continuation";
                cand_push(curves, cand);
            }
        }
        /* Move the working notes into the coalesced performance. */
        coalesced->chs[c].ch = channel->ch;
        coalesced->chs[c].notes = w->notes;
        coalesced->chs[c].nnotes = coalesced->chs[c].capnotes = w->nnotes;
        w->notes = NULL;
        w->nnotes = w->capnotes = 0;
    }

    /* Phase 2: _project_volume_curves over the coalesced notes. */
    for (c = 0; c < coalesced->nchs; c++) {
        PerfChannel *channel = &coalesced->chs[c];
        const struct WorkCh *lineage = &work[c];
        PerfNote *projected = NULL;
        size_t nproj = 0, capproj = 0;
        PerfNote *block = NULL;
        size_t nblock = 0, capblock = 0;
        long *identities = NULL;
        size_t nids = 0, capids = 0;
        size_t i;

        /* finish() as a loop body over the current block. */
        for (i = 0; i <= channel->nnotes; i++) {
            int finish = (i == channel->nnotes);
            const char *barrier_reason = NULL;
            long prev_identity = -1;
            if (i < channel->nnotes && nblock) {
                barrier_reason = perf_barrier(coalesced, channel,
                                              &block[nblock - 1],
                                              &channel->notes[i], 0, 0);
                if (barrier_reason) {
                    finish = 1;
                    prev_identity = identities[nids - 1];
                }
            }
            if (finish && nblock) {
                PerfRun *runs;
                size_t nruns;
                int accepted;
                runs = merged_runs(block, nblock, &nruns);
                accepted = nblock > 1 && single_attack(runs, nruns);
                if (nblock > 1) {
                    CurveCand cand;
                    size_t j, total = 0, pos = 0;
                    memset(&cand, 0, sizeof cand);
                    cand.channel = channel->ch;
                    for (j = 0; j < nids; j++)
                        total += lineage->group_n[identities[j]];
                    cand.original_note_ids = (long *)xmalloc(
                        (total ? total : 1) * sizeof *cand.original_note_ids);
                    for (j = 0; j < nids; j++) {
                        memcpy(cand.original_note_ids + pos,
                               lineage->groups[identities[j]],
                               lineage->group_n[identities[j]] *
                                   sizeof *cand.original_note_ids);
                        pos += lineage->group_n[identities[j]];
                    }
                    cand.nids = total;
                    {
                        size_t total_seg = 0;
                        for (j = 0; j < nblock; j++)
                            total_seg += block[j].nindices;
                        cand.segment_indices = (long *)xmalloc(
                            (total_seg ? total_seg : 1) *
                            sizeof *cand.segment_indices);
                        pos = 0;
                        for (j = 0; j < nblock; j++) {
                            memcpy(cand.segment_indices + pos,
                                   block[j].indices,
                                   block[j].nindices *
                                       sizeof *cand.segment_indices);
                            pos += block[j].nindices;
                        }
                        cand.nseg = total_seg;
                    }
                    cand.tick_start = block[0].start;
                    cand.tick_end = block[nblock - 1].start +
                                    block[nblock - 1].length;
                    cand.runs = runs;
                    cand.nruns = nruns;
                    cand.action = accepted ? "join" : "retain";
                    cand.reason = accepted ? "volume_only_single_attack"
                                           : "unresolved_curve_shape";
                    cand_push(curves, cand);
                    runs = NULL;   /* ownership moved to the candidate */
                }
                if (accepted) {
                    PerfNote joined;
                    size_t j, total_seg = 0, pos = 0;
                    long total_len = 0;
                    note_clone(&joined, &block[0]);
                    for (j = 0; j < nblock; j++) {
                        total_seg += block[j].nindices;
                        total_len += block[j].length;
                    }
                    {
                        long *indices = (long *)xmalloc(
                            (total_seg ? total_seg : 1) * sizeof *indices);
                        for (j = 0; j < nblock; j++) {
                            memcpy(indices + pos, block[j].indices,
                                   block[j].nindices * sizeof *indices);
                            pos += block[j].nindices;
                        }
                        free(joined.indices);
                        joined.indices = indices;
                        joined.nindices = joined.capindices = total_seg;
                    }
                    free(joined.runs);
                    {
                        size_t ncr;
                        joined.runs = merged_runs(block, nblock, &ncr);
                        joined.nruns = joined.capruns = ncr;
                    }
                    joined.length = total_len;
                    if (nproj == capproj) {
                        capproj = capproj ? capproj * 2 : 8;
                        projected = (PerfNote *)xrealloc(
                            projected, capproj * sizeof *projected);
                    }
                    projected[nproj++] = joined;
                } else {
                    size_t j;
                    for (j = 0; j < nblock; j++) {
                        if (nproj == capproj) {
                            capproj = capproj ? capproj * 2 : 8;
                            projected = (PerfNote *)xrealloc(
                                projected, capproj * sizeof *projected);
                        }
                        projected[nproj++] = block[j];
                        memset(&block[j], 0, sizeof block[j]);
                    }
                }
                free(runs);
                /* Pair decisions for the finished block, remapped
                 * through the lineage groups. */
                {
                    size_t j;
                    for (j = 1; j < nids; j++) {
                        long left = lineage->groups[identities[j - 1]]
                                                   [lineage->group_n[identities[j - 1]] - 1];
                        long right = lineage->groups[identities[j]][0];
                        dec_push(curves, channel->ch, left, right,
                                 accepted ? "join" : "retain",
                                 accepted ? "volume_only_single_attack"
                                          : "unresolved_curve_shape");
                    }
                }
                {
                    size_t j;
                    for (j = 0; j < nblock; j++)
                        note_dispose(&block[j]);
                    nblock = 0;
                    nids = 0;
                }
                if (barrier_reason && i < channel->nnotes) {
                    /* The protect decision follows the finished
                     * block's own pair decisions, remapped through
                     * the lineage groups like the pair decisions. */
                    long left = lineage->groups[prev_identity]
                                       [lineage->group_n[prev_identity] - 1];
                    long right = lineage->groups[i][0];
                    dec_push(curves, channel->ch, left, right,
                             "protect", barrier_reason);
                }
            }
            if (i < channel->nnotes) {
                if (nblock == capblock) {
                    capblock = capblock ? capblock * 2 : 8;
                    block = (PerfNote *)xrealloc(block,
                                                 capblock * sizeof *block);
                }
                note_clone(&block[nblock++], &channel->notes[i]);
                if (nids == capids) {
                    capids = capids ? capids * 2 : 8;
                    identities = (long *)xrealloc(
                        identities, capids * sizeof *identities);
                }
                identities[nids++] = (long)i;
            }
        }
        free(block);
        free(identities);
        result->chs[c].ch = channel->ch;
        result->chs[c].notes = projected;
        result->chs[c].nnotes = result->chs[c].capnotes = nproj;
    }

    for (c = 0; c < src->nchs; c++)
        workch_free(&work[c]);
    free(work);
    /* The coalesced performance is an intermediate; release it. */
    for (c = 0; c < coalesced->nchs; c++) {
        size_t i;
        for (i = 0; i < coalesced->chs[c].nnotes; i++)
            note_dispose(&coalesced->chs[c].notes[i]);
        free(coalesced->chs[c].notes);
    }
    free(coalesced->chs);
    free(coalesced);
    /* The projection retains the source performance's boundary
     * evidence unchanged (Python replace() semantics). */
    perf_bounds_copy(result, src);
    *out = result;
    return 0;
}

void curves_free(Curves *curves)
{
    size_t i;
    for (i = 0; i < curves->ncands; i++) {
        free(curves->cands[i].original_note_ids);
        free(curves->cands[i].segment_indices);
        free(curves->cands[i].runs);
    }
    free(curves->cands);
    for (i = 0; i < curves->ndecs; i++)
        free(curves->decs[i].reason);
    free(curves->decs);
    memset(curves, 0, sizeof *curves);
}

int curves_dump(const Curves *curves, const Perf *original,
                const Perf *projected, const char *outdir,
                const char *stem, int details)
{
    const char *chip = original->is_scc ? "scc" : "psg";
    char name[1024], path[1200];
    long before = 0, after = 0;
    size_t c, i;
    JVal *summary = jv_object();
    long accepted_curves = 0, inactive_joins = 0, unchanged_joins = 0;
    long retained = 0;

    for (c = 0; c < original->nchs; c++)
        before += (long)original->chs[c].nnotes;
    for (c = 0; c < projected->nchs; c++)
        after += (long)projected->chs[c].nnotes;
    for (i = 0; i < curves->ncands; i++) {
        if (strcmp(curves->cands[i].action, "join") == 0 &&
            strcmp(curves->cands[i].reason,
                   "volume_only_single_attack") == 0)
            accepted_curves++;
        if (strcmp(curves->cands[i].action, "join") != 0)
            retained++;
    }
    for (i = 0; i < curves->ndecs; i++) {
        if (strcmp(curves->decs[i].action, "join") == 0 &&
            strcmp(curves->decs[i].reason,
                   "inactive_hardware_envelope_reset") == 0)
            inactive_joins++;
        if (strcmp(curves->decs[i].action, "join") == 0 &&
            strcmp(curves->decs[i].reason,
                   "unchanged_period_write_release_continuation") == 0)
            unchanged_joins++;
    }
    jv_set(summary, "enabled", jv_bool(1));
    jv_set(summary, "chip", jv_string(chip));
    jv_set(summary, "scope", jv_string(
        "fixed-tone continuation and single-attack software volume curves"));
    jv_set(summary, "source_segments_unchanged", jv_bool(1));
    jv_set(summary, "lossy", jv_bool(0));
    jv_set(summary, "equality_scope",
           jv_string("performance timeline; not raw VGM replay"));
    jv_set(summary, "tick_clock_hz", jv_int(60));
    jv_set(summary, "original_units", jv_int(before));
    jv_set(summary, "projected_units", jv_int(after));
    jv_set(summary, "joined_boundaries", jv_int(before - after));
    jv_set(summary, "accepted_curves", jv_int(accepted_curves));
    jv_set(summary, "inactive_reset_joins", jv_int(inactive_joins));
    jv_set(summary, "unchanged_period_joins", jv_int(unchanged_joins));
    jv_set(summary, "retained_candidates", jv_int(retained));
    jv_set(summary, "maximum_volume_error", jv_int(0));
    jv_set(summary, "timing_shift_samples", jv_int(0));
    snprintf(name, sizeof name, "%s.%s.volume_curves.json", stem, chip);
    csvw_join(path, sizeof path, outdir, name);
    if (jv_write_file(path, summary) != 0) {
        jv_free(summary);
        return -1;
    }
    jv_free(summary);
    if (!details)
        return 0;

    /* candidates.csv */
    {
        FILE *fp;
        static const char *hdr[] = {
            "channel", "candidate_id", "original_note_ids",
            "segment_indices", "tick_start", "tick_end", "volume_runs",
            "action", "reason", "interpretation"
        };
        size_t h;
        snprintf(name, sizeof name, "%s.%s.volume_curves.candidates.csv",
                 stem, chip);
        csvw_join(path, sizeof path, outdir, name);
        fp = fopen(path, "wb");
        if (!fp) return -1;
        for (h = 0; h < sizeof hdr / sizeof *hdr; h++)
            csvw_field(fp, hdr[h], h == 0);
        csvw_endl(fp);
        for (i = 0; i < curves->ncands; i++) {
            const CurveCand *cand = &curves->cands[i];
            StrBuf sb;
            csvw_int(fp, cand->channel, 1);
            csvw_int(fp, (long)i, 0);
            sb_init(&sb);
            js_long_list(&sb, cand->original_note_ids, cand->nids);
            field_json(fp, sb_steal(&sb), 0);
            sb_init(&sb);
            js_long_list(&sb, cand->segment_indices, cand->nseg);
            field_json(fp, sb_steal(&sb), 0);
            csvw_int(fp, cand->tick_start, 0);
            csvw_int(fp, cand->tick_end, 0);
            sb_init(&sb);
            js_runs(&sb, cand->runs, cand->nruns);
            field_json(fp, sb_steal(&sb), 0);
            field_str(fp, cand->action, 0);
            field_str(fp, cand->reason, 0);
            field_str(fp, "inferred_continuation", 0);
            csvw_endl(fp);
        }
        fclose(fp);
    }
    /* notes.csv (projected performance, summary form) */
    {
        FILE *fp;
        static const char *hdr[] = {
            "channel", "projected_note", "tick_start", "tick_end",
            "rest", "segment_indices", "gate_ids", "volume_runs"
        };
        size_t h;
        snprintf(name, sizeof name, "%s.%s.volume_curves.notes.csv",
                 stem, chip);
        csvw_join(path, sizeof path, outdir, name);
        fp = fopen(path, "wb");
        if (!fp) return -1;
        for (h = 0; h < sizeof hdr / sizeof *hdr; h++)
            csvw_field(fp, hdr[h], h == 0);
        csvw_endl(fp);
        for (c = 0; c < projected->nchs; c++) {
            const PerfChannel *channel = &projected->chs[c];
            for (i = 0; i < channel->nnotes; i++) {
                const PerfNote *note = &channel->notes[i];
                StrBuf sb;
                csvw_int(fp, channel->ch, 1);
                csvw_int(fp, (long)i, 0);
                csvw_int(fp, note->start, 0);
                csvw_int(fp, note->start + note->length, 0);
                field_str(fp, note->rest ? "True" : "False", 0);
                sb_init(&sb);
                js_long_list(&sb, note->indices, note->nindices);
                field_json(fp, sb_steal(&sb), 0);
                sb_init(&sb);
                js_gate_ids(&sb, chip, channel->ch, note->gate_ids,
                            note->ngates, 1);
                field_json(fp, sb_steal(&sb), 0);
                sb_init(&sb);
                js_runs(&sb, note->runs, note->nruns);
                field_json(fp, sb_steal(&sb), 0);
                csvw_endl(fp);
            }
        }
        fclose(fp);
    }
    /* decisions.csv */
    {
        FILE *fp;
        static const char *hdr[] = {
            "channel", "left_note", "right_note", "action", "reason"
        };
        size_t h;
        snprintf(name, sizeof name, "%s.%s.volume_curves.decisions.csv",
                 stem, chip);
        csvw_join(path, sizeof path, outdir, name);
        fp = fopen(path, "wb");
        if (!fp) return -1;
        for (h = 0; h < sizeof hdr / sizeof *hdr; h++)
            csvw_field(fp, hdr[h], h == 0);
        csvw_endl(fp);
        for (i = 0; i < curves->ndecs; i++) {
            const CurveDec *dec = &curves->decs[i];
            csvw_int(fp, dec->channel, 1);
            csvw_int(fp, dec->left_note, 0);
            csvw_int(fp, dec->right_note, 0);
            field_str(fp, dec->action, 0);
            field_str(fp, dec->reason, 0);
            csvw_endl(fp);
        }
        fclose(fp);
    }
    return 0;
}
