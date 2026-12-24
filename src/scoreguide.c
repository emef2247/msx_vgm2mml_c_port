/*
 * scoreguide.c - see scoreguide.h.
 */
#include "scoreguide.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "csvw.h"
#include "util.h"

/* midi_pitch(): round() in CPython is round-half-even, which is
 * the default IEEE rounding mode nearbyint() uses. */
static int midi_pitch(int has, double frequency, long *out)
{
    if (!has || !isfinite(frequency) || frequency <= 0)
        return 0;
    *out = (long)nearbyint(69.0 + 12.0 * log2(frequency / 440.0));
    return 1;
}

typedef struct {
    long long sample;
    int has_midi;
    long midi;
} PitchPoint;

/* pitch_points() over the Builder unit's pitch curve. */
static size_t pitch_points(const Unit *u, PitchPoint **out)
{
    size_t n = 0, cap = 0, i;
    PitchPoint *pts = NULL;
    int cur_has = 0;
    long cur = 0;
    for (i = 0; i < u->pitch.n; i++) {
        if (u->pitch.v[i].sample <= u->start) {
            long m;
            cur_has = midi_pitch(u->pitch.v[i].has, u->pitch.v[i].v, &m);
            if (cur_has)
                cur = m;
        }
    }
    if (n == cap) {
        cap = cap ? cap * 2 : 8;
        pts = (PitchPoint *)xrealloc(pts, cap * sizeof *pts);
    }
    pts[n].sample = (long long)u->start;
    pts[n].has_midi = cur_has;
    pts[n].midi = cur;
    n++;
    for (i = 0; i < u->pitch.n; i++) {
        long long at = (long long)u->pitch.v[i].sample;
        long m;
        int has;
        if (!(at > (long long)u->start && at < (long long)u->end))
            continue;
        has = midi_pitch(u->pitch.v[i].has, u->pitch.v[i].v, &m);
        if (has != pts[n - 1].has_midi || (has && m != pts[n - 1].midi)) {
            if (n == cap) {
                cap = cap ? cap * 2 : 8;
                pts = (PitchPoint *)xrealloc(pts, cap * sizeof *pts);
            }
            pts[n].sample = at;
            pts[n].has_midi = has;
            pts[n].midi = has ? m : 0;
            n++;
        }
    }
    *out = pts;
    return n;
}

static void event_push(ScoreGuide *g, SgEvent *ev)
{
    if (g->n_events == g->cap_events) {
        g->cap_events = g->cap_events ? g->cap_events * 2 : 32;
        g->events = (SgEvent *)xrealloc(g->events,
                                        g->cap_events * sizeof *g->events);
    }
    g->events[g->n_events++] = *ev;
}

static void event_dispose(SgEvent *ev)
{
    size_t i;
    free(ev->event_id);
    free(ev->device_id);
    free(ev->section);
    free(ev->articulation);
    for (i = 0; i < ev->n_unit_ids; i++)
        free(ev->unit_ids[i]);
    free(ev->unit_ids);
    free(ev->source_indices);
    memset(ev, 0, sizeof *ev);
}

void scoreguide_free(ScoreGuide *guide)
{
    size_t i;
    for (i = 0; i < guide->n_events; i++)
        event_dispose(&guide->events[i]);
    free(guide->events);
    if (guide->json)
        jv_free(guide->json);
    memset(guide, 0, sizeof *guide);
}

typedef struct {
    const SgEvent *ev;
} EvPtr;

static int part_event_cmp(const void *a, const void *b)
{
    const SgEvent *x = ((const EvPtr *)a)->ev;
    const SgEvent *y = ((const EvPtr *)b)->ev;
    if (x->start != y->start)
        return x->start < y->start ? -1 : 1;
    if (x->end != y->end)
        return x->end < y->end ? -1 : 1;
    return strcmp(x->event_id, y->event_id);
}

/* Parse the Builder's flat source_indices JSON text ("[1, 2]"). */
static size_t parse_indices(const char *text, long **out)
{
    size_t n = 0, cap = 0;
    long *v = NULL;
    const char *p = text;
    *out = NULL;
    if (!p)
        return 0;
    while (*p) {
        char *end;
        long value;
        if (*p != '-' && (*p < '0' || *p > '9')) {
            p++;
            continue;
        }
        value = strtol(p, &end, 10);
        if (end == p) {
            p++;
            continue;
        }
        p = end;
        if (n == cap) {
            cap = cap ? cap * 2 : 8;
            v = (long *)xrealloc(v, cap * sizeof *v);
        }
        v[n++] = value;
    }
    *out = v;
    return n;
}

typedef struct {
    char *device_id;
    char *section;
    long channel;
    SgEvent *items;         /* owned events of this part (moved) */
    size_t n, cap;
} Part;

static int part_cmp(const void *a, const void *b)
{
    const Part *x = (const Part *)a;
    const Part *y = (const Part *)b;
    int c = strcmp(x->device_id, y->device_id);
    if (c)
        return c;
    c = strcmp(x->section, y->section);
    if (c)
        return c;
    if (x->channel != y->channel)
        return x->channel < y->channel ? -1 : 1;
    return 0;
}

static int chip_skipped(const char *chip)
{
    return strcmp(chip, "msm6258") == 0 || strcmp(chip, "msm6295") == 0 ||
           strcmp(chip, "segapcm") == 0 || strcmp(chip, "c140") == 0;
}

static int contains_pcm(const char *section)
{
    char buf[64];
    size_t i;
    for (i = 0; section[i] && i < sizeof buf - 1; i++)
        buf[i] = (char)(section[i] >= 'A' && section[i] <= 'Z'
                            ? section[i] + 32 : section[i]);
    buf[i] = 0;
    return strstr(buf, "pcm") != NULL;
}

int scoreguide_build(const Builder *b, const char *source_sha256,
                     ScoreGuide *out)
{
    Part *parts = NULL;
    size_t nparts = 0, capparts = 0, i, j;
    JVal *unit_points = jv_array();
    JVal *decisions = jv_array();
    memset(out, 0, sizeof *out);
    for (i = 0; i < b->n_units; i++) {
        const Unit *u = &b->units[i];
        const Device *device = &b->devices[u->device];
        const char *section = u->section ? u->section : "fm";
        const char *role = u->role ? u->role : "melody";
        PitchPoint *pts;
        size_t npts, k;
        Part *part = NULL;
        if (chip_skipped(device->chip) || contains_pcm(section) ||
            strcmp(role, "pcm") == 0 || strcmp(role, "sample") == 0 ||
            u->end <= u->start)
            continue;
        npts = pitch_points(u, &pts);
        {
            JVal *pair = jv_array();
            JVal *points = jv_array();
            jv_push(pair, jv_string(u->unit_id));
            for (k = 0; k < npts; k++) {
                JVal *point = jv_array();
                jv_push(point, jv_int(pts[k].sample));
                if (pts[k].has_midi)
                    jv_push(point, jv_int(pts[k].midi));
                else
                    jv_push(point, jv_null());
                jv_push(points, point);
            }
            jv_push(pair, points);
            jv_push(unit_points, pair);
        }
        for (j = 0; j < nparts; j++)
            if (strcmp(parts[j].device_id, device->device_id) == 0 &&
                strcmp(parts[j].section, section) == 0 &&
                parts[j].channel == u->channel) {
                part = &parts[j];
                break;
            }
        if (!part) {
            if (nparts == capparts) {
                capparts = capparts ? capparts * 2 : 8;
                parts = (Part *)xrealloc(parts, capparts * sizeof *parts);
            }
            part = &parts[nparts++];
            memset(part, 0, sizeof *part);
            part->device_id = xstrdup(device->device_id);
            part->section = xstrdup(section);
            part->channel = u->channel;
        }
        for (k = 0; k < npts; k++) {
            SgEvent ev;
            long long stop = (k + 1 < npts) ? pts[k + 1].sample
                                            : (long long)u->end;
            char idbuf[1024];
            memset(&ev, 0, sizeof ev);
            snprintf(idbuf, sizeof idbuf, "%s:score:%zu", u->unit_id, k);
            ev.event_id = xstrdup(idbuf);
            ev.device_id = xstrdup(device->device_id);
            ev.section = xstrdup(section);
            ev.channel = u->channel;
            ev.start = pts[k].sample;
            ev.end = stop;
            ev.has_midi = pts[k].has_midi;
            ev.midi = pts[k].midi;
            ev.articulation = xstrdup(k ? "hold" : "attack");
            ev.unit_ids = (char **)xmalloc(sizeof *ev.unit_ids);
            ev.unit_ids[0] = xstrdup(u->unit_id);
            ev.n_unit_ids = 1;
            ev.n_indices = parse_indices(u->source_indices_json,
                                         &ev.source_indices);
            if (part->n == part->cap) {
                part->cap = part->cap ? part->cap * 2 : 16;
                part->items = (SgEvent *)xrealloc(
                    part->items, part->cap * sizeof *part->items);
            }
            part->items[part->n++] = ev;
        }
        free(pts);
    }
    qsort(parts, nparts, sizeof *parts, part_cmp);
    for (i = 0; i < nparts; i++) {
        Part *part = &parts[i];
        EvPtr *sorted = (EvPtr *)xmalloc(
            (part->n ? part->n : 1) * sizeof *sorted);
        long long cursor = 0;
        int overlap = 0;
        size_t k;
        for (k = 0; k < part->n; k++)
            sorted[k].ev = &part->items[k];
        qsort(sorted, part->n, sizeof *sorted, part_event_cmp);
        for (k = 0; k < part->n; k++) {
            const SgEvent *ev = sorted[k].ev;
            if (ev->start < cursor)
                overlap = 1;
            if (ev->start > cursor) {
                SgEvent rest;
                char idbuf[1200];
                memset(&rest, 0, sizeof rest);
                snprintf(idbuf, sizeof idbuf, "('%s', '%s', %ld):rest:%lld",
                         part->device_id, part->section, part->channel,
                         cursor);
                rest.event_id = xstrdup(idbuf);
                rest.device_id = xstrdup(part->device_id);
                rest.section = xstrdup(part->section);
                rest.channel = part->channel;
                rest.start = cursor;
                rest.end = ev->start;
                rest.articulation = xstrdup("rest");
                event_push(out, &rest);
            }
            {
                SgEvent copy = *ev;
                event_push(out, &copy);
            }
            if (ev->end > cursor)
                cursor = ev->end;
        }
        if (cursor < (long long)b->end_sample) {
            SgEvent rest;
            char idbuf[1200];
            memset(&rest, 0, sizeof rest);
            snprintf(idbuf, sizeof idbuf, "('%s', '%s', %ld):rest:%lld",
                     part->device_id, part->section, part->channel, cursor);
            rest.event_id = xstrdup(idbuf);
            rest.device_id = xstrdup(part->device_id);
            rest.section = xstrdup(part->section);
            rest.channel = part->channel;
            rest.start = cursor;
            rest.end = (long long)b->end_sample;
            rest.articulation = xstrdup("rest");
            event_push(out, &rest);
        }
        free(sorted);
        if (overlap) {
            JVal *decision = jv_object();
            JVal *part_arr = jv_array();
            jv_push(part_arr, jv_string(part->device_id));
            jv_push(part_arr, jv_string(part->section));
            jv_push(part_arr, jv_int(part->channel));
            jv_set(decision, "source_part", part_arr);
            jv_set(decision, "action", jv_string("abstain_repeat_guide"));
            jv_set(decision, "reason",
                   jv_string("overlapping_source_parts"));
            jv_push(decisions, decision);
        }
    }
    for (i = 0; i < nparts; i++) {
        free(parts[i].device_id);
        free(parts[i].section);
        free(parts[i].items);
    }
    free(parts);
    /* The JSON document: asdict(ScoreGuide) plus the dump extras. */
    {
        JVal *root = jv_object();
        JVal *events = jv_array();
        for (i = 0; i < out->n_events; i++) {
            const SgEvent *ev = &out->events[i];
            JVal *e = jv_object();
            JVal *uids = jv_array();
            jv_set(e, "event_id", jv_string(ev->event_id));
            jv_set(e, "device_id", jv_string(ev->device_id));
            jv_set(e, "section", jv_string(ev->section));
            jv_set(e, "channel", jv_int(ev->channel));
            jv_set(e, "start_sample", jv_int(ev->start));
            jv_set(e, "end_sample", jv_int(ev->end));
            if (ev->has_midi)
                jv_set(e, "midi", jv_int(ev->midi));
            else
                jv_set(e, "midi", jv_null());
            jv_set(e, "articulation", jv_string(ev->articulation));
            for (j = 0; j < ev->n_unit_ids; j++)
                jv_push(uids, jv_string(ev->unit_ids[j]));
            jv_set(e, "unit_ids", uids);
            /* A long source_indices list is kept as raw JSON
             * text: materialising one JVal per index per event
             * multiplies memory by the event count (a single
             * pitch-dense unit can carry ~10^4 indices over
             * ~10^3 events), while Python shares the tuple.
             * The re-indented rendering is byte-identical. */
            {
                StrBuf sb;
                sb_init(&sb);
                sb_putc(&sb, '[');
                for (j = 0; j < ev->n_indices; j++) {
                    if (j)
                        sb_puts(&sb, ", ");
                    sb_printf(&sb, "%lld",
                              (long long)ev->source_indices[j]);
                }
                sb_putc(&sb, ']');
                jv_set(e, "source_indices", jv_raw(sb.buf));
                sb_free(&sb);
            }
            jv_push(events, e);
        }
        jv_set(root, "events", events);
        jv_set(root, "unit_points", unit_points);
        jv_set(root, "patterns", jv_array());
        jv_set(root, "decisions", decisions);
        jv_set(root, "source_sha256", jv_string(source_sha256));
        jv_set(root, "time_domain",
               jv_string("original_source_samples"));
        jv_set(root, "sample_rate", jv_int(44100));
        jv_set(root, "pitch_equality",
               jv_string("nearest_semitone_candidates_only"));
        jv_set(root, "executable", jv_bool(0));
        jv_set(root, "volume_and_timbre_in_native_source", jv_bool(1));
        out->json = root;
    }
    return 0;
}

int scoreguide_dump(const ScoreGuide *guide, const char *outdir,
                    const char *stem)
{
    char name[1024], path[1200];
    FILE *fp;
    size_t i, j;
    int rc = 0;
    static const char *hdr[] = {
        "event_id", "device_id", "section", "channel", "start_sample",
        "end_sample", "midi", "articulation", "unit_ids",
        "source_indices"
    };
    snprintf(name, sizeof name, "%s.score_guide.json", stem);
    csvw_join(path, sizeof path, outdir, name);
    if (jv_write_file(path, guide->json) != 0)
        rc = -1;
    snprintf(name, sizeof name, "%s.score_guide.events.csv", stem);
    csvw_join(path, sizeof path, outdir, name);
    fp = fopen(path, "wb");
    if (!fp)
        return -1;
    for (i = 0; i < sizeof hdr / sizeof *hdr; i++)
        csvw_field(fp, hdr[i], i == 0);
    csvw_endl(fp);
    for (i = 0; i < guide->n_events; i++) {
        const SgEvent *ev = &guide->events[i];
        JVal *uids = jv_array();
        JVal *idx = jv_array();
        char *text;
        csvw_field(fp, ev->event_id, 1);
        csvw_field(fp, ev->device_id, 0);
        csvw_field(fp, ev->section, 0);
        csvw_int(fp, ev->channel, 0);
        csvw_int(fp, ev->start, 0);
        csvw_int(fp, ev->end, 0);
        if (ev->has_midi)
            csvw_int(fp, ev->midi, 0);
        else
            csvw_field(fp, "", 0);
        csvw_field(fp, ev->articulation, 0);
        for (j = 0; j < ev->n_unit_ids; j++)
            jv_push(uids, jv_string(ev->unit_ids[j]));
        text = jv_dumps(uids, 0, 1);
        jv_free(uids);
        csvw_field(fp, text, 0);
        free(text);
        for (j = 0; j < ev->n_indices; j++)
            jv_push(idx, jv_int(ev->source_indices[j]));
        text = jv_dumps(idx, 0, 1);
        jv_free(idx);
        csvw_field(fp, text, 0);
        free(text);
        csvw_endl(fp);
    }
    fclose(fp);
    return rc;
}

/* ---------------------------------------------------------------- */
/* map_partitions                                                    */
/* ---------------------------------------------------------------- */

typedef struct {
    const SgEvent **items;
    long long *starts;
    long long *ends;    /* running max of end_sample */
    size_t n;
} IndexedPart;

static int ev_ptr_cmp(const void *a, const void *b)
{
    const SgEvent *x = *(const SgEvent *const *)a;
    const SgEvent *y = *(const SgEvent *const *)b;
    if (x->start != y->start)
        return x->start < y->start ? -1 : 1;
    if (x->end != y->end)
        return x->end < y->end ? -1 : 1;
    return strcmp(x->event_id, y->event_id);
}

typedef struct {
    char device[64];
    long channel;
    int has_mode;
    char mode[32];
} MapRoute;

static int ev_stable_cmp(const SgEvent *x, const SgEvent *y,
                         const SgEvent *base)
{
    if (x->start != y->start)
        return x->start < y->start ? -1 : 1;
    if (x->end != y->end)
        return x->end < y->end ? -1 : 1;
    return (int)((x - base) - (y - base)) < 0 ? -1
           : (int)((x - base) - (y - base)) > 0 ? 1 : 0;
}

static JVal *map_partitions_impl(const ScoreGuide *guide,
                                 const Perf *perf,
                                 const ChipSegSet *segs,
                                 const JVal *bindings)
{
    const char *chip = perf->is_scc ? "scc" : "psg";
    JVal *rows = jv_array();
    /* Events with unit_ids, grouped by (device_id, channel). */
    size_t ci, ei;
    for (ci = 0; ci < perf->nchs; ci++) {
        const PerfChannel *channel = &perf->chs[ci];
        /* The route keys for this channel: the projection
         * bindings targeting it, or the fallback (chip:0, channel)
         * route when there are none. */
        MapRoute routes[16];
        IndexedPart indexed_list[16];
        size_t n_routes = 0;
        size_t ri;
        memset(indexed_list, 0, sizeof indexed_list);
        if (bindings && bindings->kind == JV_ARRAY) {
            size_t bi;
            for (bi = 0; bi < bindings->n && n_routes < 16; bi++) {
                const JVal *row = bindings->items[bi];
                const JVal *tc, *tch, *sd, *sc, *sm;
                if (row->kind != JV_OBJECT)
                    continue;
                tc = NULL;
                tch = NULL;
                sd = NULL;
                sc = NULL;
                sm = NULL;
                {
                    size_t k;
                    for (k = 0; k < row->on; k++) {
                        if (strcmp(row->keys[k], "target_chip") == 0)
                            tc = row->vals[k];
                        else if (strcmp(row->keys[k],
                                        "target_channel") == 0)
                            tch = row->vals[k];
                        else if (strcmp(row->keys[k],
                                        "source_device") == 0)
                            sd = row->vals[k];
                        else if (strcmp(row->keys[k],
                                        "source_channel") == 0)
                            sc = row->vals[k];
                        else if (strcmp(row->keys[k],
                                        "source_mode") == 0)
                            sm = row->vals[k];
                    }
                }
                if (!tc || tc->kind != JV_STRING
                    || strcmp(tc->text, chip) != 0)
                    continue;
                if (!tch || tch->kind != JV_INT
                    || tch->integer != channel->ch)
                    continue;
                if (!sc || sc->kind != JV_INT)
                    continue;
                snprintf(routes[n_routes].device,
                         sizeof routes[n_routes].device, "%s",
                         sd && sd->kind == JV_STRING ? sd->text
                                                     : "huc6280:0");
                routes[n_routes].channel = (long)sc->integer;
                routes[n_routes].has_mode =
                    sm && sm->kind == JV_STRING;
                if (routes[n_routes].has_mode)
                    snprintf(routes[n_routes].mode,
                             sizeof routes[n_routes].mode, "%s",
                             sm->text);
                else
                    routes[n_routes].mode[0] = '\0';
                n_routes++;
            }
        }
        if (!n_routes) {
            snprintf(routes[0].device, sizeof routes[0].device, "%s:0",
                     chip);
            routes[0].channel = channel->ch;
            routes[0].has_mode = 0;
            routes[0].mode[0] = '\0';
            n_routes = 1;
        }
        for (ri = 0; ri < n_routes; ri++) {
            IndexedPart *indexed = &indexed_list[ri];
            size_t count = 0;
            for (ei = 0; ei < guide->n_events; ei++) {
                const SgEvent *ev = &guide->events[ei];
                if (ev->n_unit_ids
                    && strcmp(ev->device_id, routes[ri].device) == 0
                    && ev->channel == routes[ri].channel)
                    count++;
            }
            if (count) {
                size_t w = 0;
                long long last = 0;
                indexed->items = (const SgEvent **)xmalloc(
                    count * sizeof *indexed->items);
                for (ei = 0; ei < guide->n_events; ei++) {
                    const SgEvent *ev = &guide->events[ei];
                    if (ev->n_unit_ids
                        && strcmp(ev->device_id, routes[ri].device)
                               == 0
                        && ev->channel == routes[ri].channel)
                        indexed->items[w++] = ev;
                }
                indexed->n = count;
                /* Python sorts by (start, end) with a stable sort
                 * over guide order; an insertion sort keeps that
                 * exact order for these small lists. */
                {
                    size_t a;
                    for (a = 1; a < count; a++) {
                        const SgEvent *item = indexed->items[a];
                        size_t b = a;
                        while (b > 0
                               && ev_stable_cmp(indexed->items[b - 1],
                                                item,
                                                guide->events) > 0) {
                            indexed->items[b] = indexed->items[b - 1];
                            b--;
                        }
                        indexed->items[b] = item;
                    }
                }
                indexed->starts = (long long *)xmalloc(
                    count * sizeof(long long));
                indexed->ends = (long long *)xmalloc(
                    count * sizeof(long long));
                for (ei = 0; ei < count; ei++) {
                    indexed->starts[ei] = indexed->items[ei]->start;
                    if (indexed->items[ei]->end > last)
                        last = indexed->items[ei]->end;
                    indexed->ends[ei] = last;
                }
            }
        }
        {
            size_t ni;
            const ChipSegVec *vec = NULL;
            int s;
            for (s = 0; s < segs->nch; s++)
                if (segs->chs[s] == channel->ch) {
                    vec = &segs->per[s];
                    break;
                }
            for (ni = 0; ni < channel->nnotes; ni++) {
                const PerfNote *note = &channel->notes[ni];
                JVal *row = jv_object();
                int known = note->nindices > 0;
                long long start = 0, stop = 0;
                const SgEvent **matches = NULL;
                size_t nmatches = 0, mi;
                if (known && vec) {
                    size_t k;
                    int first = 1;
                    for (k = 0; k < note->nindices; k++) {
                        const ChipSeg *seg = &vec->v[note->indices[k]];
                        if (!seg->has_vgmticks || !seg->has_vgmticks_end) {
                            known = 0;
                            break;
                        }
                        if (first || seg->vgmticks < start)
                            start = seg->vgmticks;
                        if (first || seg->vgmticks_end > stop)
                            stop = seg->vgmticks_end;
                        first = 0;
                    }
                } else {
                    known = 0;
                }
                if (known) {
                    /* For each route in order: the window
                     * items[bisect_right(ends, start) :
                     *        bisect_left(starts, stop)]
                     * filtered to start < event.end and the
                     * route's section filter; matches are then
                     * sorted by (start, end, event_id). */
                    size_t cap_matches = 0;
                    for (ri = 0; ri < n_routes; ri++) {
                        const IndexedPart *indexed = &indexed_list[ri];
                        size_t lo = 0, hi = indexed->n, mid;
                        size_t lo2 = 0, hi2 = indexed->n;
                        if (!indexed->n)
                            continue;
                        while (lo < hi) {
                            mid = (lo + hi) / 2;
                            if (indexed->ends[mid] <= start)
                                lo = mid + 1;
                            else
                                hi = mid;
                        }
                        while (lo2 < hi2) {
                            mid = (lo2 + hi2) / 2;
                            if (indexed->starts[mid] < stop)
                                lo2 = mid + 1;
                            else
                                hi2 = mid;
                        }
                        if (lo2 > lo) {
                            size_t k;
                            if (nmatches + (lo2 - lo) > cap_matches) {
                                cap_matches = nmatches + (lo2 - lo);
                                matches = (const SgEvent **)xrealloc(
                                    matches,
                                    cap_matches * sizeof *matches);
                            }
                            for (k = lo; k < lo2; k++) {
                                const SgEvent *ev = indexed->items[k];
                                if (start < ev->end
                                    && (!routes[ri].has_mode
                                        || strcmp(ev->section,
                                                  routes[ri].mode)
                                               == 0))
                                    matches[nmatches++] = ev;
                            }
                        }
                    }
                    if (nmatches)
                        qsort(matches, nmatches, sizeof *matches,
                              ev_ptr_cmp);
                }
                jv_set(row, "channel", jv_int(channel->ch));
                jv_set(row, "note_index", jv_int((long long)ni));
                {
                    JVal *idx = jv_array();
                    size_t k;
                    for (k = 0; k < note->nindices; k++)
                        jv_push(idx, jv_int(note->indices[k]));
                    jv_set(row, "source_segment_indices", idx);
                }
                if (known) {
                    jv_set(row, "source_start", jv_int(start));
                    jv_set(row, "source_end", jv_int(stop));
                } else {
                    jv_set(row, "source_start", jv_null());
                    jv_set(row, "source_end", jv_null());
                }
                {
                    JVal *ids = jv_array();
                    JVal *uids = jv_array();
                    JVal *cuts = jv_array();
                    char **seen = NULL;
                    size_t nseen = 0, k;
                    long long *cutv = NULL;
                    size_t ncut = 0;
                    for (mi = 0; mi < nmatches; mi++)
                        jv_push(ids, jv_string(matches[mi]->event_id));
                    jv_set(row, "score_event_ids", ids);
                    for (mi = 0; mi < nmatches; mi++) {
                        size_t u2;
                        for (u2 = 0; u2 < matches[mi]->n_unit_ids; u2++) {
                            const char *uid = matches[mi]->unit_ids[u2];
                            int dup = 0;
                            for (k = 0; k < nseen; k++)
                                if (strcmp(seen[k], uid) == 0)
                                    dup = 1;
                            if (!dup) {
                                seen = (char **)xrealloc(
                                    seen, (nseen + 1) * sizeof *seen);
                                seen[nseen++] = (char *)uid;
                            }
                        }
                    }
                    /* sorted({u for e in matches for u in e.unit_ids}) */
                    {
                        size_t a, b2;
                        for (a = 0; a < nseen; a++)
                            for (b2 = a + 1; b2 < nseen; b2++)
                                if (strcmp(seen[b2], seen[a]) < 0) {
                                    char *t = seen[a];
                                    seen[a] = seen[b2];
                                    seen[b2] = t;
                                }
                    }
                    for (k = 0; k < nseen; k++)
                        jv_push(uids, jv_string(seen[k]));
                    free(seen);
                    jv_set(row, "source_unit_ids", uids);
                    for (mi = 0; mi < nmatches; mi++)
                        if (matches[mi]->start > start &&
                            matches[mi]->start < stop) {
                            int dup = 0;
                            size_t k;
                            for (k = 0; k < ncut; k++)
                                if (cutv[k] == matches[mi]->start)
                                    dup = 1;
                            if (!dup) {
                                cutv = (long long *)xrealloc(
                                    cutv, (ncut + 1) * sizeof *cutv);
                                cutv[ncut++] = matches[mi]->start;
                            }
                        }
                    {
                        size_t a, b2;
                        for (a = 0; a < ncut; a++)
                            for (b2 = a + 1; b2 < ncut; b2++)
                                if (cutv[b2] < cutv[a]) {
                                    long long t = cutv[a];
                                    cutv[a] = cutv[b2];
                                    cutv[b2] = t;
                                }
                    }
                    for (k = 0; k < ncut; k++)
                        jv_push(cuts, jv_int(cutv[k]));
                    free(cutv);
                    jv_set(row, "internal_guide_cuts", cuts);
                }
                jv_set(row, "executable_cuts_applied", jv_bool(0));
                jv_set(row, "status",
                       jv_string(note->rest ? "rest"
                                   : !known ? "unknown_source_time"
                                   : !nmatches ? "unmapped"
                                   : nmatches > 1 ? "many_to_many"
                                                  : "mapped"));
                jv_push(rows, row);
                free(matches);
            }
        }
        for (ri = 0; ri < n_routes; ri++) {
            free(indexed_list[ri].items);
            free(indexed_list[ri].starts);
            free(indexed_list[ri].ends);
        }
    }
    return rows;
}

JVal *scoreguide_map_partitions(const ScoreGuide *guide,
                                const Perf *perf,
                                const ChipSegSet *segs)
{
    return map_partitions_impl(guide, perf, segs, NULL);
}

JVal *scoreguide_map_partitions_ex(const ScoreGuide *guide,
                                   const Perf *perf,
                                   const ChipSegSet *segs,
                                   const JVal *bindings)
{
    return map_partitions_impl(guide, perf, segs, bindings);
}

int scoreguide_write_mapping(const ScoreGuide *guide, const Perf *perf,
                             const ChipSegSet *segs, const char *outdir,
                             const char *stem, const char *chip)
{
    return scoreguide_write_mapping_ex(guide, perf, segs, outdir, stem,
                                       chip, NULL);
}

int scoreguide_write_mapping_ex(const ScoreGuide *guide,
                                const Perf *perf, const ChipSegSet *segs,
                                const char *outdir, const char *stem,
                                const char *chip, const JVal *bindings)
{
    char name[1024], path[1200];
    JVal *root = jv_object();
    char guide_name[1024];
    int rc;
    snprintf(guide_name, sizeof guide_name, "%s.score_guide.json", stem);
    jv_set(root, "source_guide", jv_string(guide_name));
    jv_set(root, "executable_cuts_applied", jv_bool(0));
    jv_set(root, "mappings",
           scoreguide_map_partitions_ex(guide, perf, segs, bindings));
    snprintf(name, sizeof name, "%s.%s.score_guide.mapping.json", stem,
             chip);
    csvw_join(path, sizeof path, outdir, name);
    rc = jv_write_file(path, root);
    jv_free(root);
    return rc;
}
