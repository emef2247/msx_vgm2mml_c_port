/*
 * target.c - the export_mgs production route (milestone 6).
 *
 * Mirrors, for the production argument set of scripts/export_mgs.py
 * (normalization 8 ms, FM state 24 ms, software volume curves,
 * v110 macros and loops, macro budget 5500, tempo 225):
 *
 *   build_plan (py/musical_conversion.py): PSG/SCC performances,
 *   the software-curve projection and the accepted shared clock;
 *   _convert_mgs (vgm2mml.py): the loop-first envelope bank flush
 *   in pending order [scc, psg], the OPLL target render,
 *   normalize_outputs, the envelope-tie compensation with its
 *   base-performance fallback, and the merged MML assembly
 *   (merged -> structured macros -> format -> budget -> layout).
 *
 * Not ported (documented in docs/c_port.md): the musical-plan
 * ValueError that can replace an accepted mapper with an abstained
 * one inside build_plan, and the _convert_mgs decision-context
 * check that rejects melodic channels 6-8 under rhythm mode; both
 * need the shared musical plan, which this milestone does not
 * build. Neither fires on the public fixtures.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bank.h"
#include "hucproj.h"
#include "huctrace.h"
#include "nesaproj.h"
#include "nesatrace.h"
#include "merge.h"
#include "natdiag.h"
#include "opll.h"
#include "oplltarget.h"
#include "oseg.h"
#include "pass.h"
#include "perf.h"
#include "psgscc.h"
#include "segment.h"
#include "target.h"
#include "ties.h"
#include "timing.h"
#include "util.h"
#include "vgm.h"

/* ---- VGM feeding (same dispatch as main.c) ---- */

typedef struct {
    OpllState *opll;
    PsgState *psg;
    SccState *scc;
    int has_k051649;
} FeedCtx;

static void feed_event(void *ctx, size_t offset, uint8_t cmd,
                       uint64_t vgmticks, const uint8_t *bytes)
{
    FeedCtx *feed = (FeedCtx *)ctx;
    (void)offset;
    if (cmd == 0x51) {
        opll_write(feed->opll, vgmticks, bytes[1], bytes[2]);
    } else if (cmd == 0xA0) {
        psg_write(feed->psg, vgmticks, bytes[1], bytes[2]);
    } else if (cmd == 0xD2 && feed->has_k051649) {
        int port = bytes[1] & 0x7F;
        if (port == 0 || port == 4) {
            scc_write_wave(feed->scc, vgmticks, bytes[2], bytes[3]);
        } else if (port >= 1 && port <= 3) {
            static const int bases[3] = {0x9880, 0x988A, 0x988F};
            scc_write_scc(feed->scc, vgmticks,
                          bases[port - 1] + bytes[2], bytes[3]);
        }
    }
}

static uint32_t scc_clock_raw(const uint8_t *data,
                              const VgmHeader *header)
{
    if (header->version < 0x161 || header->data_start < 0xA0)
        return 0;
    return (uint32_t)data[0x9C] | ((uint32_t)data[0x9D] << 8) |
           ((uint32_t)data[0x9E] << 16) | ((uint32_t)data[0x9F] << 24);
}

/* ---- the MGSDRV projection gate (py/mgs_force.py) ----
 *
 * inspect_projection classifies every command in the stream:
 * supported AY/OPLL/SCC writes (with their decoder-range checks),
 * force-eligible register writes of other chips, timing commands,
 * and everything else, which blocks the projection. With no
 * supported writes at all, or with force-eligible writes and no
 * --force, the Python route raises MgsProjectionError before any
 * MML is written; the port mirrors that decision here and reports
 * the same detail strings. The evidence files inspect_projection
 * writes (mgs.force.json/csv, mgs.source.json) are batch
 * artifacts and stay out of the port, as in milestone 6. */

typedef struct {
    const char *detail;
    long count;
} BlockCount;

typedef struct {
    const uint8_t *data;
    uint32_t scc_raw;
    int scc_nonzero_volume;
    long supported;
    long candidates;
    BlockCount *blocks;
    size_t n_blocks, cap_blocks;
    size_t *addresses;
    size_t n_addresses, cap_addresses;
} GateCtx;

static void gate_block(GateCtx *ctx, const char *detail)
{
    size_t i;
    for (i = 0; i < ctx->n_blocks; i++)
        if (strcmp(ctx->blocks[i].detail, detail) == 0) {
            ctx->blocks[i].count++;
            return;
        }
    if (ctx->n_blocks == ctx->cap_blocks) {
        ctx->cap_blocks = ctx->cap_blocks ? ctx->cap_blocks * 2 : 8;
        ctx->blocks = (BlockCount *)xrealloc(
            ctx->blocks, ctx->cap_blocks * sizeof *ctx->blocks);
    }
    ctx->blocks[ctx->n_blocks].detail = detail;
    ctx->blocks[ctx->n_blocks].count = 1;
    ctx->n_blocks++;
}

/* _OMIT_WRITES of py/mgs_force.py: register-write commands whose
 * omission cannot change a later supported command's meaning. */
static int gate_is_omit_write(uint8_t cmd)
{
    switch (cmd) {
    case 0x54: case 0xa4: case 0x56: case 0x57: case 0xa6: case 0xa7:
    case 0x52: case 0x53: case 0xa2: case 0xa3: case 0x50: case 0x30:
    case 0x4f: case 0x3f: case 0xb7: case 0xc0: case 0xa1:
        return 1;
    default:
        return 0;
    }
}

/* _supported_write_error of py/mgs_force.py, or NULL. */
static const char *gate_supported_error(GateCtx *ctx, size_t off,
                                        uint8_t cmd)
{
    const uint8_t *raw = ctx->data;
    if (cmd == 0xA0) {
        uint8_t reg = raw[off + 1];
        if (reg & 0x80)
            return "Second AY instance is not supported by the "
                   "native decoder";
        if (reg > 15)
            return "AY register is outside the supported decoder "
                   "range";
    } else if (cmd == 0x51) {
        uint8_t reg = raw[off + 1], val = raw[off + 2];
        int valid = reg <= 7 || reg == 0x0E || reg == 0x0F ||
                    (0x10 <= reg && reg <= 0x18) ||
                    (0x20 <= reg && reg <= 0x28) ||
                    (0x30 <= reg && reg <= 0x38);
        if (!valid)
            return "OPLL register is outside the supported decoder "
                   "range";
        if (reg == 0x0F && val)
            return "Nonzero OPLL test control is not supported by "
                   "the projection";
    } else if (cmd == 0xD2) {
        static const int limits[4] = {127, 9, 4, 0};
        uint8_t port = raw[off + 1], reg = raw[off + 2];
        if (ctx->scc_raw & 0x80000000u)
            return "SCC variant clock flag is outside the supported "
                   "decoder scope";
        if (port > 3)
            return "SCC instance/variant/test port is not supported "
                   "by the native decoder";
        if (reg > limits[port])
            return "SCC address is outside the supported decoder "
                   "range";
    }
    return NULL;
}

static void gate_volume_event(void *ctx, size_t offset, uint8_t cmd,
                              uint64_t vgmticks, const uint8_t *bytes)
{
    GateCtx *gate = (GateCtx *)ctx;
    (void)vgmticks;
    (void)bytes;
    if (cmd == 0xD2 && gate->data[offset + 1] == 2 &&
        gate->data[offset + 2] <= 4 && (gate->data[offset + 3] & 15))
        gate->scc_nonzero_volume = 1;
}

static void gate_classify_event(void *ctx, size_t offset, uint8_t cmd,
                                uint64_t vgmticks, const uint8_t *bytes)
{
    GateCtx *gate = (GateCtx *)ctx;
    (void)vgmticks;
    (void)bytes;
    if (gate->n_addresses == gate->cap_addresses) {
        gate->cap_addresses =
            gate->cap_addresses ? gate->cap_addresses * 2 : 256;
        gate->addresses = (size_t *)xrealloc(
            gate->addresses, gate->cap_addresses * sizeof *gate->addresses);
    }
    gate->addresses[gate->n_addresses++] = offset;
    if (cmd == 0xA0 || cmd == 0x51 || cmd == 0xD2) {
        const char *error = gate_supported_error(gate, offset, cmd);
        int undeclared = cmd == 0xD2 &&
                         !(gate->scc_raw & 0x3FFFFFFFu);
        if (!error && undeclared && gate->scc_nonzero_volume)
            error = "Active SCC writes require a declared SCC clock "
                    "for native decoding";
        if (error)
            gate_block(gate, error);
        else if (!undeclared)
            gate->supported++;
    } else if (gate_is_omit_write(cmd)) {
        gate->candidates++;
    } else if (cmd == 0x61 || cmd == 0x62 || cmd == 0x63 ||
               cmd == 0x64 || cmd == 0x66 ||
               (0x70 <= cmd && cmd <= 0x7F)) {
        /* timing: no projection content */
    } else {
        gate_block(gate, "Command is outside the finite force "
                         "omission scope");
    }
}

/* Returns 0 when the projection may proceed, 1 when it is blocked
 * (the details are printed), -1 on a stream walk failure. */
static int projection_gate(const uint8_t *data, size_t size,
                           const VgmHeader *header, int force)
{
    GateCtx gate;
    uint32_t declared_end, loop_offset;
    int rc = 0;
    size_t i;
    memset(&gate, 0, sizeof gate);
    gate.data = data;
    gate.scc_raw = scc_clock_raw(data, header);
    declared_end = (uint32_t)data[4] | ((uint32_t)data[5] << 8) |
                   ((uint32_t)data[6] << 16) | ((uint32_t)data[7] << 24);
    if (declared_end && (size_t)declared_end + 4 > size) {
        fprintf(stderr,
                "error: MGSDRV source projection blocked: VGM "
                "declared EOF exceeds the available bytes\n");
        return 1;
    }
    if (vgm_walk_events(data, size, header, gate_volume_event, &gate,
                        NULL) != 0)
        return -1;
    if (vgm_walk_events(data, size, header, gate_classify_event,
                        &gate, NULL) != 0) {
        free(gate.blocks);
        free(gate.addresses);
        return -1;
    }
    loop_offset = (uint32_t)data[0x1C] | ((uint32_t)data[0x1D] << 8) |
                  ((uint32_t)data[0x1E] << 16) |
                  ((uint32_t)data[0x1F] << 24);
    if (loop_offset) {
        size_t target = (size_t)loop_offset + 0x1C;
        int found = 0;
        for (i = 0; i < gate.n_addresses; i++)
            if (gate.addresses[i] == target)
                found = 1;
        if (!found) {
            /* inspect_projection raises before classifying, so
             * this is the only reported reason. */
            free(gate.blocks);
            gate.n_blocks = 0;
            gate_block(&gate, "VGM loop offset is not a command "
                              "boundary");
        }
    }
    if (gate.supported == 0)
        gate_block(&gate, "No supported AY, OPLL or SCC writes "
                          "remain for MGSDRV");
    {
        /* The unsupported-writes reason embeds the candidate
         * count; it is appended last, as in Python. The buffer
         * outlives the report loop below. */
        char candidate_detail[128];
        if (gate.candidates && !force) {
            snprintf(candidate_detail, sizeof candidate_detail,
                     "%ld unsupported source register writes; use "
                     "--force to omit the inventoried target "
                     "operations", gate.candidates);
            gate_block(&gate, candidate_detail);
        }
        if (gate.n_blocks) {
            fprintf(stderr, "error: MGSDRV source projection blocked: ");
            for (i = 0; i < gate.n_blocks; i++) {
                if (i)
                    fprintf(stderr, "; ");
                if (gate.blocks[i].count > 1)
                    fprintf(stderr, "%s (%ld occurrences)",
                            gate.blocks[i].detail, gate.blocks[i].count);
                else
                    fprintf(stderr, "%s", gate.blocks[i].detail);
            }
            fprintf(stderr, "\n");
            rc = 1;
        }
    }
    free(gate.blocks);
    free(gate.addresses);
    return rc;
}

/* ---- _curve_timeline ---- */

typedef struct {
    long start, end;
    Key *value;                 /* (state, volume) */
} Hold;

typedef struct {
    Hold *v;
    size_t n, cap;
} HoldVec;

static void holds_free(HoldVec *holds)
{
    size_t i;
    for (i = 0; i < holds->n; i++)
        key_free(holds->v[i].value);
    free(holds->v);
    memset(holds, 0, sizeof *holds);
}

static int chip_channel_index(const ChipSegSet *segs, int ch)
{
    int i;
    for (i = 0; i < segs->nch; i++)
        if (segs->chs[i] == ch)
            return i;
    return -1;
}

/* Holds of one channel; 0 on success. */
static int curve_channel_holds(const Perf *perf, size_t channel_index,
                               HoldVec *out)
{
    const PerfChannel *channel = &perf->chs[channel_index];
    int cidx = chip_channel_index(perf->segs, channel->ch);
    size_t i, r;
    memset(out, 0, sizeof *out);
    if (cidx < 0)
        return -1;
    for (i = 0; i < channel->nnotes; i++) {
        const PerfNote *note = &channel->notes[i];
        long cursor = note->start;
        Key *state;
        if (note->rest) {
            Key **items = (Key **)xmalloc(sizeof *items);
            items[0] = key_str("rest");
            state = key_tup(items, 1);
        } else {
            state = perf_settings(
                &perf->segs->per[cidx].v[note->seg_index], perf->is_scc);
        }
        if (note->rest) {
            PerfRun run;
            run.volume = 0;
            run.length = note->length;
            {
                const PerfRun *runs = &run;
                size_t k;
                for (k = 0; k < 1; k++) {
                    Key **items;
                    Key *value;
                    if (runs[k].length <= 0)
                        continue;
                    items = (Key **)xmalloc(2 * sizeof *items);
                    items[0] = key_clone(state);
                    items[1] = key_int(runs[k].volume);
                    value = key_tup(items, 2);
                    if (out->n && out->v[out->n - 1].end == cursor &&
                        key_eq(out->v[out->n - 1].value, value)) {
                        out->v[out->n - 1].end = cursor + runs[k].length;
                        key_free(value);
                    } else {
                        if (out->n == out->cap) {
                            out->cap = out->cap ? out->cap * 2 : 16;
                            out->v = (Hold *)xrealloc(
                                out->v, out->cap * sizeof *out->v);
                        }
                        out->v[out->n].start = cursor;
                        out->v[out->n].end = cursor + runs[k].length;
                        out->v[out->n].value = value;
                        out->n++;
                    }
                    cursor += runs[k].length;
                }
            }
        } else {
            for (r = 0; r < note->nruns; r++) {
                Key **items;
                Key *value;
                if (note->runs[r].length <= 0)
                    continue;
                items = (Key **)xmalloc(2 * sizeof *items);
                items[0] = key_clone(state);
                items[1] = key_int(note->runs[r].volume);
                value = key_tup(items, 2);
                if (out->n && out->v[out->n - 1].end == cursor &&
                    key_eq(out->v[out->n - 1].value, value)) {
                    out->v[out->n - 1].end = cursor + note->runs[r].length;
                    key_free(value);
                } else {
                    if (out->n == out->cap) {
                        out->cap = out->cap ? out->cap * 2 : 16;
                        out->v = (Hold *)xrealloc(
                            out->v, out->cap * sizeof *out->v);
                    }
                    out->v[out->n].start = cursor;
                    out->v[out->n].end = cursor + note->runs[r].length;
                    out->v[out->n].value = value;
                    out->n++;
                }
                cursor += note->runs[r].length;
            }
        }
        key_free(state);
    }
    return 0;
}

static int curve_timeline_equal(const Perf *a, const Perf *b)
{
    size_t c;
    int equal = 1;
    if (a->nchs != b->nchs)
        return 0;
    for (c = 0; c < a->nchs && equal; c++) {
        HoldVec ha, hb;
        size_t i;
        if (a->chs[c].ch != b->chs[c].ch)
            return 0;
        if (curve_channel_holds(a, c, &ha) != 0)
            return 0;
        if (curve_channel_holds(b, c, &hb) != 0) {
            holds_free(&ha);
            return 0;
        }
        if (ha.n != hb.n)
            equal = 0;
        for (i = 0; equal && i < ha.n; i++)
            if (ha.v[i].start != hb.v[i].start ||
                ha.v[i].end != hb.v[i].end ||
                !key_eq(ha.v[i].value, hb.v[i].value))
                equal = 0;
        holds_free(&ha);
        holds_free(&hb);
    }
    return equal;
}

/* ---- candidate curve counting (Counter order) ---- */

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
        counter->curves = (Key **)xrealloc(counter->curves,
                                           counter->cap *
                                               sizeof *counter->curves);
        counter->counts = (long *)xrealloc(counter->counts,
                                           counter->cap *
                                               sizeof *counter->counts);
    }
    counter->curves[counter->n] = curve;
    counter->counts[counter->n] = 1;
    counter->n++;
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

/* ---- the conversion pipeline (one _convert_mgs run) ---- */

typedef struct {
    const OSegSet *osegs;
    const PatchUpdates *updates_ticks;
    const TimingMapper *mapper;
    const ChipSegSet *psg_segs;
    const ChipSegSet *scc_segs;
    int opll_mode;
    long trace_end;
    int has_psg, has_scc, has_opll;
    const char *stem;
    const char *title;
    /* outputs (owned) */
    char *psg_text, *scc_text, *opll_text, *merged;
} Job;

static void job_clear_outputs(Job *job)
{
    free(job->psg_text);
    free(job->scc_text);
    free(job->opll_text);
    free(job->merged);
    job->psg_text = job->scc_text = job->opll_text = job->merged = NULL;
}

/* Returns 0 on success, 1 when the envelope-tie fallback must run,
 * -1 on a conversion failure. */
static int run_pipeline(Job *job, Perf *psg_perf, Perf *scc_perf,
                        int software_curves)
{
    EnvBank bank;
    PreparedPerf prepared[2];
    Perf *perfs[2];
    CurveCounter counter;
    char *texts[2] = {NULL, NULL};  /* [0]=scc, [1]=psg */
    long normalized_tempo = -1;
    int i;
    perfs[0] = scc_perf;
    perfs[1] = psg_perf;
    memset(prepared, 0, sizeof prepared);
    memset(&counter, 0, sizeof counter);
    bank_init(&bank);
    for (i = 0; i < 2; i++) {
        size_t c, r;
        if (bank_prepare(perfs[i], &prepared[i]) != 0)
            goto fail;
        for (c = 0; c < prepared[i].nchs; c++) {
            ChannelPlan *plan = &prepared[i].chs[c];
            const PerfChannel *channel = NULL;
            size_t pc;
            int cidx;
            for (pc = 0; pc < perfs[i]->nchs; pc++)
                if (perfs[i]->chs[pc].ch == plan->ch)
                    channel = &perfs[i]->chs[pc];
            if (!channel)
                goto fail;
            cidx = chip_channel_index(perfs[i]->segs, plan->ch);
            if (cidx < 0)
                goto fail;
            for (r = 0; r < plan->nrepresentatives; r++) {
                const PerfNote *note =
                    &channel->notes[plan->representatives[r]];
                const ChipSeg *seg;
                if (note->rest || note->nruns <= 1)
                    continue;
                seg = &perfs[i]->segs->per[cidx].v[note->seg_index];
                if (!perfs[i]->is_scc && seg->envelope_enabled)
                    continue;
                counter_add(&counter, curve_of_note(note));
            }
        }
    }
    fprintf(stderr, "pipe: candidates=%zu\n", counter.n);
    bank_select(&bank, counter.curves, counter.counts, counter.n);
    counter_free(&counter);
    for (i = 0; i < 2; i++) {
        texts[i] = bank_render(perfs[i], &prepared[i], &bank,
                               i == 0 ? scc_perf->segs->waveforms : NULL,
                               i == 0 ? scc_perf->segs->n_waveforms : 0);
        bank_prepared_free(&prepared[i]);
        if (!texts[i]) {
            bank_free(&bank);
            goto fail_texts;
        }
    }
    bank_free(&bank);
    job->scc_text = texts[0];
    job->psg_text = texts[1];
    /* OPLL target */
    {
        char *base = opll_target_render(job->osegs, job->updates_ticks,
                                        job->opll_mode ? 6 : 9);
        char *rhythm, *optimized;
        if (!base)
            return -1;
        rhythm = rhythm_render(job->osegs, 0, job->trace_end, 1);
        if (!rhythm) {
            free(base);
            return -1;
        }
        optimized = rhythm_optimize(rhythm, 0);
        free(rhythm);
        if (!optimized) {
            free(base);
            return -1;
        }
        {
            StrBuf out;
            sb_init(&out);
            sb_puts(&out, base);
            sb_puts(&out, optimized);
            job->opll_text = sb_steal(&out);
        }
        free(base);
        free(optimized);
    }
    fprintf(stderr, "pipe: bank+opll done\n");
    /* normalize_outputs */
    if (job->mapper->plan) {
        const TimingPlan *plan = job->mapper->plan;
        int num_channels = job->opll_mode ? 6 : 9;
        char *melody = NULL, *expanded = NULL, *compacted = NULL;
        char *rhythm_text = NULL;
        char *new_opll = NULL, *new_psg = NULL, *new_scc = NULL;
        OSegSet proxies;
        int have_proxies = 0;
        double maximum = 0;
        long minimum = plan->tempo / 75;
        long end = 0;
        int ch;
        size_t ri;
        if (minimum < 1)
            minimum = 1;
        /* Python's normalize_outputs computes every replacement
         * before touching the target texts and abstains on a
         * ValueError, leaving the un-normalized texts in place.
         * Mirror that: a failure below discards the partial
         * replacements instead of failing the conversion. */
        do {
            fprintf(stderr, "norm: render_melody\n");
            if (render_melody(job->mapper->melody, plan, num_channels,
                              &melody, &expanded) != 0)
                break;
            fprintf(stderr, "norm: retime_rhythm\n");
            if (retime_rhythm(job->osegs, plan, &proxies, &maximum) != 0)
                break;
            have_proxies = 1;
            for (ch = 0; ch < OSEG_MAX_CH; ch++)
                for (ri = 0; ri < job->osegs->n[ch]; ri++) {
                    const OSeg *row = &job->osegs->rows[ch][ri];
                    if (row->has_vgmticks_end) {
                        long cand = py_round(plan_position(
                            plan, (double)row->vgmticks_end));
                        if (cand > end)
                            end = cand;
                    }
                }
            for (ch = 9; ch <= 13; ch++)
                for (ri = 0; ri < proxies.n[ch]; ri++) {
                    long cand = proxies.rows[ch][ri].tick_start + minimum;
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
                if (!rendered)
                    break;
                rhythm_text = rhythm_optimize(rendered, 0);
                free(rendered);
            }
            if (!rhythm_text)
                break;
            fprintf(stderr, "norm: timeline checks\n");
            if (!text_timeline_equal(melody, expanded))
                break;
            compacted = compact_melody(melody);
            if (!compacted || !melodic_timeline_equal(compacted, melody))
                break;
            {
                StrBuf out;
                sb_init(&out);
                sb_puts(&out, compacted);
                sb_puts(&out, rhythm_text);
                new_opll = sb_steal(&out);
            }
            fprintf(stderr, "norm: retime controls psg=%d scc=%d\n",
                    job->has_psg, job->has_scc);
            if (job->has_psg) {
                new_psg = retime_controls(job->psg_text, plan,
                                          job->psg_segs);
                if (!new_psg)
                    break;
            }
            if (job->has_scc) {
                new_scc = retime_controls(job->scc_text, plan,
                                          job->scc_segs);
                if (!new_scc)
                    break;
            }
            /* All replacements computed: apply them together. */
            free(job->opll_text);
            job->opll_text = new_opll;
            new_opll = NULL;
            if (new_psg) {
                free(job->psg_text);
                job->psg_text = new_psg;
                new_psg = NULL;
            }
            if (new_scc) {
                free(job->scc_text);
                job->scc_text = new_scc;
                new_scc = NULL;
            }
            normalized_tempo = plan->tempo;
        } while (0);
        if (have_proxies)
            retime_proxies_free(&proxies);
        free(melody);
        free(expanded);
        free(compacted);
        free(rhythm_text);
        free(new_opll);
        free(new_psg);
        free(new_scc);
    }
    fprintf(stderr, "pipe: normalized tempo=%ld\n", normalized_tempo);
    /* envelope ties */
    if (software_curves) {
        char *pair[2];
        if (normalized_tempo >= 0)
            return 1;
        pair[0] = job->psg_text;
        pair[1] = job->scc_text;
        if (ties_compensate(pair, 2, 225) != 0)
            return 1;
        job->psg_text = pair[0];
        job->scc_text = pair[1];
    }
    /* merged MML */
    {
    fprintf(stderr, "pipe: ties done\n");
        char *merged = merge_build(job->stem, job->title,
                                   job->opll_mode, job->psg_text,
                                   job->scc_text, job->opll_text,
                                   job->has_psg, job->has_scc,
                                   job->has_opll, normalized_tempo);
        char *enhanced, *formatted, *budgeted;
        if (!merged)
            return -1;
    fprintf(stderr, "pipe: merged ok\n");
        enhanced = merge_enhance_macros(merged);
        free(merged);
        if (!enhanced)
            return -1;
        formatted = merge_format_mml(enhanced);
        free(enhanced);
        budgeted = merge_enforce_budget(formatted, 5500);
        free(formatted);
        job->merged = merge_format_loops(budgeted);
        free(budgeted);
    }
    return 0;
fail:
    counter_free(&counter);
    bank_prepared_free(&prepared[0]);
    bank_prepared_free(&prepared[1]);
    bank_free(&bank);
    return -1;
fail_texts:
    free(texts[0]);
    free(texts[1]);
    job->scc_text = job->psg_text = NULL;
    return -1;
}

/* ---- file writing ---- */

static int write_text_file(const char *outdir, const char *stem,
                           const char *suffix, const char *text)
{
    size_t len = strlen(outdir) + 1 + strlen(stem) + strlen(suffix) + 1;
    char *path = (char *)xmalloc(len);
    FILE *fp;
    int rc = 0;
    snprintf(path, len, "%s/%s%s", outdir, stem, suffix);
    fp = fopen(path, "wb");
    if (!fp) {
        free(path);
        return -1;
    }
    if (fwrite(text, 1, strlen(text), fp) != strlen(text))
        rc = -1;
    fclose(fp);
    free(path);
    return rc;
}

/* ---- entry point ---- */

static int target_run_inner(const uint8_t *data, size_t size,
                            const VgmHeader *header,
                            const char *outdir, const char *stem,
                            int force)
{
    /* The MGSDRV projection gate runs before the pipeline, as
     * inspect_projection does in the Python route: a blocked
     * source writes no MML files. */
    if (projection_gate(data, size, header, force) != 0)
        return 1;

    OpllState opll;
    PsgState psg;
    SccState scc;
    FeedCtx feed;
    VgmStats stats;
    ChipSegSet psg_segs, scc_segs;
    GateSet psg_gates, scc_gates;
    Perf psg_base, scc_base;
    Perf *psg_accepted = NULL, *scc_accepted = NULL;
    SegmentList segs;
    PassList passes;
    OSegSet osegs;
    PatchUpdates updates_ticks, updates_vg;
    TimingMapper mapper;
    Job job;
    char *title;
    int opll_mode = 0;
    long trace_end = 0;
    int have_osegs = 0, have_mapper = 0;
    int rc = 1;
    size_t i;

    memset(&psg_segs, 0, sizeof psg_segs);
    memset(&scc_segs, 0, sizeof scc_segs);
    memset(&psg_gates, 0, sizeof psg_gates);
    memset(&scc_gates, 0, sizeof scc_gates);
    memset(&psg_base, 0, sizeof psg_base);
    memset(&scc_base, 0, sizeof scc_base);
    memset(&segs, 0, sizeof segs);
    memset(&passes, 0, sizeof passes);
    memset(&osegs, 0, sizeof osegs);
    memset(&updates_ticks, 0, sizeof updates_ticks);
    memset(&updates_vg, 0, sizeof updates_vg);
    memset(&mapper, 0, sizeof mapper);
    memset(&job, 0, sizeof job);

    opll_init(&opll, 1);
    psg_init(&psg, 1);
    {
        uint32_t scc_raw = scc_clock_raw(data, header);
        scc_init(&scc, (scc_raw & 0x80000000u) != 0, 1);
        feed.has_k051649 = (scc_raw & 0x3FFFFFFFu) != 0;
    }
    feed.opll = &opll;
    feed.psg = &psg;
    feed.scc = &scc;
    if (vgm_walk_events(data, size, header, feed_event, &feed,
                        &stats) != 0)
        goto done;
    job.has_psg = psg.trace.n > 0;
    job.has_scc = scc.trace.n > 0;
    job.has_opll = opll.trace.count > 0;
    for (i = 0; i < opll.trace.count; i++)
        if (opll.trace.rows[i].ticks > trace_end)
            trace_end = opll.trace.rows[i].ticks;
    job.trace_end = trace_end;

    fprintf(stderr, "stage: segments\n");
    if (psg_build_segments(&psg, 1, NULL, NULL, &psg_segs) != 0)
        goto done;
    if (scc_build_segments(&scc, 1, NULL, NULL, &scc_segs) != 0)
        goto done;
    if (psg_scc_gates(&psg_segs, 0, &psg_gates) != 0)
        goto done;
    if (psg_scc_gates(&scc_segs, 1, &scc_gates) != 0)
        goto done;
    if (perf_analyze(&psg_segs, &psg_gates, 0, &psg_base) != 0)
        goto done;
    if (perf_analyze(&scc_segs, &scc_gates, 1, &scc_base) != 0)
        goto done;
    psg_accepted = perf_clone(&psg_base);
    scc_accepted = perf_clone(&scc_base);
    perf_project_curves(psg_accepted);
    perf_project_curves(scc_accepted);

    /* OPLL segments and mode (mode_from_trace over pass events,
     * as in main.c). */
    if (opll.trace.count > 0 && opll_pass1_compute(&opll) == 0 &&
        pass_build_events(&opll, &passes) == 0) {
        Pass4Info info;
        int enabled = 0, rhythm_used = 0;
        size_t ei;
        for (ei = 0; ei < passes.count; ei++) {
            const PassEvent *ev = &passes.evs[ei];
            if (!ev->vals[P_TYPE] || strcmp(ev->vals[P_TYPE], "rhythm") != 0)
                continue;
            enabled = pass_ev_int(ev, P_IS_RYT) != 0;
            if (enabled && (pass_ev_int(ev, P_BD) || pass_ev_int(ev, P_SD) ||
                            pass_ev_int(ev, P_TOM) || pass_ev_int(ev, P_TC) ||
                            pass_ev_int(ev, P_HH)))
                rhythm_used = 1;
        }
        opll_mode = rhythm_used || enabled;
        pass2_run(&passes);
        pass3_prepare(&passes);
        pass4_run(&passes, &info);
        if (segments_build(&passes, &info, &segs) == 0 &&
            oseg_build(&segs, &osegs) == 0)
            have_osegs = 1;
    }
    if (!have_osegs) {
        /* No OPLL data: empty segment set, the mapper abstains. */
        memset(&osegs, 0, sizeof osegs);
    }
    fprintf(stderr, "stage: osegs have=%d mode=%d\n", have_osegs, opll_mode);
    patch_updates_collect(&opll, 3, &updates_ticks);
    patch_updates_collect(&opll, 7, &updates_vg);
    mapper = choose_timing(&osegs, &updates_vg, 352, 1058);
    have_mapper = 1;

    title = gd3_title(data, size, header, stem);
    job.osegs = &osegs;
    job.updates_ticks = &updates_ticks;
    job.mapper = &mapper;
    job.psg_segs = &psg_segs;
    job.scc_segs = &scc_segs;
    job.opll_mode = opll_mode;
    job.stem = stem;
    job.title = title;
    {
    fprintf(stderr, "stage: mapper plan=%p melody=%p\n", (void*)mapper.plan, (void*)mapper.melody);
        int prc = run_pipeline(&job, psg_accepted, scc_accepted, 1);
        if (prc == 1) {
            /* Envelope-tie fallback on the base performances. */
            if (!curve_timeline_equal(&psg_base, psg_accepted) ||
                !curve_timeline_equal(&scc_base, scc_accepted)) {
                job_clear_outputs(&job);
                free(title);
                goto done;
            }
            job_clear_outputs(&job);
            prc = run_pipeline(&job, &psg_base, &scc_base, 0);
        }
        if (prc != 0) {
            job_clear_outputs(&job);
            free(title);
            goto done;
        }
    }
    rc = 0;
    rc |= write_text_file(outdir, stem, ".psg.target.mml", job.psg_text);
    rc |= write_text_file(outdir, stem, ".scc.target.mml", job.scc_text);
    rc |= write_text_file(outdir, stem, ".opll.target.mml", job.opll_text);
    rc |= write_text_file(outdir, stem, ".mml", job.merged);
    job_clear_outputs(&job);
    free(title);
done:
    if (have_mapper)
        timing_mapper_free(&mapper);
    patch_updates_free(&updates_ticks);
    patch_updates_free(&updates_vg);
    if (have_osegs)
        oseg_free(&osegs);
    segments_free(&segs);
    pass_free(&passes);
    if (psg_accepted) {
        perf_free(psg_accepted);
        free(psg_accepted);
    }
    if (scc_accepted) {
        perf_free(scc_accepted);
        free(scc_accepted);
    }
    perf_free(&psg_base);
    perf_free(&scc_base);
    gates_free(&psg_gates, psg_segs.nch);
    gates_free(&scc_gates, scc_segs.nch);
    chip_segs_free(&psg_segs);
    chip_segs_free(&scc_segs);
    opll_free(&opll);
    psg_free(&psg);
    scc_free(&scc);
    return rc;
}

int target_run(const uint8_t *data, size_t size, const VgmHeader *header,
               const char *outdir, const char *stem, int force)
{
    /* HuC6280 sources are pre-projected in memory first
     * (huc6280_projection.project, as build_plan's prepare does
     * for the file route); the gate and the pipeline then run on
     * the projected VGM, exactly as the Python production route
     * feeds conversion_input to _convert_mgs.  No evidence files
     * are written in this route. */
    NatEvent *events = NULL;
    size_t n_events = 0, i;
    char *err = NULL;
    int has_huc = 0, has_apu = 0;
    if (natdiag_events(data, size, &events, &n_events, &err) != 0) {
        free(err);
        return target_run_inner(data, size, header, outdir, stem,
                                force);
    }
    for (i = 0; i < n_events; i++) {
        if (events[i].command == 0xB9)
            has_huc = 1;
        if (events[i].command == 0xB4)
            has_apu = 1;
    }
    free(events);
    if (!has_huc && has_apu) {
        /* NES APU sources take the same in-memory pre-projection
         * (nesapu_projection.project with no gains, as the HuC
         * branch above). */
        NesapuTrace trace;
        NesapuProjection proj;
        char *etype = NULL, *emsg = NULL;
        VgmHeader proj_header;
        int rc;
        if (nesapu_analyze(data, size, &trace, &err) != 0) {
            fprintf(stderr, "error: NES APU analysis failed: %s\n",
                    err ? err : "unknown");
            free(err);
            return 1;
        }
        if (nesapu_project(data, size, &trace, NULL, 0, &proj,
                           &etype, &emsg) != 0) {
            fprintf(stderr, "error: NES APU projection failed: %s\n",
                    emsg ? emsg : "unknown");
            free(etype);
            free(emsg);
            nesapu_trace_free(&trace);
            return 1;
        }
        nesapu_trace_free(&trace);
        if (vgm_parse_header(proj.vgm, proj.vgm_size, &proj_header)
            != 0) {
            nesapu_projection_free(&proj);
            return 1;
        }
        rc = target_run_inner(proj.vgm, proj.vgm_size, &proj_header,
                              outdir, stem, force);
        nesapu_projection_free(&proj);
        return rc;
    }
    if (!has_huc)
        return target_run_inner(data, size, header, outdir, stem,
                                force);
    {
        HucTraceFull trace;
        HucProjection proj;
        char *etype = NULL, *emsg = NULL;
        VgmHeader proj_header;
        int rc;
        if (huc_analyze(data, size, &trace, &err) != 0) {
            fprintf(stderr, "error: HuC6280 analysis failed: %s\n",
                    err ? err : "unknown");
            free(err);
            return 1;
        }
        if (huc_project(data, size, &trace, &proj, &etype, &emsg)
            != 0) {
            fprintf(stderr, "error: HuC6280 projection failed: %s\n",
                    emsg ? emsg : "unknown");
            free(etype);
            free(emsg);
            huc_trace_free(&trace);
            return 1;
        }
        huc_trace_free(&trace);
        if (vgm_parse_header(proj.vgm, proj.vgm_size, &proj_header)
            != 0) {
            huc_projection_free(&proj);
            return 1;
        }
        rc = target_run_inner(proj.vgm, proj.vgm_size, &proj_header,
                              outdir, stem, force);
        huc_projection_free(&proj);
        return rc;
    }
}
