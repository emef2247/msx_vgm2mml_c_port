/*
 * msx_vgm2mml - C port of msx_vgm2mml, developed alongside the Python
 * implementation.
 *
 * Milestone 1: read a VGM file and report its header fields and
 * stream statistics.
 * Milestone 2: with an output directory, reconstruct the YM2413
 * chip state and write the OPLL trace CSVs and the pass1 dump,
 * mirroring py/vgm_reader.py and py/segment_utils.py.
 * Milestone 3: the pass3 and pass4 dumps and the segment dump,
 * mirroring py/opll.py's _build_segments.
 * Milestone 4: the shared musical representation for OPLL
 * sources - the *.native_music.*.csv dumps of
 * py/native_source_music.py / py/native_music.py. A source the
 * C native stage does not decode yet only skips this stage.
 * Milestone 5: the PSG/SCC traces, passes and segments
 * (py/psg.py / py/scc.py), the legacy PSG/SCC gate construction
 * folded into the native dumps (py/psg_scc_performance.py), and
 * the per-chip compress MML files (py/opll_mml.py /
 * py/psg_mml.py / py/scc_mml.py).
 *
 * Usage: msx_vgm2mml <file.vgm|directory> [--outdir <dir>]
 *        [--vgm-variants] [--force]
 *
 * A directory input is processed recursively, mirroring
 * scripts/export_mgs.py (see run_directory below).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <dirent.h>
#include <limits.h>
#include <sys/stat.h>

#include "dbg.h"
#include "mml.h"
#include "native.h"
#include "opll.h"
#include "pass.h"
#include "psgscc.h"
#include "segment.h"
#include "target.h"
#include "variants.h"
#include "gzload.h"
#include "vgm.h"

static void print_offset_field(const char *label, uint32_t raw,
                               uint32_t base)
{
    if (raw)
        printf("%-16s 0x%X (absolute 0x%zX)\n", label, raw,
               (size_t)base + raw);
    else
        printf("%-16s 0 (none)\n", label);
}

/* Feed chip writes from the event walk into the chip trackers,
 * counting stream statistics the same way vgm_walk() does. The
 * dispatch mirrors py/vgm_reader.parse_vgm: PSG on 0xA0, OPLL on
 * 0x51, SCC on 0xD2 only when the header declares a K051649 clock. */
typedef struct {
    OpllState *opll;
    PsgState  *psg;
    SccState  *scc;
    int        has_k051649;
    VgmStats  *stats;
} FeedCtx;

static void feed_event(void *ctx, size_t offset, uint8_t cmd,
                       uint64_t vgmticks, const uint8_t *bytes)
{
    FeedCtx *feed = (FeedCtx *)ctx;
    (void)offset;
    if (cmd == 0x51) {
        feed->stats->ym2413_writes++;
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
    } else if (cmd != 0x66 && cmd != 0x61 && cmd != 0x62 && cmd != 0x63 &&
               !(cmd >= 0x70 && cmd <= 0x8F)) {
        feed->stats->other_commands++;
    }
}

/* "<dir>/<stem><suffix>", malloc'd. */
static char *out_path(const char *dir, const char *stem,
                      const char *suffix)
{
    size_t len = strlen(dir) + 1 + strlen(stem) + strlen(suffix) + 1;
    char *path = (char *)malloc(len);
    snprintf(path, len, "%s/%s%s", dir, stem, suffix);
    return path;
}

static int write_csv(const char *dir, const char *stem,
                     const char *suffix,
                     int (*writer)(FILE *, const OpllState *),
                     const OpllState *opll)
{
    char *path = out_path(dir, stem, suffix);
    FILE *fp = fopen(path, "wb");
    int rc;
    if (!fp) {
        fprintf(stderr, "error: cannot write %s\n", path);
        free(path);
        return -1;
    }
    rc = writer(fp, opll);
    fclose(fp);
    if (rc != 0)
        fprintf(stderr, "error: failed writing %s\n", path);
    else
        printf("Wrote:           %s\n", path);
    free(path);
    return rc;
}

static int write_psg_csv(const char *dir, const char *stem,
                         const char *suffix,
                         int (*writer)(FILE *, const PsgState *),
                         const PsgState *psg)
{
    char *path = out_path(dir, stem, suffix);
    FILE *fp = fopen(path, "wb");
    int rc;
    if (!fp) {
        fprintf(stderr, "error: cannot write %s\n", path);
        free(path);
        return -1;
    }
    rc = writer(fp, psg);
    fclose(fp);
    if (rc != 0)
        fprintf(stderr, "error: failed writing %s\n", path);
    else
        printf("Wrote:           %s\n", path);
    free(path);
    return rc;
}

static int write_scc_csv(const char *dir, const char *stem,
                         const char *suffix,
                         int (*writer)(FILE *, const SccState *),
                         const SccState *scc)
{
    char *path = out_path(dir, stem, suffix);
    FILE *fp = fopen(path, "wb");
    int rc;
    if (!fp) {
        fprintf(stderr, "error: cannot write %s\n", path);
        free(path);
        return -1;
    }
    rc = writer(fp, scc);
    fclose(fp);
    if (rc != 0)
        fprintf(stderr, "error: failed writing %s\n", path);
    else
        printf("Wrote:           %s\n", path);
    free(path);
    return rc;
}

/* py/vgm_io.read_vgm_header's scc_clock_raw field (0x9C, since
 * version 0x161, bounded by data_start). */
static uint32_t scc_clock_raw(const uint8_t *data,
                              const VgmHeader *header)
{
    if (header->version < 0x161 || header->data_start < 0xA0)
        return 0;
    return (uint32_t)data[0x9C] | ((uint32_t)data[0x9D] << 8) |
           ((uint32_t)data[0x9E] << 16) | ((uint32_t)data[0x9F] << 24);
}

/* Write a pass dump; an empty event list writes no file at all,
 * mirroring the *_dump_csv early return. */
static int write_pass_dump(const char *dir, const char *stem,
                           const char *suffix, const PassList *list)
{
    char *path;
    FILE *fp;
    int rc;
    if (list->count == 0)
        return 0;
    path = out_path(dir, stem, suffix);
    fp = fopen(path, "wb");
    if (!fp) {
        fprintf(stderr, "error: cannot write %s\n", path);
        free(path);
        return -1;
    }
    rc = pass_write_csv(fp, list);
    fclose(fp);
    if (rc != 0)
        fprintf(stderr, "error: failed writing %s\n", path);
    else
        printf("Wrote:           %s\n", path);
    free(path);
    return rc;
}

static int write_segments(const char *dir, const char *stem,
                          const SegmentList *segs)
{
    char *path = out_path(dir, stem, "_trace.opll.segments.csv");
    FILE *fp = fopen(path, "wb");
    int rc;
    if (!fp) {
        fprintf(stderr, "error: cannot write %s\n", path);
        free(path);
        return -1;
    }
    rc = segments_write_csv(fp, segs);
    fclose(fp);
    if (rc != 0)
        fprintf(stderr, "error: failed writing %s\n", path);
    else
        printf("Wrote:           %s\n", path);
    free(path);
    return rc;
}

static int write_pass1(const char *dir, const char *stem,
                       const OpllState *opll)
{
    char *path = out_path(dir, stem, "_trace.opll.pass1.csv");
    FILE *fp = fopen(path, "wb");
    int rc;
    if (!fp) {
        fprintf(stderr, "error: cannot write %s\n", path);
        free(path);
        return -1;
    }
    rc = opll_output_pass1_csv(fp, opll);
    fclose(fp);
    if (rc != 0)
        fprintf(stderr, "error: failed writing %s\n", path);
    else
        printf("Wrote:           %s\n", path);
    free(path);
    return rc;
}

/* File stem: basename without its last extension. */
static void make_stem(const char *path, char *stem, size_t stem_size)
{
    const char *base = strrchr(path, '/');
    const char *dot;
    size_t len;
    base = base ? base + 1 : path;
    dot = strrchr(base, '.');
    len = dot ? (size_t)(dot - base) : strlen(base);
    if (len >= stem_size)
        len = stem_size - 1;
    memcpy(stem, base, len);
    stem[len] = '\0';
}

/* The command line mirrors the Python entry points
 * (vgm2mml.py / scripts/export_mgs.py): the documented
 * spellings are --outdir and --vgm-variants.  The older C
 * spellings --variants and a positional output directory
 * remain as aliases. */
static void print_usage(FILE *out, const char *prog)
{
    fprintf(out,
            "Usage: %s <file.vgm|directory> [--outdir <dir>] "
            "[--vgm-variants] [--force]\n", prog);
}

/* Public Python options the C port does not implement: the
 * port covers the conversion itself, not the MGS compile /
 * batch stages those options steer.  Naming one is an
 * error, never a silent no-op. */
static int is_unsupported_public_option(const char *arg)
{
    static const char *const names[] = {
        "--output-format", "--timeout"};
    size_t k;
    for (k = 0; k < sizeof names / sizeof names[0]; k++) {
        size_t len = strlen(names[k]);
        if (strncmp(arg, names[k], len) == 0 &&
            (arg[len] == '\0' || arg[len] == '='))
            return 1;
    }
    return 0;
}

static int mkdirs_path(const char *path);

#ifdef _WIN32
#include <direct.h>
#define remove_dir(path) _rmdir(path)
#else
#include <unistd.h>
#define remove_dir(path) rmdir(path)
#endif

/* "<dir>/<name>", malloc'd (name may itself contain slashes). */
static char *join_alloc(const char *dir, const char *name)
{
    size_t len = strlen(dir) + 1 + strlen(name) + 1;
    char *path = (char *)malloc(len);
    snprintf(path, len, "%s/%s", dir, name);
    return path;
}

/* Recursive delete (files and directories); a missing path is a
 * no-op.  Used for the combined stage's scratch directory and for
 * replacing a previously published blueprint/ directory. */
static void remove_tree(const char *path)
{
    struct stat st;
    if (stat(path, &st) != 0)
        return;
    if (S_ISDIR(st.st_mode)) {
        DIR *dir = opendir(path);
        if (dir) {
            struct dirent *ent;
            while ((ent = readdir(dir)) != NULL) {
                char *child;
                if (strcmp(ent->d_name, ".") == 0 ||
                    strcmp(ent->d_name, "..") == 0)
                    continue;
                child = join_alloc(path, ent->d_name);
                remove_tree(child);
                free(child);
            }
            closedir(dir);
        }
        remove_dir(path);
    } else {
        remove(path);
    }
}

/* Move src to dst (both inside the same output tree, so rename
 * suffices), replacing whatever an earlier run published at dst.
 * *existed reports whether src was there at all; a missing src is
 * not an error here, the caller decides whether it had to exist. */
static int move_published(const char *src, const char *dst, int *existed)
{
    struct stat st;
    *existed = stat(src, &st) == 0;
    if (!*existed)
        return 0;
    remove_tree(dst);
    return rename(src, dst) != 0;
}

/* The tracks/ + blueprint/ half of the combined --vgm-variants
 * export, mirroring scripts/export_mgs.py's single run.  tracks/
 * and blueprint/ are standing production outputs, not debug
 * products: the plan pipeline that produces them (the same code
 * the --debug route drives) also writes the diagnostic dump
 * set, so it runs here into a scratch directory inside the
 * package and only the production products are published, in
 * the Python layout (blueprint/, tracks/<stem>.vgm,
 * tracks/<stem>.mml).  The diagnostics are discarded, the same
 * publish-from-temporary shape Python's export uses when
 * diagnostics are not retained; the --debug route is the one
 * that keeps them.  tracks/<stem>.mgs is not published: the
 * C port does not run the MGSC compile.  Returns 0 when the
 * stage succeeded and at least the merged MML or the reference
 * VGM was published. */
static int combined_tracks_blueprint(const uint8_t *data, size_t size,
                                     const VgmHeader *header,
                                     const char *vgm_path,
                                     const char *outdir,
                                     const char *stem, int force,
                                     int dump_passes)
{
    char *stage_root = join_alloc(outdir, ".combined_stage");
    char *stage = join_alloc(stage_root, stem);
    char *tracks_dir = join_alloc(outdir, "tracks");
    int stage_rc, failed;
    int published_mml = 0, published_vgm = 0, has_blueprint = 0;

    remove_tree(stage);
    mkdirs_path(stage);
    stage_rc = debug_run(data, size, header, vgm_path, stage, stem,
                         force, dump_passes);
    mkdirs_path(tracks_dir);
    {
        char *src = join_alloc(stage, "blueprint");
        char *dst = join_alloc(outdir, "blueprint");
        if (move_published(src, dst, &has_blueprint) != 0)
            stage_rc = 1;
        free(src);
        free(dst);
    }
    {
        char name[300];
        char *stage_tracks = join_alloc(stage, "tracks");
        char *src, *dst;
        snprintf(name, sizeof name, "%s.vgm", stem);
        src = join_alloc(stage_tracks, name);
        dst = join_alloc(tracks_dir, name);
        if (move_published(src, dst, &published_vgm) != 0)
            stage_rc = 1;
        free(src);
        free(dst);
        free(stage_tracks);
        snprintf(name, sizeof name, "%s.mml", stem);
        src = join_alloc(stage, name);
        dst = join_alloc(tracks_dir, name);
        if (move_published(src, dst, &published_mml) != 0)
            stage_rc = 1;
        free(src);
        free(dst);
    }
    remove_tree(stage_root);
    failed = stage_rc != 0 || (!published_mml && !published_vgm);
    if (failed) {
        fprintf(stderr, "error: tracks/blueprint conversion failed "
                        "for %s\n", vgm_path);
    } else {
        printf("Tracks:          %s/tracks/\n", outdir);
        if (has_blueprint)
            printf("Blueprint:       %s/blueprint/\n", outdir);
    }
    free(stage_root);
    free(stage);
    free(tracks_dir);
    return failed;
}

/* The parsed command line, shared by the single-file path and
 * the directory walk below. */
typedef struct {
    int include_vgmticks;
    int target_mode;
    int variants_mode;
    int debug_mode;
    int dump_passes;
    int force;
    int score_boundaries;
    VolumeOffsets offsets;
} CliOptions;

static int process_file(const char *vgm_path, const char *outdir,
                        const CliOptions *o)
{
    size_t size = 0;
    uint8_t *data;
    VgmHeader header;
    VgmStats stats;
    int include_vgmticks = o->include_vgmticks;
    int target_mode = o->target_mode;
    int variants_mode = o->variants_mode;
    int debug_mode = o->debug_mode;
    int dump_passes = o->dump_passes;
    int force = o->force;
    int score_boundaries = o->score_boundaries;
    VolumeOffsets offsets = o->offsets;
    data = vgm_load(vgm_path, &size);
    if (!data) {
        fprintf(stderr, "error: cannot read %s\n", vgm_path);
        return 1;
    }
    if (size >= 2 && data[0] == 0x1F && data[1] == 0x8B) {
        /* gzip-compressed input (.vgz), detected by the magic
         * bytes like py/vgm_io.py - never by the file name, so a
         * gzipped file named .vgm works too.  Decompress here, at
         * the single load point, so every route below sees the
         * raw VGM bytes. */
        uint8_t *raw = NULL;
        size_t raw_size = 0;
        char gzerr[256] = {0};
        if (gz_decompress(data, size, &raw, &raw_size,
                          gzerr, sizeof gzerr) != 0) {
            fprintf(stderr, "error: %s: %s\n", vgm_path, gzerr);
            free(data);
            return 1;
        }
        free(data);
        data = raw;
        size = raw_size;
    }
    if (vgm_parse_header(data, size, &header) != 0) {
        fprintf(stderr, "error: invalid or truncated VGM header\n");
        free(data);
        return 1;
    }
    if (variants_mode) {
        /* Milestone 8: the export_mgs --vgm-variants route
         * (cartridge variant VGMs under <outdir>/vgm-variants).
         * Like scripts/export_mgs.py's single run, the same
         * invocation also publishes the production tracks/ and
         * blueprint/ folders.  The two stages report separately
         * and neither stage's failure discards the other's
         * output. */
        char stem[256];
        char errbuf[512] = {0};
        int rc, trc;
        if (!outdir) {
            fprintf(stderr, "error: --vgm-variants needs an output directory "
                    "(--outdir <dir>)\n");
            free(data);
            return 2;
        }
        make_stem(vgm_path, stem, sizeof stem);
        rc = variants_run(data, size, &header, outdir, stem, force,
                          score_boundaries, &offsets, errbuf,
                          sizeof errbuf);
        if (rc != 0)
            fprintf(stderr, "error: variants conversion failed for %s: %s\n",
                    vgm_path, errbuf);
        else
            printf("Variants:        %s/vgm-variants/\n", outdir);
        trc = combined_tracks_blueprint(data, size, &header, vgm_path,
                                        outdir, stem, force,
                                        dump_passes);
        free(data);
        return (rc != 0 || trc != 0);
    }
    if (debug_mode) {
        /* Milestone 9: the production route with the --debug /
         * --dump-passes diagnostic dumps. */
        char stem[256];
        int rc;
        if (!outdir) {
            fprintf(stderr, "error: --debug needs an output directory "
                    "(--outdir <dir>)\n");
            free(data);
            return 2;
        }
        make_stem(vgm_path, stem, sizeof stem);
        rc = debug_run(data, size, &header, vgm_path, outdir, stem,
                       force, dump_passes);
        free(data);
        return rc != 0;
    }
    if (target_mode) {
        /* Milestone 6: the export_mgs production route (target
         * MML files and the merged MML). */
        char stem[256];
        int rc;
        if (!outdir) {
            fprintf(stderr, "error: --target needs an output directory "
                    "(--outdir <dir>)\n");
            free(data);
            return 2;
        }
        make_stem(vgm_path, stem, sizeof stem);
        rc = target_run(data, size, &header, outdir, stem, force);
        if (rc != 0)
            fprintf(stderr, "error: target conversion failed for %s\n",
                    vgm_path);
        else
            printf("Target MML:      %s/%s.mml\n", outdir, stem);
        free(data);
        return rc != 0;
    }

    printf("File:            %s (%zu bytes)\n", vgm_path, size);
    printf("Version:         %u.%u%u (0x%03X)\n",
           (header.version >> 8) & 0xFF, (header.version >> 4) & 0xF,
           header.version & 0xF, header.version);
    if (header.eof_offset)
        printf("EOF offset:      0x%X (file size %u)\n", header.eof_offset,
               header.eof_offset + 4);
    else
        printf("EOF offset:      0 (unset)\n");
    print_offset_field("GD3 offset:", header.gd3_offset, 0x14);
    printf("Data offset:     0x%X (stream starts at 0x%zX)\n",
           header.data_offset, header.data_start);
    printf("Total samples:   %u\n", header.total_samples);
    print_offset_field("Loop offset:", header.loop_offset, 0x1C);
    printf("Loop samples:    %u\n", header.loop_samples);
    printf("YM2413 clock:    %u Hz\n", header.ym2413_clock);

    if (!outdir) {
        if (vgm_walk(data, size, &header, &stats) != 0) {
            fprintf(stderr,
                    "error: malformed or unsupported command at stream "
                    "offset 0x%zX\n", stats.error_offset);
            free(data);
            return 1;
        }
    } else {
        OpllState opll;
        PsgState psg;
        SccState scc;
        FeedCtx feed;
        char stem[256];
        uint32_t scc_raw = scc_clock_raw(data, &header);
        int rc = 0;

        opll_init(&opll, include_vgmticks);
        psg_init(&psg, include_vgmticks);
        scc_init(&scc, (scc_raw & 0x80000000u) != 0, include_vgmticks);
        feed.opll = &opll;
        feed.psg = &psg;
        feed.scc = &scc;
        feed.has_k051649 = (scc_raw & 0x3FFFFFFFu) != 0;
        feed.stats = &stats;
        if (vgm_walk_events(data, size, &header, feed_event, &feed,
                            &stats) != 0) {
            fprintf(stderr,
                    "error: malformed or unsupported command at stream "
                    "offset 0x%zX\n", stats.error_offset);
            opll_free(&opll);
            psg_free(&psg);
            scc_free(&scc);
            free(data);
            return 1;
        }
        make_stem(vgm_path, stem, sizeof stem);
        rc |= write_csv(outdir, stem, "_trace.opll.csv",
                        opll_output_trace_csv, &opll);
        rc |= write_csv(outdir, stem, "_trace.opll_regs.csv",
                        opll_output_regs_csv, &opll);
        rc |= write_csv(outdir, stem, "_trace.opll_voice.csv",
                        opll_output_voice_csv, &opll);
        rc |= write_csv(outdir, stem, "_log.opll.csv",
                        opll_output_log_csv, &opll);
        rc |= write_psg_csv(outdir, stem, "_log.psg.csv",
                            psg_output_log_csv, &psg);
        rc |= write_psg_csv(outdir, stem, "_trace.psg.csv",
                            psg_output_trace_csv, &psg);
        rc |= write_scc_csv(outdir, stem, "_log.scc.csv",
                            scc_output_log_csv, &scc);
        rc |= write_scc_csv(outdir, stem, "_trace.scc.csv",
                            scc_output_trace_csv, &scc);
        {
            ChipSegSet psg_segs, scc_segs;
            rc |= psg_build_segments(&psg, include_vgmticks, outdir,
                                     stem, &psg_segs);
            chip_segs_free(&psg_segs);
            rc |= scc_build_segments(&scc, include_vgmticks, outdir,
                                     stem, &scc_segs);
            chip_segs_free(&scc_segs);
        }
        if (opll_pass1_compute(&opll) == 0) {
            PassList passes;
            rc |= write_pass1(outdir, stem, &opll);
            if (pass_build_events(&opll, &passes) == 0) {
                Pass4Info info;
                SegmentList segs;
                /* py/opll_mode.mode_from_trace over the trace
                 * rows, read before the passes mutate fields. */
                int opll_mode = 0;
                {
                    int enabled = 0, rhythm_used = 0;
                    size_t ei;
                    for (ei = 0; ei < passes.count; ei++) {
                        const PassEvent *ev = &passes.evs[ei];
                        if (!ev->vals[P_TYPE] ||
                            strcmp(ev->vals[P_TYPE], "rhythm") != 0)
                            continue;
                        enabled = pass_ev_int(ev, P_IS_RYT) != 0;
                        if (enabled &&
                            (pass_ev_int(ev, P_BD) ||
                             pass_ev_int(ev, P_SD) ||
                             pass_ev_int(ev, P_TOM) ||
                             pass_ev_int(ev, P_TC) ||
                             pass_ev_int(ev, P_HH)))
                            rhythm_used = 1;
                    }
                    opll_mode = rhythm_used || enabled;
                }
                pass2_run(&passes);
                rc |= write_pass_dump(outdir, stem,
                                      "_trace.opll.pass2.csv", &passes);
                /* Pass 3 is dump-only in the live Python path;
                 * _build_segments assigns tick_start/tick_end
                 * first. */
                pass3_prepare(&passes);
                rc |= write_pass_dump(outdir, stem,
                                      "_trace.opll.pass3.csv", &passes);
                pass4_run(&passes, &info);
                rc |= write_pass_dump(outdir, stem,
                                      "_trace.opll.pass4.csv", &passes);
                if (segments_build(&passes, &info, &segs) == 0) {
                    rc |= write_segments(outdir, stem, &segs);
                    /* Milestone 5: the per-chip compress MML
                     * files (the MML/MGS projection's always-
                     * written outputs). PSG/SCC segments are
                     * rebuilt in the plain variant, as the
                     * production parse uses no vgmticks column. */
                    rc |= mml_write_opll_compress(outdir, stem, &segs,
                                                  &opll, opll_mode);
                    {
                        ChipSegSet mml_psg, mml_scc;
                        rc |= psg_build_segments(&psg, 0, NULL, NULL,
                                                 &mml_psg);
                        rc |= mml_write_psg_compress(outdir, stem,
                                                     &mml_psg);
                        chip_segs_free(&mml_psg);
                        rc |= scc_build_segments(&scc, 0, NULL, NULL,
                                                 &mml_scc);
                        rc |= mml_write_scc_compress(outdir, stem,
                                                     &mml_scc);
                        chip_segs_free(&mml_scc);
                    }
                    segments_free(&segs);
                }
                pass_free(&passes);
            }
        }
        /* The native stage is independent of the OPLL pass
         * pipeline: py/native_source_music.build_native_performance
         * runs on any source, including ones with no YM2413
         * writes at all (milestone 7). */
        {
            char errbuf[256];
            if (native_run(data, size, &header, outdir, stem,
                           score_boundaries, errbuf, sizeof errbuf) != 0)
                fprintf(stderr, "warning: %s\n", errbuf);
        }
        opll_free(&opll);
        psg_free(&psg);
        scc_free(&scc);
        if (rc != 0) {
            free(data);
            return 1;
        }
    }
    printf("Walked samples:  %llu\n",
           (unsigned long long)stats.total_samples);
    printf("YM2413 writes:   %llu\n",
           (unsigned long long)stats.ym2413_writes);
    printf("Other commands:  %llu\n",
           (unsigned long long)stats.other_commands);
    printf("End command:     %s\n", stats.found_end ? "found" : "missing");
    free(data);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Directory input: scripts/export_mgs.py accepts a directory and    */
/* processes it recursively (batch_vgm_to_mgs.discover_inputs and    */
/* run_batch).  The walk below mirrors that behaviour:               */
/*                                                                   */
/* - recursive, hidden files included, symlinks followed;            */
/* - a file is an input when its suffix is .vgm/.vgz (any case) or   */
/*   its first four bytes are "Vgm " (extensionless collections);    */
/* - files under a parent directory named _huc6280_target,           */
/*   vgm_variants or vgm-variants (any case) are not discovered;     */
/* - inputs are processed in sorted order, comparing path            */
/*   components one by one (Python's sorted() over Path objects);    */
/* - each file's output package is <outdir>/<input-relative          */
/*   parent>, the batch's package layout;                            */
/* - a parent directory with a reserved output-route name, or two    */
/*   inputs landing on the same target stem in one package, abort    */
/*   the whole run before anything is converted (the batch's         */
/*   publication preflight);                                         */
/* - a file that fails to convert does not stop the walk; the        */
/*   exit status is 1 when any file failed, and the run ends with    */
/*   the batch's "<ok>/<total> exported" summary.                    */
/* ------------------------------------------------------------------ */

typedef struct {
    char *full; /* path as walked (input root as given + components) */
    char *rel;  /* path relative to the input root, '/'-separated */
} InputFile;

typedef struct {
    InputFile *items;
    size_t count, cap;
} InputList;

static void input_list_free(InputList *list)
{
    size_t i;
    for (i = 0; i < list->count; i++) {
        free(list->items[i].full);
        free(list->items[i].rel);
    }
    free(list->items);
    list->items = NULL;
    list->count = list->cap = 0;
}

static int input_list_push(InputList *list, const char *full,
                           const char *rel)
{
    char *f, *r;
    if (list->count == list->cap) {
        size_t cap = list->cap ? list->cap * 2 : 32;
        InputFile *items = (InputFile *)realloc(list->items,
                                                cap * sizeof *items);
        if (!items)
            return -1;
        list->items = items;
        list->cap = cap;
    }
    f = (char *)malloc(strlen(full) + 1);
    r = (char *)malloc(strlen(rel) + 1);
    if (!f || !r) {
        free(f);
        free(r);
        return -1;
    }
    strcpy(f, full);
    strcpy(r, rel);
    list->items[list->count].full = f;
    list->items[list->count].rel = r;
    list->count++;
    return 0;
}

static int ci_equal(const char *a, const char *b)
{
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b))
            return 0;
        a++;
        b++;
    }
    return *a == *b;
}

static int ci_equal_n(const char *a, const char *b, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++)
        if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i]))
            return 0;
    return b[n] == '\0';
}

/* Is one relative parent component (or a whole relative parent
 * path, component by component) in a name set, case-insensitively? */
static int rel_parent_has_name(const char *rel, const char *const *names,
                               size_t n_names)
{
    /* Only the parent components count: strip the basename. */
    const char *slash = strrchr(rel, '/');
    const char *p = rel;
    if (!slash)
        return 0;
    while (p < slash) {
        const char *end = p;
        size_t len, k;
        while (end < slash && *end != '/')
            end++;
        len = (size_t)(end - p);
        for (k = 0; k < n_names; k++) {
            if (strlen(names[k]) == len &&
                ci_equal_n(p, names[k], len))
                return 1;
        }
        p = end + 1;
    }
    return 0;
}

/* batch_vgm_to_mgs.discover_inputs' is_input: suffix .vgm/.vgz in
 * any case, else the "Vgm " magic in the first four bytes. */
static int is_vgm_input(const char *path, const char *base)
{
    const char *dot = strrchr(base, '.');
    if (dot && dot != base && dot[1] != '\0') {
        if (ci_equal(dot, ".vgm") || ci_equal(dot, ".vgz"))
            return 1;
    }
    {
        FILE *fp = fopen(path, "rb");
        unsigned char magic[4];
        size_t got;
        if (!fp)
            return 0;
        got = fread(magic, 1, 4, fp);
        fclose(fp);
        return got == 4 && memcmp(magic, "Vgm ", 4) == 0;
    }
}

static const char *const DISCOVER_EXCLUDED[] = {
    "_huc6280_target", "vgm_variants", "vgm-variants"};

static int discover_walk(const char *dir_full, const char *dir_rel,
                         InputList *list)
{
    DIR *dir = opendir(dir_full);
    struct dirent *ent;
    if (!dir)
        return -1;
    while ((ent = readdir(dir)) != NULL) {
        char full[8192], rel[8192];
        struct stat st;
        if (strcmp(ent->d_name, ".") == 0 ||
            strcmp(ent->d_name, "..") == 0)
            continue;
        snprintf(full, sizeof full, "%s/%s", dir_full, ent->d_name);
        if (dir_rel[0])
            snprintf(rel, sizeof rel, "%s/%s", dir_rel, ent->d_name);
        else
            snprintf(rel, sizeof rel, "%s", ent->d_name);
        if (stat(full, &st) != 0)
            continue;
        if (S_ISDIR(st.st_mode)) {
            if (discover_walk(full, rel, list) != 0) {
                closedir(dir);
                return -1;
            }
        } else if (S_ISREG(st.st_mode)) {
            if (rel_parent_has_name(rel, DISCOVER_EXCLUDED,
                                    sizeof DISCOVER_EXCLUDED /
                                        sizeof DISCOVER_EXCLUDED[0]))
                continue;
            if (!is_vgm_input(full, ent->d_name))
                continue;
            if (input_list_push(list, full, rel) != 0) {
                closedir(dir);
                return -1;
            }
        }
    }
    closedir(dir);
    return 0;
}

/* Python's sorted() over Path objects compares the path one
 * component at a time; a path whose components are a prefix of
 * another's sorts first. */
static int input_cmp(const void *a, const void *b)
{
    const char *pa = ((const InputFile *)a)->full;
    const char *pb = ((const InputFile *)b)->full;
    for (;;) {
        const char *sa = strchr(pa, '/');
        const char *sb = strchr(pb, '/');
        size_t la = sa ? (size_t)(sa - pa) : strlen(pa);
        size_t lb = sb ? (size_t)(sb - pb) : strlen(pb);
        size_t n = la < lb ? la : lb;
        int c = memcmp(pa, pb, n);
        if (c != 0)
            return c;
        if (la != lb)
            return la < lb ? -1 : 1;
        if (!sa && !sb)
            return 0;
        if (!sa)
            return -1;
        if (!sb)
            return 1;
        pa = sa + 1;
        pb = sb + 1;
    }
}

static int mkdirs_path(const char *path)
{
    char tmp[16640];
    size_t len, i;
    snprintf(tmp, sizeof tmp, "%s", path);
    len = strlen(tmp);
    while (len > 1 && tmp[len - 1] == '/')
        tmp[--len] = '\0';
    for (i = 1; i < len; i++) {
        if (tmp[i] == '/') {
            struct stat st;
            tmp[i] = '\0';
            if (stat(tmp, &st) != 0)
                mkdir(tmp, 0777);
            tmp[i] = '/';
        }
    }
    {
        struct stat st;
        if (stat(tmp, &st) != 0)
            mkdir(tmp, 0777);
    }
    return 0;
}

/* The relative parent directory of a relative path ("" at the
 * root), and its stem, for the preflight checks. */
static void rel_parent_of(const char *rel, char *out, size_t out_size)
{
    const char *slash = strrchr(rel, '/');
    size_t len = slash ? (size_t)(slash - rel) : 0;
    if (len >= out_size)
        len = out_size - 1;
    memcpy(out, rel, len);
    out[len] = '\0';
}

static const char *const RESERVED_ROUTE_NAMES[] = {
    "_diagnostics", "_source_inputs", "tracks", "blueprint",
    "psg_melody", "psg_rhythm", "_huc6280_target", "_score_normalized",
    "native_legacy", "vgm_variants", "vgm-variants"};

/* Whether two resolved paths are the same tree or nested, the
 * batch's input/output separation check. */
static int paths_overlap(const char *a, const char *b)
{
    size_t la = strlen(a), lb = strlen(b);
    if (strcmp(a, b) == 0)
        return 1;
    if (la < lb && strncmp(b, a, la) == 0 && b[la] == '/')
        return 1;
    if (lb < la && strncmp(a, b, lb) == 0 && a[lb] == '/')
        return 1;
    return 0;
}

static void resolve_existing(const char *path, char *out, size_t out_size)
{
    char buf[4096]; /* wincompat.h's realpath shim assumes 4096 */
    char joined[8192];
    if (realpath(path, buf)) {
        snprintf(out, out_size, "%s", buf);
        return;
    }
    /* The output root may not exist yet: resolve its parent. */
    {
        char tmp[8192], parent[8192];
        const char *slash;
        snprintf(tmp, sizeof tmp, "%s", path);
        slash = strrchr(tmp, '/');
        if (slash) {
            size_t plen = (size_t)(slash - tmp);
            if (plen == 0)
                plen = 1;
            memcpy(parent, tmp, plen);
            parent[plen] = '\0';
            if (realpath(parent, buf)) {
                snprintf(joined, sizeof joined, "%s/%s", buf,
                         slash + 1);
                snprintf(out, out_size, "%s", joined);
                return;
            }
        }
    }
    snprintf(out, out_size, "%s", path);
}

static int run_directory(const char *root, const char *outdir,
                         const CliOptions *o)
{
    InputList list = {0};
    char root_trim[8192];
    size_t i, ok = 0;
    int rc = 0;

    snprintf(root_trim, sizeof root_trim, "%s", root);
    {
        size_t len = strlen(root_trim);
        while (len > 1 && root_trim[len - 1] == '/')
            root_trim[--len] = '\0';
    }
    if (discover_walk(root_trim, "", &list) != 0) {
        fprintf(stderr, "error: cannot read directory %s\n", root);
        input_list_free(&list);
        return 1;
    }
    if (list.count == 0) {
        fprintf(stderr, "error: no VGM files found in %s\n", root);
        input_list_free(&list);
        return 2;
    }
    qsort(list.items, list.count, sizeof list.items[0], input_cmp);

    if (outdir) {
        char rroot[8192], rout[8192];
        resolve_existing(root_trim, rroot, sizeof rroot);
        resolve_existing(outdir, rout, sizeof rout);
        if (paths_overlap(rroot, rout)) {
            fprintf(stderr, "error: explicit input and output trees "
                            "must be separate\n");
            input_list_free(&list);
            return 2;
        }
    }
    if ((o->variants_mode || o->target_mode || o->debug_mode) &&
        !outdir) {
        fprintf(stderr, "error: %s needs an output directory "
                        "(--outdir <dir>)\n",
                o->variants_mode ? "--vgm-variants" :
                o->target_mode ? "--target" : "--debug");
        input_list_free(&list);
        return 2;
    }
    /* The batch's publication preflight: reserved route names and
     * colliding target stems abort before anything is converted. */
    for (i = 0; i < list.count; i++) {
        if (rel_parent_has_name(list.items[i].rel,
                                RESERVED_ROUTE_NAMES,
                                sizeof RESERVED_ROUTE_NAMES /
                                    sizeof RESERVED_ROUTE_NAMES[0])) {
            fprintf(stderr, "error: reserved output route in input: "
                            "%s\n", list.items[i].rel);
            input_list_free(&list);
            return 2;
        }
    }
    for (i = 0; i < list.count; i++) {
        char parent_a[8192], stem_a[256], key_a[8448];
        size_t j;
        rel_parent_of(list.items[i].rel, parent_a, sizeof parent_a);
        make_stem(list.items[i].full, stem_a, sizeof stem_a);
        snprintf(key_a, sizeof key_a, "%s/%s", parent_a, stem_a);
        for (j = i + 1; j < list.count; j++) {
            char parent_b[8192], stem_b[256], key_b[8448];
            rel_parent_of(list.items[j].rel, parent_b,
                          sizeof parent_b);
            make_stem(list.items[j].full, stem_b, sizeof stem_b);
            snprintf(key_b, sizeof key_b, "%s/%s", parent_b, stem_b);
            if (ci_equal(key_a, key_b)) {
                fprintf(stderr, "error: colliding final targets for "
                                "input: %s\n", list.items[j].rel);
                input_list_free(&list);
                return 2;
            }
        }
    }
    for (i = 0; i < list.count; i++) {
        char parent[8192], package[8448];
        int frc;
        rel_parent_of(list.items[i].rel, parent, sizeof parent);
        if (outdir) {
            if (parent[0])
                snprintf(package, sizeof package, "%s/%s", outdir,
                         parent);
            else
                snprintf(package, sizeof package, "%s", outdir);
            mkdirs_path(package);
        }
        printf("== %s ==\n", list.items[i].rel);
        frc = process_file(list.items[i].full,
                           outdir ? package : NULL, o);
        if (frc == 0)
            ok++;
        else
            rc = 1;
    }
    printf("%zu/%zu exported\n", ok, list.count);
    input_list_free(&list);
    return rc;
}

int main(int argc, char **argv)
{
    const char *vgm_path = NULL;
    const char *outdir = NULL;
    int include_vgmticks = 0;
    int target_mode = 0;
    int variants_mode = 0;
    int debug_mode = 0;
    int dump_passes = 0;
    int force = 0;
    /* Score boundaries are built by default (the Python
     * build_native_performance default); --no-score-boundaries
     * restores the legacy build. */
    int score_boundaries = 1;
    /* The hidden --v-offset-* options of scripts/export_mgs.py,
       all defaulting to 0 (see variants.h). */
    VolumeOffsets offsets;
    memset(&offsets, 0, sizeof offsets);
    int i;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--vgmticks") == 0)
            include_vgmticks = 1;
        else if (strcmp(argv[i], "--target") == 0)
            target_mode = 1;
        else if (strcmp(argv[i], "--vgm-variants") == 0 ||
                 strcmp(argv[i], "--variants") == 0)
            variants_mode = 1;
        else if (strcmp(argv[i], "--outdir") == 0) {
            if (outdir) {
                fprintf(stderr, "error: output directory given more "
                                "than once\n");
                return 2;
            }
            if (i + 1 >= argc) {
                fprintf(stderr, "error: --outdir needs a directory "
                                "argument\n");
                return 2;
            }
            outdir = argv[++i];
        }
        else if (strncmp(argv[i], "--outdir=", 9) == 0) {
            if (outdir) {
                fprintf(stderr, "error: output directory given more "
                                "than once\n");
                return 2;
            }
            outdir = argv[i] + 9;
        }
        else if (strcmp(argv[i], "-h") == 0 ||
                 strcmp(argv[i], "--help") == 0) {
            print_usage(stdout, argv[0]);
            return 0;
        }
        else if (strcmp(argv[i], "--debug") == 0)
            debug_mode = 1;
        else if (strcmp(argv[i], "--dump-passes") == 0)
            dump_passes = 1;
        else if (strcmp(argv[i], "--force") == 0)
            force = 1;
        else if (strcmp(argv[i], "--score-boundaries") == 0)
            score_boundaries = 1;
        else if (strcmp(argv[i], "--no-score-boundaries") == 0)
            score_boundaries = 0;
        else if (strncmp(argv[i], "--v-offset-", 11) == 0) {
            static const struct { const char *name; size_t at; } fields[] = {
                {"opm-melody", offsetof(VolumeOffsets, opm_melody)},
                {"opm-rhythm", offsetof(VolumeOffsets, opm_rhythm)},
                {"opna-melody", offsetof(VolumeOffsets, opna_melody)},
                {"opna-rhythm", offsetof(VolumeOffsets, opna_rhythm)},
                {"pcm-rhythm", offsetof(VolumeOffsets, pcm_rhythm)},
                {"opl3-rhythm", offsetof(VolumeOffsets, opl3_rhythm)}};
            const char *name = argv[i] + 11;
            const char *eq = strchr(name, '=');
            size_t len = eq ? (size_t)(eq - name) : strlen(name);
            const char *value = eq ? eq + 1 : NULL;
            long *field = NULL;
            size_t k;
            for (k = 0; k < sizeof fields / sizeof fields[0]; k++)
                if (strlen(fields[k].name) == len &&
                    strncmp(fields[k].name, name, len) == 0)
                    field = (long *)((char *)&offsets + fields[k].at);
            if (!value && i + 1 < argc) value = argv[++i];
            if (!field || !value) {
                fprintf(stderr, "error: bad volume offset %s\n", argv[i]);
                return 2;
            }
            *field = strtol(value, NULL, 10);
        }
        else if (is_unsupported_public_option(argv[i])) {
            const char *eq = strchr(argv[i], '=');
            fprintf(stderr, "error: %.*s is not supported by the "
                            "C port\n",
                    eq ? (int)(eq - argv[i]) : (int)strlen(argv[i]),
                    argv[i]);
            return 2;
        }
        else if (argv[i][0] == '-' && argv[i][1] != '\0') {
            fprintf(stderr, "error: unknown option %s\n", argv[i]);
            print_usage(stderr, argv[0]);
            return 2;
        }
        else if (!vgm_path)
            vgm_path = argv[i];
        else if (!outdir)
            outdir = argv[i];
        else {
            fprintf(stderr, "error: unexpected argument '%s'\n",
                    argv[i]);
            print_usage(stderr, argv[0]);
            return 2;
        }
    }
    if (!vgm_path) {
        print_usage(stderr, argv[0]);
        return 2;
    }

    {
        CliOptions o;
        struct stat st;
        o.include_vgmticks = include_vgmticks;
        o.target_mode = target_mode;
        o.variants_mode = variants_mode;
        o.debug_mode = debug_mode;
        o.dump_passes = dump_passes;
        o.force = force;
        o.score_boundaries = score_boundaries;
        o.offsets = offsets;
        if (stat(vgm_path, &st) == 0 && S_ISDIR(st.st_mode))
            return run_directory(vgm_path, outdir, &o);
        return process_file(vgm_path, outdir, &o);
    }
}
