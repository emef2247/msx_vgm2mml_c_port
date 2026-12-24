/*
 * dbg.c - see dbg.h.  The stage order mirrors vgm2mml.py's main
 * route through build_plan: the native performance first (its
 * failure is recorded, not fatal), then the score guide, then the
 * force gate for non-native sources, then the accepted plan with
 * its MusicalPlan lowering and execution report.  A native
 * profile meets the force gate in main, after build_plan.
 */
#include "dbg.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "accplan.h"
#include "blueprint.h"
#include "bperf.h"
#include "dvgm.h"
#include "force.h"
#include "hucproj.h"
#include "nesaproj.h"
#include "jsondom.h"
#include "legacy.h"
#include "natdiag.h"
#include "natjson.h"
#include "native.h"
#include "planbuild.h"
#include "scoreguide.h"

JVal *jd_to_jv(const JDValue *jd);
JVal *jd_obj_to_jv(const JDValue *jd);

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

/* ---- conversion.json (vgm2mml.py main's report) ---- */

static char *dbg_sprintf(const char *fmt, const char *arg) {
    StrBuf sb;
    sb_init(&sb);
    sb_printf(&sb, fmt, arg);
    return sb_steal(&sb);
}

static char *dbg_join(const char *dir, const char *name) {
    StrBuf sb;
    sb_init(&sb);
    sb_puts(&sb, dir);
    if (dir[0] && dir[strlen(dir) - 1] != '/')
        sb_putc(&sb, '/');
    sb_puts(&sb, name);
    return sb_steal(&sb);
}

static void save_report(const JVal *report, const char *outdir,
                        const char *stem) {
    char *name = dbg_sprintf("%s.conversion.json", stem);
    char *path = dbg_join(outdir, name);
    free(name);
    char *text = jv_dumps(report, 2, 0);
    StrBuf out;
    sb_init(&out);
    sb_puts(&out, text);
    sb_putc(&out, '\n');
    free(text);
    FILE *f = fopen(path, "wb");
    if (f) {
        fwrite(out.buf, 1, out.len, f);
        fclose(f);
    }
    sb_free(&out);
    free(path);
}

static JVal *base_report(const char *vgm_path, int force_flag) {
    JVal *report = jv_object();
    jv_set(report, "status", jv_string("converting"));
    jv_set(report, "target", jv_string("mgs"));
    jv_set(report, "input", jv_string(vgm_path));
    JVal *options = jv_object();
    jv_set(options, "normalize_lengths_requested", jv_bool(0));
    jv_set(options, "blueprint_score_normalize", jv_bool(1));
    jv_set(options, "score_normalize", jv_bool(0));
    jv_set(options, "score_tempo", jv_int(225));
    jv_set(options, "normalization_enabled", jv_bool(1));
    jv_set(options, "normalization_ms_requested", jv_double(8.0));
    jv_set(options, "fm_state_ms_requested", jv_double(24.0));
    jv_set(options, "normalization_ms", jv_double(8.0));
    jv_set(options, "fm_state_ms", jv_double(24.0));
    jv_set(options, "normalization_samples", jv_int(352));
    jv_set(options, "fm_state_samples", jv_int(1058));
    jv_set(options, "normalization_scope",
           jv_string("shared OPLL-anchored target clock; no whole-gate "
                     "omission"));
    jv_set(options, "fm_state_scope",
           jv_string("OPLL melody within accepted normalization only; "
                     "PSG/SCC approximation is independent"));
    jv_set(options, "force", jv_bool(force_flag));
    jv_set(options, "dump_passes", jv_bool(1));
    jv_set(options, "enhance_drums", jv_bool(0));
    jv_set(options, "enhance_rhythm", jv_bool(0));
    jv_set(options, "psg_part", jv_string("all"));
    jv_set(options, "software_volume_curves", jv_bool(1));
    jv_set(options, "score_guided_loops", jv_bool(0));
    jv_set(options, "psg_state_ms", jv_null());
    jv_set(options, "scc_state_ms", jv_null());
    jv_set(options, "curve_volume_error", jv_null());
    jv_set(options, "curve_mean_error", jv_null());
    jv_set(options, "curve_approximation", jv_object());
    jv_set(options, "curve_error_units",
           jv_string("native volume-register levels 0..15; not acoustic "
                     "amplitude"));
    jv_set(options, "curve_approximation_scope",
           jv_string("fixed-tone/fixed-wave volume only; native source "
                     "and score boundaries retained"));
    jv_set(report, "options", options);
    jv_set(report, "output_format", jv_string("both"));
    jv_set(report, "source_segments_unchanged", jv_bool(1));
    return report;
}

/* main's exception tail: status/error_type/detail plus the failed
 * outputs.mml entry (setdefault semantics: outputs may already hold
 * the vgm entry). */
static void fail_report(JVal *report, const char *type,
                        const char *detail, const char *outdir,
                        const char *stem) {
    jv_set(report, "status", jv_string("conversion_failed"));
    jv_set(report, "error_type", jv_string(type));
    jv_set(report, "detail", jv_string(detail));
    JVal *outputs = (JVal *)jv_obj_get(report, "outputs");
    if (!outputs) {
        outputs = jv_object();
        jv_set(report, "outputs", outputs);
    }
    JVal *mml = jv_object();
    jv_set(mml, "status", jv_string("conversion_failed"));
    jv_set(mml, "detail", jv_string(detail));
    jv_set(outputs, "mml", mml);
    save_report(report, outdir, stem);
}

/* Read back the execution.json this run just wrote (its bytes are
 * verified separately); main reads the same values from the
 * execution dict. */
static JVal *read_execution(const char *outdir, const char *stem) {
    char *name = dbg_sprintf("%s.execution.json", stem);
    char *path = dbg_join(outdir, name);
    free(name);
    FILE *f = fopen(path, "rb");
    free(path);
    if (!f) return NULL;
    StrBuf text;
    sb_init(&text);
    char chunk[8192];
    size_t n;
    while ((n = fread(chunk, 1, sizeof chunk, f)) > 0)
        sb_putn(&text, chunk, n);
    fclose(f);
    JDValue *jd = jd_parse(text.buf ? text.buf : "");
    sb_free(&text);
    if (!jd) return NULL;
    JVal *result = jd_obj_to_jv(jd);
    jd_free(jd);
    return result;
}

int debug_run(const uint8_t *data, size_t size, const VgmHeader *header,
              const char *vgm_path, const char *outdir, const char *stem,
              int force, int dump_passes)
{
    ForceResult result;
    NatDiag diag;
    Builder builder;
    JVal *performance = NULL;
    ScoreGuide guide;
    int has_guide = 0;
    char *err = NULL;
    char errbuf[512] = {0};
    int native_failed = 0;
    int rc = 1;
    Plan shared_plan;
    int has_shared = 0;
    Plan legacy_plan;
    int has_legacy_plan = 0;
    PlanMapper legacy_mapper;
    int has_mapper = 0;
    AccPlan acc;
    int has_acc = 0;
    JVal *blueprint_report = NULL;
    JVal *direct_report = NULL;
    JVal *report = base_report(vgm_path, force);
    int report_done = 0;
    save_report(report, outdir, stem);
    memset(&shared_plan, 0, sizeof shared_plan);
    memset(&legacy_plan, 0, sizeof legacy_plan);
    plan_mapper_init(&legacy_mapper);
    memset(&guide, 0, sizeof guide);
    memset(&result, 0, sizeof result);
    /* build_native_performance's analyze_source comes first in
     * the Python route (via _build_native_plan); a malformed
     * stream fails the whole conversion there. */
    if (natdiag_run(data, size, outdir, stem, &diag, &err) != 0) {
        fprintf(stderr, "error: native analysis failed: %s\n",
                err ? err : "unknown");
        fail_report(report, "ValueError", err ? err : "unknown",
                    outdir, stem);
        report_done = 1;
        free(err);
        jv_free(report);
        return 1;
    }
    memset(&builder, 0, sizeof builder);
    if (native_build(data, size, header, &builder, errbuf,
                     sizeof errbuf) != 0) {
        /* _build_native_plan records this as source_error and
         * continues with performance=None. */
        native_failed = 1;
        fprintf(stderr, "warning: native build failed: %s\n", errbuf);
    } else {
        native_dump(&builder, outdir, stem);
        accplan_legacy_run(data, size, header, &diag, outdir, stem);
        if (natjson_write(&builder, &diag, outdir, stem, &performance,
                          &err) != 0) {
            fprintf(stderr, "error: native_music.json failed: %s\n",
                    err ? err : "unknown");
            fail_report(report, "ValueError", err ? err : "unknown",
                        outdir, stem);
            report_done = 1;
            free(err);
            native_builder_free(&builder);
            natdiag_free(&diag);
            jv_free(report);
            return 1;
        }
        if (scoreguide_build(&builder, diag.source_sha256, &guide) == 0) {
            has_guide = 1;
            scoreguide_dump(&guide, outdir, stem);
        }
    }
    /* huc6280_projection.prepare (milestone 11) and, when the
     * source is not HuC6280, nesapu_projection.prepare
     * (milestone 12, with the --nes-balance gains): after the
     * native performance and score guide, before the accepted
     * plan.  On success the projected VGM becomes the conversion
     * input for the accepted plan and the legacy stage; on
     * failure the native stub plan records the error. */
    HucPrepare prep;
    NesapuPrepare nprep;
    NatDiag conv_diag;
    VgmHeader conv_header;
    int projected = 0, prep_blocked = 0;
    char *conv_path = NULL;
    const uint8_t *in_data = data;
    size_t in_size = size;
    const VgmHeader *in_header = header;
    const NatDiag *in_diag = &diag;
    const char *in_path = vgm_path;
    JVal *proj_report = NULL;
    char *proj_err_type = NULL, *proj_err_msg = NULL;
    memset(&prep, 0, sizeof prep);
    memset(&nprep, 0, sizeof nprep);
    memset(&conv_diag, 0, sizeof conv_diag);
    {
        static const double nes_gains[NES_GAIN_COUNT] =
            {1.0, 1.0, 1.0, 1.0, 1.0};
        int prep_rc = huc_prepare(vgm_path, data, size, outdir, stem,
                                  &prep);
        const uint8_t *proj_vgm = NULL;
        size_t proj_vgm_size = 0;
        const char *target_subdir = NULL;
        int active_nes = 0;
        if (prep_rc == 0 && prep.has_huc) {
            proj_vgm = prep.vgm;
            proj_vgm_size = prep.vgm_size;
            proj_report = prep.report;
            target_subdir = "_huc6280_target";
        } else if (prep_rc == 0) {
            int nrc = nesapu_prepare(vgm_path, data, size, outdir,
                                     stem, nes_gains, 1, &nprep);
            active_nes = 1;
            if (nrc == 0 && nprep.has_apu) {
                proj_vgm = nprep.vgm;
                proj_vgm_size = nprep.vgm_size;
                proj_report = nprep.report;
                target_subdir = "_nesapu_target";
            } else if (nrc != 0) {
                prep_blocked = 1;
                if (!nprep.err_type) {
                    nprep.err_type = xstrdup("ValueError");
                    nprep.err_msg = xstrdup(
                        "NES APU analysis failed");
                }
                proj_err_type = nprep.err_type;
                proj_err_msg = nprep.err_msg;
            }
        } else {
            prep_blocked = 1;
            if (!prep.err_type) {
                prep.err_type = xstrdup("ValueError");
                prep.err_msg = xstrdup("HuC6280 analysis failed");
            }
            proj_err_type = prep.err_type;
            proj_err_msg = prep.err_msg;
        }
        if (!prep_blocked && proj_vgm) {
            char *target_dir = dbg_join(outdir, target_subdir);
            char *vgm_name = dbg_sprintf("%s.vgm", stem);
            conv_path = dbg_join(target_dir, vgm_name);
            free(target_dir);
            free(vgm_name);
            if (natdiag_analyze(proj_vgm, proj_vgm_size, &conv_diag,
                                &err) == 0
                && vgm_parse_header(proj_vgm, proj_vgm_size,
                                    &conv_header) == 0) {
                projected = 1;
                in_data = proj_vgm;
                in_size = proj_vgm_size;
                in_header = &conv_header;
                in_diag = &conv_diag;
                in_path = conv_path;
            } else {
                prep_blocked = 1;
                if (active_nes) {
                    if (!nprep.err_type) {
                        nprep.err_type = xstrdup("ValueError");
                        nprep.err_msg = xstrdup(
                            err ? err
                                : "conversion input analysis failed");
                    }
                    proj_err_type = nprep.err_type;
                    proj_err_msg = nprep.err_msg;
                } else {
                    if (!prep.err_type) {
                        prep.err_type = xstrdup("ValueError");
                        prep.err_msg = xstrdup(
                            err ? err
                                : "conversion input analysis failed");
                    }
                    proj_err_type = prep.err_type;
                    proj_err_msg = prep.err_msg;
                }
                free(err);
                err = NULL;
            }
        }
    }
    {
        /* _convert_mgs decides native_profile from the CONVERSION
         * input's inventory (the projected VGM when a projection
         * ran; the WRITE_CHIPS table has no AY/SCC/OPLL entries,
         * so a projection's inventory is normally empty), plus
         * the HuC6280 source-performance clause. */
        int native_profile = in_diag->n_active > 0
            || (projected && prep.has_huc && performance != NULL);
        int gate_blocked = 0;
        const JVal *force_inventory = NULL;
        if (prep_blocked) {
            if (performance) {
                PlanPhase ctx;
                memset(&ctx, 0, sizeof ctx);
                ctx.raw = data;
                ctx.raw_size = size;
                ctx.diag = &diag;
                ctx.input_path = vgm_path;
                ctx.outdir = outdir;
                ctx.stem = stem;
                ctx.native_profile = native_profile;
                ctx.guide = has_guide ? &guide : NULL;
                ctx.performance = performance;
                ctx.plan_out = &shared_plan;
                plan_phase_stub(&ctx, proj_err_type, proj_err_msg);
                rc = 0;
                has_shared = 1;
            } else {
                fail_report(report, proj_err_type, proj_err_msg,
                            outdir, stem);
                report_done = 1;
                rc = 1;
            }
        } else if (!native_profile) {
            /* _convert_mgs inspects the CONVERSION input (the
             * projected VGM when a projection ran), not the
             * original source. */
            if (force_inspect(in_path, in_data, in_size, outdir, stem,
                              force, &result) != 0) {
                goto out;
            }
            gate_blocked = result.blocked;
            force_inventory = result.summary;
        }
        if (prep_blocked) {
            /* handled above: stub plan or failed report */
        } else if (!gate_blocked) {
            if (accplan_run(in_data, in_size, in_header, in_diag,
                            outdir, stem, dump_passes, &acc) != 0) {
                fprintf(stderr, "warning: accepted plan stage failed\n");
                fail_report(report, "ValueError",
                            "accepted plan stage failed", outdir, stem);
                report_done = 1;
            } else {
                PlanPhase ctx;
                char *err_type = NULL, *err_msg = NULL;
                memset(&ctx, 0, sizeof ctx);
                ctx.raw = in_data;
                ctx.raw_size = in_size;
                if (projected) {
                    ctx.orig_raw = data;
                    ctx.orig_size = size;
                    ctx.projection = proj_report;
                    ctx.bindings = proj_report
                        ? jv_obj_get(proj_report, "allocation")
                        : NULL;
                }
                ctx.diag = in_diag;
                ctx.input_path = vgm_path;
                ctx.outdir = outdir;
                ctx.stem = stem;
                ctx.native_profile = native_profile;
                ctx.force_inventory = force_inventory;
                ctx.guide = has_guide ? &guide : NULL;
                ctx.performance = performance;
                ctx.plan_out = &shared_plan;
                ctx.legacy_out = &legacy_plan;
                ctx.mapper_out = &legacy_mapper;
                if (native_failed) {
                    ctx.source_error_type = "ValueError";
                    ctx.source_error = errbuf;
                }
                has_acc = 1;
                if (plan_phase_run(&acc, &ctx, &err_type,
                                   &err_msg) != 0) {
                    if (performance) {
                        /* _build_native_plan retains the native
                         * source with a stub execution plan. */
                        plan_phase_stub(&ctx, err_type, err_msg);
                        rc = 0;
                    } else {
                        fprintf(stderr,
                                "error: accepted plan failed: %s: %s\n",
                                err_type ? err_type : "?",
                                err_msg ? err_msg : "?");
                        fail_report(report,
                                    err_type ? err_type : "ValueError",
                                    err_msg ? err_msg : "",
                                    outdir, stem);
                        report_done = 1;
                        rc = 1;
                    }
                    free(err_type);
                    free(err_msg);
                    if (rc == 0)
                        has_shared = 1;
                } else {
                    rc = 0;
                    has_shared = 1;
                    has_mapper = 1;
                    has_legacy_plan = 1;
                }
            }
        } else {
            /* The gate raised inside _build_accepted_plan; with a
             * retained native performance _build_native_plan
             * publishes the stub instead. */
            if (performance) {
                PlanPhase ctx;
                memset(&ctx, 0, sizeof ctx);
                ctx.raw = data;
                ctx.raw_size = size;
                ctx.diag = &diag;
                ctx.input_path = vgm_path;
                ctx.outdir = outdir;
                ctx.stem = stem;
                ctx.native_profile = native_profile;
                ctx.guide = has_guide ? &guide : NULL;
                ctx.performance = performance;
                ctx.plan_out = &shared_plan;
                plan_phase_stub(&ctx, "MgsProjectionError",
                                result.message ? result.message : "");
                rc = 0;
                has_shared = 1;
            } else {
                fail_report(report, "MgsProjectionError",
                            result.message ? result.message : "",
                            outdir, stem);
                report_done = 1;
                rc = 1;
            }
        }
        JVal *execution = NULL;
        int lowering_failed = 0;
        char *lowering_detail = NULL;
        if (rc == 0 && has_shared) {
            /* build_plan's blueprint publication: score timing
             * view + blueprint bundle, before main's later gates. */
            BPerf *bsource = NULL;
            if (!native_failed) {
                const JVal *loop_v = performance
                    ? jv_obj_get(performance, "song_loop_sample")
                    : NULL;
                int has_loop = loop_v && loop_v->kind == JV_INT;
                bsource = bperf_from_builder(
                    &builder, diag.source_sha256, has_loop,
                    has_loop ? loop_v->integer : 0);
            }
            if (blueprint_stage(&shared_plan, bsource, outdir, stem,
                                &blueprint_report) != 0)
                rc = 1;
            if (bsource) {
                bperf_free(bsource);
                free(bsource);
            }
        }
        if (rc == 0 && has_shared) {
            /* main's direct VGM publication (output_format 'both'):
             * a failure is recorded, not raised. */
            char *etype = NULL, *emsg = NULL;
            const JVal *profile = plan_meta_get(&shared_plan,
                                                "target_profile");
            int native = profile && profile->kind == JV_STRING &&
                         strcmp(profile->text, "native") == 0;
            if (native) {
                if (native_failed || !performance) {
                    etype = xstrdup("ValueError");
                    emsg = xstrdup("Native VGM profile requires "
                                   "source-native musical "
                                   "information");
                } else {
                    direct_report = direct_vgm_write_native(
                        &builder, performance, shared_plan.has_loop,
                        data, size, vgm_path, outdir, stem, &etype,
                        &emsg);
                }
            } else {
                direct_report = direct_vgm_write(
                    &shared_plan, data, size, vgm_path, outdir, stem,
                    &etype, &emsg);
            }
            if (!direct_report) {
                direct_report = jv_object();
                jv_set(direct_report, "status", jv_string("failed"));
                jv_set(direct_report, "error_type",
                       jv_string(etype ? etype : "ValueError"));
                jv_set(direct_report, "detail",
                       jv_string(emsg ? emsg : ""));
                free(etype);
                free(emsg);
            }
        }
        if (rc == 0 && has_shared) {
            /* Assemble main's report section by section. */
            execution = read_execution(outdir, stem);
            const JVal *curve = execution
                ? jv_obj_get(execution, "curve_approximation") : NULL;
            jv_set(report, "curve_approximation",
                   curve ? jv_clone(curve) : jv_object());
            if (blueprint_report)
                jv_set(report, "blueprint", jv_clone(blueprint_report));
            if (projected)
                jv_set(report, "source_projection",
                       jv_clone(proj_report));
            {
                char *mp_name = dbg_sprintf("%s.musical_plan.json", stem);
                char *mp_path = dbg_join(outdir, mp_name);
                free(mp_name);
                jv_set(report, "shared_musical_plan",
                       jv_string(mp_path));
                free(mp_path);
            }
            const JVal *norm = plan_meta_get(&shared_plan,
                                             "normalization");
            if (!norm && execution)
                norm = jv_obj_get(execution, "normalization");
            if (norm)
                jv_set(report, "shared_normalization", jv_clone(norm));
            {
                const JVal *profile = plan_meta_get(&shared_plan,
                                                    "target_profile");
                int is_native = profile && profile->kind == JV_STRING &&
                                !strcmp(profile->text, "native");
                long sustained = 0;
                char **ids = NULL;
                size_t n_ids = 0, cap_ids = 0;
                /* main reads the sustained controls from the
                 * legacy execution plan, not the native stub. */
                const Plan *loss_plan = is_native && has_legacy_plan
                                            ? &legacy_plan
                                            : &shared_plan;
                for (size_t ci = 0; ci < loss_plan->n_controls; ci++) {
                    const PlanControl *c = &loss_plan->controls[ci];
                    if (c->chip && !strcmp(c->chip, "opll") && c->kind &&
                        !strcmp(c->kind, "pitch") && c->n_value >= 3 &&
                        c->value[2] != 0) {
                        sustained++;
                        if (c->unit_id) {
                            size_t k;
                            for (k = 0; k < n_ids; k++)
                                if (!strcmp(ids[k], c->unit_id)) break;
                            if (k == n_ids) {
                                if (n_ids == cap_ids) {
                                    cap_ids = cap_ids ? cap_ids * 2 : 8;
                                    ids = xrealloc(ids, cap_ids *
                                                   sizeof *ids);
                                }
                                ids[n_ids++] = xstrdup(c->unit_id);
                            }
                        }
                    }
                }
                for (size_t a = 1; a < n_ids; a++) {
                    char *t = ids[a];
                    size_t b = a;
                    while (b > 0 && strcmp(ids[b - 1], t) > 0) {
                        ids[b] = ids[b - 1];
                        b--;
                    }
                    ids[b] = t;
                }
                JVal *losses = jv_array();
                if (sustained) {
                    JVal *entry = jv_object();
                    jv_set(entry, "kind",
                           jv_string("opll_sustain_not_encoded_by_mgs_"
                                     "lowering"));
                    jv_set(entry, "inherited", jv_bool(1));
                    jv_set(entry, "state_controls", jv_int(sustained));
                    jv_set(entry, "retained_in_shared_plan",
                           jv_bool(!is_native));
                    jv_set(entry, "retained_in_direct_vgm",
                           jv_bool(!is_native));
                    jv_set(entry, "retained_in_projected_execution",
                           jv_bool(1));
                    jv_set(entry, "reference_basis",
                           jv_string(is_native ? "original_source"
                                               : "accepted_msx_"
                                                 "execution"));
                    JVal *arr = jv_array();
                    for (size_t k = 0; k < n_ids; k++)
                        jv_push(arr, jv_string(ids[k]));
                    jv_set(entry, "unit_ids", arr);
                    jv_push(losses, entry);
                }
                for (size_t k = 0; k < n_ids; k++)
                    free(ids[k]);
                free(ids);
                jv_set(report, "backend_losses", losses);
            }
            if (direct_report)
                jv_set(report, "direct_vgm", jv_clone(direct_report));
            {
                JVal *outputs = jv_object();
                JVal *vgm_out = jv_object();
                const JVal *dstatus = direct_report
                    ? jv_obj_get(direct_report, "status") : NULL;
                if (dstatus && dstatus->kind == JV_STRING &&
                    !strcmp(dstatus->text, "success")) {
                    const JVal *vpath = jv_obj_get(direct_report,
                                                   "vgm");
                    jv_set(vgm_out, "status", jv_string("success"));
                    jv_set(vgm_out, "path",
                           jv_string(vpath && vpath->kind == JV_STRING
                                         ? vpath->text : ""));
                } else {
                    const JVal *dd = direct_report
                        ? jv_obj_get(direct_report, "detail") : NULL;
                    jv_set(vgm_out, "status", jv_string("failed"));
                    jv_set(vgm_out, "detail",
                           jv_string(dd && dd->kind == JV_STRING
                                         ? dd->text : ""));
                }
                jv_set(outputs, "vgm", vgm_out);
                jv_set(report, "outputs", outputs);
            }
            const JVal *mpe = execution
                ? jv_obj_get(execution, "mgs_projection_error") : NULL;
            if (mpe && mpe->kind == JV_OBJECT) {
                const JVal *det = jv_obj_get(mpe, "detail");
                lowering_detail = dbg_sprintf(
                    "MGS execution lowering failed: %s",
                    det && det->kind == JV_STRING ? det->text : "");
                lowering_failed = 1;
            }
        }
        if (lowering_failed && !report_done) {
            fail_report(report, "ValueError", lowering_detail, outdir,
                        stem);
            report_done = 1;
            rc = 1;
        }
        /* Nothing below reads the native builder, the score
         * guide, the native performance document or the source
         * analyses again (the legacy stage works from the raw
         * stream, the accepted plan and the mapper), so release
         * them before the force gate: on a DAC-heavy source the
         * gate's inventory is large, and stacking it on top of
         * the native footprint OOM-killed the debug route
         * (TIMETR01, milestone 13).  The frees are idempotent
         * (natdiag/scoreguide zero their structs; the builder is
         * zeroed here) so the cleanup at out: stays valid. */
        native_builder_free(&builder);
        memset(&builder, 0, sizeof builder);
        if (has_guide) {
            scoreguide_free(&guide);
            has_guide = 0;
        }
        if (performance) {
            jv_free(performance);
            performance = NULL;
        }
        natdiag_free(&diag);
        natdiag_free(&conv_diag);
        if (native_profile && !lowering_failed) {
            /* main's force gate, after build_plan (and after the
             * mgs_projection_error check, which raises first). */
            if (force_inspect(in_path, in_data, in_size, outdir, stem,
                              force, &result) != 0) {
                rc = 1;
                goto out;
            }
            if (result.blocked) {
                if (!report_done) {
                    fail_report(report, "MgsProjectionError",
                                result.message ? result.message : "",
                                outdir, stem);
                    report_done = 1;
                }
                rc = 1;
            }
        }
        if (rc == 0 && has_shared && !report_done) {
            /* report['force'], then the success tail.  The
             * normalization / volume_curve_target entries are
             * _convert_mgs products and join with that stage. */
            JVal *force_rec = jv_object();
            const JVal *fsum = NULL;
            jv_set(force_rec, "enabled", jv_bool(force));
            if (native_profile)
                fsum = result.summary;
            else if (execution)
                fsum = jv_obj_get(execution, "force");
            const JVal *oc = fsum ? jv_obj_get(fsum, "omission_count")
                                  : NULL;
            const JVal *cp = fsum ? jv_obj_get(fsum, "csv_path") : NULL;
            jv_set(force_rec, "omission_count",
                   jv_int(oc && oc->kind == JV_INT ? oc->integer : 0));
            jv_set(force_rec, "csv_path",
                   jv_string(cp && cp->kind == JV_STRING ? cp->text
                                                          : ""));
            jv_set(report, "force", force_rec);
            /* _convert_mgs (the legacy stage): on failure main's
             * exception tail replaces the success entries. */
            {
                LegacyResult lres;
                legacy_convert(in_data, in_size, in_header, outdir,
                               stem, &acc,
                               has_shared ? &shared_plan : NULL,
                               has_mapper ? &legacy_mapper : NULL,
                               dump_passes, &lres);
                if (lres.failed) {
                    fail_report(report,
                                lres.error_type ? lres.error_type
                                                : "ValueError",
                                lres.detail ? lres.detail : "",
                                outdir, stem);
                    report_done = 1;
                    rc = 1;
                    legacy_result_free(&lres);
                    goto legacy_done;
                }
                if (lres.normalization)
                    jv_set(report, "normalization",
                           jv_clone(lres.normalization));
                if (lres.volume_curve_target)
                    jv_set(report, "volume_curve_target",
                           jv_clone(lres.volume_curve_target));
                legacy_result_free(&lres);
            }
            {
            char *mml_name = dbg_sprintf("%s.mml", stem);
            char *mml_path = dbg_join(outdir, mml_name);
            free(mml_name);
            JVal *outputs = (JVal *)jv_obj_get(report, "outputs");
            JVal *mml_out = jv_object();
            jv_set(mml_out, "status", jv_string("success"));
            jv_set(mml_out, "path", jv_string(mml_path));
            jv_set(mml_out, "song_loop",
                   jv_string("finite score; loop selection applies to "
                             "direct VGM"));
            if (outputs)
                jv_set(outputs, "mml", mml_out);
            else
                jv_free(mml_out);
            const JVal *dstatus = direct_report
                ? jv_obj_get(direct_report, "status") : NULL;
            int direct_failed = !dstatus ||
                dstatus->kind != JV_STRING ||
                strcmp(dstatus->text, "success") != 0;
            jv_set(report, "status",
                   jv_string(direct_failed ? "partial_failure"
                                           : "success"));
            jv_set(report, "mml", jv_string(mml_path));
            jv_set(report, "mml_generated", jv_bool(1));
            if (direct_failed)
                jv_set(report, "detail",
                       jv_string("MML generated; requested reference "
                                 "VGM failed"));
            free(mml_path);
            save_report(report, outdir, stem);
            report_done = 1;
            }
        legacy_done:
        if (execution)
            jv_free(execution);
        free(lowering_detail);
        }
    }
out:
    huc_prepare_free(&prep);
    nesapu_prepare_free(&nprep);
    natdiag_free(&conv_diag);
    free(conv_path);
    if (has_mapper)
        plan_mapper_free(&legacy_mapper);
    if (has_acc)
        accplan_free(&acc);
    if (report)
        jv_free(report);
    if (direct_report)
        jv_free(direct_report);
    if (blueprint_report)
        jv_free(blueprint_report);
    if (has_shared)
        plan_free(&shared_plan);
    if (has_legacy_plan)
        plan_free(&legacy_plan);
    if (result.summary)
        jv_free(result.summary);
    free(result.message);
    if (performance)
        jv_free(performance);
    if (has_guide)
        scoreguide_free(&guide);
    native_builder_free(&builder);
    natdiag_free(&diag);
    return rc;
}
