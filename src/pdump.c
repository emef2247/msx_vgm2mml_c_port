#include "pdump.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "csvw.h"
#include "jsonw.h"
#include "pyfmt.h"

static const char *row_status(const PlanRow *row)
{
    return row->applied ? "applied" : "expanded_different_commands";
}

/* json.dumps of the hierarchy path dicts covering one unit. */
static char *unit_paths_json(const PlanReport *report, long unit_id)
{
    JVal *arr = jv_array();
    char *text;
    size_t r;
    if (report)
        for (r = 0; r < report->n; r++) {
            const PlanRow *row = &report->v[r];
            JVal *obj;
            if (!(row->unit_start <= unit_id && unit_id < row->unit_end))
                continue;
            obj = jv_object();
            jv_set(obj, "occurrence_id", jv_int(row->occurrence_id));
            jv_set(obj, "pattern_id", jv_int(row->pattern_id));
            jv_set(obj, "depth", jv_int(row->depth));
            jv_set(obj, "status", jv_string(row_status(row)));
            jv_set(obj, "strategy", jv_string("source_plan"));
            jv_set(obj, "candidate_status", jv_string(row_status(row)));
            jv_push(arr, obj);
        }
    text = jv_dumps(arr, 0, 1);
    jv_free(arr);
    return text;
}

typedef struct {
    long unit_id;
    const char *kind;
    char *paths;        /* owned */
} SegMeta;

void pdump_units(const char *dump_path, const PerfChannelDump *channels,
                 size_t nchannels)
{
    StrBuf sb;
    char *prefix, *path;
    FILE *fp;
    size_t c, u, r;
    /* metadata per (channel slot, segment index) */
    SegMeta **metas = (SegMeta **)xmalloc(
        (nchannels ? nchannels : 1) * sizeof *metas);
    size_t *nmetas = (size_t *)xmalloc(
        (nchannels ? nchannels : 1) * sizeof *nmetas);
    long *meta_ch = (long *)xmalloc(
        (nchannels ? nchannels : 1) * sizeof *meta_ch);
    char ***unit_paths = (char ***)xmalloc(
        (nchannels ? nchannels : 1) * sizeof *unit_paths);
    sb_init(&sb);
    sb_puts(&sb, dump_path);
    if (sb.len >= 17 && strcmp(sb.buf + sb.len - 17, ".target_notes.csv") == 0) {
        sb.len -= 17;
        sb.buf[sb.len] = '\0';
    }
    prefix = sb_steal(&sb);
    /* units.csv */
    sb_init(&sb);
    sb_puts(&sb, prefix);
    sb_puts(&sb, ".performed.units.csv");
    path = sb_steal(&sb);
    fp = fopen(path, "wb");
    free(path);
    if (fp) {
        csvw_field(fp, "ch", 1);
        csvw_field(fp, "unit_id", 0);
        csvw_field(fp, "kind", 0);
        csvw_field(fp, "tick_start", 0);
        csvw_field(fp, "tick_end", 0);
        csvw_field(fp, "segment_indices", 0);
        csvw_field(fp, "signature", 0);
        csvw_field(fp, "loop_path", 0);
        csvw_endl(fp);
        for (c = 0; c < nchannels; c++) {
            const PerfChannelDump *channel = &channels[c];
            size_t total_indices = 0, k;
            for (u = 0; u < channel->nunits; u++) {
                long first = channel->unit_first_note[u];
                long last = channel->unit_last_note[u];
                JVal *indices = jv_array();
                char *indices_text, *signature, *paths;
                long m;
                for (m = first; m <= last; m++) {
                    size_t j;
                    for (j = 0; j < channel->note_nindices[m]; j++)
                        jv_push(indices,
                                jv_int((long long)channel->note_indices[m][j]));
                    total_indices += channel->note_nindices[m];
                }
                indices_text = jv_dumps(indices, 0, 1);
                jv_free(indices);
                signature = py_json_key(channel->unit_key[u]);
                paths = unit_paths_json(channel->report, (long)u);
                csvw_int(fp, channel->ch, 1);
                csvw_int(fp, (long)u, 0);
                csvw_field(fp, channel->unit_kind[u], 0);
                csvw_int(fp, channel->note_start[first], 0);
                csvw_int(fp, channel->note_start[last] +
                             channel->note_length[last], 0);
                csvw_field(fp, indices_text, 0);
                csvw_field(fp, signature, 0);
                csvw_field(fp, paths, 0);
                csvw_endl(fp);
                free(indices_text);
                free(signature);
                free(paths);
            }
            (void)k;
            (void)total_indices;
        }
        fclose(fp);
    }
    /* loops.csv */
    sb_init(&sb);
    sb_puts(&sb, prefix);
    sb_puts(&sb, ".performed.loops.csv");
    path = sb_steal(&sb);
    fp = fopen(path, "wb");
    free(path);
    if (fp) {
        static const char *const cols[] = {
            "ch", "occurrence_id", "parent_id", "depth", "pattern_id",
            "unit_start", "unit_end", "unit_width", "repeats", "status",
            "strategy", "candidate_status"
        };
        size_t k;
        for (k = 0; k < sizeof cols / sizeof *cols; k++)
            csvw_field(fp, cols[k], k == 0);
        csvw_endl(fp);
        for (c = 0; c < nchannels; c++) {
            const PerfChannelDump *channel = &channels[c];
            if (!channel->report)
                continue;
            for (r = 0; r < channel->report->n; r++) {
                const PlanRow *row = &channel->report->v[r];
                csvw_int(fp, channel->ch, 1);
                csvw_int(fp, row->occurrence_id, 0);
                if (row->parent_id >= 0)
                    csvw_int(fp, row->parent_id, 0);
                else
                    csvw_field(fp, "", 0);
                csvw_int(fp, row->depth, 0);
                csvw_int(fp, row->pattern_id, 0);
                csvw_int(fp, row->unit_start, 0);
                csvw_int(fp, row->unit_end, 0);
                csvw_int(fp, row->unit_width, 0);
                csvw_int(fp, row->repeats, 0);
                csvw_field(fp, row_status(row), 0);
                csvw_field(fp, "source_plan", 0);
                csvw_field(fp, row_status(row), 0);
                csvw_endl(fp);
            }
        }
        fclose(fp);
    }
    /* segments.csv annotation: metadata is keyed by segment
     * index and set only for indices a performed unit's member
     * notes cover (performed_patterns.py's metadata dict). */
    for (c = 0; c < nchannels; c++) {
        const PerfChannelDump *channel = &channels[c];
        size_t total = 0, ni;
        for (ni = 0; ni < channel->nnotes; ni++) {
            size_t j;
            for (j = 0; j < channel->note_nindices[ni]; j++) {
                long idx = channel->note_indices[ni][j];
                if (idx >= 0 && (size_t)idx + 1 > total)
                    total = (size_t)idx + 1;
            }
        }
        metas[c] = (SegMeta *)xmalloc((total ? total : 1) *
                                      sizeof *metas[c]);
        nmetas[c] = total;
        meta_ch[c] = channel->ch;
        for (ni = 0; ni < total; ni++) {
            metas[c][ni].unit_id = -1;
            metas[c][ni].kind = NULL;
            metas[c][ni].paths = NULL;
        }
        unit_paths[c] = (char **)xmalloc(
            (channel->nunits ? channel->nunits : 1) *
            sizeof *unit_paths[c]);
        for (u = 0; u < channel->nunits; u++) {
            char *paths = unit_paths_json(channel->report, (long)u);
            long first = channel->unit_first_note[u];
            long last = channel->unit_last_note[u];
            long m;
            unit_paths[c][u] = paths;
            for (m = first; m <= last; m++) {
                size_t j;
                for (j = 0; j < channel->note_nindices[m]; j++) {
                    long idx = channel->note_indices[m][j];
                    if (idx < 0 || (size_t)idx >= total)
                        continue;
                    metas[c][idx].unit_id = (long)u;
                    metas[c][idx].kind = channel->unit_kind[u];
                    metas[c][idx].paths = paths;
                }
            }
        }
    }
    sb_init(&sb);
    sb_puts(&sb, prefix);
    sb_puts(&sb, ".segments.csv");
    path = sb_steal(&sb);
    {
        FILE *probe = fopen(path, "rb");
        if (probe) {
            CsvTable table;
            long col_id, col_kind, col_path, chcol;
            long counters[16];
            size_t row;
            fclose(probe);
            if (csvtab_read(path, &table) == 0) {
                col_id = csvtab_ensure_col(&table, "performed_unit_id");
                col_kind = csvtab_ensure_col(&table, "performed_unit_kind");
                col_path = csvtab_ensure_col(&table, "performed_loop_path");
                chcol = csvtab_col(&table, "ch");
                memset(counters, 0, sizeof counters);
                for (row = 0; row < table.nrows; row++) {
                    long ch = strtol(csvtab_get(&table, row, chcol),
                                     NULL, 10);
                    long index = (ch >= 0 && ch < 16)
                        ? counters[ch]++ : 0;
                    const SegMeta *meta = NULL;
                    char buf[32];
                    for (c = 0; c < nchannels; c++)
                        if (meta_ch[c] == ch && index < (long)nmetas[c] &&
                            metas[c][index].unit_id >= 0)
                            meta = &metas[c][index];
                    if (meta) {
                        snprintf(buf, sizeof buf, "%ld", meta->unit_id);
                        csvtab_set(&table, row, col_id, buf);
                        csvtab_set(&table, row, col_kind, meta->kind);
                        csvtab_set(&table, row, col_path, meta->paths);
                    } else {
                        csvtab_set(&table, row, col_path, "[]");
                    }
                }
                csvtab_write(path, &table);
                csvtab_free(&table);
            }
        }
    }
    free(path);
    /* free the shared paths strings once per unit */
    for (c = 0; c < nchannels; c++) {
        for (u = 0; u < channels[c].nunits; u++)
            free(unit_paths[c][u]);
        free(unit_paths[c]);
        free(metas[c]);
    }
    free(unit_paths);
    free(metas);
    free(nmetas);
    free(meta_ch);
    free(prefix);
}
