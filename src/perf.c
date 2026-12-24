#include "perf.h"

#include <stdlib.h>
#include <string.h>

int perf_audible(const ChipSeg *seg, int is_scc)
{
    if (is_scc)
        return strcmp(seg->scale, "r") != 0 && seg->enabled && seg->volume;
    if (!(seg->mode && (seg->volume || seg->envelope_enabled)))
        return 0;
    return (seg->mode & 2) || strcmp(seg->scale, "r") != 0;
}

Key *perf_settings(const ChipSeg *seg, int is_scc)
{
    Key **items;
    if (is_scc) {
        items = (Key **)xmalloc(5 * sizeof *items);
        items[0] = key_int(seg->tone_period);
        items[1] = key_int(seg->octave);
        items[2] = key_str(seg->scale);
        items[3] = key_int(seg->waveform_id);
        items[4] = key_int(seg->enabled);
        return key_tup(items, 5);
    }
    items = (Key **)xmalloc(8 * sizeof *items);
    items[0] = key_int(seg->tone_period);
    items[1] = key_int(seg->octave);
    items[2] = key_str(seg->scale);
    items[3] = key_int(seg->mode);
    items[4] = key_int((seg->mode & 2) ? seg->noise_period : 0);
    items[5] = key_int(seg->envelope_enabled);
    items[6] = key_int(seg->envelope_enabled ? seg->envelope_period : 0);
    items[7] = key_int(seg->envelope_enabled ? seg->envelope_shape : 0);
    return key_tup(items, 8);
}

Key *perf_note_key(const Perf *perf, const PerfNote *note,
                   const ChipSeg *seg)
{
    Key **items = (Key **)xmalloc(4 * sizeof *items);
    Key **runs;
    size_t i;
    items[0] = key_int(note->length);
    items[1] = key_bool(note->rest);
    items[2] = note->rest ? key_tup(NULL, 0)
                          : perf_settings(seg, perf->is_scc);
    runs = (Key **)xmalloc((note->nruns ? note->nruns : 1) * sizeof *runs);
    for (i = 0; i < note->nruns; i++) {
        Key **pair = (Key **)xmalloc(2 * sizeof *pair);
        pair[0] = key_int(note->runs[i].volume);
        pair[1] = key_int(note->runs[i].length);
        runs[i] = key_tup(pair, 2);
    }
    items[3] = key_tup(runs, note->nruns);
    return key_tup(items, 4);
}

/* ---- note helpers ---- */

static void note_add_run(PerfNote *note, long volume, long length)
{
    if (note->nruns && note->runs[note->nruns - 1].volume == volume) {
        note->runs[note->nruns - 1].length += length;
        return;
    }
    if (note->nruns == note->capruns) {
        note->capruns = note->capruns ? note->capruns * 2 : 4;
        note->runs = (PerfRun *)xrealloc(note->runs,
                                         note->capruns * sizeof *note->runs);
    }
    note->runs[note->nruns].volume = volume;
    note->runs[note->nruns].length = length;
    note->nruns++;
}

static void note_add_index(PerfNote *note, long index)
{
    if (note->nindices == note->capindices) {
        note->capindices = note->capindices ? note->capindices * 2 : 4;
        note->indices = (long *)xrealloc(note->indices,
                                         note->capindices * sizeof *note->indices);
    }
    note->indices[note->nindices++] = index;
}

static void note_add_gate(PerfNote *note, long gate)
{
    size_t i;
    for (i = 0; i < note->ngates; i++)
        if (note->gate_ids[i] == gate)
            return;
    if (note->ngates == note->capgates) {
        note->capgates = note->capgates ? note->capgates * 2 : 4;
        note->gate_ids = (long *)xrealloc(note->gate_ids,
                                          note->capgates * sizeof *note->gate_ids);
    }
    note->gate_ids[note->ngates++] = gate;
}

static void note_free(PerfNote *note)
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

static void note_clone_into(PerfNote *dst, const PerfNote *src)
{
    size_t i;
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
    for (i = 0; i < src->nreasons; i++) {
        if (dst->nreasons == dst->capreasons) {
            dst->capreasons = dst->capreasons ? dst->capreasons * 2 : 4;
            dst->reasons = (char **)xrealloc(dst->reasons,
                                             dst->capreasons * sizeof *dst->reasons);
        }
        dst->reasons[dst->nreasons++] = xstrdup(src->reasons[i]);
    }
}

/* replace(previous, length=..., runs=_runs(...), segment_indices=...)
 * of the curve projection: everything else stays from previous. */
static void join_note_into(PerfNote *previous, const PerfNote *note)
{
    PerfRun *runs = NULL;
    size_t nruns = 0, cap = 0, i;
    long *indices;
    for (i = 0; i < previous->nruns; i++) {
        if (nruns && runs[nruns - 1].volume == previous->runs[i].volume)
            runs[nruns - 1].length += previous->runs[i].length;
        else {
            if (nruns == cap) {
                cap = cap ? cap * 2 : 4;
                runs = (PerfRun *)xrealloc(runs, cap * sizeof *runs);
            }
            runs[nruns++] = previous->runs[i];
        }
    }
    for (i = 0; i < note->nruns; i++) {
        if (nruns && runs[nruns - 1].volume == note->runs[i].volume)
            runs[nruns - 1].length += note->runs[i].length;
        else {
            if (nruns == cap) {
                cap = cap ? cap * 2 : 4;
                runs = (PerfRun *)xrealloc(runs, cap * sizeof *runs);
            }
            runs[nruns++] = note->runs[i];
        }
    }
    indices = (long *)xmalloc(
        (previous->nindices + note->nindices) * sizeof *indices);
    memcpy(indices, previous->indices, previous->nindices * sizeof *indices);
    memcpy(indices + previous->nindices, note->indices,
           note->nindices * sizeof *indices);
    free(previous->runs);
    free(previous->indices);
    previous->runs = runs;
    previous->nruns = previous->capruns = nruns;
    previous->nindices += note->nindices;
    previous->capindices = previous->nindices;
    previous->indices = indices;
    previous->length += note->length;
}

/* ---- notes (_notes) ---- */

static void reasons_push_unique(StrVec *vec, const char *reason)
{
    size_t i;
    for (i = 0; i < vec->n; i++)
        if (strcmp(vec->v[i], reason) == 0)
            return;
    sv_push_copy(vec, reason);
}

static void boundary_append(Perf *perf, long channel, long seg_index,
                            const ChipSeg *seg, char **reasons,
                            size_t nreasons)
{
    PerfBoundary *b;
    size_t k;
    if (perf->nbounds == perf->capbounds) {
        perf->capbounds = perf->capbounds ? perf->capbounds * 2 : 16;
        perf->bounds = (PerfBoundary *)xrealloc(
            perf->bounds, perf->capbounds * sizeof *perf->bounds);
    }
    b = &perf->bounds[perf->nbounds++];
    memset(b, 0, sizeof *b);
    b->channel = channel;
    b->segment_index = seg_index;
    b->has_source = seg->has_vgmticks;
    b->source_sample = seg->vgmticks;
    b->tick = seg->ticks;
    b->nreasons = nreasons;
    if (nreasons) {
        b->reasons = (char **)xmalloc(nreasons * sizeof *b->reasons);
        for (k = 0; k < nreasons; k++)
            b->reasons[k] = xstrdup(reasons[k]);
    }
}

void perf_bounds_copy(Perf *dst, const Perf *src)
{
    size_t i, k;
    for (i = 0; i < src->nbounds; i++) {
        const PerfBoundary *sb = &src->bounds[i];
        PerfBoundary *b;
        if (dst->nbounds == dst->capbounds) {
            dst->capbounds = dst->capbounds ? dst->capbounds * 2 : 16;
            dst->bounds = (PerfBoundary *)xrealloc(
                dst->bounds, dst->capbounds * sizeof *dst->bounds);
        }
        b = &dst->bounds[dst->nbounds++];
        memset(b, 0, sizeof *b);
        b->channel = sb->channel;
        b->segment_index = sb->segment_index;
        b->has_source = sb->has_source;
        b->source_sample = sb->source_sample;
        b->tick = sb->tick;
        b->nreasons = sb->nreasons;
        if (sb->nreasons) {
            b->reasons = (char **)xmalloc(sb->nreasons *
                                          sizeof *b->reasons);
            for (k = 0; k < sb->nreasons; k++)
                b->reasons[k] = xstrdup(sb->reasons[k]);
        }
    }
}

static void build_notes(const ChipSegVec *rows, int is_scc,
                        const GateVec *gates, PerfNote **out,
                        size_t *out_n, Perf *perf, long channel_no)
{
    PerfNote *notes = NULL;
    size_t nnotes = 0, cap = 0;
    StrVec pending = { NULL, 0, 0 };
    size_t i;
    int has_melodic = 0;
    long *gate_by_index = (long *)xmalloc(
        (rows->n ? rows->n : 1) * sizeof *gate_by_index);
    size_t g, j;
    for (i = 0; i < rows->n; i++)
        gate_by_index[i] = -1;
    for (g = 0; g < gates->n; g++)
        for (j = 0; j < gates->v[g].n; j++)
            gate_by_index[gates->v[g].idx[j]] = (long)g;
    for (i = 0; i < rows->n; i++) {
        const ChipSeg *seg = &rows->v[i];
        int rest, contiguous, same;
        StrVec reasons = { NULL, 0, 0 };
        PerfNote *previous = nnotes ? &notes[nnotes - 1] : NULL;
        if ((!is_scc && (strcmp(seg->ev_type, "fCA") == 0 ||
                         strcmp(seg->ev_type, "fCB") == 0)) ||
            (is_scc && (strcmp(seg->ev_type, "f1Ctrl") == 0 ||
                        strcmp(seg->ev_type, "f2Ctrl") == 0)))
            sv_push_copy(&pending, "pitch_write");
        if (!is_scc && strcmp(seg->ev_type, "evS") == 0)
            sv_push_copy(&pending, "hardware_envelope_reset");
        if (seg->l <= 0)
            continue;
        rest = !perf_audible(seg, is_scc);
        contiguous = previous &&
                     previous->start + previous->length == seg->ticks;
        same = contiguous && previous->rest == rest;
        if (!previous)
            sv_push_copy(&reasons, "initial_partition");
        else if (!contiguous)
            sv_push_copy(&reasons, "tick_discontinuity");
        else if (previous->rest != rest)
            sv_push_copy(&reasons, "audibility_transition");
        if (same && !rest) {
            size_t k;
            Key *prev_settings, *cur_settings;
            for (k = 0; k < pending.n; k++)
                sv_push_copy(&reasons, pending.v[k]);
            prev_settings = perf_settings(&rows->v[previous->seg_index],
                                          is_scc);
            cur_settings = perf_settings(seg, is_scc);
            if (!key_eq(prev_settings, cur_settings))
                sv_push_copy(&reasons, "settings_change");
            key_free(prev_settings);
            key_free(cur_settings);
            if (seg->volume > previous->runs[previous->nruns - 1].volume)
                sv_push_copy(&reasons, "volume_rise");
            same = reasons.n == 0;
        }
        if (!same) {
            PerfNote note;
            size_t k;
            StrVec merged = { NULL, 0, 0 };
            for (k = 0; k < reasons.n; k++)
                reasons_push_unique(&merged, reasons.v[k]);
            for (k = 0; k < pending.n; k++)
                reasons_push_unique(&merged, pending.v[k]);
            memset(&note, 0, sizeof note);
            note.seg_index = (int)i;
            note.start = seg->ticks;
            note.rest = rest;
            note.reasons = merged.v;
            note.nreasons = note.capreasons = merged.n;
            if (nnotes == cap) {
                cap = cap ? cap * 2 : 8;
                notes = (PerfNote *)xrealloc(notes, cap * sizeof *notes);
            }
            notes[nnotes++] = note;
            boundary_append(perf, channel_no, (long)i, seg,
                            note.reasons, note.nreasons);
        }
        {
            PerfNote *note = &notes[nnotes - 1];
            note_add_index(note, (long)i);
            note->length += seg->l;
            if (!rest)
                note_add_run(note, seg->volume, seg->l);
            if (!note->rest)
                has_melodic = 1;
        }
        sv_free(&reasons);
        sv_free(&pending);
        memset(&pending, 0, sizeof pending);
    }
    sv_free(&pending);
    for (i = 0; i < nnotes; i++) {
        PerfNote *note = &notes[i];
        for (j = 0; j < note->nindices; j++) {
            long gid = gate_by_index[note->indices[j]];
            if (gid >= 0)
                note_add_gate(note, gid);
        }
    }
    free(gate_by_index);
    if (!has_melodic) {
        for (i = 0; i < nnotes; i++)
            note_free(&notes[i]);
        free(notes);
        *out = NULL;
        *out_n = 0;
        return;
    }
    *out = notes;
    *out_n = nnotes;
}

int perf_analyze(const ChipSegSet *segs, const GateSet *gates,
                 int is_scc, Perf *out)
{
    int ci;
    memset(out, 0, sizeof *out);
    out->is_scc = is_scc;
    out->segs = segs;
    for (ci = 0; ci < segs->nch; ci++) {
        PerfNote *notes = NULL;
        size_t nnotes = 0;
        build_notes(&segs->per[ci], is_scc, &gates->per[ci],
                    &notes, &nnotes, out, segs->chs[ci]);
        if (notes) {
            PerfChannel *pc;
            if (out->nchs == out->capchs) {
                out->capchs = out->capchs ? out->capchs * 2 : 4;
                out->chs = (PerfChannel *)xrealloc(
                    out->chs, out->capchs * sizeof *out->chs);
            }
            pc = &out->chs[out->nchs++];
            pc->ch = segs->chs[ci];
            pc->notes = notes;
            pc->nnotes = pc->capnotes = nnotes;
        }
    }
    return 0;
}

/* ---- volume curves (psg_scc_volume_curves) ---- */

static const ChipSegVec *perf_source_rows(const Perf *perf, int ch)
{
    int ci;
    for (ci = 0; ci < perf->segs->nch; ci++)
        if (perf->segs->chs[ci] == ch)
            return &perf->segs->per[ci];
    return NULL;
}

static int has_reason(const PerfNote *note, const char *reason)
{
    size_t i;
    for (i = 0; i < note->nreasons; i++)
        if (strcmp(note->reasons[i], reason) == 0)
            return 1;
    return 0;
}

/* _barrier: returns "" (NULL here) when the boundary may join. */
const char *perf_barrier(const Perf *perf, const PerfChannel *channel,
                           const PerfNote *left, const PerfNote *right,
                           int inactive_reset, int unchanged_period)
{
    const ChipSegVec *source = perf_source_rows(perf, channel->ch);
    const ChipSeg *lseg = &source->v[left->seg_index];
    const ChipSeg *rseg = &source->v[right->seg_index];
    Key *reference, *rs;
    int differ;
    if (left->rest || right->rest)
        return "rest_boundary";
    if (left->start + left->length != right->start)
        return "renderer_gap";
    if (left->ngates != 1 || right->ngates != 1 ||
        left->gate_ids[0] != right->gate_ids[0])
        return "source_audibility_boundary";
    if (has_reason(right, "pitch_write") && !unchanged_period)
        return "pitch_write";
    if (has_reason(right, "hardware_envelope_reset") && !inactive_reset)
        return "hardware_envelope_reset";
    if (!perf->is_scc &&
        (lseg->envelope_enabled || rseg->envelope_enabled ||
         lseg->mode != 1 || rseg->mode != 1))
        return "hardware_or_noise_path";
    reference = perf_settings(lseg, perf->is_scc);
    rs = perf_settings(rseg, perf->is_scc);
    differ = !key_eq(reference, rs);
    key_free(rs);
    if (differ) {
        key_free(reference);
        return "pitch_or_settings_change";
    }
    {
        static const char *const psg_allowed[] = {
            "v", "aVC", "evS", "fCA", "fCB", "wNC", "ePL", "evM"
        };
        static const char *const scc_allowed[] = { "v", "vCtrl" };
        long first = left->indices[0];
        long last = right->indices[right->nindices - 1];
        const ChipSeg *previous = NULL;
        long idx;
        for (idx = first; idx <= last; idx++) {
            const ChipSeg *segment = &source->v[idx];
            Key *ss;
            int sdiffer, allowed = 0;
            size_t a, na = perf->is_scc ? 2 : 8;
            const char *const *set = perf->is_scc ? scc_allowed : psg_allowed;
            if (!segment->has_vgmticks || !segment->has_vgmticks_end) {
                key_free(reference);
                return "unknown_source_time";
            }
            if (segment->vgmticks_end < segment->vgmticks) {
                key_free(reference);
                return "invalid_source_time";
            }
            if (previous && segment->vgmticks != previous->vgmticks_end) {
                key_free(reference);
                return "source_time_discontinuity";
            }
            if (unchanged_period && previous &&
                segment->volume > previous->volume) {
                key_free(reference);
                return "ordered_volume_rise";
            }
            if (!perf_audible(segment, perf->is_scc)) {
                key_free(reference);
                return "source_silence_or_disable";
            }
            ss = perf_settings(segment, perf->is_scc);
            sdiffer = !key_eq(ss, reference);
            key_free(ss);
            if (sdiffer) {
                key_free(reference);
                return "ordered_settings_change";
            }
            if (perf->is_scc &&
                strcmp(segment->waveform_hex, lseg->waveform_hex) != 0) {
                key_free(reference);
                return "ordered_waveform_change";
            }
            for (a = 0; a < na; a++)
                if (strcmp(segment->ev_type, set[a]) == 0)
                    allowed = 1;
            if (idx != first && !allowed) {
                key_free(reference);
                return "ordered_operation_barrier";
            }
            previous = segment;
        }
    }
    key_free(reference);
    return NULL;
}

static int reasons_equal(const PerfNote *note, const char *only)
{
    return note->nreasons == 1 && strcmp(note->reasons[0], only) == 0;
}

/* _single_attack over merged runs of a block: a rise and a fall
 * must both occur, and no rise may follow a fall. */
static int block_single_attack(const PerfNote *block, size_t nb)
{
    int falling = 0, rise = 0, fall = 0, have = 0;
    long prev = 0;
    size_t j, r;
    for (j = 0; j < nb; j++) {
        for (r = 0; r < block[j].nruns; r++) {
            long v = block[j].runs[r].volume;
            if (have) {
                if (v > prev) {
                    if (falling)
                        return 0;
                    rise = 1;
                } else if (v < prev) {
                    falling = 1;
                    fall = 1;
                }
            }
            prev = v;
            have = 1;
        }
    }
    return rise && fall;
}

void perf_project_curves(Perf *perf)
{
    size_t c;
    for (c = 0; c < perf->nchs; c++) {
        PerfChannel *channel = &perf->chs[c];
        /* Phase 1 (project): PSG-only fixed-tone coalescing. */
        if (!perf->is_scc) {
            PerfNote *projected = NULL;
            size_t np = 0, capp = 0, i;
            for (i = 0; i < channel->nnotes; i++) {
                PerfNote *note = &channel->notes[i];
                int pure_reset = reasons_equal(note, "hardware_envelope_reset");
                int pure_period = reasons_equal(note, "pitch_write");
                int joined = 0;
                if (np && (pure_reset || pure_period)) {
                    PerfNote *previous = &projected[np - 1];
                    const char *reason = perf_barrier(perf, channel, previous,
                                                 note, pure_reset,
                                                 pure_period);
                    if (!reason && pure_period) {
                        /* any volume rise across the merged runs */
                        PerfRun merged[2];
                        (void)merged;
                        {
                            long pv = -1;
                            int have = 0, rises = 0;
                            size_t r;
                            for (r = 0; r < previous->nruns && !rises; r++) {
                                if (have && previous->runs[r].volume > pv)
                                    rises = 1;
                                pv = previous->runs[r].volume;
                                have = 1;
                            }
                            for (r = 0; r < note->nruns && !rises; r++) {
                                if (have && note->runs[r].volume > pv)
                                    rises = 1;
                                pv = note->runs[r].volume;
                                have = 1;
                            }
                            if (rises)
                                reason = "volume_rise";
                        }
                    }
                    if (!reason) {
                        join_note_into(previous, note);
                        joined = 1;
                    }
                }
                if (!joined) {
                    if (np == capp) {
                        capp = capp ? capp * 2 : 8;
                        projected = (PerfNote *)xrealloc(
                            projected, capp * sizeof *projected);
                    }
                    note_clone_into(&projected[np++], note);
                }
            }
            for (i = 0; i < channel->nnotes; i++)
                note_free(&channel->notes[i]);
            free(channel->notes);
            channel->notes = projected;
            channel->nnotes = channel->capnotes = np;
        }
        /* Phase 2 (_project_volume_curves). */
        {
            PerfNote *result = NULL;
            size_t nr = 0, capr = 0, i;
            PerfNote *block = NULL;
            size_t nb = 0, capb = 0;
            for (i = 0; i <= channel->nnotes; i++) {
                int finish_block = (i == channel->nnotes);
                if (i < channel->nnotes && nb) {
                    const char *reason = perf_barrier(perf, channel,
                                                 &block[nb - 1],
                                                 &channel->notes[i], 0, 0);
                    if (reason)
                        finish_block = 1;
                }
                if (finish_block && nb) {
                    int accepted = nb > 1 && block_single_attack(block, nb);
                    if (accepted) {
                        PerfNote joined;
                        size_t j;
                        note_clone_into(&joined, &block[0]);
                        for (j = 1; j < nb; j++)
                            join_note_into(&joined, &block[j]);
                        if (nr == capr) {
                            capr = capr ? capr * 2 : 8;
                            result = (PerfNote *)xrealloc(
                                result, capr * sizeof *result);
                        }
                        result[nr++] = joined;
                    } else {
                        size_t j;
                        for (j = 0; j < nb; j++) {
                            if (nr == capr) {
                                capr = capr ? capr * 2 : 8;
                                result = (PerfNote *)xrealloc(
                                    result, capr * sizeof *result);
                            }
                            result[nr++] = block[j];
                            memset(&block[j], 0, sizeof block[j]);
                        }
                    }
                    {
                        size_t j;
                        for (j = 0; j < nb; j++)
                            note_free(&block[j]);
                        nb = 0;
                    }
                }
                if (i < channel->nnotes) {
                    if (nb == capb) {
                        capb = capb ? capb * 2 : 8;
                        block = (PerfNote *)xrealloc(
                            block, capb * sizeof *block);
                    }
                    note_clone_into(&block[nb++], &channel->notes[i]);
                }
            }
            free(block);
            for (i = 0; i < channel->nnotes; i++)
                note_free(&channel->notes[i]);
            free(channel->notes);
            channel->notes = result;
            channel->nnotes = channel->capnotes = nr;
        }
    }
}

Perf *perf_clone(const Perf *src)
{
    Perf *out = (Perf *)xmalloc(sizeof *out);
    size_t c, i;
    memset(out, 0, sizeof *out);
    out->is_scc = src->is_scc;
    out->segs = src->segs;
    if (src->nchs) {
        out->chs = (PerfChannel *)xmalloc(src->nchs * sizeof *out->chs);
        out->capchs = out->nchs = src->nchs;
    }
    for (c = 0; c < src->nchs; c++) {
        PerfChannel *dst = &out->chs[c];
        const PerfChannel *sch = &src->chs[c];
        memset(dst, 0, sizeof *dst);
        dst->ch = sch->ch;
        if (sch->nnotes) {
            dst->notes = (PerfNote *)xmalloc(sch->nnotes *
                                             sizeof *dst->notes);
            dst->capnotes = dst->nnotes = sch->nnotes;
            for (i = 0; i < sch->nnotes; i++)
                note_clone_into(&dst->notes[i], &sch->notes[i]);
        }
    }
    perf_bounds_copy(out, src);
    return out;
}

void perf_free(Perf *perf)
{
    size_t c, i, k;
    for (c = 0; c < perf->nchs; c++) {
        for (i = 0; i < perf->chs[c].nnotes; i++)
            note_free(&perf->chs[c].notes[i]);
        free(perf->chs[c].notes);
    }
    free(perf->chs);
    for (i = 0; i < perf->nbounds; i++) {
        for (k = 0; k < perf->bounds[i].nreasons; k++)
            free(perf->bounds[i].reasons[k]);
        free(perf->bounds[i].reasons);
    }
    free(perf->bounds);
    memset(perf, 0, sizeof *perf);
}
