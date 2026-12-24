#include "oseg.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "util.h"

static long seg_long(const Segment *sg, int field)
{
    const char *v = sg->vals[field];
    return v ? strtol(v, NULL, 10) : 0;
}

static int seg_has(const Segment *sg, int field)
{
    const char *v = sg->vals[field];
    return v && v[0];
}

int oseg_build(const SegmentList *list, OSegSet *out)
{
    size_t counts[OSEG_MAX_CH] = {0};
    size_t fill[OSEG_MAX_CH] = {0};
    size_t i;
    int ch;
    memset(out, 0, sizeof *out);
    for (i = 0; i < list->count; i++) {
        long c = seg_long(&list->segs[i], S_CH);
        if (c >= 0 && c < OSEG_MAX_CH)
            counts[c]++;
    }
    for (ch = 0; ch < OSEG_MAX_CH; ch++)
        out->rows[ch] = (OSeg *)xmalloc(
            (counts[ch] ? counts[ch] : 1) * sizeof(OSeg));
    for (i = 0; i < list->count; i++) {
        const Segment *sg = &list->segs[i];
        long c = seg_long(sg, S_CH);
        OSeg *row;
        if (c < 0 || c >= OSEG_MAX_CH)
            continue;
        row = &out->rows[c][fill[c]++];
        memset(row, 0, sizeof *row);
        row->seg = sg;
        row->ev_type = sg->vals[S_EV_TYPE] ? sg->vals[S_EV_TYPE] : "";
        row->time = sg->vals[S_TIME] ? strtod(sg->vals[S_TIME], NULL) : 0.0;
        row->ch = c;
        row->ticks = seg_long(sg, S_TICKS);
        row->tick_start = seg_long(sg, S_TICK_START);
        row->tick_end = seg_long(sg, S_TICK_END);
        row->onset = seg_long(sg, S_ONSET);
        row->keyon = seg_long(sg, S_KEYON) != 0;
        row->key_on_edge = seg_long(sg, S_KEY_ON_EDGE) != 0;
        row->is_legato = seg_long(sg, S_IS_LEGATO) != 0;
        row->is_vibrato = seg_long(sg, S_IS_VIBRATO) != 0;
        row->is_portamento = seg_long(sg, S_IS_PORTAMENTO) != 0;
        row->is_envelope = seg_long(sg, S_IS_ENVELOPE) != 0;
        row->is_ryt = seg_long(sg, S_IS_RYT) != 0;
        row->fnum = seg_long(sg, S_FNUM);
        row->block = seg_long(sg, S_BLOCK);
        row->inst = seg_long(sg, S_INST);
        row->vol = seg_long(sg, S_VOL);
        row->sus = seg_long(sg, S_SUS);
        row->fnum_ch6 = seg_long(sg, S_FNUM_CH6);
        row->block_ch6 = seg_long(sg, S_BLOCK_CH6);
        row->fnum_ch7 = seg_long(sg, S_FNUM_CH7);
        row->block_ch7 = seg_long(sg, S_BLOCK_CH7);
        row->fnum_ch8 = seg_long(sg, S_FNUM_CH8);
        row->block_ch8 = seg_long(sg, S_BLOCK_CH8);
        row->has_vgmticks = seg_has(sg, S_VGMTICKS);
        row->vgmticks = row->has_vgmticks ? seg_long(sg, S_VGMTICKS) : 0;
        row->has_vgmticks_end = seg_has(sg, S_VGMTICKS_END);
        row->vgmticks_end = row->has_vgmticks_end
                                ? seg_long(sg, S_VGMTICKS_END) : 0;
        out->n[c] = fill[c];
    }
    return 0;
}

void oseg_free(OSegSet *set)
{
    int ch;
    for (ch = 0; ch < OSEG_MAX_CH; ch++) {
        free(set->rows[ch]);
        set->rows[ch] = NULL;
        set->n[ch] = 0;
    }
}

/* ---- voice-CSV patch updates ---- */

static int hexval(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

/* Split one CSV row text into up to max_fields borrowed spans. */
static int split_fields(const char *text, const char **fields,
                        size_t *lens, int max_fields)
{
    int n = 0;
    const char *p = text;
    while (n < max_fields) {
        const char *comma = strchr(p, ',');
        fields[n] = p;
        if (!comma) {
            lens[n] = strlen(p);
            return n + 1;
        }
        lens[n] = (size_t)(comma - p);
        n++;
        p = comma + 1;
    }
    return n;
}

static long long field_ll(const char *p, size_t len)
{
    char tmp[32];
    size_t n = len < 31 ? len : 31;
    memcpy(tmp, p, n);
    tmp[n] = '\0';
    return strtoll(tmp, NULL, 10);
}

void patch_updates_collect(const OpllState *opll, int key_field,
                           PatchUpdates *out)
{
    size_t i;
    memset(out, 0, sizeof *out);
    for (i = 0; i < opll->voice.count; i++) {
        const char *fields[9];
        size_t lens[9];
        int nf = split_fields(opll->voice.rows[i].text, fields, lens, 9);
        PatchUpdate *u;
        int b, ok = 1;
        if (nf <= key_field || nf <= 6)
            continue;
        if (lens[0] != 5 || memcmp(fields[0], "patch", 5) != 0)
            continue;
        if (out->n == out->cap) {
            out->cap = out->cap ? out->cap * 2 : 16;
            out->v = (PatchUpdate *)xrealloc(out->v,
                                             out->cap * sizeof *out->v);
        }
        u = &out->v[out->n];
        u->key = field_ll(fields[key_field], lens[key_field]);
        /* patch_hex (stripped), bytes from hex pairs */
        {
            const char *hex = fields[6];
            size_t hlen = lens[6];
            while (hlen && (*hex == ' ' || *hex == '\t')) {
                hex++;
                hlen--;
            }
            while (hlen && (hex[hlen - 1] == ' ' || hex[hlen - 1] == '\t'))
                hlen--;
            for (b = 0; b < 8; b++) {
                size_t i0 = (size_t)b * 2;
                int hi, lo = 0;
                if (i0 >= hlen) {
                    ok = 0;
                    break;
                }
                hi = hexval(hex[i0]);
                if (hi < 0) {
                    ok = 0;
                    break;
                }
                if (i0 + 1 < hlen) {
                    lo = hexval(hex[i0 + 1]);
                    if (lo < 0) {
                        ok = 0;
                        break;
                    }
                    u->patch[b] = (uint8_t)(hi * 16 + lo);
                } else {
                    u->patch[b] = (uint8_t)hi;
                }
            }
        }
        if (ok)
            out->n++;
    }
}

void patch_updates_free(PatchUpdates *updates)
{
    free(updates->v);
    memset(updates, 0, sizeof *updates);
}

void patch_updates_sort(PatchUpdates *updates)
{
    /* Insertion sort: stable, and update lists are short. */
    size_t i, j;
    for (i = 1; i < updates->n; i++) {
        PatchUpdate tmp = updates->v[i];
        for (j = i; j > 0 && updates->v[j - 1].key > tmp.key; j--)
            updates->v[j] = updates->v[j - 1];
        updates->v[j] = tmp;
    }
}

void patch_at(const PatchUpdates *updates, long long key, uint8_t out[8])
{
    /* bisect_right over the keys, minus one. */
    size_t lo = 0, hi = updates->n;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (updates->v[mid].key <= key)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (lo == 0)
        memset(out, 0, 8);
    else
        memcpy(out, updates->v[lo - 1].patch, 8);
}

long py_round(double x)
{
    return (long)nearbyint(x);
}

long long py_round_frac(long long num, long long den)
{
    long long q = num / den;
    long long r = num % den;
    long long ar = r < 0 ? -r : r;
    long long aden = den < 0 ? -den : den;
    if (2 * ar > aden)
        q += (num < 0) != (den < 0) ? -1 : 1;
    else if (2 * ar == aden && (q % 2 != 0))
        q += (num < 0) != (den < 0) ? -1 : 1;
    return q;
}
