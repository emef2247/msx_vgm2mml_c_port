#include "pass.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* Column names in trace-header order (slots 0..55), then the
 * unnamed field and the appended keys. */
static const char *const KEY_NAMES[PASS_MAXKEYS] = {
    "#type", "time", "ch", "ticks", "l", "fl", "kl", "vl",
    "beat_pos", "beat", "fb", "kb", "vb", "keyon", "is_legato",
    "is_vibrato", "is_portamento", "is_envelope", "fnum", "block",
    "inst", "vol", "sus", "scale", "ioi", "onset", "tempo",
    "is_ryt", "r_tempo", "r_ioi", "r_mode_ioi", "r_hh_ioi",
    "r_hh_mode_ioi", "BdSdTomTcHH", "bd", "sd", "tom", "tc", "hh",
    "bd_vol", "sd_vol", "tom_vol", "tc_vol", "hh_vol",
    "fnum_ch6", "vol_ch6", "sus_ch6", "block_ch6",
    "fnum_ch7", "vol_ch7", "sus_ch7", "block_ch7",
    "fnum_ch8", "vol_ch8", "sus_ch8", "block_ch8",
    "", "vgmticks", "vgmticks_end", "key_on_edge",
    "tick_start", "tick_end"
};

/* ------------------------------------------------------------------ */
/* Value helpers (mirroring the passes' _ival and value writes)        */
/* ------------------------------------------------------------------ */

/* Python int(v) as used by _ival: ''/None/unparseable -> default. */
static long ev_int_d(const PassEvent *ev, int key, long dflt)
{
    const char *s = ev->vals[key];
    char *end;
    long v;
    if (!s || !*s)
        return dflt;
    v = strtol(s, &end, 10);
    if (end == s || *end != '\0')
        return dflt;
    return v;
}

static long ev_int(const PassEvent *ev, int key)
{
    return ev_int_d(ev, key, 0);
}

long pass_ev_int_d(const PassEvent *ev, int key, long dflt)
{
    return ev_int_d(ev, key, dflt);
}

long pass_ev_int(const PassEvent *ev, int key)
{
    return ev_int(ev, key);
}

const char *pass_ev_str(const PassEvent *ev, int key)
{
    return ev->vals[key] ? ev->vals[key] : "";
}

static void ev_set_str(PassEvent *ev, int key, const char *value)
{
    free(ev->vals[key]);
    ev->vals[key] = strdup(value);
}

static void ev_set_int(PassEvent *ev, int key, long value)
{
    char tmp[32];
    snprintf(tmp, sizeof tmp, "%ld", value);
    ev_set_str(ev, key, tmp);
}

static void ev_set_double(PassEvent *ev, int key, double value)
{
    char tmp[64];
    opll_fmt_double(tmp, sizeof tmp, value);
    ev_set_str(ev, key, tmp);
}

static int ev_type_is(const PassEvent *ev, const char *type)
{
    return ev->vals[P_TYPE] && strcmp(ev->vals[P_TYPE], type) == 0;
}

static void event_clear(PassEvent *ev)
{
    int k;
    for (k = 0; k < PASS_MAXKEYS; k++) {
        free(ev->vals[k]);
        ev->vals[k] = NULL;
    }
}

static void event_copy(PassEvent *dst, const PassEvent *src)
{
    int k;
    for (k = 0; k < PASS_MAXKEYS; k++)
        dst->vals[k] = src->vals[k] ? strdup(src->vals[k]) : NULL;
}

static void list_push(PassList *list, PassEvent *ev)
{
    if (list->count == list->cap) {
        list->cap = list->cap ? list->cap * 2 : 64;
        list->evs = (PassEvent *)realloc(list->evs,
                                         list->cap * sizeof *list->evs);
    }
    list->evs[list->count++] = *ev;
}

/* ------------------------------------------------------------------ */
/* Build events from the tracker rows                                  */
/* ------------------------------------------------------------------ */

int pass_build_events(const OpllState *s, PassList *out)
{
    size_t i;
    int k;

    memset(out, 0, sizeof *out);
    out->include_vgmticks = s->include_vgmticks;
    /* Dump key order: trace columns, the unnamed field, then the
     * variant's appended keys, with key_on_edge last (appended by
     * pass 2 in Python's dict order). */
    for (k = 0; k <= P_UNNAMED; k++)
        out->key_order[out->nkeys++] = k;
    if (s->include_vgmticks) {
        out->key_order[out->nkeys++] = P_VGMTICKS;
        out->key_order[out->nkeys++] = P_VGMTICKS_END;
    }
    out->key_order[out->nkeys++] = P_KEY_ON_EDGE;

    for (i = 0; i < s->trace.count; i++) {
        const OpllRow *row = &s->trace.rows[i];
        PassEvent ev;
        char *copy, *p, *comma;
        int field = 0;
        int want = s->include_vgmticks ? 58 : 56;

        memset(&ev, 0, sizeof ev);
        copy = strdup(row->text);
        p = copy;
        while (field < want) {
            comma = strchr(p, ',');
            if (comma)
                *comma = '\0';
            ev.vals[field++] = strdup(p);
            if (!comma)
                break;
            p = comma + 1;
        }
        free(copy);
        if (field != want) {
            event_clear(&ev);
            pass_free(out);
            return -1;
        }
        if (!s->include_vgmticks)
            ev.vals[P_UNNAMED] = strdup("");
        /* Pass 1's value state: l is an int, fl/kl are int 0. */
        ev_set_int(&ev, P_L, row->l);
        ev_set_int(&ev, P_FL, 0);
        ev_set_int(&ev, P_KL, 0);
        if (s->include_vgmticks) {
            char tmp[32];
            snprintf(tmp, sizeof tmp, "%llu",
                     (unsigned long long)row->vgmticks_end);
            ev_set_str(&ev, P_VGMTICKS_END, tmp);
        }
        list_push(out, &ev);
    }
    return 0;
}

void pass_free(PassList *list)
{
    size_t i;
    for (i = 0; i < list->count; i++)
        event_clear(&list->evs[i]);
    free(list->evs);
    list->evs = NULL;
    list->count = list->cap = 0;
}

/* ------------------------------------------------------------------ */
/* Channel grouping                                                    */
/*                                                                     */
/* Every per-channel sort in the Python passes is a stable sort by   */
/* ticks over a list that is already chronological (trace rows are   */
/* emitted in stream order and ticks never decrease), so each sort   */
/* keeps the list order and grouping in list order is equivalent.    */
/* ------------------------------------------------------------------ */

typedef struct {
    long   ch;
    size_t *idx;
    size_t count;
    size_t cap;
} ChanGroup;

typedef struct {
    ChanGroup *groups;
    size_t     count;
    size_t     cap;
} GroupSet;

static ChanGroup *groupset_get(GroupSet *gs, long ch)
{
    size_t i;
    ChanGroup *g;
    for (i = 0; i < gs->count; i++)
        if (gs->groups[i].ch == ch)
            return &gs->groups[i];
    if (gs->count == gs->cap) {
        gs->cap = gs->cap ? gs->cap * 2 : 8;
        gs->groups = (ChanGroup *)realloc(gs->groups,
                                          gs->cap * sizeof *gs->groups);
    }
    g = &gs->groups[gs->count++];
    g->ch = ch;
    g->idx = NULL;
    g->count = g->cap = 0;
    return g;
}

static void group_add(ChanGroup *g, size_t idx)
{
    if (g->count == g->cap) {
        g->cap = g->cap ? g->cap * 2 : 16;
        g->idx = (size_t *)realloc(g->idx, g->cap * sizeof *g->idx);
    }
    g->idx[g->count++] = idx;
}

static void groupset_free(GroupSet *gs)
{
    size_t i;
    for (i = 0; i < gs->count; i++)
        free(gs->groups[i].idx);
    free(gs->groups);
    gs->groups = NULL;
    gs->count = gs->cap = 0;
}

/* ------------------------------------------------------------------ */
/* pass2_compute_fl_kl_vl                                              */
/* ------------------------------------------------------------------ */

static void pass2_fl_kl_vl(PassList *list)
{
    GroupSet gs;
    size_t gi, i;

    memset(&gs, 0, sizeof gs);
    for (i = 0; i < list->count; i++)
        group_add(groupset_get(&gs, ev_int_d(&list->evs[i], P_CH, -1)), i);

    for (gi = 0; gi < gs.count; gi++) {
        ChanGroup *g = &gs.groups[gi];
        long fnum_prev = 0, block_prev = 0, inst_prev = 0, vol_prev = 0;
        int keyon_prev = 0;
        long fl_acc = 0, kl_acc = 0, vl_acc = 0;

        for (i = 0; i < g->count; i++) {
            PassEvent *ev = &list->evs[g->idx[i]];
            long l = ev_int(ev, P_L);
            long fnum = ev_int(ev, P_FNUM);
            long block = ev_int(ev, P_BLOCK);
            long inst = ev_int(ev, P_INST);
            long vol = ev_int(ev, P_VOL);
            long keyon = ev_int(ev, P_KEYON);

            if (keyon == 0) {
                fl_acc = kl_acc = vl_acc = l;
            } else if (l == 0) {
                /* Length-less control event: keep the accumulators */
            } else if (!keyon_prev) {
                fl_acc = kl_acc = vl_acc = l;
            } else if (fnum == fnum_prev && block == block_prev &&
                       inst == inst_prev && vol == vol_prev) {
                fl_acc += l;
                kl_acc += l;
                vl_acc += l;
            } else {
                fl_acc = kl_acc = vl_acc = l;
            }
            ev_set_int(ev, P_FL, fl_acc);
            ev_set_int(ev, P_KL, kl_acc);
            ev_set_int(ev, P_VL, vl_acc);
            keyon_prev = keyon ? 1 : 0;
            fnum_prev = fnum;
            block_prev = block;
            inst_prev = inst;
            vol_prev = vol;
        }
    }
    groupset_free(&gs);
}

/* ------------------------------------------------------------------ */
/* pass2_expand_rhythm                                                 */
/* ------------------------------------------------------------------ */

static const int RHY_CH[5] = { 9, 10, 11, 12, 13 };
static const int RHY_VOICE[5] = { 16, 17, 18, 19, 20 };
static const int RHY_BIT_KEY[5] = { P_BD, P_SD, P_TOM, P_TC, P_HH };
static const int RHY_VOL_KEY[5] = {
    P_BD_VOL, P_SD_VOL, P_TOM_VOL, P_TC_VOL, P_HH_VOL
};
/* F-number/sustain/block source channel per instrument:
 * bd -> ch6, sd -> ch7, tom/tc/hh -> ch8. */
static const int RHY_SRC_CH[5] = { 6, 7, 8, 8, 8 };

static void pass2_expand_rhythm(PassList *list)
{
    PassList out;
    long prev_state[5] = { 0, 0, 0, 0, 0 };
    size_t i;
    int r;

    memset(&out, 0, sizeof out);
    out.include_vgmticks = list->include_vgmticks;
    out.nkeys = list->nkeys;
    memcpy(out.key_order, list->key_order, sizeof out.key_order);

    for (i = 0; i < list->count; i++) {
        PassEvent *ev = &list->evs[i];
        long ch = ev_int(ev, P_CH);
        long is_ryt = ev_int(ev, P_IS_RYT);

        if (!(ev_type_is(ev, "rhythm") || (ch == -1 && is_ryt == 1))) {
            list_push(&out, ev);  /* Move */
            continue;
        }
        for (r = 0; r < 5; r++) {
            long current = ev_int(ev, RHY_BIT_KEY[r]);
            long keyon = (prev_state[r] == 0 && current == 1) ? 1 : 0;
            int src = RHY_SRC_CH[r];
            PassEvent copy;

            prev_state[r] = current;
            event_copy(&copy, ev);
            ev_set_int(&copy, P_CH, RHY_CH[r]);
            ev_set_int(&copy, P_KEYON, keyon);
            ev_set_int(&copy, P_FNUM,
                       ev_int(ev, P_FNUM_CH6 + (src - 6) * 4));
            ev_set_int(&copy, P_BLOCK,
                       ev_int(ev, P_BLOCK_CH6 + (src - 6) * 4));
            ev_set_int(&copy, P_INST, RHY_VOICE[r]);
            ev_set_int(&copy, P_VOL, ev_int(ev, RHY_VOL_KEY[r]));
            ev_set_int(&copy, P_SUS,
                       ev_int(ev, P_SUS_CH6 + (src - 6) * 4));
            ev_set_str(&copy, P_TYPE, "rhythm_expand");
            list_push(&out, &copy);
        }
        event_clear(ev);  /* The original rhythm row is replaced */
    }
    free(list->evs);
    *list = out;
}

/* ------------------------------------------------------------------ */
/* pass2_compute_onsets_and_ioi                                        */
/* ------------------------------------------------------------------ */

static const char *const SCALE_NAMES[12] = {
    "c", "c+", "d", "d+", "e", "f", "f+", "g", "g+", "a", "a+", "b"
};

/* py/segment_utils.py _opll_scale() */
static const char *opll_scale(long fnum, long block)
{
    double freq;
    long midi;
    if (fnum == 0)
        return "r";
    freq = 49716.0 * (double)fnum * (double)(1 << block) / (double)(1 << 19);
    if (freq < 16.0)
        return "r";
    midi = (long)nearbyint(69.0 + 12.0 * log2(freq / 440.0));
    return SCALE_NAMES[midi % 12];
}

/* statistics.mode with the median fallback of pick_mode(): the most
 * frequent value, ties resolved to the first encountered (Python
 * 3.8+ statistics.mode). */
static long pick_mode(const long *values, size_t n)
{
    size_t i, j;
    long best = 0;
    size_t best_count = 0;

    if (n == 0)
        return 0;
    for (i = 0; i < n; i++) {
        size_t count = 0;
        int seen = 0;
        for (j = 0; j < i; j++)
            if (values[j] == values[i]) {
                seen = 1;
                break;
            }
        if (seen)
            continue;
        for (j = i; j < n; j++)
            if (values[j] == values[i])
                count++;
        if (count > best_count) {
            best_count = count;
            best = values[i];
        }
    }
    return best;
}

static void pass2_onsets_ioi(PassList *list)
{
    GroupSet gs;
    size_t gi, i;
    long *r_ioi_list = NULL, *r_hh_list = NULL;
    size_t n_r_ioi = 0, n_r_hh = 0, cap_r_ioi = 0, cap_r_hh = 0;
    long r_mode_ioi, r_hh_mode_ioi;
    double r_tempo;
    long hh_acc = 0;

    /* 1. scale for every event */
    for (i = 0; i < list->count; i++) {
        PassEvent *ev = &list->evs[i];
        ev_set_str(ev, P_SCALE,
                   opll_scale(ev_int(ev, P_FNUM), ev_int(ev, P_BLOCK)));
    }

    /* 2. melody onset / ioi (rhythm_expand rows are excluded) */
    memset(&gs, 0, sizeof gs);
    for (i = 0; i < list->count; i++)
        if (!ev_type_is(&list->evs[i], "rhythm_expand"))
            group_add(groupset_get(&gs, ev_int(&list->evs[i], P_CH)), i);
    for (gi = 0; gi < gs.count; gi++) {
        ChanGroup *g = &gs.groups[gi];
        long prev_keyon = 0, prev_vol = 15;
        long total_l = 0;

        for (i = 0; i < g->count; i++) {
            PassEvent *ev = &list->evs[g->idx[i]];
            long keyon = ev_int(ev, P_KEYON);
            long vol = ev_int(ev, P_VOL);
            int is_rhythm = ev_type_is(ev, "rhythm");
            int onset = 0;

            ev_set_int(ev, P_KEY_ON_EDGE,
                       (!is_rhythm && !prev_keyon && keyon == 1) ? 1 : 0);
            if (!is_rhythm) {
                if (prev_keyon == 0 && keyon == 1 && vol < 15)
                    onset = 1;
                else if (prev_keyon == 1 && keyon == 1 &&
                         prev_vol == 15 && vol < 15)
                    onset = 1;
            }
            ev_set_int(ev, P_ONSET, onset);
            prev_keyon = keyon;
            prev_vol = vol;
        }
        for (i = 0; i < g->count; i++) {
            PassEvent *ev = &list->evs[g->idx[i]];
            long keyon = ev_int(ev, P_KEYON);
            long vol = ev_int(ev, P_VOL);
            long l = ev_int(ev, P_L);

            if (vol == 15 || ev_type_is(ev, "rhythm") || keyon == 0) {
                total_l = 0;
                ev_set_int(ev, P_IOI, 0);
                continue;
            }
            if (ev_int(ev, P_ONSET) == 1)
                total_l = l;
            else
                total_l += l;
            if (i + 1 < g->count) {
                const PassEvent *next = &list->evs[g->idx[i + 1]];
                if (ev_int(next, P_KEYON) == 0 ||
                    ev_int(next, P_VOL) == 15) {
                    ev_set_int(ev, P_IOI, total_l);
                    total_l = 0;
                } else {
                    ev_set_int(ev, P_IOI, 0);
                }
            } else {
                ev_set_int(ev, P_IOI, total_l);
                total_l = 0;
            }
        }
    }
    groupset_free(&gs);

    /* 3. rhythm_expand onset / r_ioi */
    memset(&gs, 0, sizeof gs);
    for (i = 0; i < list->count; i++)
        if (ev_type_is(&list->evs[i], "rhythm_expand"))
            group_add(groupset_get(&gs, ev_int(&list->evs[i], P_CH)), i);
    for (gi = 0; gi < gs.count; gi++) {
        ChanGroup *g = &gs.groups[gi];
        long total_l = 0;

        for (i = 0; i < g->count; i++) {
            PassEvent *ev = &list->evs[g->idx[i]];
            long onset = ev_int(ev, P_KEYON) == 1 ? 1 : 0;
            ev_set_int(ev, P_ONSET, onset);
            ev_set_int(ev, P_KEY_ON_EDGE, onset);
        }
        for (i = 0; i < g->count; i++) {
            PassEvent *ev = &list->evs[g->idx[i]];
            long l = ev_int(ev, P_L);
            long onset = ev_int(ev, P_ONSET);

            if (l <= 0) {
                ev_set_int(ev, P_R_IOI, 0);
                continue;
            }
            if (onset == 1)
                total_l = l;
            else
                total_l += l;
            if (i + 1 < g->count) {
                const PassEvent *next = &list->evs[g->idx[i + 1]];
                if (ev_int(next, P_KEYON) == 1) {
                    ev_set_int(ev, P_R_IOI, total_l);
                    total_l = 0;
                } else {
                    ev_set_int(ev, P_R_IOI, 0);
                }
            } else {
                ev_set_int(ev, P_R_IOI, total_l);
                total_l = 0;
            }
        }
    }
    groupset_free(&gs);

    /* 4. rhythm HH interval (no 'rhythm' rows survive expansion in
     * this pipeline, but the pass is implemented as written) */
    for (i = 0; i < list->count; i++) {
        PassEvent *ev = &list->evs[i];
        long l, hh;
        if (!ev_type_is(ev, "rhythm"))
            continue;
        l = ev_int(ev, P_L);
        hh = ev_int(ev, P_HH);
        if (l == 0)
            continue;
        hh_acc += l;
        if (hh == 1) {
            ev_set_int(ev, P_R_HH_IOI, hh_acc);
            hh_acc = 0;
        } else {
            ev_set_int(ev, P_R_HH_IOI, 0);
        }
    }

    /* 5. global rhythm statistics, broadcast to every event */
    for (i = 0; i < list->count; i++) {
        const PassEvent *ev = &list->evs[i];
        if (ev_type_is(ev, "rhythm_expand") && ev_int(ev, P_R_IOI) > 0) {
            if (n_r_ioi == cap_r_ioi) {
                cap_r_ioi = cap_r_ioi ? cap_r_ioi * 2 : 32;
                r_ioi_list = (long *)realloc(r_ioi_list,
                                             cap_r_ioi * sizeof(long));
            }
            r_ioi_list[n_r_ioi++] = ev_int(ev, P_R_IOI);
        }
        if (ev_type_is(ev, "rhythm") && ev_int(ev, P_R_HH_IOI) > 0) {
            if (n_r_hh == cap_r_hh) {
                cap_r_hh = cap_r_hh ? cap_r_hh * 2 : 32;
                r_hh_list = (long *)realloc(r_hh_list,
                                            cap_r_hh * sizeof(long));
            }
            r_hh_list[n_r_hh++] = ev_int(ev, P_R_HH_IOI);
        }
    }
    r_mode_ioi = pick_mode(r_ioi_list, n_r_ioi);
    r_hh_mode_ioi = pick_mode(r_hh_list, n_r_hh);
    r_tempo = r_mode_ioi > 0 ? 3600.0 / (double)r_mode_ioi : 0.0;
    free(r_ioi_list);
    free(r_hh_list);
    for (i = 0; i < list->count; i++) {
        PassEvent *ev = &list->evs[i];
        ev_set_int(ev, P_R_MODE_IOI, r_mode_ioi);
        ev_set_int(ev, P_R_HH_MODE_IOI, r_hh_mode_ioi);
        ev_set_double(ev, P_R_TEMPO, r_tempo);
    }
}

/* ------------------------------------------------------------------ */
/* pass2_mark_legato_vibrato_portamento_envelope                       */
/* ------------------------------------------------------------------ */

static void pass2_mark(PassList *list)
{
    /* Distinct channels, ascending (Python sorts the dict keys and
     * concatenates, so the result is channel-major). */
    long chans[64];
    size_t nch = 0, ci, i;

    PassEvent *merged;
    size_t nmerged = 0;

    for (i = 0; i < list->count; i++) {
        long ch = ev_int(&list->evs[i], P_CH);
        size_t j;
        int found = 0;
        for (j = 0; j < nch; j++)
            if (chans[j] == ch)
                found = 1;
        if (!found && nch < 64)
            chans[nch++] = ch;
    }
    /* Insertion sort, ascending */
    for (i = 1; i < nch; i++) {
        long v = chans[i];
        size_t j = i;
        while (j > 0 && chans[j - 1] > v) {
            chans[j] = chans[j - 1];
            j--;
        }
        chans[j] = v;
    }

    merged = (PassEvent *)malloc((list->count ? list->count : 1) *
                                 sizeof *merged);
    for (ci = 0; ci < nch; ci++) {
        long prev_keyon = 0, prev_fnum = 0, prev_vol = 0;
        long prev_scale = 0;
        int prev_scale_is_str = 1;  /* Python starts prev_scale = '' */

        for (i = 0; i < list->count; i++) {
            PassEvent *ev = &list->evs[i];
            long keyon, fnum, scale, vol, l, kl;
            int legato, portamento;

            if (ev_int(ev, P_CH) != chans[ci])
                continue;
            if (ev_type_is(ev, "rhythm")) {
                ev_set_int(ev, P_IS_LEGATO, 0);
                ev_set_int(ev, P_IS_VIBRATO, 0);
                ev_set_int(ev, P_IS_PORTAMENTO, 0);
                ev_set_int(ev, P_IS_ENVELOPE, 0);
                merged[nmerged++] = *ev;
                continue;
            }
            keyon = ev_int(ev, P_KEYON);
            fnum = ev_int(ev, P_FNUM);
            /* Python reads scale through _ival: the note-name
             * string never parses, so this is always 0 and the
             * initial '' prev_scale never equals it. */
            scale = ev_int(ev, P_SCALE);
            vol = ev_int(ev, P_VOL);
            l = ev_int(ev, P_L);
            kl = ev_int(ev, P_KL);

            if (prev_keyon == 0 && keyon == 1)
                legato = 0;
            else if (prev_keyon == 1 && kl > l)
                legato = 1;
            else
                legato = 0;
            portamento = (legato && (prev_scale_is_str ||
                                     prev_scale != scale)) ? 1 : 0;
            ev_set_int(ev, P_IS_LEGATO, legato);
            ev_set_int(ev, P_IS_PORTAMENTO, portamento);
            ev_set_int(ev, P_IS_VIBRATO,
                       (legato && !portamento && prev_fnum != fnum)
                           ? 1 : 0);
            ev_set_int(ev, P_IS_ENVELOPE,
                       (legato && prev_vol != vol) ? 1 : 0);
            prev_keyon = keyon;
            prev_fnum = fnum;
            prev_vol = vol;
            prev_scale = scale;
            prev_scale_is_str = 0;
            merged[nmerged++] = *ev;
        }
    }
    free(list->evs);
    list->evs = merged;
    list->count = nmerged;
    list->cap = nmerged;
}

void pass2_run(PassList *list)
{
    pass2_fl_kl_vl(list);
    pass2_expand_rhythm(list);
    pass2_onsets_ioi(list);
    pass2_mark(list);
}

/* ------------------------------------------------------------------ */
/* pass dumps (pass2_dump_csv / pass3_dump_csv / pass4_dump_csv)       */
/* ------------------------------------------------------------------ */

int pass_write_csv(FILE *fp, const PassList *list)
{
    size_t i;
    int k;

    if (list->count == 0)
        return -1;
    for (k = 0; k < list->nkeys; k++) {
        if (k)
            fputc(',', fp);
        fputs(KEY_NAMES[list->key_order[k]], fp);
    }
    fputs("\r\n", fp);
    for (i = 0; i < list->count; i++) {
        const PassEvent *ev = &list->evs[i];
        for (k = 0; k < list->nkeys; k++) {
            const char *v = ev->vals[list->key_order[k]];
            if (k)
                fputc(',', fp);
            if (v)
                fputs(v, fp);
        }
        fputs("\r\n", fp);
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Pre-pass-3 assignment (py/opll.py _build_segments)                  */
/* ------------------------------------------------------------------ */

void pass3_prepare(PassList *list)
{
    size_t i;

    for (i = 0; i < list->count; i++) {
        PassEvent *ev = &list->evs[i];
        long tick_start = ev_int(ev, P_TICKS);
        ev_set_int(ev, P_TICK_START, tick_start);
        ev_set_int(ev, P_TICK_END, tick_start + ev_int(ev, P_L));
    }
    list->key_order[list->nkeys++] = P_TICK_START;
    list->key_order[list->nkeys++] = P_TICK_END;
}

/* ------------------------------------------------------------------ */
/* Pass 4 (py/segment_utils.py compute_min_l + pass4_compute_beats)    */
/* ------------------------------------------------------------------ */

#define FREQ_NTSC 59.988527908187

typedef struct {
    long   ticks;
    size_t idx;
} TickIndex;

static int tick_index_cmp(const void *a, const void *b)
{
    const TickIndex *ta = (const TickIndex *)a;
    const TickIndex *tb = (const TickIndex *)b;
    if (ta->ticks != tb->ticks)
        return ta->ticks < tb->ticks ? -1 : 1;
    if (ta->idx != tb->idx)
        return ta->idx < tb->idx ? -1 : 1;
    return 0;
}

/* Python round() on a float: round-half-even of the exact double.
 * nearbyint() under the default rounding mode does the same. */
static long py_round(double x)
{
    return (long)nearbyint(x);
}

/* compute_min_l: the smallest l cluster over all channels.
 * Returns base; *min_l_out receives the float min_l. */
static long compute_min_l(const PassList *list, double *min_l_out)
{
    long *l_vals = NULL;
    size_t n = 0, cap = 0, i;
    long base, min_l_int;

    for (i = 0; i < list->count; i++) {
        const PassEvent *ev = &list->evs[i];
        long l;
        /* Silent rows are excluded. The is_melody_on condition the
         * Python code computes (ch 0..5) is never used: only the
         * vol == 15 and #type == "rhythm" tests filter, so
         * rhythm_expand rows and ch 6..8 rows do contribute. */
        if (ev_int(ev, P_VOL) == 15)
            continue;
        if (ev_type_is(ev, "rhythm"))
            continue;
        l = ev_int(ev, P_L);
        if (l > 0) {
            if (n == cap) {
                cap = cap ? cap * 2 : 64;
                l_vals = (long *)realloc(l_vals, cap * sizeof(long));
            }
            l_vals[n++] = l;
        }
    }
    if (n == 0) {
        *min_l_out = 1.0 + 0.4;
        free(l_vals);
        return 1;
    }
    base = l_vals[0];
    for (i = 1; i < n; i++)
        if (l_vals[i] < base)
            base = l_vals[i];
    {
        long sum = 0;
        size_t cnt = 0, cnt_b = 0;
        for (i = 0; i < n; i++) {
            if (l_vals[i] == base) {
                sum += l_vals[i];
                cnt++;
            } else if (l_vals[i] == base + 1) {
                sum += l_vals[i];
                cnt++;
                cnt_b++;
            }
        }
        if (cnt_b > 0)
            /* int(sum(cluster) / len(cluster)): float division,
             * truncated toward zero. */
            min_l_int = (long)((double)sum / (double)cnt);
        else
            min_l_int = base;
    }
    free(l_vals);
    *min_l_out = (double)min_l_int + 0.4;
    return base;
}

void pass4_run(PassList *list, Pass4Info *info)
{
    GroupSet gs;
    size_t gi, i;
    long *ioi_list = NULL;
    size_t n_ioi = 0, cap_ioi = 0;

    memset(info, 0, sizeof *info);
    info->base = compute_min_l(list, &info->min_l);

    /* 2. beat from min_l (truncating division) */
    for (i = 0; i < list->count; i++) {
        PassEvent *ev = &list->evs[i];
        long l = ev_int(ev, P_L);
        long beat = 0;
        if (l > 0) {
            beat = (long)((double)l / info->min_l);
            if (beat < 1)
                beat = 1;
        }
        ev_set_int(ev, P_BEAT, beat);
    }

    /* 3. beat_pos, accumulated per channel in ticks order (the
     * list is already chronological per channel; see the grouping
     * note above). */
    memset(&gs, 0, sizeof gs);
    for (i = 0; i < list->count; i++)
        group_add(groupset_get(&gs, ev_int_d(&list->evs[i], P_CH, -1)), i);
    for (gi = 0; gi < gs.count; gi++) {
        ChanGroup *g = &gs.groups[gi];
        long beat_pos = 0;
        for (i = 0; i < g->count; i++) {
            PassEvent *ev = &list->evs[g->idx[i]];
            ev_set_int(ev, P_BEAT_POS, beat_pos);
            beat_pos += ev_int(ev, P_BEAT);
        }
    }
    groupset_free(&gs);

    /* 4. fb/kb/vb: beat accumulations reset by key-off, and by a
     * key-on whose fnum/block/inst/vol differ from the previous
     * event's. */
    memset(&gs, 0, sizeof gs);
    for (i = 0; i < list->count; i++)
        group_add(groupset_get(&gs, ev_int_d(&list->evs[i], P_CH, -1)), i);
    for (gi = 0; gi < gs.count; gi++) {
        ChanGroup *g = &gs.groups[gi];
        long fnum_prev = 0, block_prev = 0, inst_prev = 0, vol_prev = 0;
        int keyon_prev = 0, have_prev = 0;
        long fb_acc = 0, kb_acc = 0, vb_acc = 0;

        for (i = 0; i < g->count; i++) {
            PassEvent *ev = &list->evs[g->idx[i]];
            long beat = ev_int(ev, P_BEAT);
            long fnum = ev_int(ev, P_FNUM);
            long block = ev_int(ev, P_BLOCK);
            long inst = ev_int(ev, P_INST);
            long vol = ev_int(ev, P_VOL);
            long keyon = ev_int(ev, P_KEYON);

            if (keyon == 0) {
                fb_acc = kb_acc = vb_acc = beat;
            } else if (have_prev && keyon_prev == 1 &&
                       fnum == fnum_prev && block == block_prev &&
                       inst == inst_prev && vol == vol_prev) {
                fb_acc += beat;
                kb_acc += beat;
                vb_acc += beat;
            } else {
                fb_acc = kb_acc = vb_acc = beat;
            }
            ev_set_int(ev, P_FB, fb_acc);
            ev_set_int(ev, P_KB, kb_acc);
            ev_set_int(ev, P_VB, vb_acc);
            keyon_prev = keyon;
            fnum_prev = fnum;
            block_prev = block;
            inst_prev = inst;
            vol_prev = vol;
            have_prev = 1;
        }
    }
    groupset_free(&gs);

    /* 5-7. IOI statistics and the tempo broadcast */
    for (i = 0; i < list->count; i++) {
        const PassEvent *ev = &list->evs[i];
        long eff = ev_int(ev, P_IOI);
        if (eff <= 0)
            eff = ev_int(ev, P_R_IOI);
        if (eff > 0) {
            if (n_ioi == cap_ioi) {
                cap_ioi = cap_ioi ? cap_ioi * 2 : 64;
                ioi_list = (long *)realloc(ioi_list,
                                           cap_ioi * sizeof(long));
            }
            ioi_list[n_ioi++] = eff;
        }
    }
    if (n_ioi == 0) {
        /* Complete fallback: no rhythm beat_pos sync either (the
         * Python function returns before that step). */
        info->min_ioi = 1;
        info->mode_ioi = 1;
        info->ticks_per_step = 2;
        info->bpm = py_round(FREQ_NTSC * 15.0 / 2.0);
        if (info->bpm < 1)
            info->bpm = 1;
        for (i = 0; i < list->count; i++)
            ev_set_int(&list->evs[i], P_TEMPO, info->bpm);
        free(ioi_list);
        return;
    }
    info->mode_ioi = pick_mode(ioi_list, n_ioi);
    info->min_ioi = ioi_list[0];
    for (i = 1; i < n_ioi; i++)
        if (ioi_list[i] < info->min_ioi)
            info->min_ioi = ioi_list[i];
    free(ioi_list);
    info->ticks_per_step = info->mode_ioi / 2;
    if (info->ticks_per_step < 2)
        info->ticks_per_step = 2;
    info->bpm = py_round(FREQ_NTSC * 15.0 /
                         (double)(info->mode_ioi > 1 ? info->mode_ioi : 1));
    if (info->bpm < 1)
        info->bpm = 1;
    for (i = 0; i < list->count; i++)
        ev_set_int(&list->evs[i], P_TEMPO, info->bpm);

    /* 8. Rhythm beat_pos sync: walk the events in global ticks
     * order (stable) and give rhythm rows the most recent melody
     * beat_pos. In this pipeline the step is a no-op as written:
     * rhythm expansion has replaced every #type == "rhythm" row,
     * and the is_ryt half of the Python test compares the CSV
     * string "1" against the int 1, which is never equal. The step
     * is implemented with exactly those semantics. */
    {
        size_t n = list->count;
        TickIndex *order =
            (TickIndex *)malloc((n ? n : 1) * sizeof(TickIndex));
        long last_melody_beat_pos = 0;
        for (i = 0; i < n; i++) {
            order[i].ticks = ev_int(&list->evs[i], P_TICKS);
            order[i].idx = i;
        }
        /* (ticks, index) ordering is exactly a stable sort by
         * ticks. */
        qsort(order, n, sizeof(TickIndex), tick_index_cmp);
        for (i = 0; i < n; i++) {
            PassEvent *ev = &list->evs[order[i].idx];
            if (!ev_type_is(ev, "rhythm"))
                last_melody_beat_pos = ev_int(ev, P_BEAT_POS);
            else
                ev_set_int(ev, P_BEAT_POS, last_melody_beat_pos);
        }
        free(order);
    }
}
