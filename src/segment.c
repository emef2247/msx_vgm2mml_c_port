#include "segment.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "opll.h"

#define NUM_CH 18 /* py/opll.py NUM_CH */

static const char *const SEG_NAMES[SEG_NFIELDS] = {
    "ev_type", "vgmticks", "vgmticks_end", "time", "ch", "ticks",
    "tick_start", "tick_end", "tempo", "onset", "key_on_edge",
    "ioi", "min_ioi", "mode_ioi", "l", "fl", "kl", "vl", "min_l",
    "beat_start", "beat_end", "beat_pos", "beat", "fb", "kb", "vb",
    "keyon", "is_legato", "is_vibrato", "is_portamento",
    "is_envelope", "fnum", "block", "inst", "vol", "sus", "scale",
    "voice_id", "odiff", "vdiff", "is_ryt", "r_tempo", "r_ioi",
    "r_mode_ioi", "r_hh_ioi", "r_hh_mode_ioi", "bd", "sd", "tom",
    "tc", "hh", "fnum_ch6", "vol_ch6", "sus_ch6", "block_ch6",
    "fnum_ch7", "vol_ch7", "sus_ch7", "block_ch7", "fnum_ch8",
    "vol_ch8", "sus_ch8", "block_ch8", "ms2_vol", "ms2_len",
    "beat_sz", "grid_sz", "at_token"
};

/* ------------------------------------------------------------------ */
/* Field formatting                                                    */
/* ------------------------------------------------------------------ */

static void seg_set_str(Segment *seg, int field, const char *value)
{
    free(seg->vals[field]);
    seg->vals[field] = strdup(value);
}

static void seg_set_long(Segment *seg, int field, long value)
{
    char tmp[32];
    snprintf(tmp, sizeof tmp, "%ld", value);
    seg_set_str(seg, field, tmp);
}

static void seg_set_double(Segment *seg, int field, double value)
{
    char tmp[64];
    opll_fmt_double(tmp, sizeof tmp, value);
    seg_set_str(seg, field, tmp);
}

/* Copy an event's integer field (the _Segment constructor reads
 * most fields through segment_utils._int with default 0). */
static void seg_from_ev(Segment *seg, int field, const PassEvent *ev,
                        int key)
{
    seg_set_long(seg, field, pass_ev_int(ev, key));
}

static void seg_clear(Segment *seg)
{
    int k;
    for (k = 0; k < SEG_NFIELDS; k++) {
        free(seg->vals[k]);
        seg->vals[k] = NULL;
    }
}

static void list_push(SegmentList *list, Segment *seg)
{
    if (list->count == list->cap) {
        list->cap = list->cap ? list->cap * 2 : 64;
        list->segs = (Segment *)realloc(list->segs,
                                        list->cap * sizeof *list->segs);
    }
    list->segs[list->count++] = *seg;
}

/* py/opll.py _opll_vol_to_ms2: OPLL vol (0=max..15=mute) mapped to
 * the MS2 volume (0=max..63=mute), Python round() semantics. */
static long opll_vol_to_ms2(long vol)
{
    long clamped = vol < 0 ? 0 : (vol > 15 ? 15 : vol);
    return (long)nearbyint((double)(clamped * 63) / 15.0);
}

/* ------------------------------------------------------------------ */
/* Segment construction (py/opll.py _build_segments, second half)      */
/* ------------------------------------------------------------------ */

int segments_build(const PassList *list, const Pass4Info *info,
                   SegmentList *out)
{
    /* Event indices per channel, in list order. The Python code
     * stable-sorts each channel by ticks afterwards; the list is
     * already chronological per channel, so list order is the
     * sorted order. */
    size_t *group_idx[NUM_CH];
    size_t group_n[NUM_CH], group_cap[NUM_CH];
    size_t i;
    int ch;

    memset(out, 0, sizeof *out);
    memset(group_idx, 0, sizeof group_idx);
    memset(group_n, 0, sizeof group_n);
    memset(group_cap, 0, sizeof group_cap);

    for (i = 0; i < list->count; i++) {
        const PassEvent *ev = &list->evs[i];
        long ev_ch = pass_ev_int(ev, P_CH);
        long is_ryt = pass_ev_int(ev, P_IS_RYT);
        int take = 0;

        if (ev_ch < -1 || ev_ch >= NUM_CH)
            continue;
        if (ev->vals[P_TYPE] &&
            strcmp(ev->vals[P_TYPE], "rhythm_expand") == 0) {
            /* Rhythm events: key-on edges of the expanded rows */
            if (is_ryt != 1)
                continue;
            if (pass_ev_int(ev, P_KEYON) != 1)
                continue;
            take = 1;
        } else if (ev_ch >= 0 && ev_ch <= 5) {
            take = 1;
        } else if (is_ryt == 1) {
            continue; /* ch 6..8 register rows are not events here */
        } else if (ev_ch >= 6 && ev_ch <= 8) {
            take = 1;
        }
        if (!take)
            continue;
        if (group_n[ev_ch] == group_cap[ev_ch]) {
            group_cap[ev_ch] = group_cap[ev_ch] ? group_cap[ev_ch] * 2 : 16;
            group_idx[ev_ch] = (size_t *)realloc(
                group_idx[ev_ch], group_cap[ev_ch] * sizeof(size_t));
        }
        group_idx[ev_ch][group_n[ev_ch]++] = i;
    }

    for (ch = 0; ch < NUM_CH; ch++) {
        long prev_block = 0, prev_vol = 0;
        int have_prev = 0;
        size_t gi;

        for (gi = 0; gi < group_n[ch]; gi++) {
            const PassEvent *ev = &list->evs[group_idx[ch][gi]];
            Segment seg;
            long ticks, beat_pos, block, vol;

            /* The Python segment loop's own filter
             * (is_melody_on / is_rhythm_on) passes every grouped
             * event: no "rhythm" rows reach the groups, so
             * is_melody_on is true for all of them and
             * is_rhythm_on never fires. */
            memset(&seg, 0, sizeof seg);
            ticks = pass_ev_int(ev, P_TICKS);
            beat_pos = pass_ev_int(ev, P_BEAT_POS);
            block = pass_ev_int(ev, P_BLOCK);
            vol = pass_ev_int(ev, P_VOL);

            seg_set_str(&seg, S_EV_TYPE, pass_ev_str(ev, P_TYPE));
            if (list->include_vgmticks) {
                if (ev->vals[P_VGMTICKS] && ev->vals[P_VGMTICKS][0])
                    seg_set_long(&seg, S_VGMTICKS,
                                 pass_ev_int(ev, P_VGMTICKS));
                else
                    seg_set_str(&seg, S_VGMTICKS, "");
                if (ev->vals[P_VGMTICKS_END] && ev->vals[P_VGMTICKS_END][0])
                    seg_set_long(&seg, S_VGMTICKS_END,
                                 pass_ev_int(ev, P_VGMTICKS_END));
                else
                    seg_set_str(&seg, S_VGMTICKS_END, "");
            } else {
                seg_set_str(&seg, S_VGMTICKS, "");
                seg_set_str(&seg, S_VGMTICKS_END, "");
            }
            /* The event's time string is already the Python repr
             * of the same double, so float(ev["time"]) round-trips
             * to it. */
            seg_set_str(&seg, S_TIME, pass_ev_str(ev, P_TIME));
            seg_set_long(&seg, S_CH, pass_ev_int(ev, P_CH));
            seg_set_long(&seg, S_TICKS, ticks);
            seg_set_long(&seg, S_TICK_START, ticks);
            seg_set_long(&seg, S_TICK_END,
                         ticks + pass_ev_int(ev, P_L));
            seg_from_ev(&seg, S_TEMPO, ev, P_TEMPO);
            seg_from_ev(&seg, S_ONSET, ev, P_ONSET);
            seg_from_ev(&seg, S_KEY_ON_EDGE, ev, P_KEY_ON_EDGE);
            seg_from_ev(&seg, S_IOI, ev, P_IOI);
            seg_set_long(&seg, S_MIN_IOI, info->min_ioi);
            if (info->mode_ioi_is_float)
                seg_set_double(&seg, S_MODE_IOI, info->mode_ioi_float);
            else
                seg_set_long(&seg, S_MODE_IOI, info->mode_ioi);
            seg_from_ev(&seg, S_L, ev, P_L);
            seg_from_ev(&seg, S_FL, ev, P_FL);
            seg_from_ev(&seg, S_KL, ev, P_KL);
            seg_from_ev(&seg, S_VL, ev, P_VL);
            /* _build_segments assigns seg.min_l = ticks_per_step
             * and seg.beat_sz = min_l (the float) - the names are
             * swapped relative to their contents. */
            seg_set_long(&seg, S_MIN_L, info->ticks_per_step);
            seg_set_long(&seg, S_BEAT_START, beat_pos);
            seg_set_long(&seg, S_BEAT_END,
                         beat_pos + pass_ev_int(ev, P_BEAT));
            seg_set_long(&seg, S_BEAT_POS, beat_pos);
            seg_from_ev(&seg, S_BEAT, ev, P_BEAT);
            seg_from_ev(&seg, S_FB, ev, P_FB);
            seg_from_ev(&seg, S_KB, ev, P_KB);
            seg_from_ev(&seg, S_VB, ev, P_VB);
            seg_from_ev(&seg, S_KEYON, ev, P_KEYON);
            seg_from_ev(&seg, S_IS_LEGATO, ev, P_IS_LEGATO);
            seg_from_ev(&seg, S_IS_VIBRATO, ev, P_IS_VIBRATO);
            seg_from_ev(&seg, S_IS_PORTAMENTO, ev, P_IS_PORTAMENTO);
            seg_from_ev(&seg, S_IS_ENVELOPE, ev, P_IS_ENVELOPE);
            seg_from_ev(&seg, S_FNUM, ev, P_FNUM);
            seg_set_long(&seg, S_BLOCK, block);
            seg_from_ev(&seg, S_INST, ev, P_INST);
            seg_set_long(&seg, S_VOL, vol);
            seg_from_ev(&seg, S_SUS, ev, P_SUS);
            seg_set_str(&seg, S_SCALE, pass_ev_str(ev, P_SCALE));
            seg_set_long(&seg, S_VOICE_ID, -1);
            seg_set_long(&seg, S_ODIFF,
                         have_prev ? block - prev_block : 0);
            seg_set_long(&seg, S_VDIFF,
                         have_prev ? vol - prev_vol : 0);
            seg_from_ev(&seg, S_IS_RYT, ev, P_IS_RYT);
            /* _Segment.__init__ assigns the passed r_tempo and
             * then overwrites it with 0; every segment's r_tempo
             * is 0. */
            seg_set_long(&seg, S_R_TEMPO, 0);
            seg_from_ev(&seg, S_R_IOI, ev, P_R_IOI);
            seg_from_ev(&seg, S_R_MODE_IOI, ev, P_R_MODE_IOI);
            seg_from_ev(&seg, S_R_HH_IOI, ev, P_R_HH_IOI);
            seg_from_ev(&seg, S_R_HH_MODE_IOI, ev, P_R_HH_MODE_IOI);
            seg_from_ev(&seg, S_BD, ev, P_BD);
            seg_from_ev(&seg, S_SD, ev, P_SD);
            seg_from_ev(&seg, S_TOM, ev, P_TOM);
            seg_from_ev(&seg, S_TC, ev, P_TC);
            seg_from_ev(&seg, S_HH, ev, P_HH);
            seg_from_ev(&seg, S_FNUM_CH6, ev, P_FNUM_CH6);
            seg_from_ev(&seg, S_VOL_CH6, ev, P_VOL_CH6);
            seg_from_ev(&seg, S_SUS_CH6, ev, P_SUS_CH6);
            seg_from_ev(&seg, S_BLOCK_CH6, ev, P_BLOCK_CH6);
            seg_from_ev(&seg, S_FNUM_CH7, ev, P_FNUM_CH7);
            seg_from_ev(&seg, S_VOL_CH7, ev, P_VOL_CH7);
            seg_from_ev(&seg, S_SUS_CH7, ev, P_SUS_CH7);
            seg_from_ev(&seg, S_BLOCK_CH7, ev, P_BLOCK_CH7);
            seg_from_ev(&seg, S_FNUM_CH8, ev, P_FNUM_CH8);
            seg_from_ev(&seg, S_VOL_CH8, ev, P_VOL_CH8);
            seg_from_ev(&seg, S_SUS_CH8, ev, P_SUS_CH8);
            seg_from_ev(&seg, S_BLOCK_CH8, ev, P_BLOCK_CH8);
            seg_set_long(&seg, S_MS2_VOL,
                         opll_vol_to_ms2(pass_ev_int_d(ev, P_VOL, 15)));
            seg_from_ev(&seg, S_MS2_LEN, ev, P_L);
            seg_set_double(&seg, S_BEAT_SZ, info->min_l);
            seg_set_long(&seg, S_GRID_SZ, 1);
            seg_set_str(&seg, S_AT_TOKEN, "");

            prev_block = block;
            prev_vol = vol;
            have_prev = 1;
            list_push(out, &seg);
        }
        free(group_idx[ch]);
    }
    return 0;
}

int segments_write_csv(FILE *fp, const SegmentList *list)
{
    size_t i;
    int k;

    for (k = 0; k < SEG_NFIELDS; k++) {
        if (k)
            fputc(',', fp);
        fputs(SEG_NAMES[k], fp);
    }
    fputs("\r\n", fp);
    for (i = 0; i < list->count; i++) {
        const Segment *seg = &list->segs[i];
        for (k = 0; k < SEG_NFIELDS; k++) {
            const char *v = seg->vals[k];
            if (k)
                fputc(',', fp);
            if (v)
                fputs(v, fp);
        }
        fputs("\r\n", fp);
    }
    return 0;
}

void segments_free(SegmentList *list)
{
    size_t i;
    for (i = 0; i < list->count; i++)
        seg_clear(&list->segs[i]);
    free(list->segs);
    list->segs = NULL;
    list->count = list->cap = 0;
}
