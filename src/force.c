/*
 * force.c - see force.h.  The event walk replicates
 * py/vgm_timing.py's command_times exactly, including its error
 * strings, because those strings land in the inventory's
 * validation_error, the blocked details and the projection error
 * message recorded in execution.json.
 */
#include "force.h"

#include <stdio.h>
#include <string.h>

#include "csvw.h"
#include "util.h"

/* ---------------------------------------------------------------- */
/* command_times replica                                             */
/* ---------------------------------------------------------------- */

typedef struct {
    size_t address;
    int command;
    uint64_t vgmticks;
    uint32_t wait;
} ForceEvent;

typedef struct {
    ForceEvent *v;
    size_t n, cap;
} ForceEvents;

static uint32_t rd32(const uint8_t *raw, size_t off)
{
    return (uint32_t)raw[off] | ((uint32_t)raw[off + 1] << 8)
        | ((uint32_t)raw[off + 2] << 16) | ((uint32_t)raw[off + 3] << 24);
}

/* Returns 0 on success; on failure returns -1 and sets err to the
 * Python exception text (malloc'd). */
static int force_command_times(const uint8_t *raw, size_t size,
                               ForceEvents *out, char **err)
{
    uint32_t version, offset, eof;
    size_t pos, end;
    uint64_t samples = 0;
    uint32_t wait62 = 735, wait63 = 882;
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
                    return -1;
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
                return -1;
            }
            len += rd32(raw, pos + 3) & 0x7fffffffu;
        } else if (cmd == 0x68) {
            len = 12;
        } else if (cmd == 0x4f || cmd == 0x50 || (0x30 <= cmd && cmd <= 0x3f)) {
            len = 2;
        } else if ((0x51 <= cmd && cmd <= 0x5f) || (0xa0 <= cmd && cmd <= 0xbf)) {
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
            return -1;
        }
        if (pos + len > end) {
            snprintf(tmp, sizeof tmp, "Truncated VGM command at 0x%llx",
                     (unsigned long long)pos);
            *err = xstrdup(tmp);
            return -1;
        }
        if (out->n == out->cap) {
            out->cap = out->cap ? out->cap * 2 : 256;
            out->v = (ForceEvent *)xrealloc(out->v,
                                            out->cap * sizeof *out->v);
        }
        out->v[out->n].address = pos;
        out->v[out->n].command = cmd;
        out->v[out->n].vgmticks = samples;
        out->v[out->n].wait = wait;
        out->n++;
        if (cmd == 0x66)
            return 0;
        samples += wait;
        pos += len;
    }
    *err = xstrdup("VGM stream has no end command");
    return -1;
}

/* ---------------------------------------------------------------- */
/* read_vgm_header replica (py/vgm_io.py)                            */
/* ---------------------------------------------------------------- */

static uint32_t hdr_field(const uint8_t *raw, uint32_t version,
                          size_t start, size_t off, size_t size,
                          uint32_t since)
{
    if (version < since || off + size > start)
        return 0;
    if (size == 1)
        return raw[off];
    return rd32(raw, off);
}

/* Returns 0 and fills the header object; -1 with err set. */
static int force_read_header(const uint8_t *raw, size_t size,
                             JVal **header_out, uint32_t *scc_clock_raw,
                             char **err)
{
    uint32_t version, offset;
    size_t start;
    JVal *h;
    *err = NULL;
    if (size < 0x40 || memcmp(raw, "Vgm ", 4) != 0) {
        *err = xstrdup("Invalid or truncated VGM header");
        return -1;
    }
    version = rd32(raw, 8);
    offset = version >= 0x150 ? rd32(raw, 0x34) : 0;
    start = offset ? 0x34 + offset : 0x40;
    if (!(0x40 <= start && start < size)) {
        *err = xstrdup("VGM data offset is outside the file");
        return -1;
    }
    h = jv_object();
    jv_set(h, "version", jv_int((long long)version));
    jv_set(h, "data_start", jv_int((long long)start));
    jv_set(h, "ay_clock_raw",
           jv_int((long long)hdr_field(raw, version, start, 0x74, 4, 0x151)));
    jv_set(h, "ay_type",
           jv_int((long long)hdr_field(raw, version, start, 0x78, 1, 0x151)));
    jv_set(h, "ay_flags",
           jv_int((long long)hdr_field(raw, version, start, 0x79, 1, 0x151)));
    *scc_clock_raw = hdr_field(raw, version, start, 0x9c, 4, 0x161);
    jv_set(h, "scc_clock_raw", jv_int((long long)*scc_clock_raw));
    jv_set(h, "huc6280_clock_raw",
           jv_int((long long)hdr_field(raw, version, start, 0xa4, 4, 0x161)));
    jv_set(h, "nes_apu_clock_raw",
           jv_int((long long)hdr_field(raw, version, start, 0x84, 4, 0x161)));
    *header_out = h;
    return 0;
}

/* ---------------------------------------------------------------- */
/* Omission inventory                                                */
/* ---------------------------------------------------------------- */

typedef struct {
    const char *chip;
    int instance;      /* -1 = None (from the table) */
    int port;          /* valid when port_stereo == 0 */
    int port_stereo;
} OmitInfo;

static int omit_info(int cmd, OmitInfo *info)
{
    switch (cmd) {
    case 0x54: *info = (OmitInfo){"OPM", 0, 0, 0}; return 1;
    case 0xa4: *info = (OmitInfo){"OPM", 1, 0, 0}; return 1;
    case 0x56: *info = (OmitInfo){"OPNA", 0, 0, 0}; return 1;
    case 0x57: *info = (OmitInfo){"OPNA", 0, 1, 0}; return 1;
    case 0xa6: *info = (OmitInfo){"OPNA", 1, 0, 0}; return 1;
    case 0xa7: *info = (OmitInfo){"OPNA", 1, 1, 0}; return 1;
    case 0x52: *info = (OmitInfo){"OPN2", 0, 0, 0}; return 1;
    case 0x53: *info = (OmitInfo){"OPN2", 0, 1, 0}; return 1;
    case 0xa2: *info = (OmitInfo){"OPN2", 1, 0, 0}; return 1;
    case 0xa3: *info = (OmitInfo){"OPN2", 1, 1, 0}; return 1;
    case 0x50: *info = (OmitInfo){"DCSG", 0, 0, 0}; return 1;
    case 0x30: *info = (OmitInfo){"DCSG", 1, 0, 0}; return 1;
    case 0x4f: *info = (OmitInfo){"DCSG", 0, 0, 1}; return 1;
    case 0x3f: *info = (OmitInfo){"DCSG", 1, 0, 1}; return 1;
    case 0xb7: *info = (OmitInfo){"MSM6258", -1, 0, 0}; return 1;
    case 0xc0: *info = (OmitInfo){"SegaPCM", -1, 0, 0}; return 1;
    case 0xa1: *info = (OmitInfo){"OPLL", 1, 0, 0}; return 1;
    default: return 0;
    }
}

/* _write_evidence as a JVal row (also used verbatim for the CSV). */
static JVal *write_evidence(const uint8_t *raw, const ForceEvent *e,
                            const OmitInfo *info)
{
    JVal *row = jv_object();
    char cmd_text[8];
    long long instance = info->instance;
    long long reg = 0;
    long long data = 0;
    int reg_is_text = 0;
    snprintf(cmd_text, sizeof cmd_text, "0x%02X", e->command);
    if (e->command == 0x50 || e->command == 0x30
        || e->command == 0x4f || e->command == 0x3f) {
        reg_is_text = 1;
        data = raw[e->address + 1];
    } else if (e->command == 0xc0) {
        long long address = raw[e->address + 1]
            | ((long long)raw[e->address + 2] << 8);
        instance = address >> 15;
        reg = address & 0x7fff;
        data = raw[e->address + 3];
    } else {
        reg = raw[e->address + 1];
        data = raw[e->address + 2];
        if (e->command == 0xb7) {
            instance = reg >> 7;
            reg &= 0x7f;
        }
    }
    jv_set(row, "command", jv_string(cmd_text));
    jv_set(row, "address", jv_int((long long)e->address));
    jv_set(row, "vgmticks", jv_int((long long)e->vgmticks));
    jv_set(row, "chip", jv_string(info->chip));
    if (instance < 0)
        jv_set(row, "instance", jv_null());
    else
        jv_set(row, "instance", jv_int(instance));
    if (info->port_stereo)
        jv_set(row, "port", jv_string("stereo"));
    else
        jv_set(row, "port", jv_int(info->port));
    if (reg_is_text)
        jv_set(row, "register", jv_string(""));
    else
        jv_set(row, "register", jv_int(reg));
    jv_set(row, "data", jv_int(data));
    jv_set(row, "reason",
           jv_string("source_to_mgs_projection_not_implemented"));
    jv_set(row, "action", jv_string("omit_write_from_target"));
    return row;
}

static const char *supported_write_error(const uint8_t *raw,
                                         const ForceEvent *e,
                                         uint32_t scc_clock_raw)
{
    size_t pos = e->address;
    if (e->command == 0xa0) {
        int reg = raw[pos + 1];
        if (reg & 0x80)
            return "Second AY instance is not supported by the native decoder";
        if (reg > 15)
            return "AY register is outside the supported decoder range";
    } else if (e->command == 0x51) {
        int reg = raw[pos + 1], data = raw[pos + 2];
        int valid = reg <= 7 || reg == 0x0e || reg == 0x0f
            || (0x10 <= reg && reg <= 0x18)
            || (0x20 <= reg && reg <= 0x28)
            || (0x30 <= reg && reg <= 0x38);
        if (!valid)
            return "OPLL register is outside the supported decoder range";
        if (reg == 0x0f && data)
            return "Nonzero OPLL test control is not supported by the projection";
    } else if (e->command == 0xd2) {
        static const int limits[4] = {127, 9, 4, 0};
        int port = raw[pos + 1], reg = raw[pos + 2];
        if (scc_clock_raw & 0x80000000u)
            return "SCC variant clock flag is outside the supported decoder scope";
        if (port < 0 || port > 3)
            return "SCC instance/variant/test port is not supported by the native decoder";
        if (reg > limits[port])
            return "SCC address is outside the supported decoder range";
    }
    return NULL;
}

/* ---------------------------------------------------------------- */

/* The three big lists in the inventory (per-command rows, blocked
 * entries, omission candidates) are streamed into compact JSON
 * text instead of being held as JVal DOM: a DAC-heavy source can
 * push the blocked count past 800k entries, whose DOM form costs
 * over a kilobyte per entry and OOM-killed the debug route on
 * TIMETR01 (peak RSS above 4 GB where Python peaks at 2.7 GB).
 * The finished text is installed as JV_RAW, whose indented
 * re-render is the writer's designed contract, so the emitted
 * bytes are unchanged. */
typedef struct {
    StrBuf text;   /* compact JSON array text under construction */
    size_t n;
} JsonSink;

static void sink_init(JsonSink *sink)
{
    sb_init(&sink->text);
    sb_putc(&sink->text, '[');
    sink->n = 0;
}

/* Renders item in compact form, appends it, and frees it. */
static void sink_add(JsonSink *sink, JVal *item)
{
    char *text = jv_dumps(item, 0, 0);
    if (sink->n)
        sb_puts(&sink->text, ", ");
    sb_puts(&sink->text, text);
    free(text);
    jv_free(item);
    sink->n++;
}

static char *sink_steal(JsonSink *sink)
{
    sb_putc(&sink->text, ']');
    return sb_steal(&sink->text);
}

static JVal *jv_raw_owned(char *text)
{
    JVal *value = jv_raw("");
    free(value->text);
    value->text = text;
    return value;
}

/* The blocked list plus the detail Counter the error message is
 * built from (first-seen order, as in py/mgs_force.py). */
typedef struct {
    JsonSink items;
    char **seen_text;
    long long *seen_count;
    size_t n_seen, cap_seen;
} BlockedSink;

static void blocked_count(BlockedSink *sink, const char *detail)
{
    size_t k;
    for (k = 0; k < sink->n_seen; k++)
        if (strcmp(sink->seen_text[k], detail) == 0)
            break;
    if (k == sink->n_seen) {
        if (sink->n_seen == sink->cap_seen) {
            sink->cap_seen = sink->cap_seen ? sink->cap_seen * 2 : 16;
            sink->seen_text = (char **)xrealloc(
                sink->seen_text, sink->cap_seen * sizeof *sink->seen_text);
            sink->seen_count = (long long *)xrealloc(
                sink->seen_count,
                sink->cap_seen * sizeof *sink->seen_count);
        }
        sink->seen_text[sink->n_seen] = xstrdup(detail);
        sink->seen_count[sink->n_seen] = 0;
        sink->n_seen++;
    }
    sink->seen_count[k]++;
}

/* dict(code=..., detail=..., **row): for unsupported_command the
 * row already carries projection='blocked' when appended; for
 * unsupported_native_write it does not (the assignment follows). */
static void blocked_add(BlockedSink *blocked, const char *code,
                        const char *detail, const ForceEvent *e,
                        int with_projection)
{
    JVal *item = jv_object();
    jv_set(item, "code", jv_string(code));
    jv_set(item, "detail", jv_string(detail));
    if (e) {
        char cmd_text[8];
        snprintf(cmd_text, sizeof cmd_text, "0x%02X", e->command);
        jv_set(item, "command", jv_string(cmd_text));
        jv_set(item, "address", jv_int((long long)e->address));
        jv_set(item, "vgmticks", jv_int((long long)e->vgmticks));
        jv_set(item, "wait_samples", jv_int((long long)e->wait));
        if (with_projection)
            jv_set(item, "projection", jv_string("blocked"));
    }
    blocked_count(blocked, detail);
    sink_add(&blocked->items, item);
}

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

/* Omission candidates, streamed like the blocked list; the CSV
 * rows are rendered alongside (same field extraction and quoting
 * as the file writer below) and kept only as text. */
typedef struct {
    JsonSink json;
    StrBuf csv;
    size_t n;
} CandSink;

static void csv_field_sb(StrBuf *out, const char *text, int first)
{
    const char *p;
    if (!first)
        sb_putc(out, ',');
    if (!strpbrk(text, ",\"\r\n")) {
        sb_puts(out, text);
        return;
    }
    sb_putc(out, '"');
    for (p = text; *p; p++) {
        if (*p == '"')
            sb_putc(out, '"');
        sb_putc(out, *p);
    }
    sb_putc(out, '"');
}

static void cand_add(CandSink *sink, JVal *evidence)
{
    static const char *fields[] = {
        "command", "address", "vgmticks", "chip", "instance",
        "port", "register", "data", "reason", "action"
    };
    size_t k;
    for (k = 0; k < 10; k++) {
        const JVal *cell = jv_obj_get(evidence, fields[k]);
        char num[32];
        const char *text = "";
        if (cell) {
            if (cell->kind == JV_STRING)
                text = cell->text;
            else if (cell->kind == JV_INT) {
                snprintf(num, sizeof num, "%lld", cell->integer);
                text = num;
            }
        }
        csv_field_sb(&sink->csv, text, k == 0);
    }
    sb_puts(&sink->csv, "\r\n");
    sink_add(&sink->json, evidence);
    sink->n++;
}

static void write_json_file(const char *path, const JVal *value)
{
    FILE *fp = fopen(path, "wb");
    char *text;
    if (!fp)
        return;
    text = jv_dumps(value, 2, 0);
    fputs(text, fp);
    fputc('\n', fp);
    free(text);
    fclose(fp);
}

int force_inspect(const char *source_path, const uint8_t *raw,
                  size_t raw_size, const char *outdir,
                  const char *stem, int force, ForceResult *out)
{
    char csv_name[1024], path[1200];
    JVal *summary = jv_object();
    JVal *inventory = jv_object();
    JVal *header = NULL;
    JVal *counts = jv_object();
    JsonSink commands;
    BlockedSink blocked;
    CandSink candidates;
    int swapped = 0;
    ForceEvents events;
    char *error = NULL;
    uint32_t scc_clock_raw = 0;
    long long supported = 0, undeclared = 0;
    size_t i;

    sink_init(&commands);
    memset(&blocked, 0, sizeof blocked);
    sink_init(&blocked.items);
    memset(&candidates, 0, sizeof candidates);
    sink_init(&candidates.json);
    sb_init(&candidates.csv);

    memset(&events, 0, sizeof events);
    memset(out, 0, sizeof *out);

    snprintf(csv_name, sizeof csv_name, "%s.mgs.force.csv", stem);
    csvw_join(path, sizeof path, outdir, csv_name);

    jv_set(summary, "enabled", jv_bool(force));
    jv_set(summary, "omission_count", jv_int(0));
    jv_set(summary, "omissions", jv_array());
    jv_set(summary, "csv_path", jv_string(path));
    jv_set(summary, "blocked", jv_raw("[]"));

    jv_set(inventory, "source_path", jv_string(source_path));
    jv_set(inventory, "header", jv_null());
    jv_set(inventory, "command_counts", counts);
    jv_set(inventory, "commands", jv_raw("[]"));
    jv_set(inventory, "supported_write_count", jv_int(0));
    jv_set(inventory, "undeclared_scc_initialization_count", jv_int(0));
    jv_set(inventory, "validation_error", jv_null());

    /* The Python try block. */
    do {
        uint32_t declared_end;
        int scc_nonzero_volume = 0;
        uint32_t loop_offset;

        if (force_read_header(raw, raw_size, &header, &scc_clock_raw,
                              &error) != 0)
            break;
        jv_set(inventory, "header", header);
        header = NULL;
        declared_end = raw_size >= 8 ? rd32(raw, 4) : 0;
        if (declared_end && (uint64_t)declared_end + 4 > raw_size) {
            error = xstrdup("VGM declared EOF exceeds the available bytes");
            break;
        }
        if (force_command_times(raw, raw_size, &events, &error) != 0)
            break;
        for (i = 0; i < events.n; i++) {
            const ForceEvent *e = &events.v[i];
            if (e->command == 0xd2 && raw[e->address + 1] == 2
                && raw[e->address + 2] <= 4 && (raw[e->address + 3] & 15))
                scc_nonzero_volume = 1;
        }
        loop_offset = raw_size >= 0x20 ? rd32(raw, 0x1c) : 0;
        if (loop_offset) {
            size_t target = (size_t)loop_offset + 0x1c;
            int found = 0;
            for (i = 0; i < events.n; i++)
                if (events.v[i].address == target)
                    found = 1;
            if (!found) {
                error = xstrdup("VGM loop offset is not a command boundary");
                break;
            }
        }
        /* command_counts in first-seen order. */
        for (i = 0; i < events.n; i++) {
            char cmd_text[8];
            const JVal *cell;
            snprintf(cmd_text, sizeof cmd_text, "0x%02X",
                     events.v[i].command);
            cell = jv_obj_get(counts, cmd_text);
            jv_set(counts, cmd_text,
                   jv_int(cell ? cell->integer + 1 : 1));
        }
        for (i = 0; i < events.n; i++) {
            const ForceEvent *e = &events.v[i];
            int cmd = e->command;
            char cmd_text[8];
            JVal *row = jv_object();
            OmitInfo info;
            snprintf(cmd_text, sizeof cmd_text, "0x%02X", cmd);
            jv_set(row, "command", jv_string(cmd_text));
            jv_set(row, "address", jv_int((long long)e->address));
            jv_set(row, "vgmticks", jv_int((long long)e->vgmticks));
            jv_set(row, "wait_samples", jv_int((long long)e->wait));
            if (cmd == 0xa0 || cmd == 0x51 || cmd == 0xd2) {
                const char *write_error =
                    supported_write_error(raw, e, scc_clock_raw);
                int undeclared_scc = cmd == 0xd2
                    && !(scc_clock_raw & 0x3fffffffu);
                if (!write_error && undeclared_scc && scc_nonzero_volume)
                    write_error = "Active SCC writes require a declared SCC clock for native decoding";
                if (write_error) {
                    blocked_add(&blocked, "unsupported_native_write",
                                write_error, e, 0);
                    jv_set(row, "projection", jv_string("blocked"));
                } else if (undeclared_scc) {
                    undeclared++;
                    jv_set(row, "projection",
                           jv_string("undeclared_scc_initialization"));
                } else {
                    supported++;
                    jv_set(row, "projection", jv_string("supported"));
                }
            } else if (omit_info(cmd, &info)) {
                JVal *evidence = write_evidence(raw, e, &info);
                size_t k;
                /* row.update(evidence): existing keys keep place;
                 * move the evidence pairs into the row in order. */
                for (k = 0; k < evidence->on; k++) {
                    const char *key = evidence->keys[k];
                    JVal *val = evidence->vals[k];
                    if (strcmp(key, "command") == 0
                        || strcmp(key, "address") == 0
                        || strcmp(key, "vgmticks") == 0) {
                        jv_free(val);
                        continue;
                    }
                    jv_set(row, key, val);
                }
                free(evidence->keys);
                free(evidence->vals);
                free(evidence);
                cand_add(&candidates, write_evidence(raw, e, &info));
                jv_set(row, "projection", jv_string("force_eligible"));
            } else if (cmd == 0x61 || cmd == 0x62 || cmd == 0x63
                       || cmd == 0x64 || cmd == 0x66
                       || (0x70 <= cmd && cmd <= 0x7f)) {
                jv_set(row, "projection", jv_string("timing"));
            } else {
                jv_set(row, "projection", jv_string("blocked"));
                blocked_add(&blocked, "unsupported_command",
                            "Command is outside the finite force omission scope",
                            e, 1);
            }
            sink_add(&commands, row);
        }
        jv_set(inventory, "supported_write_count", jv_int(supported));
        jv_set(inventory, "undeclared_scc_initialization_count",
               jv_int(undeclared));
        if (!supported)
            blocked_add(&blocked, "no_supported_source_writes",
                        "No supported AY, OPLL or SCC writes remain for MGSDRV",
                        NULL, 0);
        if (candidates.n && !force) {
            char detail[128];
            snprintf(detail, sizeof detail,
                     "%zu unsupported source register writes; "
                     "use --force to omit the inventoried target operations",
                     candidates.n);
            blocked_add(&blocked, "unsupported_source_writes", detail,
                        NULL, 0);
        }
        if (force && !blocked.items.n) {
            /* summary['omissions'] = candidates */
            swapped = 1;
            jv_set(summary, "omission_count",
                   jv_int((long long)candidates.n));
        }
    } while (0);

    if (error) {
        jv_set(inventory, "validation_error", jv_string(error));
        blocked_add(&blocked, "invalid_source", error, NULL, 0);
    }
    free(header);

    /* Install the streamed lists (the placeholders keep the key
     * positions the Python dicts have). */
    if (swapped)
        jv_set(summary, "omissions",
               jv_raw_owned(sink_steal(&candidates.json)));
    else
        free(sink_steal(&candidates.json));
    jv_set(summary, "blocked",
           jv_raw_owned(sink_steal(&blocked.items)));
    jv_set(inventory, "commands",
           jv_raw_owned(sink_steal(&commands)));

    /* The finally block: CSV of omissions, then the two JSONs. */
    {
        FILE *fp = fopen(path, "wb");
        static const char *fields[] = {
            "command", "address", "vgmticks", "chip", "instance",
            "port", "register", "data", "reason", "action"
        };
        size_t k;
        if (fp) {
            for (k = 0; k < 10; k++)
                csvw_field(fp, fields[k], k == 0);
            csvw_endl(fp);
            if (swapped && candidates.csv.buf)
                fputs(candidates.csv.buf, fp);
            fclose(fp);
        }
        free(candidates.csv.buf);
    }
    {
        char name[1024];
        snprintf(name, sizeof name, "%s.mgs.force.json", stem);
        csvw_join(path, sizeof path, outdir, name);
        write_json_file(path, summary);
        snprintf(name, sizeof name, "%s.mgs.source.json", stem);
        csvw_join(path, sizeof path, outdir, name);
        write_json_file(path, inventory);
    }

    out->summary = summary;
    if (blocked.items.n) {
        /* Counter over details, first-seen order, first 4 shown
         * (py/mgs_force.py uses collections.Counter; the counts
         * were accumulated in blocked_add as entries streamed
         * past, which keeps this linear in the blocked count --
         * a DAC-heavy source can push it past 800k entries). */
        StrBuf msg;
        size_t i2;
        out->blocked = 1;
        sb_init(&msg);
        sb_puts(&msg, "MGSDRV source projection blocked: ");
        for (i2 = 0; i2 < blocked.n_seen && i2 < 4; i2++) {
            if (i2)
                sb_puts(&msg, "; ");
            sb_puts(&msg, blocked.seen_text[i2]);
            if (blocked.seen_count[i2] > 1)
                sb_printf(&msg, " (%lld occurrences)",
                          blocked.seen_count[i2]);
        }
        if (blocked.n_seen > 4)
            sb_printf(&msg, "; %zu additional reasons in report",
                      blocked.n_seen - 4);
        {
            char name[1024];
            snprintf(name, sizeof name, "%s.mgs.force.json", stem);
            csvw_join(path, sizeof path, outdir, name);
        }
        sb_puts(&msg, "; report=");
        sb_puts(&msg, path);
        out->message = sb_steal(&msg);
    }
    for (i = 0; i < blocked.n_seen; i++)
        free(blocked.seen_text[i]);
    free(blocked.seen_text);
    free(blocked.seen_count);
    jv_free(inventory);
    free(events.v);
    free(error);
    return 0;
}
