/*
 * fm_init.c - Port of py/fm_init.py: file-head initialization
 * content and pacing for the cartridge VGM writer.
 *
 * The init is preparation before the song, not silence added to it
 * (owner, 2026-12-18): VGM has no negative time, so the writes
 * come first in file time and musical zero is where they end.
 * Spacing matched to the playback route's measured supply rate
 * still lost the final YMF262 104h on hardware, always at the file
 * head, so every init write now stands 1 ms from its neighbours
 * and the final 104h gets 50 ms of quiet on each side.  The OPNA's
 * 29h gets the same 50 ms by the same reasoning: it is the one mode
 * write whose loss would silence half the chip while every other
 * write lands.  NEW keeps its smaller isolation, because it has
 * never been seen to drop.  The head wait lets the player's own
 * initialization drain first.
 *
 * Python shares this module with a second writer,
 * opn2_target_vgm.write_vgm, which also serves the OPM/OPNA/DCSG
 * converters.  The C port has no such converters, so only the
 * variant writer calls in here; the content and pacing still live
 * apart from the writer, as they do in Python.
 */
#include <stdlib.h>
#include <string.h>

#include "variant_internal.h"

#define DRAIN 838          /* ~19 ms of player initialization */
#define DRAIN_EXTRA 574    /* ~13 ms more with other cartridges */
#define GAP 45             /* 1.02 ms between init writes */
#define NEW_ISOLATION 89   /* ~2 ms around NEW */
#define MODE_ISOLATION 2205 /* exactly 50 ms around 29h and 104h */

static void add(VRows *rows, int init, int c0, int c1, int c2) {
    rows_push3(rows, 0, -4, c0, c1, c2, -1);
    rows->v[rows->n - 1].init = init;
}

/* The minimal documented YM2151 initialization, once per file.
   Only what a previous song could leave sounding or gating
   wrongly: timers and CSM off, noise off, every key off, every
   total level muted, and the LFO depths and rate at zero.  Voice,
   pitch and pan need no clear, because every projector writes a
   channel's full voice before its first key-on.  19h takes both
   latch values, and 1Bh stays untouched because its CT bits drive
   cartridge pins. */
void fm_init_opm(VRows *rows) {
    add(rows, INIT_OPM, 0x54, 0x14, 0x30);
    add(rows, INIT_OPM, 0x54, 0x14, 0x00);
    add(rows, INIT_OPM, 0x54, 0x0f, 0x00);
    for (int ch = 0; ch < 8; ch++) add(rows, INIT_OPM, 0x54, 0x08, ch);
    for (int reg = 0x60; reg < 0x80; reg++)
        add(rows, INIT_OPM, 0x54, reg, 0x7f);
    add(rows, INIT_OPM, 0x54, 0x19, 0x00);
    add(rows, INIT_OPM, 0x54, 0x19, 0x80);
    add(rows, INIT_OPM, 0x54, 0x18, 0x00);
    add(rows, INIT_OPM, 0x54, 0x01, 0x00);
}

/* The minimal documented YM2608 initialization, once per file.
   The six-channel enable comes early, right after the timer stop,
   because channels 4-6 do not even accept their key-offs until it
   has landed; the pacing still gives it 50 ms of quiet on each
   side.  The rhythm total level goes to its documented maximum,
   3Fh, after the rhythm dump rather than before it (owner,
   2026-12-18), and a song that writes 11h itself still wins,
   because its write stands in the music.  The ADPCM-B limit
   returns to its reset value; adpcm_level=0 drops only the level
   write, for music that plays the unit without ever setting one. */
void fm_init_opna(VRows *rows, int adpcm_level) {
    add(rows, INIT_OPNA, 0x56, 0x27, 0x30);
    add(rows, INIT_OPNA, 0x56, 0x27, 0x00);
    add(rows, INIT_OPNA, 0x56, 0x29, 0x80);
    add(rows, INIT_OPNA, 0x56, 0x10, 0xbf);
    add(rows, INIT_OPNA, 0x56, 0x11, 0x3f);
    if (adpcm_level) add(rows, INIT_OPNA, 0x57, 0x0b, 0x00);
    add(rows, INIT_OPNA, 0x57, 0x0c, 0xff);
    add(rows, INIT_OPNA, 0x57, 0x0d, 0xff);
    static const int keys[6] = {0, 1, 2, 4, 5, 6};
    for (int i = 0; i < 6; i++) add(rows, INIT_OPNA, 0x56, 0x28, keys[i]);
    /* Every TL muted: 40h-4Eh per port, skipping the holes. */
    for (int port = 0; port < 2; port++)
        for (int reg = 0x40; reg < 0x4f; reg++)
            if (reg % 4 != 3) add(rows, INIT_OPNA, 0x56 + port, reg, 0x7f);
    add(rows, INIT_OPNA, 0x56, 0x08, 0);
    add(rows, INIT_OPNA, 0x56, 0x09, 0);
    add(rows, INIT_OPNA, 0x56, 0x0a, 0);
    add(rows, INIT_OPNA, 0x56, 0x07, 0x3f);
    add(rows, INIT_OPNA, 0x56, 0x22, 0);
    add(rows, INIT_OPNA, 0x56, 0x24, 0);
    add(rows, INIT_OPNA, 0x56, 0x25, 0);
    add(rows, INIT_OPNA, 0x56, 0x26, 0);
    add(rows, INIT_OPNA, 0x56, 0x2d, 0x00); /* prescaler /6 */
}

/* Silence the YM2413 at the head of the preparation.  30h-38h take
   FFh rather than 0Fh because the same registers carry two rhythm
   volumes each in rhythm mode; the custom patch stays, because FFh
   selects a preset and the patch is inert until a lane selects
   instrument 0. */
void fm_init_opll(VRows *rows) {
    add(rows, INIT_OPLL, 0x51, 0x0e, 0x00);
    for (int ch = 0; ch < 9; ch++) add(rows, INIT_OPLL, 0x51, 0x20 + ch, 0);
    for (int ch = 0; ch < 9; ch++)
        add(rows, INIT_OPLL, 0x51, 0x30 + ch, 0xff);
}

/* Past FM, deliberately: the preparation is long enough to hear a
   previous song's PSG through it.  Volumes go to zero before the
   mixer closes, because an AY channel with tone and noise both
   disabled still outputs its volume as DC.  A file with no
   preparation doesn't get these writes at all. */
void fm_init_psg_mute(VRows *rows) {
    add(rows, INIT_PSG, 0xa0, 8, 0);
    add(rows, INIT_PSG, 0xa0, 9, 0);
    add(rows, INIT_PSG, 0xa0, 10, 0);
    add(rows, INIT_PSG, 0xa0, 7, 0x3f);
}

/* The enable mask closes first, since that alone silences every
   channel, and the volumes follow so a lost mask write doesn't
   leave the previous song audible. */
void fm_init_scc_mute(VRows *rows, uint32_t scc_raw) {
    static const uint8_t mask[4] = {0xd2, 3, 0, 0};
    rows_push(rows, 0, -4, mask, 4, -1);
    rows->v[rows->n - 1].init = INIT_SCC;
    rows->v[rows->n - 1].has_scc_raw = 1;
    rows->v[rows->n - 1].scc_raw = scc_raw;
    for (int ch = 0; ch < 5; ch++) {
        uint8_t cmd[4] = {0xd2, 2, (uint8_t)ch, 0};
        rows_push(rows, 0, -4, cmd, 4, -1);
        rows->v[rows->n - 1].init = INIT_SCC;
        rows->v[rows->n - 1].has_scc_raw = 1;
        rows->v[rows->n - 1].scc_raw = scc_raw;
    }
}

/* Does the music play ADPCM-B without ever setting its level?
   Silently muting such a song with 0Bh=0 is the one wrong option,
   so the caller records the loss and leaves the level unwritten. */
int fm_init_adpcm_without_level(const VRows *rows) {
    int any = 0, level = 0;
    for (size_t i = 0; i < rows->n; i++) {
        const VRow *row = &rows->v[i];
        if (row->init || row->cmd[0] != 0x57 || row->cmd[1] > 0x0d)
            continue;
        any = 1;
        if (row->cmd[1] == 0x0b) level = 1;
    }
    return any && !level;
}

/* The minimal documented Y8950 initialization, once per unit.  Its
   shared state bites harder than the OPM's -- a leaked DA/AD bit
   replaces the music output with DAC data, SP-OFF disconnects the
   speaker, a rhythm mode left standing steals channels 6-8 -- and
   01h is TEST, not a waveform-select enable, so it clears first.
   08h goes last so the chip is silent before music output is
   restored.  No isolation: every value here is a clear our own
   files never set nonzero. */
void fm_init_y8950(VRows *rows, int init, int command) {
    add(rows, init, command, 0x01, 0x00);
    add(rows, init, command, 0xbd, 0x00);
    for (int ch = 0; ch < 9; ch++) add(rows, init, command, 0xb0 + ch, 0);
    static const int slots[18] = {0, 1, 2, 3, 4, 5, 8, 9, 10,
                                  11, 12, 13, 16, 17, 18, 19, 20, 21};
    for (int i = 0; i < 18; i++)
        add(rows, init, command, 0x40 + slots[i], 0x3f);
    add(rows, init, command, 0x12, 0x00);
    add(rows, init, command, 0x07, 0x01);
    add(rows, init, command, 0x07, 0x00);
    add(rows, init, command, 0x02, 0x00);
    add(rows, init, command, 0x03, 0x00);
    add(rows, init, command, 0x04, 0x80);
    add(rows, init, command, 0x04, 0x78);
    add(rows, init, command, 0x08, 0x00);
}

/* Two dummy writes come first in every preparation: if a receiver
   was left mid-frame by a previous song's stop, one write resyncs
   it and the second covers the two-byte handler case, so no
   meaningful write is the sacrifice.  Each chip's dummy is an
   idempotent documented write its own init is about to make
   anyway.  Head mutes have none and never own them. */
static int resync_dummy(int init, uint8_t out[3]) {
    static const struct { int init; uint8_t cmd[3]; } table[] = {
        {INIT_OPM, {0x54, 0x01, 0}}, {INIT_OPNA, {0x56, 0x27, 0x30}},
        {INIT_Y8950, {0x5c, 0x01, 0}}, {INIT_Y8950_2, {0xac, 0x01, 0}},
        {INIT_OPLL, {0x51, 0x0e, 0}}, {INIT_OPL3, {0x5e, 0x01, 0}}};
    for (size_t i = 0; i < sizeof table / sizeof table[0]; i++)
        if (table[i].init == init) {
            memcpy(out, table[i].cmd, 3);
            return 1;
        }
    return 0;
}

/* Which cartridge a VGM command belongs to, for the drain estimate.
   The PSG rides along in the base drain and data blocks are not a
   chip at all, so neither counts. */
static int command_chip(int cmd) {
    switch (cmd) {
    case 0x54: return 1;
    case 0x56: case 0x57: return 2;
    case 0x5e: case 0x5f: return 3;
    case 0x51: return 4;
    case 0x5c: return 5;
    case 0xac: return 6;
    case 0xd2: return 7;
    default: return 0;
    }
}

/* Place every chip's init before musical zero; return its length.
 *
 * One preparation serves the whole file: the player's own
 * initialization drains once, two resync dummies follow, and then
 * the chips initialize in section order with the OPL3 last, one
 * write per millisecond.  The OPL3 goes last on purpose, because
 * its final 104h keeping 50 ms of quiet and then meeting the music
 * is the exact form measured working on hardware.  Every other row
 * shifts by the preparation's length, so musical times and the
 * loop point keep their meaning relative to musical zero.  A file
 * whose projections never asked for four-op pairs still ends its
 * OPL3 init with an explicit 104h=0.
 */
int64_t fm_init_pace(VRows *rows) {
    int present[INIT_OPL3 + 1] = {0};
    for (size_t i = 0; i < rows->n; i++)
        if (rows->v[i].init) present[rows->v[i].init] = 1;
    int sections[INIT_OPL3 + 1];
    size_t n_sections = 0;
    for (int init = INIT_OPLL; init <= INIT_OPL3; init++)
        if (present[init]) sections[n_sections++] = init;
    if (!n_sections) return 0;
    if (present[INIT_OPL3]) {
        int has_mask = 0;
        for (size_t i = 0; i < rows->n; i++)
            if (rows->v[i].init == INIT_OPL3 && rows->v[i].order == -3)
                has_mask = 1;
        if (!has_mask) {
            rows_push3(rows, 0, -3, 0x5f, 0x04, 0, -1);
            rows->v[rows->n - 1].init = INIT_OPL3;
        }
    }
    int first = 0;
    uint8_t dummy[3];
    for (size_t i = 0; i < n_sections && !first; i++)
        if (resync_dummy(sections[i], dummy)) first = sections[i];
    size_t *sequence = malloc((rows->n + 2) * sizeof *sequence);
    size_t n_seq = 0;
    for (int i = 0; i < 2; i++) {
        rows_push(rows, 0, -5, dummy, 3, -1);
        rows->v[rows->n - 1].init = first;
        sequence[n_seq++] = rows->n - 1;
    }
    for (size_t s = 0; s < n_sections; s++) {
        size_t start = n_seq;
        for (size_t i = 0; i < rows->n; i++)
            if (rows->v[i].init == sections[s] && rows->v[i].order != -5)
                sequence[n_seq++] = i;
        if (sections[s] == INIT_OPL3) {
            /* Stable by order, so the pair enable (-3) closes the
               clear (-4) wherever the projections emitted it. */
            for (size_t i = start + 1; i < n_seq; i++) {
                size_t idx = sequence[i], pos = i;
                while (pos > start &&
                       rows->v[sequence[pos - 1]].order >
                           rows->v[idx].order) {
                    sequence[pos] = sequence[pos - 1];
                    pos--;
                }
                sequence[pos] = idx;
            }
        }
    }
    int chips[8] = {0};
    int n_chips = 0;
    for (size_t i = 0; i < rows->n; i++) {
        int chip = command_chip(rows->v[i].cmd[0]);
        if (chip && !chips[chip]) {
            chips[chip] = 1;
            n_chips++;
        }
    }
    int64_t cursor = DRAIN + (n_chips > 1 ? DRAIN_EXTRA : 0);
    int final_104h = present[INIT_OPL3] != 0;
    for (size_t i = 0; i < n_seq; i++) {
        rows->v[sequence[i]].sample = cursor;
        /* Isolation attaches to the register, not the position:
           the gap after a write is the larger of its own isolation
           and the next write's, and the last write's isolation is
           the quiet before musical zero. */
        int64_t gap = GAP;
        for (size_t k = i; k < n_seq && k <= i + 1; k++) {
            const uint8_t *cmd = rows->v[sequence[k]].cmd;
            int64_t iso = GAP;
            if (cmd[0] == 0x5f && cmd[1] == 0x05) iso = NEW_ISOLATION;
            else if ((cmd[0] == 0x56 && cmd[1] == 0x29) ||
                     (final_104h && k == n_seq - 1))
                iso = MODE_ISOLATION;
            if (iso > gap) gap = iso;
        }
        cursor += gap;
    }
    free(sequence);
    for (size_t i = 0; i < rows->n; i++)
        if (!rows->v[i].init) rows->v[i].sample += cursor;
    return cursor;
}
