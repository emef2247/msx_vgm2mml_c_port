/*
 * accplan.c - see accplan.h.
 *
 * The tracker feed mirrors py/vgm_reader.py's parse_vgm dispatch
 * (the same one main.c uses for the export route): PSG on 0xA0,
 * OPLL on 0x51, SCC on 0xD2 when the header declares a K051649
 * clock.  All eight trace/log CSVs are written unconditionally,
 * as parse_vgm writes them.
 */
#include "accplan.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "csvw.h"
#include "natopm.h"
#include "opll.h"
#include "pass.h"
#include "perfdump.h"

typedef struct {
    OpllState *opll;
    PsgState  *psg;
    SccState  *scc;
    int        has_k051649;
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

static uint32_t scc_clock_raw(const uint8_t *data, const VgmHeader *header)
{
    if (header->version < 0x161 || header->data_start < 0xA0)
        return 0;
    return (uint32_t)data[0x9C] | ((uint32_t)data[0x9D] << 8) |
           ((uint32_t)data[0x9E] << 16) | ((uint32_t)data[0x9F] << 24);
}

static int write_opll_csv(const char *outdir, const char *stem,
                          const char *suffix,
                          int (*writer)(FILE *, const OpllState *),
                          const OpllState *opll)
{
    char name[1024], path[1200];
    FILE *fp;
    int rc;
    snprintf(name, sizeof name, "%s%s", stem, suffix);
    csvw_join(path, sizeof path, outdir, name);
    fp = fopen(path, "wb");
    if (!fp) return -1;
    rc = writer(fp, opll);
    fclose(fp);
    return rc;
}

static int write_psg_csv(const char *outdir, const char *stem,
                         const char *suffix,
                         int (*writer)(FILE *, const PsgState *),
                         const PsgState *psg)
{
    char name[1024], path[1200];
    FILE *fp;
    int rc;
    snprintf(name, sizeof name, "%s%s", stem, suffix);
    csvw_join(path, sizeof path, outdir, name);
    fp = fopen(path, "wb");
    if (!fp) return -1;
    rc = writer(fp, psg);
    fclose(fp);
    return rc;
}

static int write_scc_csv(const char *outdir, const char *stem,
                         const char *suffix,
                         int (*writer)(FILE *, const SccState *),
                         const SccState *scc)
{
    char name[1024], path[1200];
    FILE *fp;
    int rc;
    snprintf(name, sizeof name, "%s%s", stem, suffix);
    csvw_join(path, sizeof path, outdir, name);
    fp = fopen(path, "wb");
    if (!fp) return -1;
    rc = writer(fp, scc);
    fclose(fp);
    return rc;
}

/* <stem>.vgm.timing.csv: source_times keyed by address, in
 * first-appearance order, each row the last event at its address. */
static int write_timing_csv(const NatDiag *diag, const char *outdir,
                            const char *stem)
{
    char name[1024], path[1200];
    FILE *fp;
    size_t n = 0, i;
    size_t *table;
    size_t *order;
    const NatEvent **last;
    size_t tcap = 16;

    while (tcap < 2 * (diag->n_events + 1))
        tcap *= 2;
    table = (size_t *)xmalloc(tcap * sizeof *table);
    memset(table, 0, tcap * sizeof *table);
    order = (size_t *)xmalloc((diag->n_events + 1) * sizeof *order);
    last = (const NatEvent **)xmalloc((diag->n_events + 1) * sizeof *last);
    for (i = 0; i < diag->n_events; i++) {
        const NatEvent *ev = &diag->events[i];
        size_t h = (ev->address * 2654435761u) & (tcap - 1);
        while (table[h] && order[table[h] - 1] != ev->address)
            h = (h + 1) & (tcap - 1);
        if (!table[h]) {
            order[n] = ev->address;
            table[h] = n + 1;
            n++;
        }
        last[table[h] - 1] = ev;
    }
    snprintf(name, sizeof name, "%s.vgm.timing.csv", stem);
    csvw_join(path, sizeof path, outdir, name);
    fp = fopen(path, "wb");
    if (!fp) {
        free(table); free(order); free(last);
        return -1;
    }
    csvw_field(fp, "address", 1);
    csvw_field(fp, "command", 0);
    csvw_field(fp, "vgmticks", 0);
    csvw_field(fp, "wait_samples", 0);
    csvw_endl(fp);
    for (i = 0; i < n; i++) {
        const NatEvent *ev = last[i];
        csvw_int(fp, (long long)ev->address, 1);
        csvw_int(fp, ev->command, 0);
        csvw_int(fp, (long long)ev->vgmticks, 0);
        csvw_int(fp, ev->wait, 0);
        csvw_endl(fp);
    }
    fclose(fp);
    free(table);
    free(order);
    free(last);
    return 0;
}

/* <stem>.vgm.loop.csv: dump_loop_metadata over the
 * read_loop_metadata dict. */
static const JVal *jv_obj_get(const JVal *obj, const char *key)
{
    size_t i;
    if (!obj || obj->kind != JV_OBJECT)
        return NULL;
    for (i = 0; i < obj->on; i++)
        if (strcmp(obj->keys[i], key) == 0)
            return obj->vals[i];
    return NULL;
}

static int write_loop_csv(const NatDiag *diag, const char *outdir,
                          const char *stem)
{
    char name[1024], path[1200];
    FILE *fp;
    /* natdiag_run moves the loop dict into the analysis report. */
    const JVal *loop = diag->loop ? diag->loop
                                  : jv_obj_get(diag->report, "loop");
    size_t i;
    if (!loop || loop->kind != JV_OBJECT)
        return -1;
    snprintf(name, sizeof name, "%s.vgm.loop.csv", stem);
    csvw_join(path, sizeof path, outdir, name);
    fp = fopen(path, "wb");
    if (!fp) return -1;
    for (i = 0; i < loop->on; i++)
        csvw_field(fp, loop->keys[i], i == 0);
    csvw_endl(fp);
    for (i = 0; i < loop->on; i++) {
        const JVal *v = loop->vals[i];
        switch (v->kind) {
        case JV_INT:
            csvw_int(fp, v->integer, i == 0);
            break;
        case JV_DOUBLE:
            csvw_double(fp, v->number, i == 0);
            break;
        case JV_STRING:
            csvw_field(fp, v->text, i == 0);
            break;
        case JV_BOOL:
            csvw_field(fp, v->boolean ? "True" : "False", i == 0);
            break;
        default:
            csvw_field(fp, "", i == 0);
            break;
        }
    }
    csvw_endl(fp);
    fclose(fp);
    return 0;
}

/* <stem>_trace.opm_regs.csv: parse_vgm's _OpmTrace, written when
 * the header declares an OPM clock.  Rows are the 0x54/0xA4 writes
 * in stream order. */
static int write_opm_trace_csv(const uint8_t *data, size_t size,
                               const VgmHeader *header,
                               const NatDiag *diag, const char *outdir,
                               const char *stem)
{
    uint32_t version = header->version;
    size_t clock_offset = version >= 0x110 ? 0x30 : 0x10;
    uint32_t clock_raw = 0;
    uint32_t clock_hz;
    int dual_chip;
    const char *chip_type;
    char name[1024], path[1200];
    FILE *fp;
    size_t i;
    if (clock_offset + 4 <= size)
        clock_raw = (uint32_t)data[clock_offset] |
                    ((uint32_t)data[clock_offset + 1] << 8) |
                    ((uint32_t)data[clock_offset + 2] << 16) |
                    ((uint32_t)data[clock_offset + 3] << 24);
    clock_hz = clock_raw & 0x3FFFFFFFu;
    if (!clock_hz)
        return 0;
    dual_chip = version >= 0x151 && (clock_raw & 0x40000000u);
    chip_type = (version >= 0x151 && (clock_raw & 0x80000000u))
                    ? "YM2164"
                    : "YM2151";
    snprintf(name, sizeof name, "%s_trace.opm_regs.csv", stem);
    csvw_join(path, sizeof path, outdir, name);
    fp = fopen(path, "wb");
    if (!fp)
        return -1;
    {
        static const char *fields[] = {
            "event_id", "address", "command", "vgmticks", "time",
            "chip_instance", "chip_type", "clock_hz", "clock_raw",
            "register", "data", "ch", "register_scope"
        };
        size_t f;
        for (f = 0; f < sizeof fields / sizeof *fields; f++)
            csvw_field(fp, fields[f], f == 0);
        csvw_endl(fp);
    }
    for (i = 0; i < diag->n_events; i++) {
        const NatEvent *ev = &diag->events[i];
        int instance, reg, data_byte, ch;
        const char *scope;
        if (ev->command != 0x54 && ev->command != 0xA4)
            continue;
        instance = ev->command == 0xA4;
        if (instance && !dual_chip)
            continue;
        reg = data[ev->address + 1];
        data_byte = data[ev->address + 2];
        ch = natopm_register_channel(reg, data_byte);
        scope = ch < 0 ? "shared"
                       : reg == 8 ? "key"
                       : reg == 15 ? "noise"
                       : reg < 64 ? "channel"
                                  : "operator";
        csvw_int(fp, (long long)i, 1);
        csvw_int(fp, (long long)ev->address, 0);
        csvw_int(fp, ev->command, 0);
        csvw_int(fp, (long long)ev->vgmticks, 0);
        csvw_double(fp, (double)ev->vgmticks / 44100.0, 0);
        csvw_int(fp, instance, 0);
        csvw_field(fp, chip_type, 0);
        csvw_int(fp, (long long)clock_hz, 0);
        csvw_int(fp, (long long)clock_raw, 0);
        csvw_int(fp, reg, 0);
        csvw_int(fp, data_byte, 0);
        if (ch < 0)
            csvw_field(fp, "", 0);
        else
            csvw_int(fp, ch, 0);
        csvw_field(fp, scope, 0);
        csvw_endl(fp);
    }
    fclose(fp);
    return 0;
}

int accplan_run(const uint8_t *data, size_t size, const VgmHeader *header,
                const NatDiag *diag, const char *outdir, const char *stem,
                int dump_passes, AccPlan *out)
{
    OpllState opll;
    PsgState psg;
    SccState scc;
    FeedCtx feed;
    VgmStats stats;
    uint32_t scc_raw = scc_clock_raw(data, header);
    int rc = 0;

    memset(out, 0, sizeof *out);
    memset(&stats, 0, sizeof stats);
    opll_init(&opll, 1);
    psg_init(&psg, 1);
    scc_init(&scc, (scc_raw & 0x80000000u) != 0, 1);
    feed.opll = &opll;
    feed.psg = &psg;
    feed.scc = &scc;
    feed.has_k051649 = (scc_raw & 0x3FFFFFFFu) != 0;
    if (vgm_walk_events(data, size, header, feed_event, &feed,
                        &stats) != 0) {
        opll_free(&opll);
        psg_free(&psg);
        scc_free(&scc);
        return -1;
    }
    rc |= write_opll_csv(outdir, stem, "_trace.opll.csv",
                         opll_output_trace_csv, &opll);
    rc |= write_opll_csv(outdir, stem, "_trace.opll_regs.csv",
                         opll_output_regs_csv, &opll);
    rc |= write_opll_csv(outdir, stem, "_trace.opll_voice.csv",
                         opll_output_voice_csv, &opll);
    rc |= write_opll_csv(outdir, stem, "_log.opll.csv",
                         opll_output_log_csv, &opll);
    rc |= write_psg_csv(outdir, stem, "_log.psg.csv",
                        psg_output_log_csv, &psg);
    rc |= write_psg_csv(outdir, stem, "_trace.psg.csv",
                        psg_output_trace_csv, &psg);
    rc |= write_scc_csv(outdir, stem, "_log.scc.csv",
                        scc_output_log_csv, &scc);
    rc |= write_scc_csv(outdir, stem, "_trace.scc.csv",
                        scc_output_trace_csv, &scc);
    rc |= write_timing_csv(diag, outdir, stem);
    rc |= write_loop_csv(diag, outdir, stem);
    rc |= write_opm_trace_csv(data, size, header, diag, outdir, stem);

    rc |= psg_build_segments(&psg, 1, dump_passes ? outdir : NULL, stem,
                             &out->psg_segs);
    rc |= scc_build_segments(&scc, 1, dump_passes ? outdir : NULL, stem,
                             &out->scc_segs);

    /* OPLL segments and their native dump.  An empty trace still
     * produces the header-only dump, as _build_segments does. */
    {
        int built = 0;
        if (opll_pass1_compute(&opll) == 0) {
            PassList passes;
            if (pass_build_events(&opll, &passes) == 0) {
                Pass4Info info;
                pass2_run(&passes);
                pass3_prepare(&passes);
                pass4_run(&passes, &info);
                if (segments_build(&passes, &info, &out->opll_segs) == 0)
                    built = 1;
                pass_free(&passes);
            }
        }
        if (!built)
            memset(&out->opll_segs, 0, sizeof out->opll_segs);
        out->has_opll_segs = 1;
        {
            char name[1024], path[1200];
            FILE *fp;
            snprintf(name, sizeof name, "%s.opll.native.segments.csv",
                     stem);
            csvw_join(path, sizeof path, outdir, name);
            fp = fopen(path, "wb");
            if (fp) {
                rc |= segments_write_csv(fp, &out->opll_segs);
                fclose(fp);
            } else {
                rc = -1;
            }
        }
    }

    if (out->has_opll_segs) {
        oseg_build(&out->opll_segs, &out->opll_osegs);
        patch_updates_collect(&opll, 3, &out->opll_updates_ticks);
        patch_updates_collect(&opll, 7, &out->opll_updates_vg);
    }
    rc |= psg_scc_gates(&out->psg_segs, 0, &out->psg_gates);
    rc |= psg_scc_gates(&out->scc_segs, 1, &out->scc_gates);
    out->native_psg = (Perf *)xmalloc(sizeof(Perf));
    out->native_scc = (Perf *)xmalloc(sizeof(Perf));
    memset(out->native_psg, 0, sizeof(Perf));
    memset(out->native_scc, 0, sizeof(Perf));
    rc |= perf_analyze(&out->psg_segs, &out->psg_gates, 0, out->native_psg);
    rc |= perf_analyze(&out->scc_segs, &out->scc_gates, 1, out->native_scc);
    rc |= perfdump_dump(outdir, stem, "native", out->native_psg,
                        &out->psg_gates);
    rc |= perfdump_dump(outdir, stem, "native", out->native_scc,
                        &out->scc_gates);
    {
        Curves curves;
        Perf *projected = NULL;
        if (curves_project(out->native_psg, &projected, &curves) == 0) {
            rc |= curves_dump(&curves, out->native_psg, projected,
                              outdir, stem, dump_passes);
            out->accepted_psg = projected;
            curves_free(&curves);
        }
    }
    {
        Curves curves;
        Perf *projected = NULL;
        if (curves_project(out->native_scc, &projected, &curves) == 0) {
            rc |= curves_dump(&curves, out->native_scc, projected,
                              outdir, stem, dump_passes);
            out->accepted_scc = projected;
            curves_free(&curves);
        }
    }
    if (out->accepted_psg)
        rc |= perfdump_dump(outdir, stem, "accepted", out->accepted_psg,
                            &out->psg_gates);
    if (out->accepted_scc)
        rc |= perfdump_dump(outdir, stem, "accepted", out->accepted_scc,
                            &out->scc_gates);

    /* Retain the OPLL state for the legacy MML stage. */
    out->opll_state = opll;
    out->has_opll_state = 1;
    memset(&opll, 0, sizeof opll);
    psg_free(&psg);
    scc_free(&scc);
    return rc;
}

int accplan_legacy_run(const uint8_t *data, size_t size,
                       const VgmHeader *header, const NatDiag *diag,
                       const char *outdir, const char *stem)
{
    size_t i;
    int applies = 0;
    char folder[1200], name[1024], path[1400];
    OpllState opll;
    PsgState psg;
    SccState scc;
    FeedCtx feed;
    VgmStats stats;
    uint32_t scc_raw;
    ChipSegSet psg_segs, scc_segs;
    int rc = 0;
    for (i = 0; i < diag->n_events; i++)
        if (diag->events[i].command == 0xA0 ||
            diag->events[i].command == 0xD2 ||
            diag->events[i].command == 0x51)
            applies = 1;
    if (!applies)
        return 1;
    csvw_join(folder, sizeof folder, outdir, "native_legacy");
    mkdir(folder, 0777);
    snprintf(name, sizeof name, "%s.source.vgm", stem);
    csvw_join(path, sizeof path, folder, name);
    {
        FILE *fp = fopen(path, "wb");
        if (!fp)
            return -1;
        fwrite(data, 1, size, fp);
        fclose(fp);
    }
    memset(&stats, 0, sizeof stats);
    opll_init(&opll, 1);
    psg_init(&psg, 1);
    scc_raw = scc_clock_raw(data, header);
    scc_init(&scc, (scc_raw & 0x80000000u) != 0, 1);
    feed.opll = &opll;
    feed.psg = &psg;
    feed.scc = &scc;
    feed.has_k051649 = (scc_raw & 0x3FFFFFFFu) != 0;
    if (vgm_walk_events(data, size, header, feed_event, &feed,
                        &stats) != 0) {
        opll_free(&opll);
        psg_free(&psg);
        scc_free(&scc);
        return -1;
    }
    {
        char source_stem[1024];
        snprintf(source_stem, sizeof source_stem, "%s.source", stem);
        rc |= write_opll_csv(folder, source_stem, "_trace.opll.csv",
                             opll_output_trace_csv, &opll);
        rc |= write_opll_csv(folder, source_stem, "_trace.opll_regs.csv",
                             opll_output_regs_csv, &opll);
        rc |= write_opll_csv(folder, source_stem, "_trace.opll_voice.csv",
                             opll_output_voice_csv, &opll);
        rc |= write_opll_csv(folder, source_stem, "_log.opll.csv",
                             opll_output_log_csv, &opll);
        rc |= write_psg_csv(folder, source_stem, "_log.psg.csv",
                            psg_output_log_csv, &psg);
        rc |= write_psg_csv(folder, source_stem, "_trace.psg.csv",
                            psg_output_trace_csv, &psg);
        rc |= write_scc_csv(folder, source_stem, "_log.scc.csv",
                            scc_output_log_csv, &scc);
        rc |= write_scc_csv(folder, source_stem, "_trace.scc.csv",
                            scc_output_trace_csv, &scc);
        rc |= write_timing_csv(diag, folder, source_stem);
        rc |= write_opm_trace_csv(data, size, header, diag, folder,
                                  source_stem);
    }
    memset(&psg_segs, 0, sizeof psg_segs);
    memset(&scc_segs, 0, sizeof scc_segs);
    rc |= psg_build_segments(&psg, 1, folder, stem, &psg_segs);
    rc |= scc_build_segments(&scc, 1, folder, stem, &scc_segs);
    chip_segs_free(&psg_segs);
    chip_segs_free(&scc_segs);
    opll_free(&opll);
    psg_free(&psg);
    scc_free(&scc);
    return rc;
}

void accplan_free(AccPlan *plan)
{
    chip_segs_free(&plan->psg_segs);
    chip_segs_free(&plan->scc_segs);
    gates_free(&plan->psg_gates, plan->psg_segs.nch);
    gates_free(&plan->scc_gates, plan->scc_segs.nch);
    if (plan->native_psg) {
        perf_free(plan->native_psg);
        free(plan->native_psg);
    }
    if (plan->native_scc) {
        perf_free(plan->native_scc);
        free(plan->native_scc);
    }
    if (plan->accepted_psg) {
        perf_free(plan->accepted_psg);
        free(plan->accepted_psg);
    }
    if (plan->accepted_scc) {
        perf_free(plan->accepted_scc);
        free(plan->accepted_scc);
    }
    if (plan->has_opll_segs) {
        segments_free(&plan->opll_segs);
        oseg_free(&plan->opll_osegs);
        patch_updates_free(&plan->opll_updates_ticks);
        patch_updates_free(&plan->opll_updates_vg);
    }
    if (plan->has_opll_state)
        opll_free(&plan->opll_state);
    memset(plan, 0, sizeof *plan);
}
