/*
 * natdiag.c - see natdiag.h.  The event walk replicates
 * py/native_imports/vgm_timing.py's command_times (loop_count=1):
 * source_event_id is the event index, loop_iteration is 0 and
 * original_vgmticks equals vgmticks for every event.
 */
#include "natdiag.h"

#include <stdio.h>
#include <string.h>

#include "csvw.h"
#include "nesatrace.h"
#include "sha256.h"
#include "util.h"

static uint32_t rd32(const uint8_t *raw, size_t off)
{
    return (uint32_t)raw[off] | ((uint32_t)raw[off + 1] << 8)
        | ((uint32_t)raw[off + 2] << 16) | ((uint32_t)raw[off + 3] << 24);
}

/* command_times replica; -1 with *err set to the Python text. */
static int nat_command_times(const uint8_t *raw, size_t size,
                             NatEvent **out_events, size_t *out_n,
                             char **err)
{
    uint32_t version, offset, eof;
    size_t pos, end, cap = 0, n = 0;
    uint64_t samples = 0;
    uint32_t wait62 = 735, wait63 = 882;
    NatEvent *events = NULL;
    char tmp[128];

    *err = NULL;
    if (size < 0x40 || memcmp(raw, "Vgm ", 4) != 0) {
        *err = xstrdup("Invalid or truncated VGM header");
        return -1;
    }
    version = rd32(raw, 8);
    offset = version >= 0x150 ? rd32(raw, 0x34) : 0;
    pos = offset ? 0x34 + offset : 0x40;
    eof = rd32(raw, 4);
    end = size;
    if (eof && eof + 4 < end)
        end = eof + 4;
    if (!(0x40 <= pos && pos < end)) {
        *err = xstrdup("VGM data offset is outside the file");
        return -1;
    }
    while (pos < end) {
        int cmd = raw[pos];
        size_t len = 1;
        uint32_t wait = 0;
        if (cmd == 0x61) {
            len = 3;
            if (pos + len <= end)
                wait = raw[pos + 1] | ((uint32_t)raw[pos + 2] << 8);
        } else if (cmd == 0x62) {
            wait = wait62;
        } else if (cmd == 0x63) {
            wait = wait63;
        } else if (0x70 <= cmd && cmd <= 0x7f) {
            wait = (uint32_t)(cmd & 15) + 1;
        } else if (0x80 <= cmd && cmd <= 0x8f) {
            wait = (uint32_t)(cmd & 15);
        } else if (cmd == 0x64) {
            len = 4;
            if (pos + len <= end) {
                int target = raw[pos + 1];
                if (target != 0x62 && target != 0x63) {
                    snprintf(tmp, sizeof tmp,
                             "Invalid wait override at 0x%llx",
                             (unsigned long long)pos);
                    *err = xstrdup(tmp);
                    goto fail;
                }
                if (target == 0x62)
                    wait62 = raw[pos + 2] | ((uint32_t)raw[pos + 3] << 8);
                else
                    wait63 = raw[pos + 2] | ((uint32_t)raw[pos + 3] << 8);
            }
        } else if (cmd == 0x67) {
            len = 7;
            if (pos + len > end || raw[pos + 1] != 0x66) {
                snprintf(tmp, sizeof tmp, "Invalid data block at 0x%llx",
                         (unsigned long long)pos);
                *err = xstrdup(tmp);
                goto fail;
            }
            len += rd32(raw, pos + 3) & 0x7fffffffu;
        } else if (cmd == 0x68) {
            len = 12;
        } else if (cmd == 0x4f || cmd == 0x50
                   || (0x30 <= cmd && cmd <= 0x3f)) {
            len = 2;
        } else if ((0x51 <= cmd && cmd <= 0x5f)
                   || (0xa0 <= cmd && cmd <= 0xbf)) {
            len = 3;
        } else if (0xc0 <= cmd && cmd <= 0xdf) {
            len = 4;
        } else if (cmd == 0xe0 || cmd == 0xe1) {
            len = 5;
        } else if (0x90 <= cmd && cmd <= 0x95) {
            static const size_t sizes[6] = {5, 5, 6, 11, 2, 5};
            len = sizes[cmd - 0x90];
        } else if (cmd != 0x66) {
            snprintf(tmp, sizeof tmp,
                     "Unsupported VGM command 0x%x at 0x%llx",
                     cmd, (unsigned long long)pos);
            *err = xstrdup(tmp);
            goto fail;
        }
        if (pos + len > end) {
            snprintf(tmp, sizeof tmp, "Truncated VGM command at 0x%llx",
                     (unsigned long long)pos);
            *err = xstrdup(tmp);
            goto fail;
        }
        if (n == cap) {
            cap = cap ? cap * 2 : 256;
            events = (NatEvent *)xrealloc(events, cap * sizeof *events);
        }
        events[n].address = pos;
        events[n].command = cmd;
        events[n].vgmticks = samples;
        events[n].wait = wait;
        n++;
        if (cmd == 0x66) {
            *out_events = events;
            *out_n = n;
            return 0;
        }
        samples += wait;
        pos += len;
    }
    *err = xstrdup("VGM stream has no end command");
fail:
    free(events);
    return -1;
}

/* ---------------------------------------------------------------- */
/* read_loop_metadata replica                                        */
/* ---------------------------------------------------------------- */

static JVal *nat_read_loop(const uint8_t *raw, size_t size)
{
    uint32_t version = size >= 12 ? rd32(raw, 8) : 0;
    uint32_t offset = version >= 0x150 && size >= 0x38 ? rd32(raw, 0x34) : 0;
    size_t start = offset ? 0x34 + offset : 0x40;
    uint32_t relative = size >= 0x20 ? rd32(raw, 0x1c) : 0;
    uint32_t header_samples = size >= 0x24 ? rd32(raw, 0x20) : 0;
    int has_address = relative != 0;
    size_t address = has_address ? 0x1c + relative : 0;
    uint32_t eof = size >= 8 ? rd32(raw, 4) : 0;
    size_t end = size;
    const char *status = has_address ? "not_reached" : "no_loop";
    int has_start = 0;
    uint64_t loop_start = 0;
    int has_end = 0;
    uint64_t decoded_end = 0;
    JVal *result = jv_object();

    if (eof && eof + 4 < end)
        end = eof + 4;
    if (has_address) {
        if (!(start <= address && address < end)) {
            status = "outside_data";
        } else {
            size_t pos = start;
            uint64_t samples = 0;
            uint32_t wait62 = 735, wait63 = 882;
            int done = 0;
            while (pos < end && !done) {
                int cmd;
                size_t len = 1;
                uint32_t wait = 0;
                if (pos == address) {
                    status = "valid";
                    has_start = 1;
                    loop_start = samples;
                }
                cmd = raw[pos];
                if (cmd == 0x66) {
                    has_end = 1;
                    decoded_end = samples;
                    done = 1;
                    break;
                }
                if (cmd == 0x61) {
                    len = 3;
                    if (pos + len <= end)
                        wait = raw[pos + 1] | ((uint32_t)raw[pos + 2] << 8);
                } else if (cmd == 0x62) {
                    wait = wait62;
                } else if (cmd == 0x63) {
                    wait = wait63;
                } else if (0x70 <= cmd && cmd <= 0x7f) {
                    wait = (uint32_t)(cmd & 15) + 1;
                } else if (0x80 <= cmd && cmd <= 0x8f) {
                    wait = (uint32_t)(cmd & 15);
                } else if (cmd == 0x64) {
                    len = 4;
                    if (pos + len <= end
                        && (raw[pos + 1] == 0x62 || raw[pos + 1] == 0x63)) {
                        if (raw[pos + 1] == 0x62)
                            wait62 = raw[pos + 2]
                                | ((uint32_t)raw[pos + 3] << 8);
                        else
                            wait63 = raw[pos + 2]
                                | ((uint32_t)raw[pos + 3] << 8);
                    }
                } else if (cmd == 0x67) {
                    len = 7;
                    if (pos + len <= end && raw[pos + 1] == 0x66) {
                        len += rd32(raw, pos + 3) & 0x7fffffffu;
                    } else {
                        status = "invalid_data_block";
                        done = 1;
                        break;
                    }
                } else if (cmd == 0x68) {
                    len = 12;
                } else if (cmd == 0x4f || cmd == 0x50
                           || (0x30 <= cmd && cmd <= 0x3f)) {
                    len = 2;
                } else if ((0x51 <= cmd && cmd <= 0x5f)
                           || (0xa0 <= cmd && cmd <= 0xbf)) {
                    len = 3;
                } else if (0xc0 <= cmd && cmd <= 0xdf) {
                    len = 4;
                } else if (cmd == 0xe0 || cmd == 0xe1) {
                    len = 5;
                } else if (0x90 <= cmd && cmd <= 0x95) {
                    static const size_t sizes[6] = {5, 5, 6, 11, 2, 5};
                    len = sizes[cmd - 0x90];
                } else {
                    status = "unsupported_command";
                    done = 1;
                    break;
                }
                if (pos + len > end) {
                    status = "truncated_command";
                    done = 1;
                    break;
                }
                if (pos < address && address < pos + len) {
                    status = "inside_command";
                    done = 1;
                    break;
                }
                samples += wait;
                pos += len;
            }
            if (!done && !has_end)
                status = "missing_end_command";
            /* Python: the 0x66 return sets decoded fields before
             * any later status overwrite; statuses assigned inside
             * the walk (invalid_data_block etc.) replace 'valid'
             * only when they occur before the loop point is seen;
             * the code sets status='valid' at the address and a
             * later error overwrites it.  The transcription above
             * follows the same order. */
        }
    }
    jv_set(result, "loop_offset", jv_int((long long)relative));
    if (has_address)
        jv_set(result, "loop_address", jv_int((long long)address));
    else
        jv_set(result, "loop_address", jv_null());
    jv_set(result, "header_loop_samples", jv_int((long long)header_samples));
    jv_set(result, "status", jv_string(status));
    if (has_start) {
        jv_set(result, "loop_start_samples", jv_int((long long)loop_start));
        jv_set(result, "loop_start_seconds",
               jv_double((double)loop_start / 44100.0));
        jv_set(result, "loop_start_trace_seconds",
               jv_double((double)loop_start / 44100.0));
    } else {
        jv_set(result, "loop_start_samples", jv_null());
        jv_set(result, "loop_start_seconds", jv_null());
        jv_set(result, "loop_start_trace_seconds", jv_null());
    }
    if (has_end)
        jv_set(result, "decoded_end_samples", jv_int((long long)decoded_end));
    else
        jv_set(result, "decoded_end_samples", jv_null());
    if (has_end && has_start)
        jv_set(result, "decoded_loop_samples",
               jv_int((long long)(decoded_end - loop_start)));
    else
        jv_set(result, "decoded_loop_samples", jv_null());
    return result;
}

/* ---------------------------------------------------------------- */
/* Header (py/native_imports/source.py _header over vgm_io)          */
/* ---------------------------------------------------------------- */

static uint32_t fieldn(const uint8_t *raw, size_t size, uint32_t version,
                       size_t start, size_t off, size_t width,
                       uint32_t since)
{
    if (version < since || off + width > start || off + width > size)
        return 0;
    if (width == 1)
        return raw[off];
    if (width == 2)
        return raw[off] | ((uint32_t)raw[off + 1] << 8);
    return rd32(raw, off);
}

static void nat_header(const uint8_t *raw, size_t size, NatDiag *d,
                       JVal *header_obj)
{
    uint32_t version = d->version;
    size_t start = d->data_start;
    /* py/native_imports/vgm_io.py read_vgm_header, in key order. */
    d->segapcm_clock_raw = fieldn(raw, size, version, start, 0x38, 4, 0x151);
    d->segapcm_interface_raw = fieldn(raw, size, version, start, 0x3c, 4, 0x151);
    d->opna_clock_raw = fieldn(raw, size, version, start, 0x48, 4, 0x151);
    d->opna_ssg_flags = fieldn(raw, size, version, start, 0x7b, 1, 0x151);
    d->extra_header_offset = fieldn(raw, size, version, start, 0xbc, 4, 0x170);
    d->ay_clock_raw = fieldn(raw, size, version, start, 0x74, 4, 0x151);
    d->scc_clock_raw = fieldn(raw, size, version, start, 0x9c, 4, 0x161);
    d->msm6295_clock_raw = fieldn(raw, size, version, start, 0x98, 4, 0x161);
    d->c140_clock_raw = fieldn(raw, size, version, start, 0xa8, 4, 0x161);
    d->c140_type = fieldn(raw, size, version, start, 0x96, 1, 0x161);
    d->msm6258_clock_raw = fieldn(raw, size, version, start, 0x90, 4, 0x161);
    d->msm6258_flags = fieldn(raw, size, version, start, 0x94, 1, 0x161);
    /* source.py _header additions, in key order. */
    d->opm_clock_raw = fieldn(raw, size, version, start, 0x30, 4, 0x110);
    d->opn2_clock_raw = fieldn(raw, size, version, start, 0x2c, 4, 0x150);
    d->opn_clock_raw = fieldn(raw, size, version, start, 0x44, 4, 0x110);
    d->dcsg_clock_raw = fieldn(raw, size, version, start, 0x0c, 4, 0x100);
    d->dcsg_feedback_raw = fieldn(raw, size, version, start, 0x28, 2, 0x110);
    d->dcsg_shift_width_raw = fieldn(raw, size, version, start, 0x2a, 1, 0x110);
    d->dcsg_flags_raw = fieldn(raw, size, version, start, 0x2b, 1, 0x151);
    jv_set(header_obj, "version", jv_int((long long)version));
    jv_set(header_obj, "data_start", jv_int((long long)start));
    jv_set(header_obj, "segapcm_clock_raw",
           jv_int((long long)d->segapcm_clock_raw));
    jv_set(header_obj, "segapcm_interface_raw",
           jv_int((long long)d->segapcm_interface_raw));
    jv_set(header_obj, "opna_clock_raw", jv_int((long long)d->opna_clock_raw));
    jv_set(header_obj, "opna_ssg_flags", jv_int((long long)d->opna_ssg_flags));
    jv_set(header_obj, "extra_header_offset",
           jv_int((long long)d->extra_header_offset));
    jv_set(header_obj, "ay_clock_raw", jv_int((long long)d->ay_clock_raw));
    jv_set(header_obj, "ay_type",
           jv_int((long long)fieldn(raw, size, version, start, 0x78, 1, 0x151)));
    jv_set(header_obj, "ay_flags",
           jv_int((long long)fieldn(raw, size, version, start, 0x79, 1, 0x151)));
    jv_set(header_obj, "msm6295_clock_raw",
           jv_int((long long)d->msm6295_clock_raw));
    jv_set(header_obj, "c140_clock_raw", jv_int((long long)d->c140_clock_raw));
    jv_set(header_obj, "c140_type", jv_int((long long)d->c140_type));
    jv_set(header_obj, "msm6258_clock_raw",
           jv_int((long long)d->msm6258_clock_raw));
    jv_set(header_obj, "msm6258_flags", jv_int((long long)d->msm6258_flags));
    jv_set(header_obj, "scc_clock_raw", jv_int((long long)d->scc_clock_raw));
    jv_set(header_obj, "opm_clock_raw", jv_int((long long)d->opm_clock_raw));
    jv_set(header_obj, "opn2_clock_raw",
           jv_int((long long)d->opn2_clock_raw));
    jv_set(header_obj, "opn_clock_raw", jv_int((long long)d->opn_clock_raw));
    jv_set(header_obj, "dcsg_clock_raw",
           jv_int((long long)d->dcsg_clock_raw));
    jv_set(header_obj, "dcsg_feedback_raw",
           jv_int((long long)d->dcsg_feedback_raw));
    jv_set(header_obj, "dcsg_shift_width_raw",
           jv_int((long long)d->dcsg_shift_width_raw));
    jv_set(header_obj, "dcsg_flags_raw",
           jv_int((long long)d->dcsg_flags_raw));
}

/* ---------------------------------------------------------------- */

static const char *const CHIP_ORDER[] = {
    "opm", "opna", "dcsg", "msm6258", "msm6295", "segapcm", "c140",
    "opn2", "opn"
};

static const char *write_chip(int cmd)
{
    switch (cmd) {
    case 0x54: case 0xa4: return "opm";
    case 0x56: case 0x57: case 0xa6: case 0xa7: return "opna";
    case 0x52: case 0x53: case 0xa2: case 0xa3: return "opn2";
    case 0x55: return "opn";
    case 0x50: case 0x30: case 0x4f: case 0x3f: return "dcsg";
    case 0xb7: return "msm6258";
    case 0xb8: return "msm6295";
    case 0xc0: return "segapcm";
    case 0xd4: return "c140";
    default: return NULL;
    }
}

static const char *block_chip(int type)
{
    switch (type) {
    case 4: case 0x44: return "msm6258";
    case 0x80: return "segapcm";
    case 0x81: return "opna";
    case 0x8b: return "msm6295";
    case 0x8d: return "c140";
    default: return NULL;
    }
}

static const char *stream_chip(int type)
{
    switch (type) {
    case 0: return "dcsg";
    case 2: return "opn2";
    case 3: return "opm";
    case 4: return "segapcm";
    case 7: return "opna";
    case 0x17: return "msm6258";
    case 0x18: return "msm6295";
    case 0x1c: return "c140";
    default: return NULL;
    }
}

void natdiag_free(NatDiag *d)
{
    size_t i;
    if (!d)
        return;
    free(d->events);
    jv_free(d->loop);
    jv_free(d->report);
    for (i = 0; i < d->n_active; i++)
        free(d->active_chips[i]);
    free(d->active_chips);
    memset(d, 0, sizeof *d);
}

/* Per-chip trace analyses live in nattrace.c. */
int nattrace_run(const uint8_t *raw, size_t size, const NatDiag *diag,
                 const char *outdir, const char *stem,
                 JVal *errors, JVal *issues, JVal *available);

int natdiag_events(const uint8_t *raw, size_t size, NatEvent **out,
                   size_t *n, char **err)
{
    return nat_command_times(raw, size, out, n, err);
}

static int natdiag_impl(const uint8_t *raw, size_t size,
                        const char *outdir, const char *stem,
                        NatDiag *out, char **err, int write_files)
{
    JVal *header_obj = jv_object();
    JVal *counts = jv_object();
    JVal *errors = jv_object();
    JVal *issues = jv_object();
    JVal *available = jv_object();
    JVal *report = jv_object();
    char path[1200], name[1024];
    size_t i;
    int active_seen[9] = {0};
    long stream_map[256];
    uint8_t digest[32];

    memset(out, 0, sizeof *out);
    *err = NULL;
    if (nat_command_times(raw, size, &out->events, &out->n_events, err) != 0) {
        jv_free(header_obj);
        jv_free(counts);
        jv_free(errors);
        jv_free(issues);
        jv_free(available);
        jv_free(report);
        return -1;
    }
    out->version = rd32(raw, 8);
    {
        uint32_t offset = out->version >= 0x150 ? rd32(raw, 0x34) : 0;
        out->data_start = offset ? 0x34 + offset : 0x40;
    }
    nat_header(raw, size, out, header_obj);
    out->loop = nat_read_loop(raw, size);
    {
        Sha256 ctx;
        sha256_init(&ctx);
        sha256_update(&ctx, raw, size);
        sha256_final(&ctx, digest);
    }
    for (i = 0; i < 32; i++)
        snprintf(out->source_sha256 + i * 2, 3, "%02x", digest[i]);
    out->source_sha256[64] = '\0';

    for (i = 0; i < 256; i++)
        stream_map[i] = -1;
    out->source_end_sample = 0;
    for (i = 0; i < out->n_events; i++) {
        const NatEvent *e = &out->events[i];
        const char *chip = write_chip(e->command);
        uint64_t end = e->vgmticks + e->wait;
        if (end > out->source_end_sample)
            out->source_end_sample = end;
        if (e->command == 0x67) {
            chip = block_chip(raw[e->address + 2]);
        } else if (0x91 <= e->command && e->command <= 0x95) {
            long idx = stream_map[raw[e->address + 1]];
            chip = idx >= 0 && idx < 9 ? CHIP_ORDER[idx] : NULL;
        }
        if (e->command == 0x90) {
            const char *c2 = stream_chip(raw[e->address + 2] & 0x7f);
            long idx = -1;
            if (c2) {
                size_t k;
                for (k = 0; k < 9; k++)
                    if (strcmp(CHIP_ORDER[k], c2) == 0)
                        idx = (long)k;
            }
            stream_map[raw[e->address + 1]] = idx;
            chip = c2;
        }
        if (chip) {
            size_t k;
            const JVal *cell;
            for (k = 0; k < 9; k++)
                if (strcmp(CHIP_ORDER[k], chip) == 0)
                    active_seen[k] = 1;
            cell = NULL;
            for (k = 0; k < counts->on; k++)
                if (strcmp(counts->keys[k], chip) == 0)
                    cell = counts->vals[k];
            jv_set(counts, chip, jv_int(cell ? cell->integer + 1 : 1));
        }
    }
    {
        size_t k, m = 0;
        for (k = 0; k < 9; k++)
            if (active_seen[k])
                m++;
        out->active_chips = (char **)xmalloc(m * sizeof(char *));
        out->n_active = 0;
        for (k = 0; k < 9; k++)
            if (active_seen[k])
                out->active_chips[out->n_active++] = xstrdup(CHIP_ORDER[k]);
    }

    /* native.commands.csv */
    snprintf(name, sizeof name, "%s.native.commands.csv", stem);
    csvw_join(path, sizeof path, outdir, name);
    if (write_files) {
        FILE *fp = fopen(path, "wb");
        static const char *fields[] = {
            "event_id", "address", "command", "vgmticks", "wait_samples",
            "source_event_id", "loop_iteration", "original_vgmticks"
        };
        size_t k;
        if (fp) {
            for (k = 0; k < 8; k++)
                csvw_field(fp, fields[k], k == 0);
            csvw_endl(fp);
            for (i = 0; i < out->n_events; i++) {
                const NatEvent *e = &out->events[i];
                csvw_int(fp, (long long)i, 1);
                csvw_int(fp, (long long)e->address, 0);
                csvw_int(fp, e->command, 0);
                csvw_int(fp, (long long)e->vgmticks, 0);
                csvw_int(fp, (long long)e->wait, 0);
                csvw_int(fp, (long long)i, 0);
                csvw_int(fp, 0, 0);
                csvw_int(fp, (long long)e->vgmticks, 0);
                csvw_endl(fp);
            }
            fclose(fp);
        }
    }

    if (write_files)
        nattrace_run(raw, size, out, outdir, stem, errors, issues,
                     available);
    else {
        static const char *const chips[9] = {
            "opm", "opna", "dcsg", "msm6258", "msm6295", "segapcm",
            "c140", "opn2", "opn"
        };
        size_t k;
        for (k = 0; k < 9; k++)
            jv_set(available, chips[k], jv_bool(0));
    }

    {
        JVal *active = jv_array();
        for (i = 0; i < out->n_active; i++)
            jv_push(active, jv_string(out->active_chips[i]));
        jv_set(report, "source_sha256", jv_string(out->source_sha256));
        jv_set(report, "source_end_sample",
               jv_int((long long)out->source_end_sample));
        jv_set(report, "active_chips", active);
        jv_set(report, "command_counts", counts);
        jv_set(report, "header", header_obj);
        jv_set(report, "loop", out->loop);
        out->loop = NULL; /* owned by the report now */
        jv_set(report, "errors", errors);
        jv_set(report, "interpretation_issues", issues);
        jv_set(report, "source_only", jv_bool(1));
        jv_set(report, "target_projection", jv_bool(0));
        jv_set(report, "analysis_available", available);
    }
    /* py/native_huc6280.py's add_units mutates the bundle report
     * (and rewrites native.source.json) when the source carries
     * any 0xB9 command: huc6280 joins active_chips, the command
     * counts and analysis_available, and its trace issues are
     * recorded (empty when the analysis is clean). */
    {
        long huc_writes = 0;
        size_t k;
        for (i = 0; i < out->n_events; i++)
            if (out->events[i].command == 0xB9)
                huc_writes++;
        if (huc_writes) {
            JVal *active = NULL, *huc_issues = jv_array();
            char **seen = NULL;
            size_t n_seen = 0;
            uint32_t clock_raw = 0, version = out->version;
            /* Trace issues, in py/huc6280.py's analyze order. */
            if (version >= 0x161 && out->data_start >= 0xA8
                && size >= 0xA8)
                clock_raw = (uint32_t)raw[0xA4]
                    | ((uint32_t)raw[0xA5] << 8)
                    | ((uint32_t)raw[0xA6] << 16)
                    | ((uint32_t)raw[0xA7] << 24);
            {
                const char *flags[2] = {NULL, NULL};
                int nf = 0;
                if (clock_raw & 0x40000000u)
                    flags[nf++] = "dual_huc6280_header_unsupported";
                if (clock_raw & 0x80000000u)
                    flags[nf++] = "unknown_huc6280_clock_flag";
                for (k = 0; k < (size_t)nf; k++) {
                    size_t m;
                    int dup = 0;
                    for (m = 0; m < n_seen; m++)
                        if (strcmp(seen[m], flags[k]) == 0)
                            dup = 1;
                    if (!dup) {
                        seen = (char **)xrealloc(
                            seen, (n_seen + 1) * sizeof *seen);
                        seen[n_seen++] = xstrdup(flags[k]);
                        jv_push(huc_issues, jv_string(flags[k]));
                    }
                }
            }
            for (i = 0; i < out->n_events; i++) {
                const NatEvent *e = &out->events[i];
                char text[64];
                const char *issue = NULL;
                if (e->command != 0xB9)
                    continue;
                if (raw[e->address + 1] >> 7)
                    issue = "second_huc6280_write_unsupported";
                else if ((raw[e->address + 1] & 127) > 9) {
                    snprintf(text, sizeof text,
                             "unsupported_register_%02x",
                             raw[e->address + 1] & 127);
                    issue = text;
                }
                if (issue) {
                    size_t m;
                    int dup = 0;
                    for (m = 0; m < n_seen; m++)
                        if (strcmp(seen[m], issue) == 0)
                            dup = 1;
                    if (!dup) {
                        seen = (char **)xrealloc(
                            seen, (n_seen + 1) * sizeof *seen);
                        seen[n_seen++] = xstrdup(issue);
                        jv_push(huc_issues, jv_string(issue));
                    }
                }
            }
            if (!(clock_raw & 0x3FFFFFFFu)) {
                size_t m;
                int dup = 0;
                for (m = 0; m < n_seen; m++)
                    if (strcmp(seen[m], "missing_huc6280_clock") == 0)
                        dup = 1;
                if (!dup)
                    jv_push(huc_issues,
                            jv_string("missing_huc6280_clock"));
            }
            for (k = 0; k < n_seen; k++)
                free(seen[k]);
            free(seen);
            for (k = 0; k < report->on; k++)
                if (strcmp(report->keys[k], "active_chips") == 0)
                    active = report->vals[k];
            if (active && active->kind == JV_ARRAY) {
                int present = 0;
                for (k = 0; k < active->n; k++)
                    if (active->items[k]->kind == JV_STRING
                        && strcmp(active->items[k]->text, "huc6280")
                               == 0)
                        present = 1;
                if (!present)
                    jv_push(active, jv_string("huc6280"));
            }
            out->active_chips = (char **)xrealloc(
                out->active_chips,
                (out->n_active + 1) * sizeof *out->active_chips);
            out->active_chips[out->n_active++] = xstrdup("huc6280");
            jv_set(counts, "huc6280", jv_int(huc_writes));
            jv_set(available, "huc6280", jv_bool(1));
            jv_set(issues, "huc6280", huc_issues);
        }
    }
    /* py/native_nesapu.py's add_units mutates the bundle report
     * the same way when the source carries any 0xB4 command:
     * nesapu joins active_chips, the command counts and
     * analysis_available, and its trace issues are recorded. */
    {
        long apu_writes = 0;
        for (i = 0; i < out->n_events; i++)
            if (out->events[i].command == 0xB4)
                apu_writes++;
        if (apu_writes) {
            NesapuTrace nt;
            char *aerr = NULL;
            if (nesapu_analyze(raw, size, &nt, &aerr) == 0) {
                JVal *active = NULL;
                size_t k;
                for (k = 0; k < report->on; k++)
                    if (strcmp(report->keys[k], "active_chips") == 0)
                        active = report->vals[k];
                if (active && active->kind == JV_ARRAY) {
                    int present = 0;
                    for (k = 0; k < active->n; k++)
                        if (active->items[k]->kind == JV_STRING
                            && strcmp(active->items[k]->text,
                                      "nesapu") == 0)
                            present = 1;
                    if (!present)
                        jv_push(active, jv_string("nesapu"));
                }
                out->active_chips = (char **)xrealloc(
                    out->active_chips,
                    (out->n_active + 1) * sizeof *out->active_chips);
                out->active_chips[out->n_active++] =
                    xstrdup("nesapu");
                jv_set(counts, "nesapu",
                       jv_int((long long)nt.n_writes));
                jv_set(available, "nesapu", jv_bool(1));
                {
                    JVal *arr = jv_array();
                    for (k = 0; k < nt.n_issues; k++)
                        jv_push(arr, jv_string(nt.issues[k]));
                    jv_set(issues, "nesapu", arr);
                }
                nesapu_trace_free(&nt);
            }
            free(aerr);
        }
    }
    out->report = report;

    if (write_files) {
        snprintf(name, sizeof name, "%s.native.source.json", stem);
        csvw_join(path, sizeof path, outdir, name);
        jv_write_file(path, report);
    }
    return 0;
}

int natdiag_run(const uint8_t *raw, size_t size, const char *outdir,
                const char *stem, NatDiag *out, char **err)
{
    return natdiag_impl(raw, size, outdir, stem, out, err, 1);
}

int natdiag_analyze(const uint8_t *raw, size_t size, NatDiag *out,
                    char **err)
{
    return natdiag_impl(raw, size, "", "", out, err, 0);
}
