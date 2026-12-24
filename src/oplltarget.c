#include "oplltarget.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "loopplan.h"
#include "mmltext.h"
#include "opll.h"
#include "pdump.h"
#include "pyfmt.h"

/* ---- shared token helpers (py/mml_utils.py, py/mml_envelopes.py) ---- */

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

/* length_tokens() of py/mml_envelopes.py. */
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

static void hex8(const uint8_t patch[8], char out[17])
{
    static const char digits[] = "0123456789abcdef";
    int i;
    for (i = 0; i < 8; i++) {
        out[2 * i] = digits[patch[i] >> 4];
        out[2 * i + 1] = digits[patch[i] & 15];
    }
    out[16] = '\0';
}

/* ---- decode_patch / target_note ---- */

void ot_decode_patch(const uint8_t patch[8], long values[24])
{
    int n = 0, carrier;
    values[n++] = patch[2] & 63;
    values[n++] = patch[3] & 7;
    for (carrier = 0; carrier < 2; carrier++) {
        int control = patch[carrier];
        int rate = patch[4 + carrier];
        int release = patch[6 + carrier];
        values[n++] = rate >> 4;
        values[n++] = rate & 15;
        values[n++] = release >> 4;
        values[n++] = release & 15;
        values[n++] = patch[2 + carrier] >> 6;
        values[n++] = control & 15;
        values[n++] = control >> 7;
        values[n++] = (control >> 6) & 1;
        values[n++] = (control >> 5) & 1;
        values[n++] = (control >> 4) & 1;
        values[n++] = (patch[3] >> (3 + carrier)) & 1;
    }
}

void ot_target_note(long fnum, long block, long *octave, const char **note)
{
    static const char *names[12] = {"c", "c+", "d", "d+", "e", "f",
                                    "f+", "g", "g+", "a", "a+", "b"};
    double freq, midi_d;
    long midi, oct;
    if (!fnum) {
        *octave = 1;
        *note = "r";
        return;
    }
    freq = 49716.0 * (double)fnum * (double)(1 << block) / (double)(1 << 19);
    midi_d = 69.0 + 12.0 * log2(freq / 440.0);
    midi = py_round(midi_d);
    oct = midi / 12;
    if (midi < 0 && midi % 12 != 0)
        oct -= 1;               /* Python floor division */
    if (oct < 1)
        oct = 1;
    if (oct > 8)
        oct = 8;
    *octave = oct;
    *note = names[((midi % 12) + 12) % 12];
}

void ot_patch_header(StrVec *header, const uint8_t patch[8], long voice)
{
    long values[24];
    StrBuf line;
    int i;
    ot_decode_patch(patch, values);
    sb_init(&line);
    sb_printf(&line, "@%ld = {", voice);
    sv_push(header, sb_steal(&line));
    sv_push_copy(header, "; TL FB");
    sb_init(&line);
    sb_printf(&line, "%ld, %ld,", values[0], values[1]);
    sv_push(header, sb_steal(&line));
    sv_push_copy(header, "; AR DR SL RR KL MT AM VB EG KR WF");
    sb_init(&line);
    for (i = 2; i < 13; i++)
        sb_printf(&line, "%s%ld", i > 2 ? ", " : "", values[i]);
    sb_putc(&line, ',');
    sv_push(header, sb_steal(&line));
    sb_init(&line);
    for (i = 13; i < 24; i++)
        sb_printf(&line, "%s%ld", i > 13 ? ", " : "", values[i]);
    sb_puts(&line, " }");
    sv_push(header, sb_steal(&line));
}

/* ---- melody_patterns.analyze (items only; patterns are dump-only) ---- */

static Key *item_state(const OSeg *seg)
{
    Key **items = (Key **)xmalloc(13 * sizeof *items);
    items[0] = key_str(seg->ev_type);
    items[1] = key_int(seg->keyon);
    items[2] = key_int(seg->key_on_edge);
    items[3] = key_int(seg->onset);
    items[4] = key_int(seg->is_legato);
    items[5] = key_int(seg->is_vibrato);
    items[6] = key_int(seg->is_portamento);
    items[7] = key_int(seg->is_envelope);
    items[8] = key_int(seg->fnum);
    items[9] = key_int(seg->block);
    items[10] = key_int(seg->inst);
    items[11] = key_int(seg->vol);
    items[12] = key_int(seg->sus);
    return key_tup(items, 13);
}

void ot_mel_analysis_free(MelAnalysis *an)
{
    int ch;
    size_t i;
    for (ch = 0; ch < 9; ch++) {
        for (i = 0; i < an->n[ch]; i++) {
            key_free(an->items[ch][i].state);
            free(an->items[ch][i].patch);
            key_free(an->items[ch][i].changes);
        }
        free(an->items[ch]);
    }
    memset(an, 0, sizeof *an);
}

/* Returns 0 on success, -1 on the invalid-timing ValueError. */
int ot_mel_analyze(const OSegSet *segs, const PatchUpdates *sorted,
                   MelAnalysis *an)
{
    int ch;
    memset(an, 0, sizeof *an);
    for (ch = 0; ch < 9; ch++) {
        size_t n = segs->n[ch], i;
        if (!n)
            continue;
        an->present[ch] = 1;
        an->items[ch] = (MelItem *)xmalloc(n * sizeof(MelItem));
        an->n[ch] = n;
        for (i = 0; i < n; i++) {
            const OSeg *seg = &segs->rows[ch][i];
            MelItem *item = &an->items[ch][i];
            long start = seg->tick_start, end = seg->tick_end;
            long following = (i + 1 < n) ? segs->rows[ch][i + 1].tick_start
                                         : end;
            if (end < start || following < start) {
                ot_mel_analysis_free(an);
                return -1;
            }
            item->duration = end - start;
            item->advance = following - start;
            item->state = item_state(seg);
            item->patch = NULL;
            item->changes = NULL;
            if (seg->inst == 0) {
                /* lo = bisect_right(times, start),
                 * hi = bisect_right(times, end - 1) */
                size_t lo = 0, hi = 0, k;
                uint8_t patch[8];
                Key **chg;
                size_t nchg = 0;
                while (lo < sorted->n && sorted->v[lo].key <= start)
                    lo++;
                hi = lo;
                while (hi < sorted->n && sorted->v[hi].key <= end - 1)
                    hi++;
                if (lo)
                    memcpy(patch, sorted->v[lo - 1].patch, 8);
                else
                    memset(patch, 0, 8);
                item->patch = (char *)xmalloc(17);
                hex8(patch, item->patch);
                chg = (Key **)xmalloc((hi - lo ? hi - lo : 1) * sizeof *chg);
                for (k = lo; k < hi; k++) {
                    Key **pair = (Key **)xmalloc(2 * sizeof *pair);
                    char hex[17];
                    hex8(sorted->v[k].patch, hex);
                    pair[0] = key_int(sorted->v[k].key - start);
                    pair[1] = key_str(hex);
                    chg[nchg++] = key_tup(pair, 2);
                }
                item->changes = key_tup(chg, nchg);
            } else {
                item->changes = key_tup(NULL, 0);
            }
        }
    }
    return 0;
}

Key *ot_item_signature(const MelItem *item)
{
    Key **items = (Key **)xmalloc(5 * sizeof *items);
    items[0] = key_int(item->duration);
    items[1] = key_int(item->advance);
    items[2] = key_clone(item->state);
    items[3] = item->patch ? key_str(item->patch) : key_none();
    items[4] = key_clone(item->changes);
    return key_tup(items, 5);
}

/* ---- opll_note_units.group_notes ---- */

void ot_members_free(MemberVec *mv)
{
    size_t i;
    for (i = 0; i < mv->n; i++)
        key_free(mv->v[i].trajectory);
    free(mv->v);
    memset(mv, 0, sizeof *mv);
}

void ot_group_notes(const OSegSet *segs, const MelAnalysis *an, int ch,
                    MemberVec *out)
{
    const OSeg *rows = segs->rows[ch];
    size_t n = segs->n[ch], i, ncuts = 0, ci;
    size_t *cuts;
    int previous_key = 0;
    memset(out, 0, sizeof *out);
    if (!n)
        return;
    cuts = (size_t *)xmalloc((n + 1) * sizeof *cuts);
    cuts[ncuts++] = 0;
    for (i = 0; i < n; i++) {
        const OSeg *seg = &rows[i];
        int edge = seg->key_on_edge;
        if (i && (edge || seg->keyon != previous_key ||
                  seg->tick_start != rows[i - 1].tick_end))
            cuts[ncuts++] = i;
        previous_key = seg->keyon;
    }
    cuts[ncuts++] = n;
    for (ci = 0; ci + 1 < ncuts; ci++) {
        size_t start = cuts[ci], stop = cuts[ci + 1], k, ntraj = 0, captraj = 0;
        Key **traj = NULL;
        NoteMember *member;
        for (k = start; k < stop; k++) {
            const OSeg *seg = &rows[k];
            const MelItem *item = &an->items[ch][k];
            long duration = seg->tick_end - seg->tick_start;
            long offset = seg->tick_start - rows[start].tick_start;
            Key **state_items, *state;
            if (duration <= 0)
                continue;
            state_items = (Key **)xmalloc(8 * sizeof *state_items);
            state_items[0] = key_int(seg->keyon);
            state_items[1] = key_int(seg->fnum);
            state_items[2] = key_int(seg->block);
            state_items[3] = key_int(seg->inst);
            state_items[4] = key_int(seg->vol);
            state_items[5] = key_int(seg->sus);
            state_items[6] = item->patch ? key_str(item->patch) : key_none();
            state_items[7] = key_clone(item->changes);
            state = key_tup(state_items, 8);
            if (ntraj) {
                Key *last = traj[ntraj - 1];
                long lo_off = last->items[0]->i;
                long lo_dur = last->items[1]->i;
                if (key_eq(last->items[2], state) &&
                    lo_off + lo_dur == offset) {
                    last->items[1]->i += duration;
                    key_free(state);
                    continue;
                }
            }
            {
                Key **entry = (Key **)xmalloc(3 * sizeof *entry);
                entry[0] = key_int(offset);
                entry[1] = key_int(duration);
                entry[2] = state;
                if (ntraj == captraj) {
                    captraj = captraj ? captraj * 2 : 8;
                    traj = (Key **)xrealloc(traj, captraj * sizeof *traj);
                }
                traj[ntraj++] = key_tup(entry, 3);
            }
        }
        if (out->n == out->cap) {
            out->cap = out->cap ? out->cap * 2 : 8;
            out->v = (NoteMember *)xrealloc(out->v,
                                            out->cap * sizeof *out->v);
        }
        member = &out->v[out->n++];
        member->start = rows[start].tick_start;
        member->length = rows[stop - 1].tick_end - rows[start].tick_start;
        member->seg_begin = start;
        member->seg_end = stop;
        member->kind = rows[start].keyon ? "note" : "rest";
        member->duration = member->length;
        member->trajectory = key_tup(traj, ntraj);
    }
    free(cuts);
}

/* ---- opll_inner_loops.OpllLoopPlan (structural strategy) ---- */

typedef struct {
    SourcePlan *outer;
    SourcePlan **inner;         /* per member */
    size_t nmembers;
    /* milestone 10: render reports for the debug dumps */
    PlanReport *inner_reports;  /* per member */
    PlanReport outer_report;
    int selection_inner;
} OpllPlan;

static void opll_plan_free(OpllPlan *plan)
{
    size_t i, j;
    if (!plan)
        return;
    if (plan->inner_reports) {
        for (i = 0; i < plan->nmembers; i++)
            plan_report_free(&plan->inner_reports[i]);
        free(plan->inner_reports);
    }
    plan_report_free(&plan->outer_report);
    source_plan_free(plan->outer);
    /* inner plans come from a cache: the same plan can serve
     * several members, so free each distinct pointer once. */
    for (i = 0; i < plan->nmembers; i++) {
        int seen = 0;
        for (j = 0; j < i; j++)
            if (plan->inner[j] == plan->inner[i])
                seen = 1;
        if (!seen)
            source_plan_free(plan->inner[i]);
    }
    free(plan->inner);
    free(plan);
}

static OpllPlan *opll_plan_build(const MemberVec *members,
                                 const MelAnalysis *an, int ch)
{
    OpllPlan *plan = (OpllPlan *)xmalloc(sizeof *plan);
    Key **outer_keys, **cache_keys = NULL;
    memset(plan, 0, sizeof *plan);
    SourcePlan **cache_plans = NULL;
    size_t ncache = 0, capcache = 0, i, k;
    plan->nmembers = members->n;
    plan->inner = (SourcePlan **)xmalloc(
        (members->n ? members->n : 1) * sizeof *plan->inner);
    outer_keys = (Key **)xmalloc(
        (members->n ? members->n : 1) * sizeof *outer_keys);
    for (i = 0; i < members->n; i++) {
        Key **items = (Key **)xmalloc(3 * sizeof *items);
        items[0] = key_str(members->v[i].kind);
        items[1] = key_int(members->v[i].duration);
        items[2] = key_clone(members->v[i].trajectory);
        outer_keys[i] = key_tup(items, 3);
    }
    plan->outer = source_plan_build(outer_keys, members->n);
    for (i = 0; i < members->n; i++)
        key_free(outer_keys[i]);
    free(outer_keys);
    for (i = 0; i < members->n; i++) {
        const NoteMember *member = &members->v[i];
        size_t count = member->seg_end - member->seg_begin, j;
        Key **keys = (Key **)xmalloc((count ? count : 1) * sizeof *keys);
        Key *cache_key;
        SourcePlan *child = NULL;
        for (j = 0; j < count; j++)
            keys[j] = ot_item_signature(&an->items[ch][member->seg_begin + j]);
        cache_key = key_tup(keys, count);   /* takes ownership of keys */
        for (k = 0; k < ncache; k++)
            if (key_eq(cache_keys[k], cache_key)) {
                child = cache_plans[k];
                break;
            }
        if (!child) {
            /* rebuild signature keys for the plan (cache_key owns its) */
            Key **pkeys = (Key **)xmalloc((count ? count : 1) * sizeof *pkeys);
            for (j = 0; j < count; j++)
                pkeys[j] = ot_item_signature(
                    &an->items[ch][member->seg_begin + j]);
            child = source_plan_build(pkeys, count);
            for (j = 0; j < count; j++)
                key_free(pkeys[j]);
            free(pkeys);
            if (ncache == capcache) {
                capcache = capcache ? capcache * 2 : 8;
                cache_keys = (Key **)xrealloc(cache_keys,
                                              capcache * sizeof *cache_keys);
                cache_plans = (SourcePlan **)xrealloc(
                    cache_plans, capcache * sizeof *cache_plans);
            }
            cache_keys[ncache] = cache_key;
            cache_plans[ncache] = child;
            ncache++;
        } else {
            key_free(cache_key);
        }
        plan->inner[i] = child;
    }
    for (k = 0; k < ncache; k++)
        key_free(cache_keys[k]);
    free(cache_keys);
    free(cache_plans);
    return plan;
}

/* Render one channel body through the plan; NULL on a failed
 * expansion check. Collects the render reports into the plan. */
static char *opll_plan_render(OpllPlan *plan, const MemberVec *members,
                              char **body, const size_t *boundaries)
{
    char **plain, **nested;
    char *baseline, *result;
    PlanReport rep_b, rep_r;
    size_t i, j;
    memset(&rep_b, 0, sizeof rep_b);
    memset(&rep_r, 0, sizeof rep_r);
    if (!plan->inner_reports) {
        plan->inner_reports = (PlanReport *)xmalloc(
            (plan->nmembers ? plan->nmembers : 1) *
            sizeof *plan->inner_reports);
        memset(plan->inner_reports, 0,
               plan->nmembers * sizeof *plan->inner_reports);
    }
    plain = (char **)xmalloc((plan->nmembers ? plan->nmembers : 1) *
                             sizeof *plain);
    nested = (char **)xmalloc((plan->nmembers ? plan->nmembers : 1) *
                              sizeof *nested);
    for (i = 0; i < plan->nmembers; i++) {
        const NoteMember *member = &members->v[i];
        size_t count = member->seg_end - member->seg_begin;
        char **commands = (char **)xmalloc((count ? count : 1) *
                                           sizeof *commands);
        StrBuf joined;
        sb_init(&joined);
        for (j = 0; j < count; j++) {
            size_t idx = member->seg_begin + j, b;
            StrBuf cmd;
            sb_init(&cmd);
            for (b = boundaries[idx]; b < boundaries[idx + 1]; b++) {
                if (b > boundaries[idx])
                    sb_putc(&cmd, ' ');
                sb_puts(&cmd, body[b]);
            }
            commands[j] = sb_steal(&cmd);
            if (j)
                sb_putc(&joined, ' ');
            sb_puts(&joined, commands[j]);
        }
        plain[i] = sb_steal(&joined);
        plan_report_free(&plan->inner_reports[i]);
        memset(&plan->inner_reports[i], 0,
               sizeof plan->inner_reports[i]);
        nested[i] = source_plan_render_r(plan->inner[i], commands, count,
                                         &plan->inner_reports[i]);
        for (j = 0; j < count; j++)
            free(commands[j]);
        free(commands);
        if (!nested[i]) {
            size_t k;
            for (k = 0; k <= i; k++) {
                free(plain[k]);
                free(nested[k]);
            }
            free(plain);
            free(nested);
            return NULL;
        }
    }
    baseline = source_plan_render_r(plan->outer, plain, plan->nmembers,
                                    &rep_b);
    result = source_plan_render_r(plan->outer, nested, plan->nmembers,
                                  &rep_r);
    for (i = 0; i < plan->nmembers; i++) {
        free(plain[i]);
        free(nested[i]);
    }
    free(plain);
    free(nested);
    if (!baseline || !result) {
        free(baseline);
        free(result);
        plan_report_free(&rep_b);
        plan_report_free(&rep_r);
        return NULL;
    }
    plan_report_free(&plan->outer_report);
    if (strlen(result) <= strlen(baseline)) {
        plan->outer_report = rep_r;
        plan->selection_inner = 1;
        free(baseline);
        return result;
    }
    plan->outer_report = rep_b;
    plan->selection_inner = 0;
    free(result);
    plan_report_free(&rep_r);
    return baseline;
}

/* ---- opll_target.segment_decisions + render ---- */

void ot_segment_decisions(const OSeg *rows, size_t n,
                          const PatchUpdates *updates,
                          OtDecision *out)
{
    size_t i, j;
    for (i = 0; i < n; i++) {
        const OSeg *seg = &rows[i];
        OtDecision *d = &out[i];
        d->edge = seg->key_on_edge;
        ot_target_note(seg->fnum, seg->block, &d->octave, &d->note);
        d->has_patch = 0;
        if (!seg->inst) {
            patch_at(updates, seg->tick_start, d->patch);
            d->has_patch = 1;
        }
        d->continuation = 0;
        {
            long end = seg->tick_end;
            for (j = i + 1; j < n; j++) {
                const OSeg *later = &rows[j];
                int later_edge = later->key_on_edge;
                if (!later->keyon || later_edge ||
                    later->tick_start != end)
                    break;
                if (later->tick_end > later->tick_start) {
                    d->continuation = later->fnum != 0;
                    break;
                }
            }
        }
    }
}

typedef struct {
    uint8_t patch[8];
    long voice;
} PatchVoice;

static char track_char(int ch_plus_9)
{
    if (ch_plus_9 >= 1 && ch_plus_9 <= 9)
        return (char)('0' + ch_plus_9);
    return (char)('a' + ch_plus_9 - 10);
}

char *opll_target_render(const OSegSet *segs, const PatchUpdates *updates,
                         int num_channels)
{
    PatchUpdates sorted;
    MelAnalysis an;
    MemberVec members[9];
    OpllPlan *plans[9];
    PatchVoice *patches = NULL;
    size_t npatches = 0, cappatches = 0;
    StrVec lines, header;
    StrBuf result;
    int ch;
    memset(members, 0, sizeof members);
    memset(plans, 0, sizeof plans);
    sorted = *updates;
    sorted.v = (PatchUpdate *)xmalloc(
        (updates->n ? updates->n : 1) * sizeof *sorted.v);
    memcpy(sorted.v, updates->v, updates->n * sizeof *sorted.v);
    sorted.n = sorted.cap = updates->n;
    patch_updates_sort(&sorted);
    if (ot_mel_analyze(segs, &sorted, &an) != 0) {
        free(sorted.v);
        return NULL;
    }
    for (ch = 0; ch < num_channels && ch < 9; ch++) {
        if (!an.present[ch])
            continue;
        ot_group_notes(segs, &an, ch, &members[ch]);
        plans[ch] = opll_plan_build(&members[ch], &an, ch);
    }
    memset(&lines, 0, sizeof lines);
    for (ch = 0; ch < num_channels; ch++) {
        const OSeg *rows = ch < OSEG_MAX_CH ? segs->rows[ch] : NULL;
        size_t n = ch < OSEG_MAX_CH ? segs->n[ch] : 0, i;
        OtDecision *decisions = (OtDecision *)xmalloc(
            (n ? n : 1) * sizeof *decisions);
        StrVec body;
        size_t *boundaries = (size_t *)xmalloc((n + 1) * sizeof *boundaries);
        long cursor = 0;
        int sounding = 0, active = 0, pending_edge = 0;
        /* current state: voice/volume/octave/gate with presence */
        long cur_voice = 0, cur_volume = 0, cur_octave = 0, cur_gate = 8;
        int has_voice = 0, has_volume = 0, has_octave = 0, has_gate = 0;
        memset(&body, 0, sizeof body);
        ot_segment_decisions(rows, n, updates, decisions);
        for (i = 0; i < n; i++) {
            const OSeg *seg = &rows[i];
            const OtDecision *d = &decisions[i];
            long length;
            boundaries[i] = body.n;
            if (d->edge)
                pending_edge = 1;
            if (!seg->keyon)
                active = 0;
            length = seg->tick_end - seg->tick_start;
            if (length <= 0)
                continue;
            if (seg->tick_start > cursor) {
                sv_push(&body, length_tokens("r", seg->tick_start - cursor,
                                             0, 0));
                active = 0;
            }
            cursor = seg->tick_end;
            if (!seg->keyon || !seg->fnum || strcmp(d->note, "r") == 0) {
                sv_push(&body, length_tokens("r", length, 0, 0));
                active = 0;
                pending_edge = 0;
                continue;
            }
            sounding = 1;
            if (active && !pending_edge)
                sv_push_copy(&body, "&");
            active = 1;
            pending_edge = 0;
            {
                long voice;
                if (seg->inst) {
                    voice = seg->inst - 1;
                } else {
                    size_t k;
                    voice = -1;
                    for (k = 0; k < npatches; k++)
                        if (memcmp(patches[k].patch, d->patch, 8) == 0) {
                            voice = patches[k].voice;
                            break;
                        }
                    if (voice < 0) {
                        voice = 16 + (long)npatches;
                        if (voice > 255) {
                            free(decisions);
                            free(boundaries);
                            sv_free(&body);
                            sv_free(&lines);
                            free(patches);
                            for (ch = 0; ch < 9; ch++) {
                                ot_members_free(&members[ch]);
                                opll_plan_free(plans[ch]);
                            }
                            ot_mel_analysis_free(&an);
                            free(sorted.v);
                            return NULL;
                        }
                        if (npatches == cappatches) {
                            cappatches = cappatches ? cappatches * 2 : 8;
                            patches = (PatchVoice *)xrealloc(
                                patches, cappatches * sizeof *patches);
                        }
                        memcpy(patches[npatches].patch, d->patch, 8);
                        patches[npatches].voice = voice;
                        npatches++;
                    }
                }
                {
                    long values[3];
                    char prefixes[3];
                    long *curs[3];
                    int *hass[3];
                    int t;
                    values[0] = voice;
                    prefixes[0] = '@';
                    curs[0] = &cur_voice;
                    hass[0] = &has_voice;
                    values[1] = 15 - seg->vol;
                    prefixes[1] = 'v';
                    curs[1] = &cur_volume;
                    hass[1] = &has_volume;
                    values[2] = d->octave;
                    prefixes[2] = 'o';
                    curs[2] = &cur_octave;
                    hass[2] = &has_octave;
                    for (t = 0; t < 3; t++) {
                        if (!*hass[t] || *curs[t] != values[t]) {
                            sv_push(&body, compact_state_token(
                                               prefixes[t], values[t],
                                               *hass[t], *curs[t]));
                            *curs[t] = values[t];
                            *hass[t] = 1;
                        }
                    }
                }
                {
                    long gate = d->continuation ? 0 : 8;
                    if ((has_gate ? cur_gate : 8) != gate) {
                        char buf[16];
                        snprintf(buf, sizeof buf, "q%ld", gate);
                        sv_push_copy(&body, buf);
                        cur_gate = gate;
                        has_gate = 1;
                    }
                }
                sv_push(&body, length_tokens(d->note, length, 0, 0));
            }
        }
        boundaries[n] = body.n;
        free(decisions);
        if (sounding) {
            char *text = opll_plan_render(plans[ch], &members[ch],
                                          body.v, boundaries);
            StrBuf line;
            if (!text) {
                free(boundaries);
                sv_free(&body);
                sv_free(&lines);
                free(patches);
                for (ch = 0; ch < 9; ch++) {
                    ot_members_free(&members[ch]);
                    opll_plan_free(plans[ch]);
                }
                ot_mel_analysis_free(&an);
                free(sorted.v);
                return NULL;
            }
            sb_init(&line);
            sb_putc(&line, track_char(ch + 9));
            sb_putc(&line, ' ');
            sb_puts(&line, text);
            free(text);
            sv_push(&lines, sb_steal(&line));
        }
        free(boundaries);
        sv_free(&body);
    }
    memset(&header, 0, sizeof header);
    sv_push_copy(&header, "#tempo 225");
    sv_push_copy(&header, "#alloc 9=0");
    {
        size_t k;
        for (k = 0; k < npatches; k++)
            ot_patch_header(&header, patches[k].patch, patches[k].voice);
    }
    sb_init(&result);
    {
        size_t k;
        for (k = 0; k < header.n; k++) {
            sb_puts(&result, header.v[k]);
            sb_putc(&result, '\n');
        }
        for (k = 0; k < lines.n; k++) {
            sb_puts(&result, lines.v[k]);
            sb_putc(&result, '\n');
        }
    }
    sv_free(&header);
    sv_free(&lines);
    free(patches);
    for (ch = 0; ch < 9; ch++) {
        ot_members_free(&members[ch]);
        opll_plan_free(plans[ch]);
    }
    ot_mel_analysis_free(&an);
    free(sorted.v);
    return sb_steal(&result);
}

/* ---- milestone 10: OpllLoopPlan.dump / annotate_segments ---- */

static int ot_write_file(const char *path, const char *data, size_t len)
{
    FILE *fp = fopen(path, "wb");
    if (!fp)
        return -1;
    if (len && fwrite(data, 1, len, fp) != len) {
        fclose(fp);
        return -1;
    }
    return fclose(fp);
}

typedef struct {
    long note_unit_id, pattern_id, occurrence_id;
    int has_parent;
    long parent_occurrence_id;
    long depth, segment_start, segment_end, segment_width;
    long repeats, emitted_repeats;
    int applied, target_selected;
} MarkerRow;

typedef struct {
    MarkerRow *v;
    size_t n, cap;
} MarkerVec;

static void marker_push(MarkerVec *vec, const MarkerRow *row)
{
    if (vec->n == vec->cap) {
        vec->cap = vec->cap ? vec->cap * 2 : 16;
        vec->v = (MarkerRow *)xrealloc(vec->v, vec->cap * sizeof *vec->v);
    }
    vec->v[vec->n++] = *row;
}

/* OpllLoopPlan.marker_rows(). */
static void opll_marker_rows(const OpllPlan *plan,
                             const MemberVec *members, MarkerVec *out)
{
    Key **interned = NULL;
    size_t ninterned = 0, capinterned = 0, m, r;
    memset(out, 0, sizeof *out);
    for (m = 0; m < plan->nmembers; m++) {
        const SourcePlan *inner = plan->inner[m];
        /* A channel that never sounded keeps the plan's empty
         * inner_reports (NULL here), as in Python's marker_rows()
         * over the unrendered plan. */
        const PlanReport *report = plan->inner_reports
                                       ? &plan->inner_reports[m]
                                       : NULL;
        const NoteMember *member = &members->v[m];
        long offset = (long)out->n;
        for (r = 0; report && r < report->n; r++) {
            const PlanRow *row = &report->v[r];
            Key **slice = (Key **)xmalloc(
                (row->unit_width ? row->unit_width : 1) * sizeof *slice);
            Key *signature;
            long pattern_id = -1, k;
            MarkerRow mr;
            for (k = 0; k < row->unit_width; k++)
                slice[k] = key_clone(inner->keys[row->pattern_id + k]);
            signature = key_tup(slice, (size_t)row->unit_width);
            for (k = 0; k < (long)ninterned; k++)
                if (key_eq(interned[k], signature)) {
                    pattern_id = k;
                    break;
                }
            if (pattern_id < 0) {
                if (ninterned == capinterned) {
                    capinterned = capinterned ? capinterned * 2 : 16;
                    interned = (Key **)xrealloc(
                        interned, capinterned * sizeof *interned);
                }
                pattern_id = (long)ninterned;
                interned[ninterned++] = signature;
                signature = NULL;
            }
            if (signature)
                key_free(signature);
            memset(&mr, 0, sizeof mr);
            mr.note_unit_id = (long)m;
            mr.pattern_id = pattern_id;
            mr.occurrence_id = offset + row->occurrence_id;
            mr.has_parent = row->parent_id >= 0;
            mr.parent_occurrence_id = offset + row->parent_id;
            mr.depth = row->depth;
            mr.segment_start = (long)member->seg_begin + row->unit_start;
            mr.segment_end = (long)member->seg_begin + row->unit_end;
            mr.segment_width = row->unit_width;
            mr.repeats = row->repeats;
            mr.emitted_repeats = row->emitted_repeats;
            mr.applied = row->applied;
            mr.target_selected = plan->selection_inner;
            marker_push(out, &mr);
        }
    }
    for (m = 0; m < ninterned; m++)
        key_free(interned[m]);
    free(interned);
}

/* OpllLoopPlan.dump(): the outer plan dump plus the inner marker
 * CSVs beside it. */
static void opll_plan_dump(const OpllPlan *plan,
                           const MemberVec *members, const char *path)
{
    size_t **indices = (size_t **)xmalloc(
        (plan->nmembers ? plan->nmembers : 1) * sizeof *indices);
    size_t *counts = (size_t *)xmalloc(
        (plan->nmembers ? plan->nmembers : 1) * sizeof *counts);
    size_t m, j;
    MarkerVec rows;
    StrBuf text;
    char *prefix, *ipath;
    size_t plen;
    for (m = 0; m < plan->nmembers; m++) {
        const NoteMember *member = &members->v[m];
        counts[m] = member->seg_end - member->seg_begin;
        indices[m] = (size_t *)xmalloc(
            (counts[m] ? counts[m] : 1) * sizeof *indices[m]);
        for (j = 0; j < counts[m]; j++)
            indices[m][j] = member->seg_begin + j;
    }
    source_plan_dump(plan->outer, path, indices, counts,
                     &plan->outer_report);
    for (m = 0; m < plan->nmembers; m++)
        free(indices[m]);
    free(indices);
    free(counts);
    plen = strlen(path);
    prefix = (char *)xmalloc(plen + 1);
    memcpy(prefix, path, plen + 1);
    if (plen > 4 && strcmp(prefix + plen - 4, ".csv") == 0)
        prefix[plen - 4] = '\0';
    /* inner_loops.csv */
    opll_marker_rows(plan, members, &rows);
    sb_init(&text);
    sb_puts(&text, "note_unit_id,pattern_id,occurrence_id,"
            "parent_occurrence_id,depth,segment_start,segment_end,"
            "segment_width,repeats,emitted_repeats,status,"
            "target_selected\r\n");
    for (m = 0; m < rows.n; m++) {
        const MarkerRow *row = &rows.v[m];
        char num[512];
        snprintf(num, sizeof num,
                 "%ld,%ld,%ld,%s%ld,%ld,%ld,%ld,%ld,%ld,%ld,%s,%s\r\n",
                 row->note_unit_id, row->pattern_id, row->occurrence_id,
                 row->has_parent ? "" : "", row->parent_occurrence_id,
                 row->depth, row->segment_start, row->segment_end,
                 row->segment_width, row->repeats, row->emitted_repeats,
                 row->applied ? "applied" : "expanded_different_commands",
                 row->target_selected ? "True" : "False");
        if (!row->has_parent) {
            /* rebuild without the parent number */
            snprintf(num, sizeof num,
                     "%ld,%ld,%ld,,%ld,%ld,%ld,%ld,%ld,%ld,%s,%s\r\n",
                     row->note_unit_id, row->pattern_id,
                     row->occurrence_id, row->depth, row->segment_start,
                     row->segment_end, row->segment_width, row->repeats,
                     row->emitted_repeats,
                     row->applied ? "applied"
                                  : "expanded_different_commands",
                     row->target_selected ? "True" : "False");
        }
        sb_puts(&text, num);
    }
    ipath = (char *)xmalloc(strlen(prefix) + 32);
    sprintf(ipath, "%s.inner_loops.csv", prefix);
    ot_write_file(ipath, text.buf, text.len);
    free(ipath);
    sb_free(&text);
    free(rows.v);
    /* inner_repeat_candidates.csv */
    sb_init(&text);
    sb_puts(&text, "note_unit_id,segment_start,segment_width,"
            "min_repeats,max_repeats,max_segment_end\r\n");
    for (m = 0; m < plan->nmembers; m++) {
        const SourcePlan *inner = plan->inner[m];
        const NoteMember *member = &members->v[m];
        size_t s;
        if (!inner->structure)
            continue;
        for (s = 0; s < inner->structure->n; s++) {
            size_t c;
            for (c = 0; c < inner->structure->catalog_n[s]; c++) {
                const RepeatCand *cand = &inner->structure->catalog[s][c];
                long end = (long)s + cand->width * cand->max_repeats;
                char num[256];
                snprintf(num, sizeof num, "%zu,%ld,%ld,2,%ld,%ld\r\n",
                         m, (long)member->seg_begin + (long)s,
                         cand->width, cand->max_repeats,
                         (long)member->seg_begin + end);
                sb_puts(&text, num);
            }
        }
    }
    ipath = (char *)xmalloc(strlen(prefix) + 40);
    sprintf(ipath, "%s.inner_repeat_candidates.csv", prefix);
    ot_write_file(ipath, text.buf, text.len);
    free(ipath);
    sb_free(&text);
    free(prefix);
}

/* opll_inner_loops.annotate_segments() over the collected plans. */
static void opll_annotate_segments(const char *path, OpllPlan **plans,
                                   MemberVec *members, const int *present,
                                   const OSegSet *segs)
{
    CsvTable table;
    size_t r;
    long counters[14];
    /* per channel: note id per segment index and path fragments */
    long *note_ids[14];
    StrBuf *fragments[14];
    int ch;
    long col_ch, col_id, col_path;
    FILE *probe = fopen(path, "rb");
    if (!probe)
        return;
    fclose(probe);
    memset(&table, 0, sizeof table);
    if (csvtab_read(path, &table) != 0)
        return;
    memset(counters, 0, sizeof counters);
    memset(note_ids, 0, sizeof note_ids);
    memset(fragments, 0, sizeof fragments);
    col_id = csvtab_ensure_col(&table, "opll_note_unit_id");
    col_path = csvtab_ensure_col(&table, "opll_inner_loop_path");
    col_ch = csvtab_col(&table, "ch");
    for (ch = 0; ch < 14; ch++) {
        MarkerVec rows;
        size_t m, i;
        if (!present[ch] || !plans[ch])
            continue;
        note_ids[ch] = (long *)xmalloc(
            (segs->n[ch] ? segs->n[ch] : 1) * sizeof(long));
        fragments[ch] = (StrBuf *)xmalloc(
            (segs->n[ch] ? segs->n[ch] : 1) * sizeof(StrBuf));
        memset(fragments[ch], 0, segs->n[ch] * sizeof(StrBuf));
        for (i = 0; i < segs->n[ch]; i++)
            note_ids[ch][i] = -1;
        for (m = 0; m < members[ch].n; m++)
            for (i = members[ch].v[m].seg_begin;
                 i < members[ch].v[m].seg_end; i++)
                note_ids[ch][i] = (long)m;
        opll_marker_rows(plans[ch], &members[ch], &rows);
        for (r = 0; r < rows.n; r++) {
            const MarkerRow *row = &rows.v[r];
            long idx;
            for (idx = row->segment_start; idx < row->segment_end;
                 idx++) {
                long position = idx - row->segment_start;
                JVal *obj = jv_object();
                StrBuf *sb = &fragments[ch][idx];
                char *text;
                jv_set(obj, "pattern_id", jv_int(row->pattern_id));
                jv_set(obj, "occurrence_id", jv_int(row->occurrence_id));
                if (row->has_parent)
                    jv_set(obj, "parent_occurrence_id",
                           jv_int(row->parent_occurrence_id));
                else
                    jv_set(obj, "parent_occurrence_id", jv_string(""));
                jv_set(obj, "depth", jv_int(row->depth));
                jv_set(obj, "repeat_index",
                       jv_int(row->segment_width
                                  ? position / row->segment_width
                                  : 0));
                jv_set(obj, "pattern_step",
                       jv_int(row->segment_width
                                  ? position % row->segment_width
                                  : 0));
                jv_set(obj, "status",
                       jv_string(row->applied
                                     ? "applied"
                                     : "expanded_different_commands"));
                jv_set(obj, "target_selected",
                       jv_bool(row->target_selected));
                text = jv_dumps(obj, 0, 1);
                jv_free(obj);
                if (sb->len)
                    sb_puts(sb, ", ");
                sb_puts(sb, text);
                free(text);
            }
        }
        free(rows.v);
    }
    for (r = 0; r < table.nrows; r++) {
        const char *ch_text = col_ch >= 0
                                  ? csvtab_get(&table, r, col_ch)
                                  : NULL;
        long chv = ch_text ? strtol(ch_text, NULL, 10) : -1;
        long index;
        if (chv < 0 || chv >= 14)
            continue;
        index = counters[chv]++;
        if (note_ids[chv] && index < (long)segs->n[chv] &&
            note_ids[chv][index] >= 0) {
            char num[32];
            StrBuf path_json;
            snprintf(num, sizeof num, "%ld", note_ids[chv][index]);
            csvtab_set(&table, r, col_id, num);
            sb_init(&path_json);
            sb_putc(&path_json, '[');
            if (fragments[chv][index].len)
                sb_puts(&path_json, fragments[chv][index].buf);
            sb_putc(&path_json, ']');
            csvtab_set(&table, r, col_path, path_json.buf);
            sb_free(&path_json);
        } else {
            csvtab_set(&table, r, col_id, "");
            csvtab_set(&table, r, col_path, "[]");
        }
    }
    csvtab_write(path, &table);
    csvtab_free(&table);
    for (ch = 0; ch < 14; ch++) {
        size_t i;
        free(note_ids[ch]);
        if (fragments[ch]) {
            for (i = 0; i < segs->n[ch]; i++)
                sb_free(&fragments[ch][i]);
            free(fragments[ch]);
        }
    }
}

/* opll_target.render() with the debug dumps (milestone 10):
 * target_notes.csv, per-channel source-loop plan dumps, performed
 * dumps, segment annotations and the melody projection dumps. */
char *opll_target_render_d(const OSegSet *segs,
                           const PatchUpdates *updates, int num_channels,
                           const char *outdir, const char *stem)
{
    PatchUpdates sorted;
    MelAnalysis an;
    MemberVec members[9];
    OpllPlan *plans[9];
    PatchVoice *patches = NULL;
    size_t npatches = 0, cappatches = 0;
    StrVec lines, header, before_lines;
    StrBuf result;
    StrBuf evidence;
    int present[14];
    int sounding_ch[9];
    int ch;
    char *dump_path;
    memset(members, 0, sizeof members);
    memset(plans, 0, sizeof plans);
    memset(present, 0, sizeof present);
    sorted = *updates;
    sorted.v = (PatchUpdate *)xmalloc(
        (updates->n ? updates->n : 1) * sizeof *sorted.v);
    memcpy(sorted.v, updates->v, updates->n * sizeof *sorted.v);
    sorted.n = sorted.cap = updates->n;
    patch_updates_sort(&sorted);
    if (ot_mel_analyze(segs, &sorted, &an) != 0) {
        free(sorted.v);
        return NULL;
    }
    for (ch = 0; ch < num_channels && ch < 9; ch++) {
        if (!an.present[ch])
            continue;
        present[ch] = 1;
        ot_group_notes(segs, &an, ch, &members[ch]);
        plans[ch] = opll_plan_build(&members[ch], &an, ch);
    }
    dump_path = (char *)xmalloc(strlen(outdir) + strlen(stem) + 32);
    sprintf(dump_path, "%s/%s.opll.target_notes.csv", outdir, stem);
    sb_init(&evidence);
    sb_puts(&evidence,
            "ch,segment_index,tick_start,tick_end,source_inst,"
            "target_voice,patch_hex,note,octave,volume,source_keyon,"
            "key_on_edge,onset\r\n");
    memset(sounding_ch, 0, sizeof sounding_ch);
    memset(&lines, 0, sizeof lines);
    memset(&before_lines, 0, sizeof before_lines);
    for (ch = 0; ch < num_channels; ch++) {
        const OSeg *rows = ch < OSEG_MAX_CH ? segs->rows[ch] : NULL;
        size_t n = ch < OSEG_MAX_CH ? segs->n[ch] : 0, i;
        OtDecision *decisions = (OtDecision *)xmalloc(
            (n ? n : 1) * sizeof *decisions);
        StrVec body;
        size_t *boundaries = (size_t *)xmalloc((n + 1) * sizeof *boundaries);
        long cursor = 0;
        int sounding = 0, active = 0, pending_edge = 0;
        long cur_voice = 0, cur_volume = 0, cur_octave = 0, cur_gate = 8;
        int has_voice = 0, has_volume = 0, has_octave = 0, has_gate = 0;
        memset(&body, 0, sizeof body);
        ot_segment_decisions(rows, n, updates, decisions);
        for (i = 0; i < n; i++) {
            const OSeg *seg = &rows[i];
            const OtDecision *d = &decisions[i];
            long length;
            boundaries[i] = body.n;
            if (d->edge)
                pending_edge = 1;
            if (!seg->keyon)
                active = 0;
            length = seg->tick_end - seg->tick_start;
            if (length <= 0)
                continue;
            if (seg->tick_start > cursor) {
                sv_push(&body, length_tokens("r", seg->tick_start - cursor,
                                             0, 0));
                active = 0;
            }
            cursor = seg->tick_end;
            if (!seg->keyon || !seg->fnum || strcmp(d->note, "r") == 0) {
                sv_push(&body, length_tokens("r", length, 0, 0));
                active = 0;
                pending_edge = 0;
                continue;
            }
            sounding = 1;
            if (active && !pending_edge)
                sv_push_copy(&body, "&");
            active = 1;
            pending_edge = 0;
            {
                long voice;
                char patch_hex[17] = "";
                if (seg->inst) {
                    voice = seg->inst - 1;
                } else {
                    size_t k;
                    voice = -1;
                    for (k = 0; k < npatches; k++)
                        if (memcmp(patches[k].patch, d->patch, 8) == 0) {
                            voice = patches[k].voice;
                            break;
                        }
                    if (voice < 0) {
                        voice = 16 + (long)npatches;
                        if (voice > 255) {
                            free(decisions);
                            free(boundaries);
                            sv_free(&body);
                            sv_free(&lines);
                            sv_free(&before_lines);
                            free(patches);
                            for (ch = 0; ch < 9; ch++) {
                                ot_members_free(&members[ch]);
                                opll_plan_free(plans[ch]);
                            }
                            ot_mel_analysis_free(&an);
                            free(sorted.v);
                            sb_free(&evidence);
                            free(dump_path);
                            return NULL;
                        }
                        if (npatches == cappatches) {
                            cappatches = cappatches ? cappatches * 2 : 8;
                            patches = (PatchVoice *)xrealloc(
                                patches, cappatches * sizeof *patches);
                        }
                        memcpy(patches[npatches].patch, d->patch, 8);
                        patches[npatches].voice = voice;
                        npatches++;
                    }
                    for (k = 0; k < 8; k++)
                        sprintf(patch_hex + 2 * k, "%02x", d->patch[k]);
                }
                {
                    long values[3];
                    char prefixes[3];
                    long *curs[3];
                    int *hass[3];
                    int t;
                    values[0] = voice;
                    prefixes[0] = '@';
                    curs[0] = &cur_voice;
                    hass[0] = &has_voice;
                    values[1] = 15 - seg->vol;
                    prefixes[1] = 'v';
                    curs[1] = &cur_volume;
                    hass[1] = &has_volume;
                    values[2] = d->octave;
                    prefixes[2] = 'o';
                    curs[2] = &cur_octave;
                    hass[2] = &has_octave;
                    for (t = 0; t < 3; t++) {
                        if (!*hass[t] || *curs[t] != values[t]) {
                            sv_push(&body, compact_state_token(
                                               prefixes[t], values[t],
                                               *hass[t], *curs[t]));
                            *curs[t] = values[t];
                            *hass[t] = 1;
                        }
                    }
                }
                {
                    long gate = d->continuation ? 0 : 8;
                    if ((has_gate ? cur_gate : 8) != gate) {
                        char buf[16];
                        snprintf(buf, sizeof buf, "q%ld", gate);
                        sv_push_copy(&body, buf);
                        cur_gate = gate;
                        has_gate = 1;
                    }
                }
                sv_push(&body, length_tokens(d->note, length, 0, 0));
                sb_printf(&evidence,
                          "%d,%zu,%ld,%ld,%ld,%ld,%s,%s,%ld,%ld,%ld,"
                          "%d,%ld\r\n",
                          ch, i, seg->tick_start, seg->tick_end,
                          seg->inst, voice, patch_hex, d->note,
                          d->octave, 15 - seg->vol, seg->keyon,
                          d->edge ? 1 : 0, seg->onset);
            }
        }
        boundaries[n] = body.n;
        free(decisions);
        if (sounding) {
            char *text;
            StrBuf line, joined;
            size_t b;
            sounding_ch[ch] = 1;
            sb_init(&joined);
            for (b = 0; b < body.n; b++) {
                if (b)
                    sb_putc(&joined, ' ');
                sb_puts(&joined, body.v[b]);
            }
            sb_init(&line);
            sb_putc(&line, track_char(ch + 9));
            sb_putc(&line, ' ');
            sb_puts(&line, joined.buf);
            sv_push(&before_lines, sb_steal(&line));
            sb_free(&joined);
            text = opll_plan_render(plans[ch], &members[ch],
                                    body.v, boundaries);
            if (!text) {
                free(boundaries);
                sv_free(&body);
                sv_free(&lines);
                sv_free(&before_lines);
                free(patches);
                for (ch = 0; ch < 9; ch++) {
                    ot_members_free(&members[ch]);
                    opll_plan_free(plans[ch]);
                }
                ot_mel_analysis_free(&an);
                free(sorted.v);
                sb_free(&evidence);
                free(dump_path);
                return NULL;
            }
            sb_init(&line);
            sb_putc(&line, track_char(ch + 9));
            sb_putc(&line, ' ');
            sb_puts(&line, text);
            free(text);
            sv_push(&lines, sb_steal(&line));
            {
                char *plan_path = (char *)xmalloc(strlen(outdir) +
                                                  strlen(stem) + 40);
                sprintf(plan_path, "%s/%s.opll.ch%d.source_loops.csv",
                        outdir, stem, ch);
                opll_plan_dump(plans[ch], &members[ch], plan_path);
                free(plan_path);
            }
        }
        free(boundaries);
        sv_free(&body);
    }
    ot_write_file(dump_path, evidence.buf, evidence.len);
    sb_free(&evidence);
    /* performed dumps + segment annotations */
    {
        PerfChannelDump perf[9];
        size_t nperf = 0;
        int pch;
        memset(perf, 0, sizeof perf);
        for (pch = 0; pch < num_channels && pch < 9; pch++) {
            PerfChannelDump *pc;
            MemberVec *mv;
            size_t m;
            if (!plans[pch] || !sounding_ch[pch])
                continue;
            /* only sounding channels enter `performed` */
            pc = &perf[nperf];
            mv = &members[pch];
            pc->ch = pch;
            pc->nnotes = mv->n;
            pc->note_start = (const long *)xmalloc(mv->n * sizeof(long));
            pc->note_length = (const long *)xmalloc(mv->n * sizeof(long));
            pc->note_indices = (size_t **)xmalloc(
                mv->n * sizeof(size_t *));
            pc->note_nindices = (const size_t *)xmalloc(
                mv->n * sizeof(size_t));
            pc->nunits = mv->n;
            pc->unit_first_note = (const long *)xmalloc(
                mv->n * sizeof(long));
            pc->unit_last_note = (const long *)xmalloc(
                mv->n * sizeof(long));
            pc->unit_kind = (const char **)xmalloc(
                mv->n * sizeof(char *));
            pc->unit_key = (Key **)xmalloc(mv->n * sizeof(Key *));
            for (m = 0; m < mv->n; m++) {
                const NoteMember *member = &mv->v[m];
                size_t j, cnt = member->seg_end - member->seg_begin;
                ((long *)pc->note_start)[m] = member->start;
                ((long *)pc->note_length)[m] = member->length;
                ((size_t **)pc->note_indices)[m] = (size_t *)xmalloc(
                    (cnt ? cnt : 1) * sizeof(size_t));
                for (j = 0; j < cnt; j++)
                    ((size_t **)pc->note_indices)[m][j] =
                        member->seg_begin + j;
                ((size_t *)pc->note_nindices)[m] = cnt;
                ((long *)pc->unit_first_note)[m] = (long)m;
                ((long *)pc->unit_last_note)[m] = (long)m;
                ((const char **)pc->unit_kind)[m] = member->kind;
                ((Key **)pc->unit_key)[m] = member->trajectory;
            }
            pc->report = &plans[pch]->outer_report;
            nperf++;
        }
        pdump_units(dump_path, perf, nperf);
        for (pch = 0; pch < (int)nperf; pch++) {
            PerfChannelDump *pc = &perf[pch];
            size_t m;
            free((void *)pc->note_start);
            free((void *)pc->note_length);
            for (m = 0; m < pc->nnotes; m++)
                free(pc->note_indices[m]);
            free((void *)pc->note_indices);
            free((void *)pc->note_nindices);
            free((void *)pc->unit_first_note);
            free((void *)pc->unit_last_note);
            free((void *)pc->unit_kind);
            free((void *)pc->unit_key);
        }
    }
    {
        char *seg_path = (char *)xmalloc(strlen(outdir) + strlen(stem) +
                                         32);
        sprintf(seg_path, "%s/%s.opll.segments.csv", outdir, stem);
        opll_annotate_segments(seg_path, plans, members, present, segs);
        free(seg_path);
    }
    memset(&header, 0, sizeof header);
    sv_push_copy(&header, "#tempo 225");
    sv_push_copy(&header, "#alloc 9=0");
    {
        size_t k;
        for (k = 0; k < npatches; k++)
            ot_patch_header(&header, patches[k].patch, patches[k].voice);
    }
    sb_init(&result);
    {
        size_t k;
        for (k = 0; k < header.n; k++) {
            sb_puts(&result, header.v[k]);
            sb_putc(&result, '\n');
        }
        for (k = 0; k < lines.n; k++) {
            sb_puts(&result, lines.v[k]);
            sb_putc(&result, '\n');
        }
    }
    /* dump_projection: melody.before/after.target.mml + loops.csv */
    {
        StrBuf before;
        char *path = (char *)xmalloc(strlen(outdir) + strlen(stem) + 40);
        sb_init(&before);
        {
            size_t k;
            for (k = 0; k < header.n; k++) {
                sb_puts(&before, header.v[k]);
                sb_putc(&before, '\n');
            }
            for (k = 0; k < before_lines.n; k++) {
                sb_puts(&before, before_lines.v[k]);
                sb_putc(&before, '\n');
            }
        }
        sprintf(path, "%s/%s.opll.melody.before.target.mml", outdir,
                stem);
        ot_write_file(path, before.buf, before.len);
        sb_free(&before);
        sprintf(path, "%s/%s.opll.melody.after.target.mml", outdir,
                stem);
        ot_write_file(path, result.buf, result.len);
        sprintf(path, "%s/%s.opll.melody.loops.csv", outdir, stem);
        ot_write_file(path,
                      "ch,pattern_id,occurrence_id,candidate_repeats,"
                      "looped_repeats,status\r\n",
                      strlen("ch,pattern_id,occurrence_id,"
                             "candidate_repeats,looped_repeats,status\r\n"));
        free(path);
    }
    sv_free(&header);
    sv_free(&lines);
    sv_free(&before_lines);
    free(patches);
    for (ch = 0; ch < 9; ch++) {
        ot_members_free(&members[ch]);
        opll_plan_free(plans[ch]);
    }
    ot_mel_analysis_free(&an);
    free(sorted.v);
    free(dump_path);
    return sb_steal(&result);
}

/* rhythm_mml._target_groups collision scan: writes the collisions
 * CSV exactly like Python (file written even when empty) and
 * returns -1 with the ValueError message when a retrigger cannot
 * be represented. */
int rhythm_collisions_write(const OSegSet *segs, const char *path,
                            char *errbuf, size_t errbuf_size)
{
    size_t ngroups, g;
    RGroup *groups = rhythm_group_segments(segs, &ngroups);
    StrBuf text;
    int rc = 0;
    sb_init(&text);
    sb_puts(&text, "tick,instrument,reason,dropped_segment_index,"
            "kept_segment_index,dropped_source_time,kept_source_time,"
            "dropped_state,kept_state\r\n");
    for (g = 0; g < ngroups && rc == 0; g++) {
        RGroup *group = &groups[g];
        const RHit *kept[16];
        size_t nkept = 0, h;
        for (h = 0; h < group->nhits; h++) {
            const RHit *hit = &group->hits[h];
            size_t k, found = (size_t)-1;
            for (k = 0; k < nkept; k++)
                if (kept[k]->instrument == hit->instrument) {
                    found = k;
                    break;
                }
            if (found != (size_t)-1) {
                const RHit *previous = kept[found];
                const char *reason;
                char t1[32], t2[32];
                char *s1, *s2;
                if (previous->interval != 0 ||
                    hit->source_time < previous->source_time) {
                    snprintf(errbuf, errbuf_size,
                             "Cannot represent multiple %s triggers at "
                             "tick %ld in MGSDRV rhythm MML",
                             hit->instrument, group->tick);
                    rc = -1;
                    break;
                }
                if (previous->source_time == hit->source_time)
                    reason = "same-time";
                else if (hit->source_time - previous->source_time <=
                         1.0 / 44100.0 + 1e-12)
                    reason = "one-sample";
                else
                    reason = "quantized-tick";
                opll_fmt_double(t1, sizeof t1, previous->source_time);
                opll_fmt_double(t2, sizeof t2, hit->source_time);
                s1 = py_json_key(previous->state);
                s2 = py_json_key(hit->state);
                sb_printf(&text, "%ld,%s,%s,%zu,%zu,%s,%s,\"%s\",\"%s\"\r\n",
                        group->tick, hit->instrument, reason,
                        previous->segment_index, hit->segment_index,
                        t1, t2, s1, s2);
                free(s1);
                free(s2);
                kept[found] = hit;
                continue;
            }
            kept[nkept++] = hit;
        }
    }
    if (rc == 0)
        ot_write_file(path, text.buf, text.len);
    sb_free(&text);
    rhythm_groups_free(groups, ngroups);
    return rc;
}

/* ---- rhythm_patterns.group_segments ---- */

static const struct {
    int channel;
    const char *name;
    char letter;
} INSTRUMENTS[5] = {
    {9, "BD", 'b'}, {10, "SD", 's'}, {11, "TOM", 'm'},
    {12, "CYM", 'c'}, {13, "HH", 'h'},
};

static Key *hit_state(const OSeg *seg)
{
    Key **items = (Key **)xmalloc(10 * sizeof *items);
    items[0] = key_int(seg->vol);
    items[1] = key_int(seg->fnum);
    items[2] = key_int(seg->block);
    items[3] = key_int(seg->sus);
    items[4] = key_int(seg->fnum_ch6);
    items[5] = key_int(seg->block_ch6);
    items[6] = key_int(seg->fnum_ch7);
    items[7] = key_int(seg->block_ch7);
    items[8] = key_int(seg->fnum_ch8);
    items[9] = key_int(seg->block_ch8);
    return key_tup(items, 10);
}

static void group_push_hit(RGroup *group, RHit hit)
{
    if (group->nhits == group->caphits) {
        group->caphits = group->caphits ? group->caphits * 2 : 4;
        group->hits = (RHit *)xrealloc(group->hits,
                                       group->caphits * sizeof *group->hits);
    }
    group->hits[group->nhits++] = hit;
}

RGroup *rhythm_group_segments(const OSegSet *segs, size_t *out_n)
{
    RGroup *groups = NULL;
    size_t ngroups = 0, capgroups = 0;
    int ii;
    size_t i;
    for (ii = 0; ii < 5; ii++) {
        int ch = INSTRUMENTS[ii].channel;
        for (i = 0; i < segs->n[ch]; i++) {
            const OSeg *seg = &segs->rows[ch][i];
            RHit hit;
            size_t g;
            if (strcmp(seg->ev_type, "rhythm_expand") != 0 ||
                !seg->is_ryt || !seg->keyon)
                continue;
            hit.instrument = INSTRUMENTS[ii].name;
            hit.letter = INSTRUMENTS[ii].letter;
            hit.channel = ch;
            hit.segment_index = i;
            hit.source_time = seg->time;
            hit.interval = seg->tick_end - seg->tick_start;
            hit.state = hit_state(seg);
            /* by_tick.setdefault(tick_start, []).append(hit), then
             * ticks are sorted at the end. */
            for (g = 0; g < ngroups; g++)
                if (groups[g].tick == seg->tick_start)
                    break;
            if (g == ngroups) {
                if (ngroups == capgroups) {
                    capgroups = capgroups ? capgroups * 2 : 16;
                    groups = (RGroup *)xrealloc(
                        groups, capgroups * sizeof *groups);
                }
                memset(&groups[ngroups], 0, sizeof *groups);
                groups[ngroups].tick = seg->tick_start;
                ngroups++;
            }
            group_push_hit(&groups[g], hit);
        }
    }
    /* sort groups by tick (insertion sort; group counts are small) */
    for (i = 1; i < ngroups; i++) {
        RGroup tmp = groups[i];
        size_t j;
        for (j = i; j > 0 && groups[j - 1].tick > tmp.tick; j--)
            groups[j] = groups[j - 1];
        groups[j] = tmp;
    }
    for (i = 0; i < ngroups; i++) {
        if (i + 1 < ngroups) {
            groups[i].has_gap = 1;
            groups[i].gap = groups[i + 1].tick - groups[i].tick;
        } else {
            groups[i].has_gap = 0;
            groups[i].gap = 0;
        }
    }
    *out_n = ngroups;
    return groups;
}

void rhythm_groups_free(RGroup *groups, size_t n)
{
    size_t i, j;
    for (i = 0; i < n; i++) {
        for (j = 0; j < groups[i].nhits; j++)
            key_free(groups[i].hits[j].state);
        free(groups[i].hits);
    }
    free(groups);
}

static Key *hit_signature(const RHit *hit)
{
    Key **items = (Key **)xmalloc(3 * sizeof *items);
    items[0] = key_str(hit->instrument);
    items[1] = key_int(hit->interval);
    items[2] = key_clone(hit->state);
    return key_tup(items, 3);
}

static Key *group_signature(const RGroup *group)
{
    Key **items = (Key **)xmalloc(2 * sizeof *items);
    Key **hits;
    size_t i;
    items[0] = group->has_gap ? key_int(group->gap) : key_none();
    hits = (Key **)xmalloc((group->nhits ? group->nhits : 1) * sizeof *hits);
    for (i = 0; i < group->nhits; i++)
        hits[i] = hit_signature(&group->hits[i]);
    items[1] = key_tup(hits, group->nhits);
    return key_tup(items, 2);
}

Key *rhythm_group_signature(const RGroup *group)
{
    return group_signature(group);
}

/* ---- rhythm_patterns.find_patterns ---- */

typedef struct {
    size_t pattern_id, group_start, repeats;
} Occurrence;

typedef struct {
    size_t start, width;        /* pattern = keys[start:start+width] */
} PatternDef;

/* Greedy tandem repeats over group signature keys. Returns 0. */
static void find_patterns(Key **keys, size_t nkeys,
                          PatternDef **out_patterns, size_t *out_np,
                          Occurrence **out_occs, size_t *out_no)
{
    PatternDef *patterns = NULL;
    size_t np = 0, capp = 0;
    Occurrence *occs = NULL;
    size_t no = 0, capo = 0;
    size_t start = 0;
    while (start < nkeys) {
        size_t width = 1, repeats = 1, size;
        long saving = 0;
        for (size = 1; size <= (nkeys - start) / 2; size++) {
            size_t count, k;
            long benefit;
            if (!key_eq(keys[start], keys[start + size]))
                continue;
            count = 1;
            for (;;) {
                int equal = 1;
                if (start + (count + 1) * size > nkeys)
                    break;
                for (k = 0; k < size; k++)
                    if (!key_eq(keys[start + count * size + k],
                                keys[start + k])) {
                        equal = 0;
                        break;
                    }
                if (!equal)
                    break;
                count++;
            }
            benefit = (long)size * (long)(count - 1);
            if (benefit > saving) {
                width = size;
                repeats = count;
                saving = benefit;
            }
        }
        {
            size_t pid;
            for (pid = 0; pid < np; pid++) {
                size_t k;
                int equal = 1;
                if (patterns[pid].width != width)
                    continue;
                for (k = 0; k < width; k++)
                    if (!key_eq(keys[patterns[pid].start + k],
                                keys[start + k])) {
                        equal = 0;
                        break;
                    }
                if (equal)
                    break;
            }
            if (pid == np) {
                if (np == capp) {
                    capp = capp ? capp * 2 : 8;
                    patterns = (PatternDef *)xrealloc(
                        patterns, capp * sizeof *patterns);
                }
                patterns[np].start = start;
                patterns[np].width = width;
                np++;
            }
            if (no == capo) {
                capo = capo ? capo * 2 : 8;
                occs = (Occurrence *)xrealloc(occs, capo * sizeof *occs);
            }
            occs[no].pattern_id = pid;
            occs[no].group_start = start;
            occs[no].repeats = repeats;
            no++;
        }
        start += width * repeats;
    }
    *out_patterns = patterns;
    *out_np = np;
    *out_occs = occs;
    *out_no = no;
}

/* ---- rhythm_mml ---- */

/* _timed(): appends token strings to out; -1 when a chunk falls
 * below minimum_steps. */
static int timed_tokens(StrVec *out, const char *token, long steps,
                        int raw, long minimum_steps)
{
    const char *current = token;
    char buf[64];
    while (steps > 0) {
        long length = steps > 255 ? 255 : steps;
        const char *suffix_kind;
        long divisor = 0;
        if (length < minimum_steps)
            return -1;
        if (steps - length > 0 && steps - length < minimum_steps)
            length -= minimum_steps - (steps - length);
        suffix_kind = "%";
        if (!raw && 192 % length == 0) {
            long q = 192 / length;
            if (q == 1 || q == 2 || q == 4 || q == 8 || q == 16 ||
                q == 32 || q == 64) {
                suffix_kind = "";
                divisor = q;
            }
        }
        if (suffix_kind[0])
            snprintf(buf, sizeof buf, "%s%%%ld", current, length);
        else
            snprintf(buf, sizeof buf, "%s%ld", current, divisor);
        sv_push_copy(out, buf);
        current = "r";
        steps -= length;
    }
    return 0;
}

/* _target_groups(): collapse duplicate instruments per group.
 * Returns 0, or -1 on the unrepresentable-retrigger ValueError.
 * Works on a shallow copy of the group array (hits are replaced,
 * never mutated in the caller's groups beyond the copy). */
static int target_groups(RGroup *groups, size_t ngroups)
{
    size_t g, h;
    for (g = 0; g < ngroups; g++) {
        RGroup *group = &groups[g];
        size_t kept = 0;
        for (h = 0; h < group->nhits; h++) {
            RHit hit = group->hits[h];
            size_t k;
            int found = -1;
            for (k = 0; k < kept; k++)
                if (group->hits[k].instrument == hit.instrument) {
                    found = (int)k;
                    break;
                }
            if (found >= 0) {
                RHit previous = group->hits[found];
                if (previous.interval != 0 ||
                    hit.source_time < previous.source_time)
                    return -1;
                group->hits[found] = hit;
                continue;
            }
            group->hits[kept++] = hit;
        }
        group->nhits = kept;
    }
    return 0;
}

char *rhythm_render_groups(RGroup *groups_in, size_t ngroups, int raw_ticks,
                           long end_tick, long minimum_steps)
{
    RGroup *groups;
    Key **keys;
    PatternDef *patterns = NULL;
    Occurrence *occs = NULL;
    size_t np = 0, no = 0, i;
    StrVec tokens;
    StrBuf result;
    long factor = raw_ticks ? 1 : 3;
    if (!ngroups)
        return xstrdup("");
    groups = (RGroup *)xmalloc(ngroups * sizeof *groups);
    memcpy(groups, groups_in, ngroups * sizeof *groups);
    if (target_groups(groups, ngroups) != 0) {
        free(groups);
        return NULL;
    }
    keys = (Key **)xmalloc(ngroups * sizeof *keys);
    for (i = 0; i < ngroups; i++)
        keys[i] = group_signature(&groups[i]);
    find_patterns(keys, ngroups, &patterns, &np, &occs, &no);
    memset(&tokens, 0, sizeof tokens);
    if (timed_tokens(&tokens, "r", groups[0].tick * factor, raw_ticks,
                     minimum_steps) != 0)
        goto fail;
    for (i = 0; i < no; i++) {
        size_t count = patterns[occs[i].pattern_id].width;
        size_t gs = occs[i].group_start, gi;
        StrVec body;
        long volumes[256];
        int has_volume[256];
        long remaining;
        memset(&body, 0, sizeof body);
        memset(has_volume, 0, sizeof has_volume);
        for (gi = 0; gi < count; gi++) {
            const RGroup *group = &groups[gs + gi];
            int seen[256];
            StrBuf notes;
            long gap;
            size_t h;
            memset(seen, 0, sizeof seen);
            sb_init(&notes);
            for (h = 0; h < group->nhits; h++) {
                const RHit *hit = &group->hits[h];
                unsigned char letter = (unsigned char)hit->letter;
                long volume;
                if (seen[letter])
                    goto fail_body;
                seen[letter] = 1;
                volume = 15 - hit->state->items[0]->i;
                if (!has_volume[letter] || volumes[letter] != volume) {
                    char buf[32];
                    snprintf(buf, sizeof buf, "v%c%ld", hit->letter,
                             volume);
                    sv_push_copy(&body, buf);
                    volumes[letter] = volume;
                    has_volume[letter] = 1;
                }
                sb_putc(&notes, hit->letter);
            }
            gap = group->has_gap ? group->gap
                                 : (end_tick - group->tick > 1
                                        ? end_tick - group->tick : 1);
            if (timed_tokens(&body, notes.buf ? notes.buf : "", gap * factor,
                             raw_ticks, minimum_steps) != 0) {
                sb_free(&notes);
                goto fail_body;
            }
            sb_free(&notes);
        }
        remaining = (long)occs[i].repeats;
        while (remaining) {
            long repeats = remaining > 255 ? 255 : remaining;
            StrBuf joined;
            size_t b;
            sb_init(&joined);
            for (b = 0; b < body.n; b++) {
                if (b)
                    sb_putc(&joined, ' ');
                sb_puts(&joined, body.v[b]);
            }
            if (repeats > 1) {
                StrBuf wrapped;
                sb_init(&wrapped);
                sb_putc(&wrapped, '[');
                sb_puts(&wrapped, joined.buf ? joined.buf : "");
                sb_printf(&wrapped, "]%ld", repeats);
                sv_push(&tokens, sb_steal(&wrapped));
                sb_free(&joined);
            } else {
                sv_push(&tokens, sb_steal(&joined));
            }
            remaining -= repeats;
        }
        sv_free(&body);
        continue;
    fail_body:
        sv_free(&body);
        goto fail;
    }
    sb_init(&result);
    sb_puts(&result, "\nf ");
    for (i = 0; i < tokens.n; i++) {
        if (i)
            sb_putc(&result, ' ');
        sb_puts(&result, tokens.v[i]);
    }
    sb_putc(&result, '\n');
    sv_free(&tokens);
    for (i = 0; i < ngroups; i++)
        key_free(keys[i]);
    free(keys);
    free(patterns);
    free(occs);
    free(groups);
    return sb_steal(&result);
fail:
    sv_free(&tokens);
    for (i = 0; i < ngroups; i++)
        key_free(keys[i]);
    free(keys);
    free(patterns);
    free(occs);
    free(groups);
    return NULL;
}

char *rhythm_render(const OSegSet *segs, int raw_ticks, long end_tick,
                    long minimum_steps)
{
    long end = 0;
    int ch;
    size_t i, ngroups = 0;
    RGroup *groups;
    char *result;
    for (ch = 0; ch < OSEG_MAX_CH; ch++)
        for (i = 0; i < segs->n[ch]; i++)
            if (segs->rows[ch][i].tick_end > end)
                end = segs->rows[ch][i].tick_end;
    if (end_tick >= 0 && end_tick > end)
        end = end_tick;
    groups = rhythm_group_segments(segs, &ngroups);
    result = rhythm_render_groups(groups, ngroups, raw_ticks, end,
                                  minimum_steps);
    rhythm_groups_free(groups, ngroups);
    return result;
}

/* ---- rhythm_notation.optimize ---- */

typedef struct {
    long value[256];
    int has[256];
} VolState;

static void free_node_values(PNode *nodes, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++) {
        free(nodes[i].text);
        if (nodes[i].children) {
            free_node_values(nodes[i].children, nodes[i].nchildren);
            free(nodes[i].children);
        }
    }
}

/* ^v([bsmch])(\d+)$ */
static int volume_match(const char *text, char *letter, long *value)
{
    size_t i, len = strlen(text);
    if (len < 3 || text[0] != 'v')
        return 0;
    if (!strchr("bsmch", text[1]))
        return 0;
    for (i = 2; i < len; i++)
        if (text[i] < '0' || text[i] > '9')
            return 0;
    *letter = text[1];
    *value = strtol(text + 2, NULL, 10);
    return 1;
}

/* ^([bsmch]+|r)(%\d+|\d+)(\.*)$ : fills letter/length/dots spans. */
static int hit_match(const char *text, size_t *letters_len,
                     const char **length, size_t *length_len,
                     const char **dots)
{
    size_t i = 0, len = strlen(text);
    if (text[0] == 'r') {
        i = 1;
    } else {
        while (i < len && strchr("bsmch", text[i]))
            i++;
        if (!i)
            return 0;
    }
    *letters_len = i;
    if (i < len && text[i] == '%')
        i++;
    {
        size_t digits_start = i;
        while (i < len && text[i] >= '0' && text[i] <= '9')
            i++;
        if (i == digits_start)
            return 0;
        *length = text + (*letters_len);
        *length_len = i - *letters_len;
    }
    *dots = text + i;
    while (i < len) {
        if (text[i] != '.')
            return 0;
        i++;
    }
    return 1;
}

static void final_volumes(const PNode *nodes, size_t n, VolState *state)
{
    size_t i;
    for (i = 0; i < n; i++) {
        if (nodes[i].is_loop) {
            final_volumes(nodes[i].children, nodes[i].nchildren, state);
        } else {
            char letter;
            long value;
            if (volume_match(nodes[i].text, &letter, &value))
                state->value[(unsigned char)letter] = value,
                state->has[(unsigned char)letter] = 1;
        }
    }
}

typedef struct {
    PNode *v;
    size_t n, cap;
} NodeVec;

static void nodevec_push(NodeVec *nv, PNode node)
{
    if (nv->n == nv->cap) {
        nv->cap = nv->cap ? nv->cap * 2 : 8;
        nv->v = (PNode *)xrealloc(nv->v, nv->cap * sizeof *nv->v);
    }
    nv->v[nv->n++] = node;
}

/* _volumes(): returns a new node array; *state is updated. */
static PNode *volumes_transform(const PNode *nodes, size_t n,
                                VolState *state, size_t *out_n)
{
    NodeVec out;
    size_t i;
    memset(&out, 0, sizeof out);
    for (i = 0; i < n; i++) {
        if (nodes[i].is_loop) {
            VolState final = *state, entry;
            PNode loop;
            size_t sub_n;
            PNode *sub;
            VolState inner_state;
            final_volumes(nodes[i].children, nodes[i].nchildren, &final);
            if (nodes[i].count == 1) {
                entry = *state;
            } else {
                int k;
                memset(&entry, 0, sizeof entry);
                for (k = 0; k < 256; k++)
                    if (state->has[k] && final.has[k] &&
                        final.value[k] == state->value[k]) {
                        entry.has[k] = 1;
                        entry.value[k] = state->value[k];
                    }
            }
            inner_state = entry;
            sub = volumes_transform(nodes[i].children, nodes[i].nchildren,
                                    &inner_state, &sub_n);
            memset(&loop, 0, sizeof loop);
            loop.is_loop = 1;
            loop.children = sub;
            loop.nchildren = sub_n;
            loop.capchildren = sub_n;
            loop.count = nodes[i].count;
            nodevec_push(&out, loop);
            *state = final;
        } else {
            char letter;
            long value;
            if (volume_match(nodes[i].text, &letter, &value)) {
                unsigned char u = (unsigned char)letter;
                if (state->has[u] && state->value[u] == value)
                    continue;
                state->has[u] = 1;
                state->value[u] = value;
            }
            {
                PNode copy;
                memset(&copy, 0, sizeof copy);
                copy.text = xstrdup(nodes[i].text);
                nodevec_push(&out, copy);
            }
        }
    }
    *out_n = out.n;
    return out.v;
}

/* _lengths(): returns a new node array. */
static PNode *lengths_transform(const PNode *nodes, size_t n, long dflt)
{
    PNode *out = (PNode *)xmalloc((n ? n : 1) * sizeof *out);
    size_t i;
    for (i = 0; i < n; i++) {
        out[i] = nodes[i];
        out[i].text = NULL;
        out[i].children = NULL;
        if (nodes[i].is_loop) {
            out[i].children = lengths_transform(nodes[i].children,
                                                nodes[i].nchildren, dflt);
            out[i].capchildren = nodes[i].nchildren;
        } else {
            size_t letters_len, length_len;
            const char *length, *dots;
            if (hit_match(nodes[i].text, &letters_len, &length,
                          &length_len, &dots) &&
                !(letters_len == 1 && nodes[i].text[0] == 'r')) {
                char *lenstr = xstrndup(length, length_len);
                long dur = mduration(lenstr, dots, 48);
                free(lenstr);
                if (dur == dflt) {
                    StrBuf sb;
                    sb_init(&sb);
                    sb_putn(&sb, nodes[i].text, letters_len);
                    sb_putc(&sb, ':');
                    out[i].text = sb_steal(&sb);
                    continue;
                }
            }
            out[i].text = xstrdup(nodes[i].text);
        }
    }
    return out;
}

static void collect_candidates(const PNode *nodes, size_t n, LongVec *out)
{
    size_t i;
    for (i = 0; i < n; i++) {
        if (nodes[i].is_loop) {
            collect_candidates(nodes[i].children, nodes[i].nchildren, out);
        } else {
            size_t letters_len, length_len;
            const char *length, *dots;
            if (hit_match(nodes[i].text, &letters_len, &length,
                          &length_len, &dots)) {
                char *lenstr = xstrndup(length, length_len);
                long dur = mduration(lenstr, dots, 48);
                free(lenstr);
                if (dur >= 0)
                    lv_push(out, dur);
            }
        }
    }
}

static char *spelling(const PNode *nodes, size_t n)
{
    StrBuf out;
    size_t i;
    sb_init(&out);
    for (i = 0; i < n; i++) {
        char *text = pnode_text(&nodes[i]);
        if (i)
            sb_putc(&out, ' ');
        sb_puts(&out, text);
        free(text);
    }
    return sb_steal(&out);
}

static int cmp_long_asc(const void *a, const void *b)
{
    long x = *(const long *)a, y = *(const long *)b;
    return (x > y) - (x < y);
}

char *rhythm_optimize(const char *text, int raw_ticks)
{
    const char *p;
    int blank = 1;
    StrBuf body;
    PNode *root;
    VolState state;
    PNode *nodes;
    size_t nnodes = 0;
    char *best;
    LongVec candidates;
    size_t i;
    for (p = text; *p; p++)
        if (!strchr(" \t\r\n\f\v", *p)) {
            blank = 0;
            break;
        }
    if (blank)
        return xstrdup(text);
    sb_init(&body);
    {
        /* lines starting with 'f ': take the part after the first
         * space, joined by ' '. */
        const char *line = text;
        int first = 1;
        while (*line) {
            const char *eol = strchr(line, '\n');
            size_t len = eol ? (size_t)(eol - line) : strlen(line);
            if (len >= 2 && line[0] == 'f' && line[1] == ' ') {
                const char *space = memchr(line, ' ', len);
                if (!first)
                    sb_putc(&body, ' ');
                sb_putn(&body, space + 1, len - (size_t)(space - line) - 1);
                first = 0;
            }
            if (!eol)
                break;
            line = eol + 1;
        }
    }
    root = mparse(body.buf ? body.buf : "", 1, 0);
    sb_free(&body);
    if (!root)
        return NULL;
    memset(&state, 0, sizeof state);
    nodes = volumes_transform(root->children, root->nchildren, &state,
                              &nnodes);
    best = spelling(nodes, nnodes);
    memset(&candidates, 0, sizeof candidates);
    collect_candidates(nodes, nnodes, &candidates);
    qsort(candidates.v, candidates.n, sizeof(long), cmp_long_asc);
    for (i = 0; i < candidates.n; i++) {
        long length = candidates.v[i];
        char suffix[32];
        PNode *trial_nodes;
        char *spelled, *trial;
        StrBuf tb;
        if (i && candidates.v[i] == candidates.v[i - 1])
            continue;
        if (!raw_ticks && 192 % length == 0) {
            long q = 192 / length;
            if (q == 1 || q == 2 || q == 4 || q == 8 || q == 16 ||
                q == 32 || q == 64)
                snprintf(suffix, sizeof suffix, "%ld", q);
            else
                snprintf(suffix, sizeof suffix, "%%%ld", length);
        } else {
            snprintf(suffix, sizeof suffix, "%%%ld", length);
        }
        trial_nodes = lengths_transform(nodes, nnodes, length);
        spelled = spelling(trial_nodes, nnodes);
        sb_init(&tb);
        sb_printf(&tb, "l%s ", suffix);
        sb_puts(&tb, spelled);
        free(spelled);
        trial = sb_steal(&tb);
        if (strlen(trial) < strlen(best)) {
            free(best);
            best = trial;
        } else {
            free(trial);
        }
        free_node_values(trial_nodes, nnodes);
        free(trial_nodes);
    }
    lv_free(&candidates);
    free_node_values(nodes, nnodes);
    free(nodes);
    pnode_free(root);
    {
        StrBuf out;
        sb_init(&out);
        sb_puts(&out, "\nf ");
        sb_puts(&out, best);
        sb_putc(&out, '\n');
        free(best);
        return sb_steal(&out);
    }
}
