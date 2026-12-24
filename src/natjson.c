/*
 * natjson.c - see natjson.h.  Field order and value shapes follow
 * dataclasses.asdict(NativePerformance) as serialised by
 * NativePerformance.dump (json.dump with indent=2).  Curve and
 * parameter values reuse the native stage's canonical JSON text
 * through JV_RAW, which the writer re-indents structurally.
 */
#include "natjson.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "csvw.h"
#include "jsondom.h"
#include "loopstruct.h"
#include "sha256.h"

static const char *UNIT_PARAMS_DEFAULT =
    "[[\"boundary_origin\", \"observed_key_or_rhythm_resource\"], "
    "[\"volume_domain\", \"native_attenuation\"]]";
static const char *PERC_PARAMS_DEFAULT =
    "[[\"volume_domain\", \"native_attenuation\"]]";

static char *hex_bytes(const uint8_t *data, size_t n)
{
    char *out = (char *)xmalloc(n * 2 + 1);
    size_t i;
    for (i = 0; i < n; i++)
        snprintf(out + i * 2, 3, "%02x", data[i]);
    out[n * 2] = '\0';
    return out;
}

/* ---------------------------------------------------------------- */
/* _patterns                                                         */
/* ---------------------------------------------------------------- */

typedef struct {
    int device;
    const char *section;
    long channel;
    size_t *unit_indices;
    size_t n;
} Group;

static int group_cmp(const void *a, const void *b, const Builder *bd)
{
    const Group *x = (const Group *)a, *y = (const Group *)b;
    int c = strcmp(bd->devices[x->device].device_id,
                   bd->devices[y->device].device_id);
    if (c)
        return c;
    c = strcmp(x->section, y->section);
    if (c)
        return c;
    if (x->channel != y->channel)
        return x->channel < y->channel ? -1 : 1;
    return 0;
}

static int unit_order_cmp(const Builder *b, size_t ia, size_t ib)
{
    const Unit *x = &b->units[ia], *y = &b->units[ib];
    if (x->start != y->start)
        return x->start < y->start ? -1 : 1;
    if (x->end != y->end)
        return x->end < y->end ? -1 : 1;
    return strcmp(x->unit_id, y->unit_id);
}

static Key *curve_key_pitch(const DCurve *curve, uint64_t start)
{
    Key **items = (Key **)xmalloc((curve->n ? curve->n : 1) * sizeof *items);
    size_t i;
    for (i = 0; i < curve->n; i++) {
        Key **point = (Key **)xmalloc(2 * sizeof *point);
        point[0] = key_int((long long)(curve->v[i].sample - start));
        point[1] = curve->v[i].has ? key_dbl(curve->v[i].v) : key_none();
        items[i] = key_tup(point, 2);
    }
    return key_tup(items, curve->n);
}

static Key *curve_key_level(const Unit *u, uint64_t start)
{
    const ICurve *curve = &u->volume;
    Key **items;
    size_t i;
    if (u->volume_json) {
        /* HuC6280 (level, left, right) tuples stored as JSON text;
         * parse them back into key tuples. */
        JDValue *parsed = jd_parse(u->volume_json);
        size_t n = parsed && parsed->type == JD_ARRAY ? parsed->count : 0;
        items = (Key **)xmalloc((n ? n : 1) * sizeof *items);
        for (i = 0; i < n; i++) {
            const JDValue *point_v = parsed->items[i];
            const JDValue *value = point_v->items[1];
            Key **point = (Key **)xmalloc(2 * sizeof *point);
            Key **triple = (Key **)xmalloc(3 * sizeof *triple);
            size_t k;
            point[0] = key_int(jd_int(point_v->items[0], 0)
                               - (long long)start);
            for (k = 0; k < 3; k++)
                triple[k] = key_int(jd_int(value->items[k], 0));
            point[1] = key_tup(triple, 3);
            items[i] = key_tup(point, 2);
        }
        jd_free(parsed);
        return key_tup(items, n);
    }
    items = (Key **)xmalloc((curve->n ? curve->n : 1) * sizeof *items);
    for (i = 0; i < curve->n; i++) {
        Key **point = (Key **)xmalloc(2 * sizeof *point);
        point[0] = key_int((long long)(curve->v[i].sample - start));
        point[1] = curve->v[i].has ? key_int(curve->v[i].v) : key_none();
        items[i] = key_tup(point, 2);
    }
    return key_tup(items, curve->n);
}

static Key *curve_key_voice(const Builder *b, const VCurve *curve,
                            uint64_t start)
{
    Key **items = (Key **)xmalloc((curve->n ? curve->n : 1) * sizeof *items);
    size_t i;
    for (i = 0; i < curve->n; i++) {
        Key **point = (Key **)xmalloc(2 * sizeof *point);
        point[0] = key_int((long long)(curve->v[i].sample - start));
        point[1] = key_str(b->voices[curve->v[i].voice].voice_id);
        items[i] = key_tup(point, 2);
    }
    return key_tup(items, curve->n);
}

static void visit_patterns(const Builder *b, const Group *group,
                           LSNode *const *nodes, size_t n_nodes,
                           int depth, const Unit **rows, JVal *patterns)
{
    size_t i;
    for (i = 0; i < n_nodes; i++) {
        const LSNode *node = nodes[i];
        JVal *pattern, *ids;
        int width, k;
        if (!node->n_children)
            continue;
        width = (node->end - node->start) / node->repeats;
        pattern = jv_object();
        jv_set(pattern, "device_id",
               jv_string(b->devices[group->device].device_id));
        jv_set(pattern, "section", jv_string(group->section));
        jv_set(pattern, "channel", jv_int(group->channel));
        jv_set(pattern, "start_unit", jv_int(node->start));
        jv_set(pattern, "end_unit", jv_int(node->end));
        jv_set(pattern, "body_units", jv_int(width));
        jv_set(pattern, "repeats", jv_int(node->repeats));
        jv_set(pattern, "depth", jv_int(depth));
        ids = jv_array();
        for (k = 0; k < width; k++)
            jv_push(ids, jv_string(rows[node->start + k]->unit_id));
        jv_set(pattern, "body_unit_ids", ids);
        jv_set(pattern, "equality_basis",
               jv_string("complete unit duration/gap/pitch/volume/voice; "
                         "native shared controls remain separate"));
        jv_set(pattern, "executable", jv_bool(0));
        jv_push(patterns, pattern);
        visit_patterns(b, group, node->children, node->n_children,
                       depth + 1, rows, patterns);
    }
}

/* Runs _patterns: writes the loop CSVs, fills patterns and
 * artifacts (prefix strings). */
static void run_patterns(const Builder *b, const char *outdir,
                         const char *stem, uint64_t end_sample,
                         JVal *patterns, JVal *artifacts)
{
    Group *groups = NULL;
    size_t n_groups = 0, cap_groups = 0, i, j;
    for (i = 0; i < b->n_units; i++) {
        const Unit *u = &b->units[i];
        const char *role = u->role ? u->role : "melody";
        const char *section = u->section ? u->section : "fm";
        Group *group = NULL;
        if (strcmp(role, "pcm") == 0 || strcmp(role, "sample") == 0)
            continue;
        for (j = 0; j < n_groups; j++) {
            if (groups[j].device == u->device
                && strcmp(groups[j].section, section) == 0
                && groups[j].channel == u->channel)
                group = &groups[j];
        }
        if (!group) {
            if (n_groups == cap_groups) {
                cap_groups = cap_groups ? cap_groups * 2 : 8;
                groups = (Group *)xrealloc(groups,
                                           cap_groups * sizeof *groups);
            }
            group = &groups[n_groups++];
            group->device = u->device;
            group->section = section;
            group->channel = u->channel;
            group->unit_indices = NULL;
            group->n = 0;
        }
        group->unit_indices = (size_t *)xrealloc(
            group->unit_indices, (group->n + 1) * sizeof(size_t));
        group->unit_indices[group->n++] = i;
    }
    /* sorted(parts.items()): sort groups by (device_id, section,
     * channel).  Insertion sort (few groups). */
    for (i = 1; i < n_groups; i++) {
        Group tmp = groups[i];
        j = i;
        while (j > 0 && group_cmp(&groups[j - 1], &tmp, b) > 0) {
            groups[j] = groups[j - 1];
            j--;
        }
        groups[j] = tmp;
    }
    for (i = 0; i < n_groups; i++) {
        Group *group = &groups[i];
        const Unit **rows;
        Key **keys;
        LoopStruct ls;
        char prefix[1200], dev[128];
        size_t k;
        /* rows sorted by (start, end, unit_id) */
        for (j = 1; j < group->n; j++) {
            size_t tmp = group->unit_indices[j];
            size_t m = j;
            while (m > 0 && unit_order_cmp(b, group->unit_indices[m - 1],
                                           tmp) > 0) {
                group->unit_indices[m] = group->unit_indices[m - 1];
                m--;
            }
            group->unit_indices[m] = tmp;
        }
        rows = (const Unit **)xmalloc((group->n ? group->n : 1)
                                      * sizeof *rows);
        keys = (Key **)xmalloc((group->n ? group->n : 1) * sizeof *keys);
        for (k = 0; k < group->n; k++) {
            const Unit *u = &b->units[group->unit_indices[k]];
            uint64_t next_start = k + 1 < group->n
                ? b->units[group->unit_indices[k + 1]].start : end_sample;
            Key **items = (Key **)xmalloc(6 * sizeof *items);
            rows[k] = u;
            items[0] = key_int((long long)(u->end - u->start));
            items[1] = key_int((long long)(next_start - u->end));
            items[2] = curve_key_pitch(&u->pitch, u->start);
            items[3] = curve_key_level(u, u->start);
            items[4] = curve_key_voice(b, &u->voice, u->start);
            items[5] = key_str(u->role ? u->role : "melody");
            keys[k] = key_tup(items, 6);
        }
        ls_build((const Key *const *)keys, group->n, &ls);
        snprintf(dev, sizeof dev, "%s",
                 b->devices[group->device].device_id);
        for (k = 0; dev[k]; k++)
            if (dev[k] == ':')
                dev[k] = '_';
        snprintf(prefix, sizeof prefix, "%s/%s.native_music.%s.%s.ch%ld",
                 outdir, stem, dev, group->section, group->channel);
        ls_dump(&ls, (const Key *const *)keys, prefix);
        jv_push(artifacts, jv_string(prefix));
        visit_patterns(b, group, ls.tree, ls.n_tree, 0, rows, patterns);
        ls_free(&ls);
        for (k = 0; k < group->n; k++)
            key_free(keys[k]);
        free(keys);
        free(rows);
    }
    for (i = 0; i < n_groups; i++)
        free(groups[i].unit_indices);
    free(groups);
}

/* ---------------------------------------------------------------- */

static JVal *pair(const char *key, JVal *value)
{
    JVal *row = jv_array();
    jv_push(row, jv_string(key));
    jv_push(row, value);
    return row;
}

int natjson_write(const Builder *b, const NatDiag *diag,
                  const char *outdir, const char *stem,
                  JVal **performance_out, char **err)
{
    JVal *root = jv_object();
    JVal *patterns = jv_array();
    JVal *artifacts = jv_array();
    char path[1200], name[1024];
    size_t i, j;
    char *gd3_hex;
    const JVal *loop_status = NULL;
    long long loop_sample = -1;
    long long loop_order = -1;

    *err = NULL;
    *performance_out = NULL;

    /* GD3 block (build_native_performance raises on malformed). */
    {
        uint32_t offset = b->raw_size >= 0x18
            ? (uint32_t)b->raw[0x14] | ((uint32_t)b->raw[0x15] << 8)
                | ((uint32_t)b->raw[0x16] << 16)
                | ((uint32_t)b->raw[0x17] << 24)
            : 0;
        if (!offset) {
            gd3_hex = xstrdup("");
        } else {
            size_t address = 0x14 + offset;
            uint32_t length;
            if (address + 12 > b->raw_size
                || memcmp(b->raw + address, "Gd3 ", 4) != 0) {
                *err = xstrdup("Invalid native source GD3 metadata");
                jv_free(root);
                jv_free(patterns);
                jv_free(artifacts);
                return -1;
            }
            length = ((uint32_t)b->raw[address + 8]
                | ((uint32_t)b->raw[address + 9] << 8)
                | ((uint32_t)b->raw[address + 10] << 16)
                | ((uint32_t)b->raw[address + 11] << 24)) + 12;
            if (address + length > b->raw_size) {
                *err = xstrdup("Truncated native source GD3 metadata");
                jv_free(root);
                jv_free(patterns);
                jv_free(artifacts);
                return -1;
            }
            gd3_hex = hex_bytes(b->raw + address, length);
        }
    }
    if (diag->report) {
        for (i = 0; i < diag->report->on; i++)
            if (strcmp(diag->report->keys[i], "loop") == 0)
                loop_status = diag->report->vals[i];
    }
    if (loop_status && loop_status->kind == JV_OBJECT) {
        const JVal *status = NULL, *address_v = NULL, *start_v = NULL;
        for (i = 0; i < loop_status->on; i++) {
            if (strcmp(loop_status->keys[i], "status") == 0)
                status = loop_status->vals[i];
            if (strcmp(loop_status->keys[i], "loop_address") == 0)
                address_v = loop_status->vals[i];
            if (strcmp(loop_status->keys[i], "loop_start_samples") == 0)
                start_v = loop_status->vals[i];
        }
        if (status && status->kind == JV_STRING
            && strcmp(status->text, "valid") == 0) {
            if (start_v && start_v->kind == JV_INT)
                loop_sample = start_v->integer;
            if (address_v && address_v->kind == JV_INT) {
                for (j = 0; j < diag->n_events; j++)
                    if ((long long)diag->events[j].address
                        == address_v->integer) {
                        loop_order = (long long)j;
                        break;
                    }
            }
        }
    }

    run_patterns(b, outdir, stem, diag->source_end_sample, patterns,
                 artifacts);

    /* devices, sorted by device_id */
    {
        JVal *devices = jv_array();
        size_t *order = (size_t *)xmalloc((b->n_devices ? b->n_devices : 1)
                                          * sizeof *order);
        for (i = 0; i < b->n_devices; i++)
            order[i] = i;
        for (i = 1; i < b->n_devices; i++) {
            size_t tmp = order[i];
            size_t m = i;
            while (m > 0 && strcmp(b->devices[order[m - 1]].device_id,
                                   b->devices[tmp].device_id) > 0) {
                order[m] = order[m - 1];
                m--;
            }
            order[m] = tmp;
        }
        for (i = 0; i < b->n_devices; i++) {
            const Device *d = &b->devices[order[i]];
            JVal *device = jv_object();
            jv_set(device, "device_id", jv_string(d->device_id));
            jv_set(device, "chip", jv_string(d->chip));
            jv_set(device, "instance", jv_int(d->instance));
            jv_set(device, "clock_hz", jv_int((long long)d->clock_hz));
            jv_set(device, "clock_raw", jv_int((long long)d->clock_raw));
            jv_set(device, "parameters", jv_raw(d->params_json));
            jv_push(devices, device);
        }
        free(order);
        jv_set(root, "devices", devices);
    }
    /* units */
    {
        JVal *units = jv_array();
        for (i = 0; i < b->n_units; i++) {
            const Unit *u = &b->units[i];
            JVal *unit = jv_object();
            char *text;
            jv_set(unit, "unit_id", jv_string(u->unit_id));
            jv_set(unit, "device_id",
                   jv_string(b->devices[u->device].device_id));
            jv_set(unit, "section",
                   jv_string(u->section ? u->section : "fm"));
            jv_set(unit, "channel", jv_int(u->channel));
            jv_set(unit, "start_sample", jv_int((long long)u->start));
            jv_set(unit, "end_sample", jv_int((long long)u->end));
            text = curve_pitch_json(b, &u->pitch);
            jv_set(unit, "pitch_curve", jv_raw(text));
            free(text);
            if (u->volume_json) {
                jv_set(unit, "volume_curve", jv_raw(u->volume_json));
            } else {
                text = curve_level_json(b, &u->volume);
                jv_set(unit, "volume_curve", jv_raw(text));
                free(text);
            }
            text = curve_voice_json(b, &u->voice);
            jv_set(unit, "voice_curve", jv_raw(text));
            free(text);
            text = cids_json(b, u->cids, u->n_cids);
            jv_set(unit, "control_ids", jv_raw(text));
            free(text);
            jv_set(unit, "source_indices",
                   jv_raw(u->source_indices_json
                              ? u->source_indices_json : "[]"));
            jv_set(unit, "role", jv_string(u->role ? u->role : "melody"));
            jv_set(unit, "parameters",
                   jv_raw(u->params_json ? u->params_json
                                         : UNIT_PARAMS_DEFAULT));
            jv_push(units, unit);
        }
        jv_set(root, "units", units);
    }
    /* controls */
    {
        JVal *controls = jv_array();
        for (i = 0; i < b->n_controls; i++) {
            const Control *c = &b->controls[i];
            JVal *control = jv_object();
            char *text;
            jv_set(control, "control_id", jv_string(c->control_id));
            jv_set(control, "device_id",
                   jv_string(b->devices[c->device].device_id));
            jv_set(control, "section", jv_string(c->section));
            if (c->channel >= 0)
                jv_set(control, "channel", jv_int(c->channel));
            else
                jv_set(control, "channel", jv_null());
            jv_set(control, "sample", jv_int((long long)c->sample));
            jv_set(control, "order", jv_int(c->order));
            jv_set(control, "kind", jv_string(c->kind));
            jv_set(control, "parameters", jv_raw(c->params_json));
            jv_set(control, "source_event_id",
                   jv_int(c->source_event_id));
            jv_set(control, "source_indices", jv_raw("[]"));
            text = unit_ids_json(b, c);
            jv_set(control, "unit_ids", jv_raw(text));
            free(text);
            jv_push(controls, control);
        }
        jv_set(root, "controls", controls);
    }
    /* voices */
    {
        JVal *voices = jv_array();
        for (i = 0; i < b->n_voices; i++) {
            const Voice *v = &b->voices[i];
            JVal *voice = jv_object();
            jv_set(voice, "voice_id", jv_string(v->voice_id));
            jv_set(voice, "device_id",
                   jv_string(b->devices[v->device].device_id));
            jv_set(voice, "section", jv_string(v->section));
            jv_set(voice, "parameters", jv_raw(v->params_json));
            jv_push(voices, voice);
        }
        jv_set(root, "voices", voices);
    }
    /* percussion */
    {
        JVal *percussion = jv_array();
        size_t *seen = (size_t *)calloc(b->n_devices ? b->n_devices : 1,
                                        sizeof(size_t));
        for (i = 0; i < b->n_percs; i++) {
            const Perc *p = &b->percs[i];
            JVal *perc = jv_object();
            char id[160], inst[16];
            char *text;
            snprintf(id, sizeof id, "%s:rhythm:%zu",
                     b->devices[p->device].device_id, seen[p->device]++);
            snprintf(inst, sizeof inst, "%d", p->instrument);
            jv_set(perc, "event_id", jv_string(id));
            jv_set(perc, "device_id",
                   jv_string(b->devices[p->device].device_id));
            jv_set(perc, "instrument_id", jv_string(inst));
            jv_set(perc, "instrument_family", jv_string(p->family));
            jv_set(perc, "start_sample", jv_int((long long)p->start));
            if (p->has_stop)
                jv_set(perc, "stop_sample", jv_int((long long)p->stop));
            else
                jv_set(perc, "stop_sample", jv_null());
            text = curve_level_json(b, &p->volume);
            jv_set(perc, "volume_curve", jv_raw(text));
            free(text);
            jv_set(perc, "pitch_curve", jv_raw("[]"));
            text = cids_json(b, p->cids, p->n_cids);
            jv_set(perc, "control_ids", jv_raw(text));
            free(text);
            jv_set(perc, "observed", jv_bool(1));
            jv_set(perc, "parameters",
                   jv_raw(p->params_json ? p->params_json
                                         : PERC_PARAMS_DEFAULT));
            jv_push(percussion, perc);
        }
        free(seen);
        jv_set(root, "percussion", percussion);
    }
    /* pcm_packets */
    {
        JVal *packets = jv_array();
        for (i = 0; i < b->n_packets; i++) {
            const Packet *p = &b->packets[i];
            JVal *packet = jv_object();
            StrBuf sb;
            sb_init(&sb);
            sb_putc(&sb, '[');
            for (j = 0; j < p->n_deps; j++) {
                if (j)
                    sb_puts(&sb, ", ");
                sb_printf(&sb, "\"%s\"", b->packets[p->deps[j]].packet_id);
            }
            sb_putc(&sb, ']');
            jv_set(packet, "packet_id", jv_string(p->packet_id));
            jv_set(packet, "sample", jv_int((long long)p->sample));
            jv_set(packet, "order", jv_int(p->order));
            jv_set(packet, "command_hex", jv_string(p->command_hex));
            jv_set(packet, "chip", jv_string(p->chip));
            jv_set(packet, "kind", jv_string(p->kind));
            jv_set(packet, "dependencies", jv_raw(sb.buf ? sb.buf : "[]"));
            sb_free(&sb);
            jv_set(packet, "source_event_id",
                   jv_int(p->source_event_id));
            jv_push(packets, packet);
        }
        jv_set(root, "pcm_packets", packets);
    }
    jv_set(root, "end_sample", jv_int((long long)b->end_sample));
    jv_set(root, "source_sha256", jv_string(diag->source_sha256));
    {
        char *hex = hex_bytes(b->raw, b->nstart);
        jv_set(root, "source_header_hex", jv_string_owned(hex));
    }
    if (loop_sample >= 0)
        jv_set(root, "song_loop_sample", jv_int(loop_sample));
    else
        jv_set(root, "song_loop_sample", jv_null());
    if (loop_order >= 0)
        jv_set(root, "song_loop_order", jv_int(loop_order));
    else
        jv_set(root, "song_loop_order", jv_null());
    /* metadata */
    {
        JVal *metadata = jv_array();
        char source_path[1200], name2[1024];
        int wait_override = 0;
        for (i = 0; i < diag->n_events; i++)
            if (diag->events[i].command == 0x64)
                wait_override = 1;
        jv_push(metadata, pair("gd3_hex", jv_string(gd3_hex)));
        jv_push(metadata, pair("native_analysis",
                               jv_clone(diag->report)));
        jv_push(metadata, pair("pattern_artifacts", artifacts));
        jv_push(metadata, pair("wait_override_in_loop",
                               jv_bool(loop_sample >= 0 && wait_override)));
        snprintf(name2, sizeof name2, "%s.native.source.json", stem);
        csvw_join(source_path, sizeof source_path, outdir, name2);
        {
            /* Path.resolve(): absolutise against the cwd when the
             * joined path is relative. */
            char resolved[2400];
            if (source_path[0] == '/') {
                snprintf(resolved, sizeof resolved, "%s", source_path);
            } else {
                char cwd[1024];
                if (getcwd(cwd, sizeof cwd))
                    snprintf(resolved, sizeof resolved, "%s/%s", cwd,
                             source_path);
                else
                    snprintf(resolved, sizeof resolved, "%s", source_path);
            }
            jv_push(metadata, pair("native_source_evidence",
                                   jv_string(resolved)));
        }
        jv_push(metadata, pair("opm_unwritten_fraction_assumption",
                               jv_string("Derived pitch assumes reset KF=0; "
                                         "native unknown state remains "
                                         "unknown")));
        jv_push(metadata, pair("pcm_policy",
                               jv_string("original native commands/data/"
                                         "stream dependencies; no bank "
                                         "conversion or waveform "
                                         "generation")));
        jv_set(root, "metadata", metadata);
    }
    free(gd3_hex);
    if (b->decisions)
        jv_set(root, "decisions", jv_clone(b->decisions));
    else
        jv_set(root, "decisions", jv_array());
    jv_set(root, "patterns", patterns);

    /* pcm_assets */
    {
        JVal *assets = jv_array();
        for (i = 0; i < b->n_assets; i++) {
            const PcmAsset *a = &b->assets[i];
            JVal *asset = jv_object();
            StrBuf sb, ib;
            sb_init(&sb);
            sb_putc(&sb, '[');
            for (j = 0; j < a->n_samples; j++) {
                if (j)
                    sb_puts(&sb, ", ");
                sb_printf(&sb, "%d", a->samples[j]);
            }
            sb_putc(&sb, ']');
            sb_init(&ib);
            sb_putc(&ib, '[');
            for (j = 0; j < a->n_ids; j++) {
                if (j)
                    sb_puts(&ib, ", ");
                sb_printf(&ib, "%ld", a->source_ids[j]);
            }
            sb_putc(&ib, ']');
            jv_set(asset, "asset_id", jv_string(a->asset_id));
            jv_set(asset, "device_id",
                   jv_string(b->devices[a->device].device_id));
            jv_set(asset, "start_sample", jv_int((long long)a->start));
            jv_set(asset, "end_sample", jv_int((long long)a->end));
            if (a->rate_is_int)
                jv_set(asset, "rate_hz", jv_int((long long)a->rate_hz));
            else
                jv_set(asset, "rate_hz", jv_double(a->rate_hz));
            jv_set(asset, "samples", jv_raw(sb.buf ? sb.buf : "[]"));
            sb_free(&sb);
            jv_set(asset, "source_event_ids",
                   jv_raw(ib.buf ? ib.buf : "[]"));
            sb_free(&ib);
            jv_set(asset, "parameters", jv_raw(a->params_json));
            jv_push(assets, asset);
        }
        jv_set(root, "pcm_assets", assets);
    }
    jv_set(root, "sample_rate", jv_int(44100));
    jv_set(root, "time_domain", jv_string("original_source_samples"));
    jv_set(root, "projection_applied", jv_bool(0));
    jv_set(root, "patterns_are_descriptive", jv_bool(1));

    snprintf(name, sizeof name, "%s.native_music.json", stem);
    csvw_join(path, sizeof path, outdir, name);
    jv_write_file(path, root);
    *performance_out = root;
    return 0;
}
