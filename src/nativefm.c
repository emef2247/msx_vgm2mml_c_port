/*
 * nativefm.c - Milestone-7 source families for the C native
 * stage: register decoders (py/native_registers.py), the FM
 * segment analyses (py/native_imports), and the unit builders
 * of py/native_source_music.py for those families.
 */
#include "nativefm.h"

#include <math.h>
#include <stdio.h>

#include "jsonw.h"

/* ------------------------------------------------------------------ */
/* Parameter recipes (py/native_registers.RECIPES): each field is   */
/* (name, mask, shift); the bits no field covers become 'reserved'. */
/* Kinds without a recipe carry ('native_value', data).             */
/* ------------------------------------------------------------------ */

typedef struct { const char *name; int mask; int shift; } RecipeField;
typedef struct { const char *kind; RecipeField fields[6]; int n; } Recipe;
static const Recipe RECIPES[] = {
    {"huc_select", {{"channel_select", 7, 0}}, 1},
    {"huc_balance", {{"right_level", 15, 0}, {"left_level", 240, 4}}, 2},
    {"huc_period_low", {{"period_low", 255, 0}}, 1},
    {"huc_period_high", {{"period_high", 15, 0}}, 1},
    {"huc_control", {{"level", 31, 0}, {"dda_enabled", 64, 6}, {"enabled", 128, 7}}, 3},
    {"huc_wave_data", {{"sample_u5", 31, 0}}, 1},
    {"huc_sample_data", {{"sample_u5", 31, 0}}, 1},
    {"huc_noise", {{"rate", 31, 0}, {"enabled", 128, 7}}, 2},
    {"huc_lfo_frequency", {{"frequency", 255, 0}}, 1},
    {"huc_lfo_control", {{"mode", 3, 0}, {"reset", 128, 7}}, 2},
    {"opm_test", {{"test_flags", 255, 0}}, 1},
    {"opm_timer_a_high", {{"timer_a_high", 255, 0}}, 1},
    {"opm_timer_a_low", {{"timer_a_low", 3, 0}}, 1},
    {"opm_timer_b", {{"timer_b", 255, 0}}, 1},
    {"opm_timer_control", {{"timer_flags", 255, 0}}, 1},
    {"opm_lfo_rate", {{"rate", 255, 0}}, 1},
    {"opm_key", {{"channel_code", 7, 0}, {"key_mask", 120, 3}}, 2},
    {"opm_channel", {{"algorithm", 7, 0}, {"feedback", 56, 3}, {"left", 64, 6}, {"right", 128, 7}}, 4},
    {"opm_pitch_note", {{"note_code", 15, 0}, {"octave", 112, 4}}, 2},
    {"opm_pitch_fraction", {{"fraction", 252, 2}}, 1},
    {"opm_sensitivity", {{"ams", 3, 0}, {"pms", 112, 4}}, 2},
    {"opm_operator_multiple", {{"multiple", 15, 0}, {"detune", 112, 4}}, 2},
    {"fm_operator_level", {{"total_level", 127, 0}}, 1},
    {"fm_operator_attack", {{"attack", 31, 0}, {"key_scale", 192, 6}}, 2},
    {"fm_operator_decay1", {{"decay1", 31, 0}, {"am_enabled", 128, 7}}, 2},
    {"opm_operator_decay2", {{"decay2", 31, 0}, {"detune2", 192, 6}}, 2},
    {"fm_operator_release", {{"release", 15, 0}, {"sustain_level", 240, 4}}, 2},
    {"opm_noise", {{"rate", 31, 0}, {"enabled", 128, 7}}, 2},
    {"opm_modulation_depth", {{"depth", 127, 0}, {"phase_modulation", 128, 7}}, 2},
    {"opm_lfo_wave", {{"waveform", 3, 0}, {"ct", 192, 6}}, 2},
    {"opn2_dac_enable", {{"enabled", 128, 7}}, 1},
    {"opna_key", {{"channel_code", 7, 0}, {"key_mask", 240, 4}}, 2},
    {"opna_operator_multiple", {{"multiple", 15, 0}, {"detune", 112, 4}}, 2},
    {"opna_operator_decay2", {{"decay2", 31, 0}}, 1},
    {"opna_operator_ssg", {{"ssg_shape", 7, 0}, {"ssg_enabled", 8, 3}}, 2},
    {"opna_frequency_high", {{"fnum_high", 7, 0}, {"block", 56, 3}}, 2},
    {"opna_channel", {{"algorithm", 7, 0}, {"feedback", 56, 3}}, 2},
    {"opna_pan_modulation", {{"pms", 7, 0}, {"ams", 48, 4}, {"right", 64, 6}, {"left", 128, 7}}, 4},
    {"opna_lfo", {{"rate", 7, 0}, {"enabled", 8, 3}}, 2},
    {"opna_timer_a_high", {{"timer_a_high", 255, 0}}, 1},
    {"opna_timer_a_low", {{"timer_a_low", 3, 0}}, 1},
    {"opna_timer_b", {{"timer_b", 255, 0}}, 1},
    {"opna_mode", {{"timer_flags", 63, 0}, {"channel3_special", 64, 6}, {"csm", 128, 7}}, 3},
    {"opna_channel_enable", {{"lower_flags", 127, 0}, {"six_channel_enabled", 128, 7}}, 2},
    {"opna_prescaler_select", {{"ignored_write_data", 255, 0}}, 1},
    {"opna_rhythm_key", {{"instrument_mask", 63, 0}, {"dump", 128, 7}}, 2},
    {"opna_rhythm_total_level", {{"attenuation", 63, 0}}, 1},
    {"opna_rhythm_instrument", {{"attenuation", 31, 0}, {"right", 64, 6}, {"left", 128, 7}}, 3},
    {"opna_frequency_low", {{"fnum_low", 255, 0}}, 1},
    {"ssg_period_low", {{"period_low", 255, 0}}, 1},
    {"ssg_period_high", {{"period_high", 15, 0}}, 1},
    {"ssg_noise", {{"period", 31, 0}}, 1},
    {"ssg_amplitude", {{"level", 15, 0}, {"envelope_enabled", 16, 4}}, 2},
    {"ssg_shape", {{"shape", 15, 0}}, 1},
    {"ssg_mixer", {{"tone_disable_mask", 7, 0}, {"noise_disable_mask", 56, 3}, {"io_flags", 192, 6}}, 3},
    {"ssg_envelope_low", {{"envelope_low", 255, 0}}, 1},
    {"ssg_envelope_high", {{"envelope_high", 255, 0}}, 1},
    {"opll_pitch_low", {{"fnum_low", 255, 0}}, 1},
    {"opll_pitch_high", {{"fnum_high", 1, 0}, {"block", 14, 1}, {"key_on", 16, 4}, {"sustain", 32, 5}}, 4},
    {"opll_instrument_level", {{"attenuation", 15, 0}, {"instrument", 240, 4}}, 2},
    {"opll_patch", {{"patch_byte", 255, 0}}, 1},
    {"opll_rhythm", {{"instrument_mask", 31, 0}, {"mode", 32, 5}}, 2},
    {"y8950_operator_flags", {{"am", 128, 7}, {"vib", 64, 6}, {"egt", 32, 5}, {"ksr", 16, 4}, {"multiple", 15, 0}}, 5},
    {"y8950_operator_level", {{"total_level", 63, 0}, {"key_scale", 192, 6}}, 2},
    {"y8950_operator_attack_decay", {{"attack", 240, 4}, {"decay", 15, 0}}, 2},
    {"y8950_operator_sustain_release", {{"sustain_level", 240, 4}, {"release", 15, 0}}, 2},
    {"y8950_frequency_low", {{"fnum_low", 255, 0}}, 1},
    {"y8950_frequency_high", {{"fnum_high", 3, 0}, {"block", 28, 2}, {"key_on", 32, 5}}, 3},
    {"y8950_channel", {{"connection", 1, 0}, {"feedback", 14, 1}}, 2},
    {"y8950_rhythm", {{"instrument_mask", 31, 0}, {"mode", 32, 5}, {"vibrato_depth", 64, 6}, {"am_depth", 128, 7}}, 4},
    {"ymf262_operator_flags", {{"am", 128, 7}, {"vib", 64, 6}, {"egt", 32, 5}, {"ksr", 16, 4}, {"multiple", 15, 0}}, 5},
    {"ymf262_operator_level", {{"total_level", 63, 0}, {"key_scale", 192, 6}}, 2},
    {"ymf262_operator_attack_decay", {{"attack", 240, 4}, {"decay", 15, 0}}, 2},
    {"ymf262_operator_sustain_release", {{"sustain_level", 240, 4}, {"release", 15, 0}}, 2},
    {"ymf262_waveform", {{"waveform", 7, 0}}, 1},
    {"ymf262_frequency_low", {{"fnum_low", 255, 0}}, 1},
    {"ymf262_frequency_high", {{"fnum_high", 3, 0}, {"block", 28, 2}, {"key_on", 32, 5}}, 3},
    {"ymf262_channel", {{"connection", 1, 0}, {"feedback", 14, 1}, {"right", 16, 4}, {"left", 32, 5}}, 4},
    {"ymf262_rhythm", {{"instrument_mask", 31, 0}, {"mode", 32, 5}, {"vibrato_depth", 64, 6}, {"am_depth", 128, 7}}, 4},
    {"ymf262_four_op", {{"pair_mask", 63, 0}}, 1},
    {"ymf262_mode", {{"opl3_enabled", 1, 0}}, 1},
    {"nes_envelope", {{"duty", 192, 6}, {"length_halt", 32, 5}, {"constant_volume", 16, 4}, {"volume_period", 15, 0}}, 4},
    {"nes_sweep", {{"enabled", 128, 7}, {"divider_period", 112, 4}, {"negate", 8, 3}, {"shift", 7, 0}}, 4},
    {"nes_period_low", {{"period_low", 255, 0}}, 1},
    {"nes_period_high_length", {{"period_high", 7, 0}, {"length_index", 248, 3}}, 2},
    {"nes_triangle_control", {{"length_halt", 128, 7}, {"linear_reload", 127, 0}}, 2},
    {"nes_noise_mode", {{"lfsr_mode", 128, 7}, {"period_index", 15, 0}}, 2},
    {"nes_noise_length", {{"length_index", 248, 3}, {"unused_low", 7, 0}}, 2},
    {"nes_dmc_control", {{"irq_enabled", 128, 7}, {"loop", 64, 6}, {"rate_index", 15, 0}}, 3},
    {"nes_dmc_level", {{"level", 127, 0}}, 1},
    {"nes_dmc_address", {{"sample_address", 255, 0}}, 1},
    {"nes_dmc_length", {{"sample_length", 255, 0}}, 1},
    {"nes_status", {{"dmc_enabled", 16, 4}, {"noise_enabled", 8, 3}, {"triangle_enabled", 4, 2}, {"pulse2_enabled", 2, 1}, {"pulse1_enabled", 1, 0}}, 5},
    {"nes_frame_counter", {{"sequence_mode", 128, 7}, {"irq_inhibit", 64, 6}}, 2},
    {"nes_oam_dma", {{"page", 255, 0}}, 1},
    {"scc_wave", {{"sample_byte", 255, 0}}, 1},
    {"scc_period_low", {{"period_low", 255, 0}}, 1},
    {"scc_period_high", {{"period_high", 15, 0}}, 1},
    {"scc_level", {{"level", 15, 0}}, 1},
    {"scc_enable", {{"mask", 31, 0}}, 1},
};


static const Recipe *recipe_find(const char *kind)
{
    size_t i;
    for (i = 0; i < sizeof RECIPES / sizeof RECIPES[0]; i++)
        if (strcmp(RECIPES[i].kind, kind) == 0)
            return &RECIPES[i];
    return NULL;
}

/* Append the recipe fields of `kind` for byte `data` to pj. */
static void recipe_params(Pj *pj, const char *kind, int data)
{
    const Recipe *r = recipe_find(kind);
    int i, known = 0;
    if (!r) {
        pj_int(pj, "native_value", data);
        return;
    }
    for (i = 0; i < r->n; i++) {
        known |= r->fields[i].mask;
        pj_int(pj, r->fields[i].name,
               (data & r->fields[i].mask) >> r->fields[i].shift);
    }
    pj_int(pj, "reserved", data & ~known & 255);
}

/* ------------------------------------------------------------------ */
/* register_channel (py/native_imports/{opm,opn,opna,opn2}.py).     */
/* Returns the logical channel or -1 for a shared control.          */
/* ------------------------------------------------------------------ */

static int opm_register_channel(int reg, int data)
{
    if (reg == 8)
        return data & 7;
    if (reg == 15)
        return 7;
    return reg >= 32 ? (reg & 7) : -1;
}

static int opn_register_channel(int reg, int data, int port)
{
    if (port != 0)
        return -1;
    if (reg == 0x28) {
        int local = data & 3;
        return (local == 3 || (data & 4)) ? -1 : local;
    }
    if (reg >= 0x30 && reg <= 0x9F && (reg & 3) != 3)
        return reg & 3;
    if ((reg >= 0xA0 && reg <= 0xA2) || (reg >= 0xA4 && reg <= 0xA6) ||
        (reg >= 0xB0 && reg <= 0xB2))
        return reg & 3;
    if ((reg >= 0xA8 && reg <= 0xAA) || (reg >= 0xAC && reg <= 0xAE))
        return 2;
    return -1;
}

static int opna_register_channel(int reg, int data, int port)
{
    if (port == 0 && reg == 0x28) {
        int local = data & 3;
        return local == 3 ? -1 : local + ((data & 4) ? 3 : 0);
    }
    if (reg >= 0x30 && reg <= 0x9F && (reg & 3) != 3)
        return (reg & 3) + port * 3;
    if ((reg >= 0xA0 && reg <= 0xA2) || (reg >= 0xA4 && reg <= 0xA6) ||
        (reg >= 0xB0 && reg <= 0xB2) || (reg >= 0xB4 && reg <= 0xB6))
        return (reg & 3) + port * 3;
    if (port == 0 && ((reg >= 0xA8 && reg <= 0xAA) ||
                      (reg >= 0xAC && reg <= 0xAE)))
        return 2;
    return -1;
}

/* ------------------------------------------------------------------ */
/* Decoders (py/native_registers.decode_control). The register     */
/* value a control carries is recovered in Python through          */
/* encode_control, which for every recipe is the identity on the   */
/* data byte; the C control keeps the byte in c->value, with       */
/* c->reg / c->port beside it for the register builders.           */
/* ------------------------------------------------------------------ */

static Control *emit(Builder *b, int device, const char *section,
                     long channel, uint64_t sample, long order,
                     const char *kind, int reg, int port, int data)
{
    Pj pj;
    Control *c;
    pj_init(&pj);
    pj_int(&pj, "register", reg);
    pj_int(&pj, "port", port);
    recipe_params(&pj, kind, data);
    c = control_add(b, device, section, channel, sample, order, kind,
                    pj_finish(&pj));
    c->reg = reg;
    c->value = data;
    c->port = port;
    return c;
}

static void decode_opm(Builder *b, int device, int reg, int data,
                       uint64_t sample, long order)
{
    long channel = opm_register_channel(reg, data);
    const char *kind;
    if (reg == 8)
        kind = "opm_key";
    else if (reg >= 0x20 && reg <= 0x27)
        kind = "opm_channel";
    else if (reg >= 0x28 && reg <= 0x2F)
        kind = "opm_pitch_note";
    else if (reg >= 0x30 && reg <= 0x37)
        kind = "opm_pitch_fraction";
    else if (reg >= 0x38 && reg <= 0x3F)
        kind = "opm_sensitivity";
    else if (reg >= 0x40) {
        static const char *const OPS[6] = {
            "opm_operator_multiple", "fm_operator_level",
            "fm_operator_attack", "fm_operator_decay1",
            "opm_operator_decay2", "fm_operator_release"};
        kind = OPS[(reg - 0x40) / 32];
    } else {
        switch (reg) {
        case 1:    kind = "opm_test"; break;
        case 0x0F: kind = "opm_noise"; break;
        case 0x10: kind = "opm_timer_a_high"; break;
        case 0x11: kind = "opm_timer_a_low"; break;
        case 0x12: kind = "opm_timer_b"; break;
        case 0x14: kind = "opm_timer_control"; break;
        case 0x18: kind = "opm_lfo_rate"; break;
        case 0x19: kind = "opm_modulation_depth"; break;
        case 0x1B: kind = "opm_lfo_wave"; break;
        default:   kind = "opm_shared_parameter"; break;
        }
    }
    emit(b, device, channel >= 0 ? "fm" : "shared", channel, sample,
         order, kind, reg, 0, data);
}

static const char *ssg_kind(int reg)
{
    if (reg <= 5)
        return (reg & 1) ? "ssg_period_high" : "ssg_period_low";
    switch (reg) {
    case 6:  return "ssg_noise";
    case 7:  return "ssg_mixer";
    case 8: case 9: case 10: return "ssg_amplitude";
    case 11: return "ssg_envelope_low";
    case 12: return "ssg_envelope_high";
    case 13: return "ssg_shape";
    default: return "ssg_io";
    }
}

static long ssg_channel(int reg)
{
    if (reg <= 5)
        return reg / 2;
    if (reg >= 8 && reg <= 10)
        return reg - 8;
    return -1;
}

static const char *op_op_kind(int reg)
{
    static const char *const OPS[7] = {
        "opna_operator_multiple", "fm_operator_level",
        "fm_operator_attack", "fm_operator_decay1",
        "opna_operator_decay2", "fm_operator_release",
        "opna_operator_ssg"};
    return OPS[(reg - 0x30) / 16];
}

static void decode_opn(Builder *b, int device, int reg, int data,
                       uint64_t sample, long order)
{
    long channel = opn_register_channel(reg, data, 0);
    const char *section = channel >= 0 ? "fm" : "shared";
    const char *kind;
    if (reg <= 15) {
        section = "ssg";
        channel = ssg_channel(reg);
        kind = ssg_kind(reg);
    } else if (reg == 0x28) {
        kind = "opna_key";
    } else if (reg >= 0x30 && reg <= 0x9F) {
        kind = op_op_kind(reg);
    } else if (reg >= 0xA0 && reg <= 0xAE) {
        kind = (reg & 4) ? "opna_frequency_high" : "opna_frequency_low";
    } else if (reg >= 0xB0 && reg <= 0xB2) {
        kind = "opna_channel";
    } else {
        switch (reg) {
        case 0x24: kind = "opna_timer_a_high"; break;
        case 0x25: kind = "opna_timer_a_low"; break;
        case 0x26: kind = "opna_timer_b"; break;
        case 0x27: kind = "opna_mode"; break;
        case 0x2D: case 0x2E: case 0x2F:
            kind = "opna_prescaler_select"; break;
        default:   kind = "opn_shared_parameter"; break;
        }
    }
    emit(b, device, section, channel, sample, order, kind, reg, 0,
         data);
}

static void decode_opna2(Builder *b, int device, const char *chip,
                         int cmd, int reg, int data,
                         uint64_t sample, long order)
{
    int is2 = strcmp(chip, "opn2") == 0;
    int port = is2 ? (cmd == 0x53 || cmd == 0xA3)
                   : (cmd == 0x57 || cmd == 0xA7);
    long channel = opna_register_channel(reg, data, port);
    const char *section = channel >= 0 ? "fm" : "shared";
    const char *kind;
    if (is2 && reg == 0x2B && !port) {
        kind = "opn2_dac_enable";
    } else if (is2 && reg < 0x20) {
        kind = "opn2_native_parameter";
    } else if (!port && reg <= 15) {
        section = "ssg";
        channel = ssg_channel(reg);
        kind = ssg_kind(reg);
    } else if (!port && reg >= 0x10 && reg <= 0x1F) {
        section = "rhythm";
        channel = -1;
        if (reg == 0x10)
            kind = "opna_rhythm_key";
        else if (reg == 0x11)
            kind = "opna_rhythm_total_level";
        else if (reg >= 0x18 && reg <= 0x1D)
            kind = "opna_rhythm_instrument";
        else
            kind = "opna_rhythm_parameter";
    } else if (reg == 0x28 && !port) {
        kind = "opna_key";
    } else if (reg >= 0x30 && reg <= 0x9F) {
        kind = op_op_kind(reg);
    } else if (reg >= 0xA0 && reg <= 0xAE) {
        kind = (reg & 4) ? "opna_frequency_high" : "opna_frequency_low";
    } else if (reg >= 0xB0 && reg <= 0xB2) {
        kind = "opna_channel";
    } else if (reg >= 0xB4 && reg <= 0xB6) {
        kind = "opna_pan_modulation";
    } else {
        switch (reg) {
        case 0x22: kind = "opna_lfo"; break;
        case 0x24: kind = "opna_timer_a_high"; break;
        case 0x25: kind = "opna_timer_a_low"; break;
        case 0x26: kind = "opna_timer_b"; break;
        case 0x27: kind = "opna_mode"; break;
        case 0x29: kind = "opna_channel_enable"; break;
        case 0x2D: case 0x2E: case 0x2F:
            kind = "opna_prescaler_select"; break;
        default:   kind = "opna_shared_parameter"; break;
        }
    }
    emit(b, device, section, channel, sample, order, kind, reg, port,
         data);
}

static void decode_dcsg(Builder *b, int device, int cmd, int data,
                        uint64_t sample, long order, int *latch)
{
    Pj pj;
    Control *c;
    const char *kind, *section;
    long channel;
    int reg;
    if (cmd == 0x4F || cmd == 0x3F) {
        pj_init(&pj);
        pj_int(&pj, "stereo_mask", data);
        c = control_add(b, device, "shared", -1, sample, order,
                        "dcsg_stereo", pj_finish(&pj));
        c->reg = -1;
        c->value = data;
        return;
    }
    pj_init(&pj);
    if (data & 128) {
        reg = (data >> 4) & 7;
        *latch = reg;
        channel = reg / 2;
        section = channel == 3 ? "noise" : "tone";
        kind = "dcsg_latch";
        pj_int(&pj, "register", reg);
        pj_int(&pj, "low_nibble", data & 15);
    } else {
        reg = *latch;
        channel = reg >= 0 ? reg / 2 : -1;
        section = channel == 3 ? "noise" : "tone";
        kind = "dcsg_data";
        if (reg < 0)
            pj_none(&pj, "register");
        else
            pj_int(&pj, "register", reg);
        pj_int(&pj, "data_bits", data & 63);
        pj_int(&pj, "reserved", data & 64);
    }
    c = control_add(b, device, section, channel, sample, order, kind,
                    pj_finish(&pj));
    c->reg = reg;
    c->value = data;
}

/* The OPL-family register layout shared by y8950 and ymf262. */
static void decode_opl_family(Builder *b, int device, const char *chip,
                              int cmd, int reg, int data,
                              uint64_t sample, long order)
{
    int is262 = strcmp(chip, "ymf262") == 0;
    int port = is262 && cmd == 0x5F ? 1 : 0;
    const char *section = "shared";
    const char *kind;
    long channel = -1;
    int group = reg / 0x20;
    if (group >= 1 && group <= 4 && (reg % 0x20) < 0x18) {
        int off = reg - group * 0x20;
        int slot = off % 8;
        static const char *const KINDS[2][4] = {
            {"y8950_operator_flags", "y8950_operator_level",
             "y8950_operator_attack_decay",
             "y8950_operator_sustain_release"},
            {"ymf262_operator_flags", "ymf262_operator_level",
             "ymf262_operator_attack_decay",
             "ymf262_operator_sustain_release"}};
        if (slot < 6) {
            channel = (off / 8) * 3 + slot % 3;
            section = "fm";
        }
        kind = KINDS[is262][group - 1];
        emit(b, device, section, channel, sample, order, kind, reg,
             port, data);
        return;
    }
    if (reg >= 0xA0 && reg <= 0xA8) {
        channel = reg - 0xA0;
        section = "fm";
        kind = is262 ? "ymf262_frequency_low" : "y8950_frequency_low";
    } else if (reg >= 0xB0 && reg <= 0xB8) {
        channel = reg - 0xB0;
        section = "fm";
        kind = is262 ? "ymf262_frequency_high" : "y8950_frequency_high";
    } else if (reg == 0xBD && (!is262 || !port)) {
        section = "rhythm";
        kind = is262 ? "ymf262_rhythm" : "y8950_rhythm";
    } else if (reg >= 0xC0 && reg <= 0xC8) {
        channel = reg - 0xC0;
        section = "fm";
        kind = is262 ? "ymf262_channel" : "y8950_channel";
    } else if (is262 && reg >= 0xE0 && reg <= 0xF5) {
        int off = reg - 0xE0;
        int slot = off % 8;
        if (slot < 6) {
            channel = (off / 8) * 3 + slot % 3;
            section = "fm";
        }
        kind = "ymf262_waveform";
    } else if (is262 && port && reg == 4) {
        kind = "ymf262_four_op";
    } else if (is262 && port && reg == 5) {
        kind = "ymf262_mode";
    } else {
        kind = is262 ? "ymf262_shared_parameter"
                     : "y8950_shared_parameter";
    }
    emit(b, device, section, channel, sample, order, kind, reg, port,
         data);
}

void nfm_huc_latch_init(HucLatch *l)
{
    memset(l, 0, sizeof *l);
}

static void decode_huc(Builder *b, int device, HucLatch *latch,
                       int reg, int data, uint64_t sample, long order)
{
    const char *section = "shared";
    const char *kind;
    long channel = -1;
    int selected, control, noise;
    reg &= 127;
    if (reg == 0)
        latch->select = data & 7;
    selected = latch->select;
    if (reg == 4)
        latch->control[selected] = data;
    if (reg == 7)
        latch->noise[selected] = data;
    control = latch->control[selected];
    noise = latch->noise[selected];
    if (reg >= 2 && reg <= 7) {
        channel = selected;
        section = (selected >= 4 && (noise & 128)) ? "noise"
                  : (control & 64) ? "pcm_dda" : "wave";
    }
    switch (reg) {
    case 0: kind = "huc_select"; break;
    case 1: kind = "huc_balance"; break;
    case 2: kind = "huc_period_low"; break;
    case 3: kind = "huc_period_high"; break;
    case 4: kind = "huc_control"; break;
    case 5: kind = "huc_balance"; break;
    case 6: kind = (control & 64) ? "huc_sample_data" : "huc_wave_data"; break;
    case 7: kind = "huc_noise"; break;
    case 8: kind = "huc_lfo_frequency"; break;
    case 9: kind = "huc_lfo_control"; break;
    default: kind = "huc_unknown_register"; break;
    }
    emit(b, device, section, channel, sample, order, kind, reg, 0,
         data);
}

static void decode_nes(Builder *b, int device, int reg, int data,
                       uint64_t sample, long order)
{
    const char *section = "shared";
    const char *kind;
    long channel = -1;
    if (reg <= 7) {
        section = "pulse";
        channel = reg / 4;
        kind = ((const char *[]){"nes_envelope", "nes_sweep",
            "nes_period_low", "nes_period_high_length"})[reg & 3];
    } else if (reg <= 11) {
        section = "triangle";
        channel = 2;
        kind = reg == 8 ? "nes_triangle_control"
             : reg == 10 ? "nes_period_low"
             : reg == 11 ? "nes_period_high_length" : "nes_unused";
    } else if (reg <= 15) {
        section = "noise";
        channel = 3;
        kind = reg == 12 ? "nes_envelope"
             : reg == 14 ? "nes_noise_mode"
             : reg == 15 ? "nes_noise_length" : "nes_unused";
    } else if (reg <= 19) {
        section = "dpcm";
        channel = 4;
        kind = ((const char *[]){"nes_dmc_control", "nes_dmc_level",
            "nes_dmc_address", "nes_dmc_length"})[reg - 16];
    } else if (reg == 20) {
        kind = "nes_oam_dma";
    } else if (reg == 21) {
        kind = "nes_status";
    } else if (reg == 23) {
        kind = "nes_frame_counter";
    } else if (reg >= 0x20 && reg <= 0x2F) {
        section = "fds";
        kind = "nes_fds_parameter";
    } else if (reg >= 0x40 && reg <= 0x7F) {
        section = "fds";
        kind = "nes_fds_wave";
    } else {
        kind = "nes_unmapped";
    }
    emit(b, device, section, channel, sample, order, kind, reg, 0,
         data);
}

void nfm_decode(Builder *b, const char *chip, int device, int cmd,
                const uint8_t *raw, size_t pos, uint64_t sample,
                long order, int *dcsg_latch, HucLatch *huc_latch)
{
    int reg = raw[pos + 1];
    int data = raw[pos + 2];
    if (strcmp(chip, "opm") == 0)
        decode_opm(b, device, reg, data, sample, order);
    else if (strcmp(chip, "opn") == 0)
        decode_opn(b, device, reg, data, sample, order);
    else if (strcmp(chip, "opna") == 0 || strcmp(chip, "opn2") == 0)
        decode_opna2(b, device, chip, cmd, reg, data, sample, order);
    else if (strcmp(chip, "dcsg") == 0)
        /* DCSG commands carry a single operand byte. */
        decode_dcsg(b, device, cmd, raw[pos + 1], sample, order,
                    dcsg_latch);
    else if (strcmp(chip, "y8950") == 0 || strcmp(chip, "ymf262") == 0)
        decode_opl_family(b, device, chip, cmd, reg, data, sample,
                          order);
    else if (strcmp(chip, "huc6280") == 0)
        decode_huc(b, device, huc_latch, reg, data, sample, order);
    else if (strcmp(chip, "nesapu") == 0)
        decode_nes(b, device, reg, data, sample, order);
    else {
        /* PCM-register chips never reach decode (packets instead);
         * anything else is a porting gap: emit a native_value
         * control so the failure is visible in the dumps. */
        emit(b, device, "shared", -1, sample, order,
             "native_undecoded", reg, 0, data);
    }
}

/* ------------------------------------------------------------------ */
/* FM analyses (py/native_imports/{opm,opn,opna,opn2}.py). A        */
/* snapshot mirrors the frozen state dataclass field for field; an */
/* optional value is an (has, v) pair so a whole snapshot compares */
/* with memcmp, like Python's dataclass equality.                  */
/* ------------------------------------------------------------------ */

typedef struct { int has; int v; } OI;

static OI oi_none(void) { OI o; o.has = 0; o.v = 0; return o; }
static OI oi_val(int v) { OI o; o.has = 1; o.v = v; return o; }
static OI oi_bits(int present, int raw, int shift, int mask)
{
    return present ? oi_val((raw >> shift) & mask) : oi_none();
}

/* ---- OPN family (opn / opna / opn2 share one state shape) ---- */

typedef struct { OI f[13]; } OpnOp; /* dt,mul,tl,ks,ar,am,d1r,d2r,sl,rr,ssg_raw,ssg_en,ssg_shape */

typedef struct {
    int key_mask;
    OI key_raw, fnum_low, fnum_high, fnum, block, latch_raw;
    OI algorithm, feedback, left, right, ams, pms;
    OpnOp ops[4];
    OI spec_fnum[4], spec_block[4];
    OI spec_latch_raw;
    int spec_raw_n;                 /* 3 for channel 2, else 0 */
    OI spec_raw_low[3], spec_raw_high[3];
    OI timer_a_high, timer_a_low, timer_b, mode_raw;
    OI ch3_special, csm;
    OI enable_bit, enable_raw;      /* opna only */
    OI lfo_raw, lfo_enabled, lfo_rate; /* opna / opn2 */
    OI dac_enabled;                 /* opn2 only */
    OI prescaler_addr;              /* opn / opna */
    int divisor;
    int n_chan;   uint8_t chan_regs[80][3];   /* (port, reg, data) */
    int n_shared; uint8_t shared_regs[80][3];
} OpnSnap;

typedef struct {
    int nch;
    int regs[2][256];               /* -1 = absent */
    int keys[6];
    OI key_raw[6];
    int continuity[6];
    int freq_has[6], freq_low[6], freq_high_has[6], freq_high[6];
    int hl_has, hl;
    int shl_has, shl;
    int spec_has[3], spec_low[3], spec_high_has[3], spec_high[3];
    int prescaler;                  /* register address or -1 */
    int divisor;
} OpnMachine;

static void opn_machine_init(OpnMachine *m, int nch)
{
    int i, j;
    memset(m, 0, sizeof *m);
    m->nch = nch;
    for (i = 0; i < 2; i++)
        for (j = 0; j < 256; j++)
            m->regs[i][j] = -1;
    for (i = 0; i < 6; i++)
        m->key_raw[i] = oi_none();
    m->prescaler = -1;
    m->divisor = 6;
}

enum {
    ROLE_OTHER, ROLE_KEY, ROLE_COMMON_TIMER, ROLE_PRESCALER,
    ROLE_OP_LEVEL, ROLE_OP_VOICE, ROLE_PITCH, ROLE_VOICE,
    ROLE_COMMON_LFO, ROLE_CHANNEL_ENABLE, ROLE_PAN_MOD,
    ROLE_DAC_ENABLE
};

static int opn_role(const char *chip, int reg, int port)
{
    int fam = strcmp(chip, "opn") == 0 ? 0 : strcmp(chip, "opna") == 0
              ? 1 : 2;
    if (fam == 0) {
        if (port != 0)
            return ROLE_OTHER;
        if (reg <= 0x0F)
            return ROLE_OTHER;      /* 'ssg': not FM-supported */
        if (reg == 0x28)
            return ROLE_KEY;
        if (reg >= 0x24 && reg <= 0x27)
            return ROLE_COMMON_TIMER;
        if (reg >= 0x2D && reg <= 0x2F)
            return ROLE_PRESCALER;
    } else {
        if (port == 0 && reg == 0x28)
            return ROLE_KEY;
        if (port == 0 && reg >= 0x24 && reg <= 0x27)
            return ROLE_COMMON_TIMER;
        if (port == 0 && reg == 0x22)
            return ROLE_COMMON_LFO;
        if (fam == 1 && port == 0 && reg >= 0x2D && reg <= 0x2F)
            return ROLE_PRESCALER;
        if (fam == 1 && port == 0 && reg == 0x29)
            return ROLE_CHANNEL_ENABLE;
        if (fam == 2 && port == 0 && reg == 0x2B)
            return ROLE_DAC_ENABLE;
    }
    if (reg >= 0x30 && reg <= 0x9F && (reg & 3) != 3)
        return (reg & 0xF0) == 0x40 ? ROLE_OP_LEVEL : ROLE_OP_VOICE;
    if ((reg >= 0xA0 && reg <= 0xA2) || (reg >= 0xA4 && reg <= 0xA6) ||
        (port == 0 && reg >= 0xA8 && reg <= 0xAE))
        return ROLE_PITCH;
    if (reg >= 0xB0 && reg <= 0xB2)
        return ROLE_VOICE;
    if (fam != 0 && reg >= 0xB4 && reg <= 0xB6)
        return ROLE_PAN_MOD;
    return ROLE_OTHER;
}

static int opn_role_supported(const char *chip, int role)
{
    switch (role) {
    case ROLE_KEY: case ROLE_COMMON_TIMER: case ROLE_OP_LEVEL:
    case ROLE_OP_VOICE: case ROLE_PITCH: case ROLE_VOICE:
        return 1;
    case ROLE_PRESCALER:
        return strcmp(chip, "opn2") != 0;
    case ROLE_COMMON_LFO: case ROLE_PAN_MOD:
        return strcmp(chip, "opn") != 0;
    case ROLE_CHANNEL_ENABLE:
        return strcmp(chip, "opna") == 0;
    case ROLE_DAC_ENABLE:
        return strcmp(chip, "opn2") == 0;
    default:
        return 0;
    }
}

static int opn_reg_channel(const char *chip, int reg, int data,
                           int port)
{
    return strcmp(chip, "opn") == 0
               ? opn_register_channel(reg, data, port)
               : opna_register_channel(reg, data, port);
}

/* Machine write: returns the channel bitmask that receives an
 * event; sets the rising/falling outputs for key writes. Mirrors
 * OpnRegisterState.write (and its OPNA/OPN2 variants). */
static int opn_write(OpnMachine *m, const char *chip, int role,
                     int reg, int data, int port, int *rising,
                     int *falling)
{
    int ch, mask;
    *rising = *falling = 0;
    if (role == ROLE_KEY) {
        ch = opn_reg_channel(chip, reg, data, port);
        if (ch < 0 || ch >= m->nch)
            return 0;
        mask = (data >> 4) & 15;
        *rising = mask & ~m->keys[ch];
        *falling = m->keys[ch] & ~mask;
        m->keys[ch] = mask;
        m->key_raw[ch] = oi_val(data);
        if (*rising)
            m->continuity[ch]++;
        return 1 << ch;
    }
    m->regs[port][reg] = data;
    if (role == ROLE_PRESCALER) {
        m->prescaler = reg;
        if (reg == 0x2D)
            m->divisor = 6;
        else if (reg == 0x2E && m->divisor == 6)
            m->divisor = 3;
        else if (reg == 0x2F)
            m->divisor = 2;
    }
    if (role == ROLE_DAC_ENABLE)
        return 1 << 5;
    if (reg >= 0xA4 && reg <= 0xA6) {
        m->hl = data;
        m->hl_has = 1;
        return (1 << m->nch) - 1;
    }
    if (reg >= 0xA0 && reg <= 0xA2) {
        ch = opn_reg_channel(chip, reg, data, port);
        if (ch >= 0 && ch < m->nch) {
            m->freq_has[ch] = 1;
            m->freq_low[ch] = data;
            m->freq_high_has[ch] = m->hl_has;
            m->freq_high[ch] = m->hl;
        }
    }
    if (port == 0 && reg >= 0xAC && reg <= 0xAE) {
        m->shl = data;
        m->shl_has = 1;
    }
    if (port == 0 && reg >= 0xA8 && reg <= 0xAA) {
        int i = reg - 0xA8;
        m->spec_has[i] = 1;
        m->spec_low[i] = data;
        m->spec_high_has[i] = m->shl_has;
        m->spec_high[i] = m->shl;
    }
    ch = opn_reg_channel(chip, reg, data, port);
    if (ch < 0)
        return (1 << m->nch) - 1;
    return ch < m->nch ? 1 << ch : 0;
}

static void opn_snapshot(const OpnMachine *m, const char *chip,
                         int ch, OpnSnap *s)
{
    int port = ch / 3, local = ch % 3;
    int bank, i, p, reg;
    memset(s, 0, sizeof *s);
    s->key_mask = m->keys[ch];
    s->key_raw = m->key_raw[ch];
    s->fnum_low = m->freq_has[ch] ? oi_val(m->freq_low[ch]) : oi_none();
    s->fnum_high = m->freq_has[ch] && m->freq_high_has[ch]
                       ? oi_val(m->freq_high[ch]) : oi_none();
    if (s->fnum_low.has && s->fnum_high.has) {
        s->fnum = oi_val(s->fnum_low.v | ((s->fnum_high.v & 7) << 8));
        s->block = oi_val((s->fnum_high.v >> 3) & 7);
    }
    s->latch_raw = m->hl_has ? oi_val(m->hl) : oi_none();
    {
        int voice = m->regs[port][0xB0 + local];
        int pan = m->regs[port][0xB4 + local];
        int mode = m->regs[0][0x27];
        s->algorithm = oi_bits(voice >= 0, voice, 0, 7);
        s->feedback = oi_bits(voice >= 0, voice, 3, 7);
        if (strcmp(chip, "opn") != 0) {
            s->left = oi_bits(pan >= 0, pan, 7, 1);
            s->right = oi_bits(pan >= 0, pan, 6, 1);
            s->ams = oi_bits(pan >= 0, pan, 4, 3);
            s->pms = oi_bits(pan >= 0, pan, 0, 7);
        }
        s->mode_raw = oi_bits(mode >= 0, mode, 0, 255);
        if (mode >= 0) {
            s->ch3_special = oi_val((mode & 0xC0) != 0);
            s->csm = oi_val((mode >> 7) & 1);
        }
        if (strcmp(chip, "opna") == 0) {
            int enable = m->regs[0][0x29];
            int lfo = m->regs[0][0x22];
            s->enable_bit = oi_bits(enable >= 0, enable, 7, 1);
            s->enable_raw = oi_bits(enable >= 0, enable, 0, 255);
            s->lfo_raw = oi_bits(lfo >= 0, lfo, 0, 255);
            s->lfo_enabled = oi_bits(lfo >= 0, lfo, 3, 1);
            s->lfo_rate = oi_bits(lfo >= 0, lfo, 0, 7);
            s->prescaler_addr = m->prescaler >= 0
                                    ? oi_val(m->prescaler) : oi_none();
        } else if (strcmp(chip, "opn2") == 0) {
            int lfo = m->regs[0][0x22];
            int dac = m->regs[0][0x2B];
            s->lfo_raw = oi_bits(lfo >= 0, lfo, 0, 255);
            s->lfo_enabled = oi_bits(lfo >= 0, lfo, 3, 1);
            s->lfo_rate = oi_bits(lfo >= 0, lfo, 0, 7);
            s->dac_enabled = oi_bits(dac >= 0, dac, 7, 1);
        } else {
            s->prescaler_addr = m->prescaler >= 0
                                    ? oi_val(m->prescaler) : oi_none();
        }
        s->timer_a_high = oi_bits(m->regs[0][0x24] >= 0,
                                  m->regs[0][0x24], 0, 255);
        s->timer_a_low = oi_bits(m->regs[0][0x25] >= 0,
                                 m->regs[0][0x25], 0, 255);
        s->timer_b = oi_bits(m->regs[0][0x26] >= 0, m->regs[0][0x26],
                             0, 255);
    }
    s->divisor = strcmp(chip, "opn2") == 0 ? 6 : m->divisor;
    for (bank = 0; bank < 4; bank++) {
        static const int BASES[7] = {0x30, 0x40, 0x50, 0x60,
                                     0x70, 0x80, 0x90};
        int v[7];
        OpnOp *op = &s->ops[bank];
        for (i = 0; i < 7; i++)
            v[i] = m->regs[port][BASES[i] + bank * 4 + local];
        op->f[0] = oi_bits(v[0] >= 0, v[0], 4, 7);   /* dt */
        op->f[1] = oi_bits(v[0] >= 0, v[0], 0, 15);  /* mul */
        op->f[2] = oi_bits(v[1] >= 0, v[1], 0, 127); /* tl */
        op->f[3] = oi_bits(v[2] >= 0, v[2], 6, 3);   /* ks */
        op->f[4] = oi_bits(v[2] >= 0, v[2], 0, 31);  /* ar */
        op->f[5] = oi_bits(v[3] >= 0, v[3], 7, 1);   /* am */
        op->f[6] = oi_bits(v[3] >= 0, v[3], 0, 31);  /* d1r */
        op->f[7] = oi_bits(v[4] >= 0, v[4], 0, 31);  /* d2r */
        op->f[8] = oi_bits(v[5] >= 0, v[5], 4, 15);  /* sl */
        op->f[9] = oi_bits(v[5] >= 0, v[5], 0, 15);  /* rr */
        op->f[10] = oi_bits(v[6] >= 0, v[6], 0, 255);/* ssg raw */
        op->f[11] = oi_bits(v[6] >= 0, v[6], 3, 1);  /* ssg en */
        op->f[12] = oi_bits(v[6] >= 0, v[6], 0, 7);  /* ssg shape */
    }
    /* Special (channel-3) frequencies: named tuples for op1/op2/
     * op3 come from the stored special pairs (channel 2 only);
     * op4 mirrors the channel's own pair. */
    {
        static const int IDX[3] = {1, 2, 0};
        for (i = 0; i < 3; i++) {
            int has = ch == 2 && m->spec_has[IDX[i]];
            int lo = has ? m->spec_low[IDX[i]] : 0;
            int hi_has = has && m->spec_high_has[IDX[i]];
            int hi = hi_has ? m->spec_high[IDX[i]] : 0;
            if (has && hi_has)
                s->spec_fnum[i] = oi_val(lo | ((hi & 7) << 8));
            s->spec_block[i] = oi_bits(hi_has, hi, 3, 7);
        }
        if (s->fnum_low.has && s->fnum_high.has)
            s->spec_fnum[3] = oi_val(s->fnum_low.v |
                                     ((s->fnum_high.v & 7) << 8));
        s->spec_block[3] = oi_bits(s->fnum_high.has,
                                   s->fnum_high.v, 3, 7);
        if (ch == 2) {
            s->spec_latch_raw = m->shl_has ? oi_val(m->shl)
                                           : oi_none();
            s->spec_raw_n = 3;
            for (i = 0; i < 3; i++) {
                s->spec_raw_low[i] = m->spec_has[i]
                    ? oi_val(m->spec_low[i]) : oi_none();
                s->spec_raw_high[i] = m->spec_has[i] &&
                    m->spec_high_has[i] ? oi_val(m->spec_high[i])
                                        : oi_none();
            }
        }
    }
    /* Register tuples, sorted by (port, address): the channel's
     * own registers and the shared (target-less) ones. */
    for (p = 0; p < 2; p++)
        for (reg = 0; reg < 256; reg++) {
            int data = m->regs[p][reg];
            int target;
            if (data < 0)
                continue;
            target = opn_reg_channel(chip, reg, data, p);
            if (target == ch) {
                if (s->n_chan < 80) {
                    s->chan_regs[s->n_chan][0] = (uint8_t)p;
                    s->chan_regs[s->n_chan][1] = (uint8_t)reg;
                    s->chan_regs[s->n_chan][2] = (uint8_t)data;
                    s->n_chan++;
                }
            } else if (target < 0) {
                if (s->n_shared < 80) {
                    s->shared_regs[s->n_shared][0] = (uint8_t)p;
                    s->shared_regs[s->n_shared][1] = (uint8_t)reg;
                    s->shared_regs[s->n_shared][2] = (uint8_t)data;
                    s->n_shared++;
                }
            }
        }
}

/* ---- OPM ---- */

typedef struct { OI f[11]; } OpmOp; /* dt1,mul,tl,ks,ar,am,d1r,dt2,d2r,d1l,rr */

typedef struct {
    int key_mask;
    OI key_raw, kc, kf, semitone, kf_scaled;
    OI algorithm, feedback, left, right, pms, ams;
    OpmOp ops[4];
    OI test_raw, lfo_reset, noise_raw, noise_enabled, noise_rate;
    OI timer_a_high, timer_a_low, timer_b, timer_control, csm;
    OI lfo_rate, amd, pmd, lfo_control, lfo_waveform, ct;
    int n_chan;   uint8_t chan_regs[80][2];
    int n_shared; uint8_t shared_regs[80][2];
} OpmSnap;

typedef struct {
    int regs[256];
    int keys[8];
    OI key_raw[8];
    int continuity[8];
    OI amd, pmd;
} OpmMachine;

static void opm_machine_init(OpmMachine *m)
{
    int i;
    memset(m, 0, sizeof *m);
    for (i = 0; i < 256; i++)
        m->regs[i] = -1;
    for (i = 0; i < 8; i++)
        m->key_raw[i] = oi_none();
    m->amd = m->pmd = oi_none();
}

static void opm_snapshot(const OpmMachine *m, int ch, OpmSnap *s)
{
    static const int KC_NOTES[16] = {1, 2, 3, -1, 4, 5, 6, -1,
                                     7, 8, 9, -1, 10, 11, 12, -1};
    static const int BASES[6] = {0x40, 0x60, 0x80, 0xA0, 0xC0, 0xE0};
    int bank, i, reg;
    memset(s, 0, sizeof *s);
    s->key_mask = m->keys[ch];
    s->key_raw = m->key_raw[ch];
    s->kc = oi_bits(m->regs[0x28 + ch] >= 0, m->regs[0x28 + ch], 0, 255);
    s->kf = oi_bits(m->regs[0x30 + ch] >= 0, m->regs[0x30 + ch], 0, 255);
    if (s->kc.has && KC_NOTES[s->kc.v & 15] >= 0)
        s->semitone = oi_val(KC_NOTES[s->kc.v & 15]);
    s->kf_scaled = oi_bits(s->kf.has, s->kf.v, 2, 63);
    {
        int control = m->regs[0x20 + ch];
        int sens = m->regs[0x38 + ch];
        s->algorithm = oi_bits(control >= 0, control, 0, 7);
        s->feedback = oi_bits(control >= 0, control, 3, 7);
        s->left = oi_bits(control >= 0, control, 6, 1);
        s->right = oi_bits(control >= 0, control, 7, 1);
        s->pms = oi_bits(sens >= 0, sens, 4, 7);
        s->ams = oi_bits(sens >= 0, sens, 0, 3);
    }
    for (bank = 0; bank < 4; bank++) {
        int v[6];
        OpmOp *op = &s->ops[bank];
        for (i = 0; i < 6; i++)
            v[i] = m->regs[BASES[i] + bank * 8 + ch];
        op->f[0] = oi_bits(v[0] >= 0, v[0], 4, 7);   /* dt1 */
        op->f[1] = oi_bits(v[0] >= 0, v[0], 0, 15);  /* mul */
        op->f[2] = oi_bits(v[1] >= 0, v[1], 0, 127); /* tl */
        op->f[3] = oi_bits(v[2] >= 0, v[2], 6, 3);   /* ks */
        op->f[4] = oi_bits(v[2] >= 0, v[2], 0, 31);  /* ar */
        op->f[5] = oi_bits(v[3] >= 0, v[3], 7, 1);   /* am */
        op->f[6] = oi_bits(v[3] >= 0, v[3], 0, 31);  /* d1r */
        op->f[7] = oi_bits(v[4] >= 0, v[4], 6, 3);   /* dt2 */
        op->f[8] = oi_bits(v[4] >= 0, v[4], 0, 31);  /* d2r */
        op->f[9] = oi_bits(v[5] >= 0, v[5], 4, 15);  /* d1l */
        op->f[10] = oi_bits(v[5] >= 0, v[5], 0, 15); /* rr */
    }
    s->test_raw = oi_bits(m->regs[1] >= 0, m->regs[1], 0, 255);
    s->lfo_reset = oi_bits(m->regs[1] >= 0, m->regs[1], 1, 1);
    if (ch == 7) {
        s->noise_raw = oi_bits(m->regs[0x0F] >= 0, m->regs[0x0F], 0, 255);
        s->noise_enabled = oi_bits(m->regs[0x0F] >= 0, m->regs[0x0F], 7, 1);
        s->noise_rate = oi_bits(m->regs[0x0F] >= 0, m->regs[0x0F], 0, 31);
    }
    s->timer_a_high = oi_bits(m->regs[0x10] >= 0, m->regs[0x10], 0, 255);
    s->timer_a_low = oi_bits(m->regs[0x11] >= 0, m->regs[0x11], 0, 255);
    s->timer_b = oi_bits(m->regs[0x12] >= 0, m->regs[0x12], 0, 255);
    s->timer_control = oi_bits(m->regs[0x14] >= 0, m->regs[0x14], 0, 255);
    s->csm = oi_bits(m->regs[0x14] >= 0, m->regs[0x14], 7, 1);
    s->lfo_rate = oi_bits(m->regs[0x18] >= 0, m->regs[0x18], 0, 255);
    s->amd = m->amd;
    s->pmd = m->pmd;
    s->lfo_control = oi_bits(m->regs[0x1B] >= 0, m->regs[0x1B], 0, 255);
    s->lfo_waveform = oi_bits(m->regs[0x1B] >= 0, m->regs[0x1B], 0, 3);
    s->ct = oi_bits(m->regs[0x1B] >= 0, m->regs[0x1B], 6, 3);
    for (reg = 0; reg < 256; reg++) {
        int data = m->regs[reg];
        if (data < 0)
            continue;
        if (reg >= 0x20 && (reg & 7) == ch) {
            if (s->n_chan < 80) {
                s->chan_regs[s->n_chan][0] = (uint8_t)reg;
                s->chan_regs[s->n_chan][1] = (uint8_t)data;
                s->n_chan++;
            }
        } else if (reg < 0x20 && (reg != 0x0F || ch == 7)) {
            if (s->n_shared < 80) {
                s->shared_regs[s->n_shared][0] = (uint8_t)reg;
                s->shared_regs[s->n_shared][1] = (uint8_t)data;
                s->n_shared++;
            }
        }
    }
}

/* OPM write: returns the channel bitmask receiving an event. */
static int opm_write(OpmMachine *m, int reg, int data, int *rising,
                     int *falling)
{
    int ch, mask;
    *rising = *falling = 0;
    if (reg == 8) {
        ch = data & 7;
        mask = (data >> 3) & 15;
        *rising = mask & ~m->keys[ch];
        *falling = m->keys[ch] & ~mask;
        m->keys[ch] = mask;
        m->key_raw[ch] = oi_val(data);
        if (*rising)
            m->continuity[ch]++;
        return 1 << ch;
    }
    m->regs[reg] = data;
    if (reg == 0x19) {
        if (data & 0x80)
            m->pmd = oi_val(data & 127);
        else
            m->amd = oi_val(data & 127);
    }
    if (reg == 0x0F)
        return 1 << 7;
    if (reg < 0x20)
        return 0xFF;
    return 1 << (reg & 7);
}

/* ---- Segment/event records shared by the FM builder ---- */

typedef struct {
    int instance, ch;
    uint64_t tick;
    int falling, key_mask;
    long source_event_id;
} FmEv;

typedef struct {
    int instance, ch;
    long segment_id;
    uint64_t start, end;
    long source_event_id;   /* -1 = None (initial record) */
    int continuity;
    int key_mask;
    int dac_enabled;        /* opn2 snapshot flag (truthy) */
    int ch3_special;        /* truthy */
    int csm;                /* truthy */
    int noise_enabled;      /* opm truthy */
    int kf_missing;         /* opm: kf_raw is None */
    int has_pitch; double pitch;
    int has_level; long level;
    char *voice_json;
} FmSeg;

typedef struct {
    FmSeg *segs; size_t n_segs, cap_segs;
    FmEv *evs; size_t n_evs, cap_evs;
    int valid;
} FmAnalysis;

static void fm_seg_push(FmAnalysis *a, const FmSeg *s)
{
    if (a->n_segs == a->cap_segs)
        a->segs = (FmSeg *)xgrow(a->segs, &a->cap_segs, sizeof *a->segs);
    a->segs[a->n_segs++] = *s;
}

static void fm_ev_push(FmAnalysis *a, const FmEv *e)
{
    if (a->n_evs == a->cap_evs)
        a->evs = (FmEv *)xgrow(a->evs, &a->cap_evs, sizeof *a->evs);
    a->evs[a->n_evs++] = *e;
}

static const int CARRIER_MASKS[8] = {8, 8, 8, 8, 12, 14, 14, 15};

/* _fm_level over an operator tl array (index = snapshot order). */
static int fm_level(const OI *tls, const OI *algorithm, long *out)
{
    int i, found = 0;
    long best = 0;
    if (!algorithm->has)
        return 0;
    for (i = 0; i < 4; i++)
        if ((CARRIER_MASKS[algorithm->v] & (1 << i)) && tls[i].has) {
            if (!found || tls[i].v < best)
                best = tls[i].v;
            found = 1;
        }
    if (!found)
        return 0;
    *out = best;
    return 1;
}

/* Serialize one JSON value: int or null. */
static void js_oi(NStrBuf *sb, OI v)
{
    if (v.has)
        nsb_addi(sb, v.v);
    else
        nsb_adds(sb, "null");
}

/* Serialize a ["name", value] pair (not the first in its list). */
static void js_pair_oi(NStrBuf *sb, const char *name, OI v, int first)
{
    if (!first)
        nsb_adds(sb, ", ");
    nsb_adds(sb, "[\"");
    nsb_adds(sb, name);
    nsb_adds(sb, "\", ");
    js_oi(sb, v);
    nsb_addc(sb, ']');
}

/* _fm_voice for the OPN family: operators carry the 13 fields in
 * sorted-name order; carrier tl values lose the gate attenuation. */
static char *opn_voice_json(const OpnSnap *s)
{
    static const char *const NAMES[13] = {
        "am_enabled", "ar", "d1r", "d2r", "dt", "ks", "mul", "rr",
        "sl", "ssg_eg_enabled", "ssg_eg_raw", "ssg_eg_shape", "tl"};
    static const int ORDER[13] = {5, 4, 6, 7, 0, 3, 1, 9, 8, 11, 10, 12, 2};
    NStrBuf sb;
    OI tls[4];
    long level = 0;
    int has_level, i, j;
    for (i = 0; i < 4; i++)
        tls[i] = s->ops[i].f[2];
    has_level = fm_level(tls, &s->algorithm, &level);
    nsb_init(&sb);
    nsb_addc(&sb, '[');
    js_pair_oi(&sb, "algorithm", s->algorithm, 1);
    js_pair_oi(&sb, "feedback", s->feedback, 0);
    nsb_adds(&sb, ", [\"operators\", [");
    for (i = 0; i < 4; i++) {
        if (i)
            nsb_adds(&sb, ", ");
        nsb_addc(&sb, '[');
        for (j = 0; j < 13; j++) {
            OI v = s->ops[i].f[ORDER[j]];
            if (ORDER[j] == 2 && s->algorithm.has &&
                (CARRIER_MASKS[s->algorithm.v] & (1 << i)) && v.has &&
                has_level)
                v.v -= (int)level;
            js_pair_oi(&sb, NAMES[j], v, j == 0);
        }
        nsb_addc(&sb, ']');
    }
    nsb_adds(&sb, "]]");
    js_pair_oi(&sb, "ams", s->ams, 0);
    js_pair_oi(&sb, "pms", s->pms, 0);
    js_pair_oi(&sb, "left", s->left, 0);
    js_pair_oi(&sb, "right", s->right, 0);
    nsb_addc(&sb, ']');
    return sb.buf;
}

static char *opm_voice_json(const OpmSnap *s)
{
    static const char *const NAMES[11] = {
        "am_enabled", "ar", "d1l", "d1r", "d2r", "dt1", "dt2", "ks",
        "mul", "rr", "tl"};
    static const int ORDER[11] = {5, 4, 9, 6, 8, 0, 7, 3, 1, 10, 2};
    NStrBuf sb;
    OI tls[4];
    long level = 0;
    int has_level, i, j;
    for (i = 0; i < 4; i++)
        tls[i] = s->ops[i].f[2];
    has_level = fm_level(tls, &s->algorithm, &level);
    nsb_init(&sb);
    nsb_addc(&sb, '[');
    js_pair_oi(&sb, "algorithm", s->algorithm, 1);
    js_pair_oi(&sb, "feedback", s->feedback, 0);
    nsb_adds(&sb, ", [\"operators\", [");
    for (i = 0; i < 4; i++) {
        if (i)
            nsb_adds(&sb, ", ");
        nsb_addc(&sb, '[');
        for (j = 0; j < 11; j++) {
            OI v = s->ops[i].f[ORDER[j]];
            if (ORDER[j] == 2 && s->algorithm.has &&
                (CARRIER_MASKS[s->algorithm.v] & (1 << i)) && v.has &&
                has_level)
                v.v -= (int)level;
            js_pair_oi(&sb, NAMES[j], v, j == 0);
        }
        nsb_addc(&sb, ']');
    }
    nsb_adds(&sb, "]]");
    js_pair_oi(&sb, "ams", s->ams, 0);
    js_pair_oi(&sb, "pms", s->pms, 0);
    js_pair_oi(&sb, "left", s->left, 0);
    js_pair_oi(&sb, "right", s->right, 0);
    nsb_addc(&sb, ']');
    return sb.buf;
}

/* ---- Analysis engines ---- */

static uint32_t fm_clock_raw(Builder *b, const char *chip)
{
    if (strcmp(chip, "opm") == 0)
        return native_field(b, 0x30, 4, 0x110);
    if (strcmp(chip, "opna") == 0)
        return native_field(b, 0x48, 4, 0x151);
    if (strcmp(chip, "opn2") == 0)
        return native_field(b, 0x2C, 4, 0x150);
    return native_field(b, 0x44, 4, 0x110);   /* opn */
}

static int fm_write_chip(int cmd, const char *chip)
{
    if (strcmp(chip, "opm") == 0)
        return cmd == 0x54 || cmd == 0xA4;
    if (strcmp(chip, "opna") == 0)
        return cmd == 0x56 || cmd == 0x57 || cmd == 0xA6 || cmd == 0xA7;
    if (strcmp(chip, "opn2") == 0)
        return cmd == 0x52 || cmd == 0x53 || cmd == 0xA2 || cmd == 0xA3;
    return cmd == 0x55;
}

typedef struct {
    int exists;
    OpnSnap snap;
    uint64_t start;
    long source_event_id;
    int continuity;
} OpnRecord;

static void opn_analyze(Builder *b, const NativeEvent *events,
                        size_t n_events, const char *chip,
                        FmAnalysis *out)
{
    uint32_t clock_raw = fm_clock_raw(b, chip);
    uint32_t clock = clock_raw & 0x3FFFFFFFu;
    int nch = strcmp(chip, "opn") == 0 ? 3 : 6;
    OpnMachine machines[2];
    OpnRecord records[2][6];
    int created[2] = {0, 0};
    long seg_counter = 0;
    size_t i;
    int inst, ch;
    memset(out, 0, sizeof *out);
    out->valid = 1;
    if (!clock || (clock_raw & 0x80000000u) ||
        (strcmp(chip, "opn") == 0 && (clock_raw & 0x40000000u))) {
        out->valid = 0;
        return;
    }
    for (i = 0; i < n_events; i++) {
        const NativeEvent *e = &events[i];
        size_t pos = e->address;
        int cmd = e->command, reg, data, port, instance, role;
        int channels, rising, falling;
        if (!fm_write_chip(cmd, chip))
            continue;
        reg = b->raw[pos + 1];
        data = b->raw[pos + 2];
        instance = (cmd == 0xA4 || cmd == 0xA6 || cmd == 0xA7 ||
                    cmd == 0xA2 || cmd == 0xA3) ? 1 : 0;
        port = (cmd == 0x57 || cmd == 0xA7 || cmd == 0x53 ||
                cmd == 0xA3) ? 1 : 0;
        if (instance == 1 && strcmp(chip, "opn") != 0 &&
            !(clock_raw & 0x40000000u)) {
            out->valid = 0;
            return;
        }
        if (!created[instance]) {
            /* The instance (and its initial records) exists from
             * its first trace row, even an unmodeled one. */
            created[instance] = 1;
            opn_machine_init(&machines[instance], nch);
            for (ch = 0; ch < nch; ch++) {
                OpnRecord *r = &records[instance][ch];
                r->exists = 1;
                r->start = 0;
                r->source_event_id = -1;
                r->continuity = 0;
                opn_snapshot(&machines[instance], chip, ch, &r->snap);
            }
        }
        role = opn_role(chip, reg, port);
        if (!opn_role_supported(chip, role))
            continue;
        channels = opn_write(&machines[instance], chip, role, reg,
                             data, port, &rising, &falling);
        if (!channels)
            continue;
        if (role == ROLE_KEY) {
            FmEv ev;
            ch = opn_reg_channel(chip, reg, data, port);
            ev.instance = instance;
            ev.ch = ch;
            ev.tick = e->vgmticks;
            ev.falling = falling;
            ev.key_mask = machines[instance].keys[ch];
            ev.source_event_id = (long)i;
            fm_ev_push(out, &ev);
        }
        for (ch = 0; ch < nch; ch++) {
            OpnRecord *r;
            OpnSnap snap;
            int changed;
            if (!(channels & (1 << ch)))
                continue;
            r = &records[instance][ch];
            opn_snapshot(&machines[instance], chip, ch, &snap);
            changed = memcmp(&snap, &r->snap, sizeof snap) != 0;
            if (changed || role == ROLE_COMMON_TIMER ||
                role == ROLE_PRESCALER) {
                FmSeg seg;
                memset(&seg, 0, sizeof seg);
                seg.instance = instance;
                seg.ch = ch;
                seg.segment_id = seg_counter++;
                seg.start = r->start;
                seg.end = e->vgmticks;
                seg.source_event_id = r->source_event_id;
                seg.continuity = r->continuity;
                seg.key_mask = r->snap.key_mask;
                seg.dac_enabled = r->snap.dac_enabled.has &&
                                  r->snap.dac_enabled.v;
                seg.ch3_special = r->snap.ch3_special.has &&
                                  r->snap.ch3_special.v;
                seg.csm = r->snap.csm.has && r->snap.csm.v;
                {
                    OI tls[4];
                    long level = 0;
                    int k;
                    for (k = 0; k < 4; k++)
                        tls[k] = r->snap.ops[k].f[2];
                    seg.has_level = fm_level(tls, &r->snap.algorithm,
                                             &level);
                    seg.level = level;
                    if (clock && r->snap.fnum.has && r->snap.block.has)
                        seg.has_pitch = 1,
                        seg.pitch = (double)r->snap.fnum.v *
                            (double)clock *
                            (6.0 / r->snap.divisor) /
                            (144.0 * ldexp(1.0, 21 - r->snap.block.v));
                    seg.voice_json = opn_voice_json(&r->snap);
                }
                fm_seg_push(out, &seg);
                r->snap = snap;
                r->start = e->vgmticks;
                r->source_event_id = (long)i;
                r->continuity = machines[instance].continuity[ch];
            }
        }
    }
    for (inst = 0; inst < 2; inst++) {
        if (!created[inst])
            continue;
        for (ch = 0; ch < nch; ch++) {
            OpnRecord *r = &records[inst][ch];
            FmSeg seg;
            OI tls[4];
            long level = 0;
            int k;
            memset(&seg, 0, sizeof seg);
            seg.instance = inst;
            seg.ch = ch;
            seg.segment_id = seg_counter++;
            seg.start = r->start;
            seg.end = b->end_sample;
            seg.source_event_id = r->source_event_id;
            seg.continuity = r->continuity;
            seg.key_mask = r->snap.key_mask;
            seg.dac_enabled = r->snap.dac_enabled.has &&
                              r->snap.dac_enabled.v;
            seg.ch3_special = r->snap.ch3_special.has &&
                              r->snap.ch3_special.v;
            seg.csm = r->snap.csm.has && r->snap.csm.v;
            for (k = 0; k < 4; k++)
                tls[k] = r->snap.ops[k].f[2];
            seg.has_level = fm_level(tls, &r->snap.algorithm, &level);
            seg.level = level;
            if (clock && r->snap.fnum.has && r->snap.block.has)
                seg.has_pitch = 1,
                seg.pitch = (double)r->snap.fnum.v * (double)clock *
                    (6.0 / r->snap.divisor) /
                    (144.0 * ldexp(1.0, 21 - r->snap.block.v));
            seg.voice_json = opn_voice_json(&r->snap);
            fm_seg_push(out, &seg);
        }
    }
}

typedef struct {
    int exists;
    OpmSnap snap;
    uint64_t start;
    long source_event_id;
    int continuity;
} OpmRecord;

static void opm_seg_fill(FmSeg *seg, const OpmSnap *snap,
                         uint32_t clock, int instance, int ch,
                         long segment_id, uint64_t start, uint64_t end,
                         long source_event_id, int continuity)
{
    OI tls[4];
    long level = 0;
    int k;
    memset(seg, 0, sizeof *seg);
    seg->instance = instance;
    seg->ch = ch;
    seg->segment_id = segment_id;
    seg->start = start;
    seg->end = end;
    seg->source_event_id = source_event_id;
    seg->continuity = continuity;
    seg->key_mask = snap->key_mask;
    seg->csm = snap->csm.has && snap->csm.v;
    seg->noise_enabled = snap->noise_enabled.has &&
                         snap->noise_enabled.v;
    seg->kf_missing = !snap->kf.has;
    for (k = 0; k < 4; k++)
        tls[k] = snap->ops[k].f[2];
    seg->has_level = fm_level(tls, &snap->algorithm, &level);
    seg->level = level;
    if (clock && snap->kc.has) {
        int kc = snap->kc.v & 127;
        int q = (kc - (kc >> 2)) * 64 +
                ((snap->kf.has ? snap->kf.v : 0) >> 2);
        seg->has_pitch = 1;
        seg->pitch = 440.0 * (double)clock / 3579545.0 *
                     pow(2.0, ((q / 64.0) - 56.0) / 12.0);
    }
    seg->voice_json = opm_voice_json(snap);
}

static void opm_analyze(Builder *b, const NativeEvent *events,
                        size_t n_events, FmAnalysis *out)
{
    uint32_t clock_raw = fm_clock_raw(b, "opm");
    uint32_t clock = clock_raw & 0x3FFFFFFFu;
    OpmMachine machines[2];
    OpmRecord records[2][8];
    int created[2] = {0, 0};
    long seg_counter = 0;
    size_t i;
    int inst, ch;
    memset(out, 0, sizeof *out);
    out->valid = 1;
    if (!clock) {
        out->valid = 0;
        return;
    }
    for (i = 0; i < n_events; i++) {
        const NativeEvent *e = &events[i];
        size_t pos = e->address;
        int cmd = e->command, reg, data, instance;
        int channels, rising, falling;
        if (!fm_write_chip(cmd, "opm"))
            continue;
        reg = b->raw[pos + 1];
        data = b->raw[pos + 2];
        instance = cmd == 0xA4 ? 1 : 0;
        if (!created[instance]) {
            created[instance] = 1;
            opm_machine_init(&machines[instance]);
            for (ch = 0; ch < 8; ch++) {
                OpmRecord *r = &records[instance][ch];
                r->exists = 1;
                r->start = 0;
                r->source_event_id = -1;
                r->continuity = 0;
                opm_snapshot(&machines[instance], ch, &r->snap);
            }
        }
        channels = opm_write(&machines[instance], reg, data, &rising,
                             &falling);
        if (reg == 8) {
            FmEv ev;
            ev.instance = instance;
            ev.ch = data & 7;
            ev.tick = e->vgmticks;
            ev.falling = falling;
            ev.key_mask = machines[instance].keys[data & 7];
            ev.source_event_id = (long)i;
            fm_ev_push(out, &ev);
        }
        for (ch = 0; ch < 8; ch++) {
            OpmRecord *r;
            OpmSnap snap;
            int changed;
            if (!(channels & (1 << ch)))
                continue;
            r = &records[instance][ch];
            opm_snapshot(&machines[instance], ch, &snap);
            changed = memcmp(&snap, &r->snap, sizeof snap) != 0;
            if (changed || reg == 1 || reg == 0x14) {
                FmSeg seg;
                opm_seg_fill(&seg, &r->snap, clock, instance, ch,
                             seg_counter++, r->start, e->vgmticks,
                             r->source_event_id, r->continuity);
                fm_seg_push(out, &seg);
                r->snap = snap;
                r->start = e->vgmticks;
                r->source_event_id = (long)i;
                r->continuity = machines[instance].continuity[ch];
            }
        }
    }
    for (inst = 0; inst < 2; inst++) {
        if (!created[inst])
            continue;
        for (ch = 0; ch < 8; ch++) {
            FmSeg seg;
            opm_seg_fill(&seg, &records[inst][ch].snap, clock, inst,
                         ch, seg_counter++, records[inst][ch].start,
                         b->end_sample,
                         records[inst][ch].source_event_id,
                         records[inst][ch].continuity);
            fm_seg_push(out, &seg);
        }
    }
}

/* ---- _Builder.fm: gates over the analysis segments ---- */

static int fm_seg_cmp(const void *a, const void *b)
{
    const FmSeg *x = *(FmSeg *const *)a, *y = *(FmSeg *const *)b;
    if (x->start != y->start)
        return x->start < y->start ? -1 : 1;
    if (x->segment_id != y->segment_id)
        return x->segment_id < y->segment_id ? -1 : 1;
    return 0;
}

static void fm_build(Builder *b, const char *chip, FmAnalysis *an)
{
    /* Groups keyed by (instance, channel), in sorted order. */
    int inst, ch;
    size_t i;
    if (!an->valid)
        return;
    for (inst = 0; inst < 2; inst++)
        for (ch = 0; ch < 8; ch++) {
            FmSeg **rows = NULL;
            size_t n_rows = 0, cap_rows = 0, g;
            int device;
            size_t gate_start;
            long gate_index = 0;
            for (i = 0; i < an->n_segs; i++) {
                FmSeg *s = &an->segs[i];
                if (s->instance != inst || s->ch != ch || !s->key_mask)
                    continue;
                if (strcmp(chip, "opn2") == 0 && ch == 5 &&
                    s->dac_enabled)
                    continue;
                if (n_rows == cap_rows)
                    rows = (FmSeg **)xgrow(rows, &cap_rows,
                                           sizeof *rows);
                rows[n_rows++] = s;
            }
            if (!n_rows) {
                free(rows);
                continue;
            }
            qsort(rows, n_rows, sizeof *rows, fm_seg_cmp);
            device = device_get(b, chip, inst);
            gate_start = 0;
            for (g = 1; g <= n_rows; g++) {
                int split = g == n_rows;
                if (!split) {
                    const FmSeg *prev = rows[g - 1];
                    const FmSeg *row = rows[g];
                    int in_full_off = 0;
                    size_t k;
                    for (k = 0; k < an->n_evs; k++) {
                        const FmEv *e = &an->evs[k];
                        if (e->instance == inst && e->ch == ch &&
                            e->tick == row->start && e->falling &&
                            !e->key_mask) {
                            in_full_off = 1;
                            break;
                        }
                    }
                    split = prev->end != row->start ||
                            (in_full_off &&
                             prev->continuity != row->continuity);
                }
                if (!split)
                    continue;
                {
                    /* One gate: rows[gate_start, g). */
                    size_t n_gate = g - gate_start, k;
                    const FmSeg *first = rows[gate_start];
                    const FmSeg *last = rows[g - 1];
                    uint64_t start = first->start, stop = last->end;
                    long start_order = first->source_event_id;
                    long end_order = -1;
                    const FmSeg *effective = first;
                    DCurve pitch;
                    ICurve volume;
                    VCurve voice;
                    Unit *u;
                    char id[160];
                    NStrBuf sb;
                    int *cids = NULL;
                    size_t n_cids = 0, cap_cids = 0;
                    int eff_voice;
                    memset(&pitch, 0, sizeof pitch);
                    memset(&volume, 0, sizeof volume);
                    memset(&voice, 0, sizeof voice);
                    for (k = 0; k < an->n_evs; k++) {
                        const FmEv *e = &an->evs[k];
                        if (e->instance == inst && e->ch == ch &&
                            e->tick == stop && e->falling &&
                            !e->key_mask &&
                            (start_order < 0 ||
                             e->source_event_id >= start_order) &&
                            (end_order < 0 ||
                             e->source_event_id < end_order))
                            end_order = e->source_event_id;
                    }
                    {
                        int eff_found = 0;
                        for (k = 0; k < n_gate; k++) {
                            const FmSeg *s = rows[gate_start + k];
                            int vidx = voice_intern(b, device, "fm",
                                                    s->voice_json);
                            dcurve_add(&pitch, s->start, s->has_pitch,
                                       s->pitch);
                            icurve_add(&volume, s->start, s->has_level,
                                       s->level);
                            vcurve_add(&voice, s->start, vidx);
                            if (!eff_found && s->start == start &&
                                s->end > start) {
                                effective = s;
                                eff_found = 1;
                            }
                        }
                    }
                    /* The effective (positive-span onset) voice
                     * replaces the curve head, as in Python. */
                    eff_voice = voice_intern(b, device, "fm",
                                             effective->voice_json);
                    {
                        VCurve nv;
                        size_t m;
                        memset(&nv, 0, sizeof nv);
                        vcurve_add(&nv, start, eff_voice);
                        for (m = 0; m < voice.n; m++)
                            if (voice.v[m].sample > start) {
                                if (nv.n == nv.cap)
                                    nv.v = (VPt *)xgrow(
                                        nv.v, &nv.cap, sizeof *nv.v);
                                nv.v[nv.n++] = voice.v[m];
                            }
                        free(voice.v);
                        voice = nv;
                    }
                    control_ids_collect(b, device, "fm", ch, start,
                                        stop, &cids, &n_cids, &cap_cids);
                    /* Unit parameters JSON. */
                    nsb_init(&sb);
                    nsb_adds(&sb, "[[\"native_segment_ids\", [");
                    for (k = 0; k < n_gate; k++) {
                        if (k)
                            nsb_adds(&sb, ", ");
                        nsb_addi(&sb, rows[gate_start + k]->segment_id);
                    }
                    nsb_adds(&sb, "]], [\"source_continuity_ids\", [");
                    for (k = 0; k < n_gate; k++) {
                        if (k)
                            nsb_adds(&sb, ", ");
                        nsb_addi(&sb, rows[gate_start + k]->continuity);
                    }
                    nsb_adds(&sb, "]], [\"volume_domain\", "
                                  "\"native_carrier_attenuation\"], "
                                  "[\"voice_basis\", \"positive onset "
                                  "state and complete mid-gate voice "
                                  "curve; zero-width setup remains in "
                                  "controls\"], ");
                    {
                        int ch3 = 0, csm = 0, noise = 0, kfmiss = 0;
                        if (strcmp(chip, "opm") != 0)
                            for (k = 0; k < n_gate; k++)
                                ch3 |= rows[gate_start + k]->ch3_special;
                        for (k = 0; k < n_gate; k++) {
                            csm |= rows[gate_start + k]->csm;
                            noise |= rows[gate_start + k]->noise_enabled;
                            kfmiss |= rows[gate_start + k]->kf_missing;
                        }
                        nsb_adds(&sb, "[\"channel3_special_observed\", ");
                        nsb_adds(&sb, ch3 ? "true" : "false");
                        nsb_adds(&sb, "], [\"csm_observed\", ");
                        nsb_adds(&sb, csm ? "true" : "false");
                        nsb_adds(&sb, "], [\"noise_enabled_observed\", ");
                        nsb_adds(&sb, (strcmp(chip, "opm") == 0 &&
                                       ch == 7 && noise)
                                          ? "true" : "false");
                        nsb_adds(&sb,
                                 "], [\"pitch_fraction_reset_assumption\""
                                 ", ");
                        nsb_adds(&sb, (strcmp(chip, "opm") == 0 &&
                                       kfmiss) ? "true" : "false");
                    }
                    nsb_adds(&sb, "], [\"termination\", ");
                    nsb_adds(&sb, end_order >= 0
                                      ? "\"observed_key_off\""
                                      : "\"source_observation_end\"");
                    nsb_adds(&sb, "], [\"source_gate_start_order\", ");
                    if (start_order >= 0)
                        nsb_addi(&sb, start_order);
                    else
                        nsb_adds(&sb, "null");
                    nsb_adds(&sb, "], [\"source_gate_end_order\", ");
                    if (end_order >= 0)
                        nsb_addi(&sb, end_order);
                    else
                        nsb_adds(&sb, "null");
                    nsb_adds(&sb, "], [\"onset_controls_after_key\", [");
                    {
                        size_t m;
                        int first_onset = 1;
                        for (m = 0; m < n_cids; m++) {
                            const Control *c = &b->controls[cids[m]];
                            if (c->channel != ch ||
                                c->sample != start ||
                                start_order < 0 ||
                                c->order <= start_order ||
                                !(stop > start || end_order < 0 ||
                                  c->order < end_order) ||
                                strcmp(c->kind, "opm_key") == 0 ||
                                strcmp(c->kind, "opna_key") == 0 ||
                                strcmp(c->kind, "opm_pitch_note") == 0 ||
                                strcmp(c->kind,
                                       "opm_pitch_fraction") == 0 ||
                                strcmp(c->kind,
                                       "opna_frequency_low") == 0 ||
                                strcmp(c->kind,
                                       "opna_frequency_high") == 0)
                                continue;
                            if (!first_onset)
                                nsb_adds(&sb, ", ");
                            first_onset = 0;
                            nsb_add_json_string(&sb, c->control_id);
                        }
                    }
                    nsb_adds(&sb, "]]]");
                    if (b->n_units == b->cap_units)
                        b->units = (Unit *)xgrow(b->units,
                                                 &b->cap_units,
                                                 sizeof *b->units);
                    u = &b->units[b->n_units++];
                    memset(u, 0, sizeof *u);
                    snprintf(id, sizeof id, "%s:fm:%d:gate:%ld",
                             b->devices[device].device_id, ch,
                             gate_index++);
                    u->unit_id = nxstrdup(id);
                    u->device = device;
                    u->channel = ch;
                    u->start = start;
                    u->end = stop;
                    u->pitch = pitch;
                    u->volume = volume;
                    u->voice = voice;
                    u->cids = cids;
                    u->n_cids = n_cids;
                    u->cap_cids = cap_cids;
                    u->section = "fm";
                    u->role = "melody";
                    u->params_json = sb.buf;
                    {
                        NStrBuf ib;
                        nsb_init(&ib);
                        nsb_addc(&ib, '[');
                        for (k = 0; k < n_gate; k++) {
                            if (k)
                                nsb_adds(&ib, ", ");
                            nsb_addi(&ib,
                                     rows[gate_start + k]->segment_id);
                        }
                        nsb_addc(&ib, ']');
                        u->source_indices_json = ib.buf;
                    }
                }
                gate_start = g;
            }
            free(rows);
        }
}

void nfm_fm_build_all(Builder *b, const NativeEvent *events,
                      size_t n_events)
{
    static const char *const ORDER[4] = {"opm", "opna", "opn2", "opn"};
    int i;
    for (i = 0; i < 4; i++) {
        FmAnalysis an;
        if (strcmp(ORDER[i], "opm") == 0)
            opm_analyze(b, events, n_events, &an);
        else
            opn_analyze(b, events, n_events, ORDER[i], &an);
        if (an.valid)
            fm_build(b, ORDER[i], &an);
        {
            size_t k;
            for (k = 0; k < an.n_segs; k++)
                free(an.segs[k].voice_json);
            free(an.segs);
            free(an.evs);
        }
    }
}

/* ------------------------------------------------------------------ */
/* SSG auxiliary builders (_opna_aux / _opn_aux): gates from the    */
/* decoded register controls, plus OPNA rhythm percussion.  The   */
/* final flush follows Python's dict insertion order for the      */
/* still-active gates (the order their current rows started), not  */
/* channel order.                                                  */
/* ------------------------------------------------------------------ */

typedef struct {
    int on;
    uint64_t start;
    DCurve pitch;
    ICurve volume;
    VCurve voice;
} GateRow;

static void ssg_finish(Builder *b, int device, int ch, GateRow *row,
                       uint64_t at, long *index)
{
    Unit *u;
    char id[160];
    if (!row->on)
        return;
    row->on = 0;
    if (b->n_units == b->cap_units)
        b->units = (Unit *)xgrow(b->units, &b->cap_units,
                                 sizeof *b->units);
    u = &b->units[b->n_units++];
    memset(u, 0, sizeof *u);
    snprintf(id, sizeof id, "%s:ssg:%d:gate:%ld",
             b->devices[device].device_id, ch, (*index)++);
    u->unit_id = nxstrdup(id);
    u->device = device;
    u->channel = ch;
    u->start = row->start;
    u->end = at;
    u->pitch = row->pitch;
    u->volume = row->volume;
    u->voice = row->voice;
    memset(&row->pitch, 0, sizeof row->pitch);
    memset(&row->volume, 0, sizeof row->volume);
    memset(&row->voice, 0, sizeof row->voice);
    u->section = "ssg";
    u->role = "melody";
    u->params_json = nxstrdup(
        "[[\"boundary_origin\", \"source_audibility\"], "
        "[\"volume_domain\", \"native_ssg_amplitude_register\"]]");
    control_ids_collect(b, device, "ssg", ch, u->start, at, &u->cids,
                        &u->n_cids, &u->cap_cids);
}

typedef struct {
    int instrument;
    const char *family;
    uint64_t start;
    int has_stop;
    uint64_t stop;
    ICurve volume;
    int *cids;
    size_t n_cids, cap_cids;
} RhythmRow;

static void aux_build(Builder *b, int device, int with_rhythm)
{
    static const char *const FAMILIES[6] = {"BD", "SD", "CYM", "HH",
                                            "TOM", "RIM"};
    int regs[256];
    int known[256];
    int prescale = 6;
    GateRow active[3];
    int active_order[3];
    int n_active_order = 0;
    long indices[3] = {0, 0, 0};
    RhythmRow *rhythm = NULL;
    size_t n_rhythm = 0, cap_rhythm = 0;
    int latest[6];
    int latest_order[6], n_latest = 0;
    uint32_t clock = b->devices[device].clock_hz;
    size_t i;
    int ch, k;
    memset(regs, 0, sizeof regs);
    memset(known, 0, sizeof known);
    memset(active, 0, sizeof active);
    for (k = 0; k < 6; k++)
        latest[k] = -1;
    for (i = 0; i < b->n_controls; i++) {
        Control *c = &b->controls[i];
        int reg, value;
        if (c->device != device || c->reg < 0)
            continue;
        reg = c->reg;
        value = c->value;
        if (with_rhythm && c->port)
            continue;
        regs[reg] = value;
        known[reg] = 1;
        if (reg == 0x2D)
            prescale = 6;
        else if (reg == 0x2E)
            prescale = prescale == 6 ? 3 : prescale;
        else if (reg == 0x2F)
            prescale = 2;
        for (ch = 0; ch < 3; ch++) {
            int mixer = known[7] ? regs[7] : -1;
            int amplitude = known[8 + ch] ? regs[8 + ch] : 0;
            int enabled = mixer >= 0 &&
                          (!(mixer & (1 << ch)) ||
                           !(mixer & (8 << ch))) &&
                          (amplitude & 31);
            GateRow *row = &active[ch];
            if (!enabled) {
                if (row->on) {
                    int j;
                    ssg_finish(b, device, ch, row, c->sample,
                               &indices[ch]);
                    for (j = 0; j < n_active_order; j++)
                        if (active_order[j] == ch) {
                            memmove(&active_order[j],
                                    &active_order[j + 1],
                                    (size_t)(n_active_order - j - 1) *
                                        sizeof(int));
                            n_active_order--;
                            break;
                        }
                }
                continue;
            }
            if (!row->on) {
                row->on = 1;
                row->start = c->sample;
                active_order[n_active_order++] = ch;
            }
            {
                int has_period = known[2 * ch] && known[2 * ch + 1];
                int period = has_period
                    ? regs[2 * ch] | ((regs[2 * ch + 1] & 15) << 8)
                    : 0;
                int divisor = prescale == 6 ? 4 : prescale == 3 ? 2 : 1;
                NStrBuf vb;
                char *vp;
                int vidx;
                dcurve_add(&row->pitch, c->sample, has_period,
                           has_period
                               ? (double)clock / divisor /
                                     (16.0 * (period > 1 ? period : 1))
                               : 0.0);
                icurve_add(&row->volume, c->sample, 1, amplitude & 31);
                nsb_init(&vb);
                nsb_adds(&vb, "[[\"tone_enabled\", ");
                nsb_adds(&vb, !(mixer & (1 << ch)) ? "true" : "false");
                nsb_adds(&vb, "], [\"noise_enabled\", ");
                nsb_adds(&vb, !(mixer & (8 << ch)) ? "true" : "false");
                nsb_adds(&vb, "], [\"hardware_envelope\", ");
                nsb_adds(&vb, (amplitude & 16) ? "true" : "false");
                nsb_adds(&vb, "], [\"envelope_shape\", ");
                if (amplitude & 16)
                    js_oi(&vb, known[13] ? oi_val(regs[13]) : oi_none());
                else
                    nsb_adds(&vb, "null");
                nsb_adds(&vb, "]]");
                vp = vb.buf;
                vidx = voice_intern(b, device, "ssg", vp);
                free(vp);
                vcurve_add(&row->voice, c->sample, vidx);
            }
        }
        if (with_rhythm && reg == 0x10) {
            for (k = 0; k < 6; k++) {
                if (!(value & (1 << k)))
                    continue;
                if (value & 128) {
                    if (latest[k] >= 0) {
                        RhythmRow *row = &rhythm[latest[k]];
                        int j;
                        row->has_stop = 1;
                        row->stop = c->sample;
                        int_push(&row->cids, &row->n_cids,
                                 &row->cap_cids, (int)i);
                        latest[k] = -1;
                        for (j = 0; j < n_latest; j++)
                            if (latest_order[j] == k) {
                                memmove(&latest_order[j],
                                        &latest_order[j + 1],
                                        (size_t)(n_latest - j - 1) *
                                            sizeof(int));
                                n_latest--;
                                break;
                            }
                    }
                } else {
                    RhythmRow *row;
                    if (n_rhythm == cap_rhythm)
                        rhythm = (RhythmRow *)xgrow(
                            rhythm, &cap_rhythm, sizeof *rhythm);
                    row = &rhythm[n_rhythm];
                    memset(row, 0, sizeof *row);
                    row->instrument = k;
                    row->family = FAMILIES[k];
                    row->start = c->sample;
                    latest[k] = (int)n_rhythm++;
                    latest_order[n_latest++] = k;
                }
            }
        }
        if (with_rhythm) {
            int j;
            for (j = 0; j < n_latest; j++) {
                int inst = latest_order[j];
                RhythmRow *row = &rhythm[latest[inst]];
                if (reg == 0x11 || reg == 0x18 + inst || reg == 0x10) {
                    icurve_add(&row->volume, c->sample,
                               known[0x18 + inst],
                               known[0x18 + inst]
                                   ? regs[0x18 + inst] & 31 : 0);
                    int_push(&row->cids, &row->n_cids, &row->cap_cids,
                             (int)i);
                }
            }
        }
    }
    {
        int j;
        for (j = 0; j < n_active_order; j++) {
            int ach = active_order[j];
            ssg_finish(b, device, ach, &active[ach], b->end_sample,
                       &indices[ach]);
        }
    }
    for (i = 0; i < n_rhythm; i++) {
        RhythmRow *row = &rhythm[i];
        Perc *p;
        if (b->n_percs == b->cap_percs)
            b->percs = (Perc *)xgrow(b->percs, &b->cap_percs,
                                     sizeof *b->percs);
        p = &b->percs[b->n_percs++];
        memset(p, 0, sizeof *p);
        p->device = device;
        p->instrument = row->instrument;
        p->family = row->family;
        p->start = row->start;
        p->has_stop = row->has_stop;
        p->stop = row->stop;
        p->volume = row->volume;
        p->cids = row->cids;
        p->n_cids = row->n_cids;
        p->cap_cids = row->cap_cids;
        p->params_json = nxstrdup(
            "[[\"volume_domain\", \"native_rhythm_attenuation\"], "
            "[\"global_total_level_retained_in_controls\", true]]");
    }
    free(rhythm);
}

void nfm_opna_aux_build(Builder *b)
{
    size_t i;
    for (i = 0; i < b->n_devices; i++)
        if (strcmp(b->devices[i].chip, "opna") == 0)
            aux_build(b, (int)i, 1);
}

void nfm_opn_aux_build(Builder *b)
{
    size_t i;
    for (i = 0; i < b->n_devices; i++)
        if (strcmp(b->devices[i].chip, "opn") == 0)
            aux_build(b, (int)i, 0);
}

/* ------------------------------------------------------------------ */
/* Y8950 / YMF262 register builders (_y8950 / _ymf262): gates over  */
/* the decoded controls with the OPL operator layout.              */
/* ------------------------------------------------------------------ */

static const int OPL_OFFSETS[9] = {0, 1, 2, 8, 9, 10, 16, 17, 18};

typedef struct {
    int on;
    uint64_t start;
    DCurve pitch;
    ICurve volume;
    VCurve voice;
} OplGate;

/* One operator's fields as optional values, in the voice order
 * (am, vib, egt, ksr, multiple, key_scale, total_level, attack,
 * decay, sustain_level, release, waveform). */
typedef struct { OI f[12]; } OplOp;

static OplOp opl_operator(const int *regs, const int *known, int off,
                          int with_wave)
{
    OplOp op;
    int r20 = 0x20 + off, r40 = 0x40 + off, r60 = 0x60 + off,
        r80 = 0x80 + off, rE0 = 0xE0 + off;
    memset(&op, 0, sizeof op);
    op.f[0] = oi_bits(known[r20], regs[r20], 7, 1);
    op.f[1] = oi_bits(known[r20], regs[r20], 6, 1);
    op.f[2] = oi_bits(known[r20], regs[r20], 5, 1);
    op.f[3] = oi_bits(known[r20], regs[r20], 4, 1);
    op.f[4] = oi_bits(known[r20], regs[r20], 0, 15);
    op.f[5] = oi_bits(known[r40], regs[r40], 6, 3);
    op.f[6] = oi_bits(known[r40], regs[r40], 0, 63);
    op.f[7] = oi_bits(known[r60], regs[r60], 4, 15);
    op.f[8] = oi_bits(known[r60], regs[r60], 0, 15);
    op.f[9] = oi_bits(known[r80], regs[r80], 4, 15);
    op.f[10] = oi_bits(known[r80], regs[r80], 0, 15);
    op.f[11] = with_wave ? oi_bits(known[rE0], regs[rE0], 0, 7)
                         : oi_none();
    return op;
}

static void js_opl_op(NStrBuf *sb, const OplOp *op, int with_wave)
{
    static const char *const NAMES[12] = {
        "am", "attack", "decay", "egt", "key_scale", "ksr",
        "multiple", "release", "sustain_level", "total_level", "vib",
        "waveform"};
    static const int ORDER[12] = {0, 7, 8, 2, 5, 3, 4, 10, 9, 6, 1, 11};
    int n = with_wave ? 12 : 11, j;
    nsb_addc(sb, '[');
    for (j = 0; j < n; j++)
        js_pair_oi(sb, NAMES[j], op->f[ORDER[j]], j == 0);
    nsb_addc(sb, ']');
}

static void opl_finish(Builder *b, int device, int ch, OplGate *g,
                       uint64_t at, long *index)
{
    Unit *u;
    char id[160];
    if (!g->on)
        return;
    g->on = 0;
    if (b->n_units == b->cap_units)
        b->units = (Unit *)xgrow(b->units, &b->cap_units,
                                 sizeof *b->units);
    u = &b->units[b->n_units++];
    memset(u, 0, sizeof *u);
    snprintf(id, sizeof id, "%s:fm:%d:gate:%ld",
             b->devices[device].device_id, ch, (*index)++);
    u->unit_id = nxstrdup(id);
    u->device = device;
    u->channel = ch;
    u->start = g->start;
    u->end = at;
    u->pitch = g->pitch;
    u->volume = g->volume;
    u->voice = g->voice;
    memset(&g->pitch, 0, sizeof g->pitch);
    memset(&g->volume, 0, sizeof g->volume);
    memset(&g->voice, 0, sizeof g->voice);
    u->section = "fm";
    u->role = "melody";
    u->params_json = nxstrdup(
        "[[\"boundary_origin\", \"observed_key_or_rhythm_resource\"], "
        "[\"volume_domain\", \"native_carrier_attenuation\"]]");
    control_ids_collect(b, device, "fm", ch, u->start, at, &u->cids,
                        &u->n_cids, &u->cap_cids);
}

/* Rhythm handling shared by _y8950/_ymf262 (bit order BD, SD,
 * TOM, CYM, HH against levels registers 0x53, 0x54, 0x52, 0x55,
 * 0x51). */
typedef struct {
    Perc *rows[5];      /* active Perc index per instrument, -1 */
    int active[5];
    int order[5];
    int n_order;
} OplRhythm;

static void opl_rhythm_init(OplRhythm *r)
{
    int k;
    for (k = 0; k < 5; k++)
        r->active[k] = -1;
    r->n_order = 0;
}

static void opl_rhythm_update(Builder *b, OplRhythm *r, int device,
                              int old_bits, int new_bits,
                              const int *regs, const int *known,
                              uint64_t sample, int control_index,
                              int do_startstop)
{
    static const int BITS[5] = {16, 8, 4, 2, 1};
    static const char *const FAMILIES[5] = {"BD", "SD", "TOM", "CYM",
                                            "HH"};
    static const int LEVEL_REGS[5] = {0x53, 0x54, 0x52, 0x55, 0x51};
    int k, j;
    if (!do_startstop) {
        old_bits = new_bits;
    }
    for (k = 0; k < 5; k++) {
        if ((old_bits & BITS[k]) && !(new_bits & BITS[k]) &&
            r->active[k] >= 0) {
            Perc *p = &b->percs[r->active[k]];
            p->has_stop = 1;
            p->stop = sample;
            int_push(&p->cids, &p->n_cids, &p->cap_cids,
                     control_index);
            r->active[k] = -1;
            for (j = 0; j < r->n_order; j++)
                if (r->order[j] == k) {
                    memmove(&r->order[j], &r->order[j + 1],
                            (size_t)(r->n_order - j - 1) * sizeof(int));
                    r->n_order--;
                    break;
                }
        }
        if ((new_bits & BITS[k]) && !(old_bits & BITS[k])) {
            Perc *p;
            if (b->n_percs == b->cap_percs)
                b->percs = (Perc *)xgrow(b->percs, &b->cap_percs,
                                         sizeof *b->percs);
            p = &b->percs[b->n_percs];
            memset(p, 0, sizeof *p);
            p->device = device;
            p->instrument = k;
            p->family = FAMILIES[k];
            p->start = sample;
            r->active[k] = (int)b->n_percs++;
            r->order[r->n_order++] = k;
        }
    }
    for (j = 0; j < r->n_order; j++) {
        int inst = r->order[j];
        Perc *p = &b->percs[r->active[inst]];
        int reg = LEVEL_REGS[inst];
        icurve_add(&p->volume, sample, known[reg],
                   known[reg] ? regs[reg] & 63 : 0);
        int_push(&p->cids, &p->n_cids, &p->cap_cids, control_index);
    }
}

void nfm_y8950_build(Builder *b)
{
    size_t dev, i;
    int ch, slot;
    for (dev = 0; dev < b->n_devices; dev++) {
        int device = (int)dev;
        int regs[256], known[256];
        OplGate active[9];
        long index[9];
        OplRhythm rhythm;
        uint32_t clock;
        if (strcmp(b->devices[device].chip, "y8950") != 0)
            continue;
        clock = b->devices[device].clock_hz;
        memset(regs, 0, sizeof regs);
        memset(known, 0, sizeof known);
        memset(active, 0, sizeof active);
        memset(index, 0, sizeof index);
        opl_rhythm_init(&rhythm);
        {
            int active_order[9], n_active_order = 0;
        for (i = 0; i < b->n_controls; i++) {
            Control *c = &b->controls[i];
            int reg, value, old_rhythm, new_rhythm;
            if (c->device != device || c->reg < 0)
                continue;
            reg = c->reg;
            value = c->value;
            old_rhythm = regs[0xBD];
            regs[reg] = value;
            known[reg] = 1;
            new_rhythm = regs[0xBD];
            for (ch = 0; ch < 9; ch++) {
                int enabled = (regs[0xB0 + ch] & 32) &&
                              !(ch >= 6 && (new_rhythm & 32));
                OplGate *g = &active[ch];
                OplOp ops[2];
                int carriers[2], n_carriers, has_level;
                long level = 0;
                if (!enabled) {
                    if (g->on) {
                        int j;
                        opl_finish(b, device, ch, g, c->sample,
                                   &index[ch]);
                        for (j = 0; j < n_active_order; j++)
                            if (active_order[j] == ch) {
                                memmove(&active_order[j],
                                        &active_order[j + 1],
                                        (size_t)(n_active_order - j - 1) *
                                            sizeof(int));
                                n_active_order--;
                                break;
                            }
                    }
                    continue;
                }
                if (!g->on) {
                    g->on = 1;
                    g->start = c->sample;
                    active_order[n_active_order++] = ch;
                }
                for (slot = 0; slot < 2; slot++)
                    ops[slot] = opl_operator(regs, known,
                                             OPL_OFFSETS[ch] +
                                                 3 * slot, 0);
                if (!known[0xC0 + ch]) {
                    carriers[0] = 1;
                    n_carriers = 1;
                } else if (regs[0xC0 + ch] & 1) {
                    carriers[0] = 0;
                    carriers[1] = 1;
                    n_carriers = 2;
                } else {
                    carriers[0] = 1;
                    n_carriers = 1;
                }
                has_level = 0;
                for (slot = 0; slot < n_carriers; slot++) {
                    OI tl = ops[carriers[slot]].f[6];
                    if (tl.has && (!has_level || tl.v < level)) {
                        level = tl.v;
                        has_level = 1;
                    }
                }
                {
                    int has_pitch = known[0xA0 + ch] &&
                                    known[0xB0 + ch] && clock;
                    double pitch = 0.0;
                    if (has_pitch) {
                        int high = regs[0xB0 + ch];
                        int fnum = regs[0xA0 + ch] | ((high & 3) << 8);
                        int block = (high >> 2) & 7;
                        pitch = (double)fnum * (double)clock /
                                (144.0 * ldexp(1.0, 19 - block));
                    }
                    dcurve_add(&g->pitch, c->sample, has_pitch, pitch);
                }
                icurve_add(&g->volume, c->sample, has_level, level);
                {
                    NStrBuf vb;
                    char *vp;
                    int vidx;
                    nsb_init(&vb);
                    nsb_adds(&vb, "[[\"feedback\", ");
                    js_oi(&vb, known[0xC0 + ch]
                                   ? oi_val((regs[0xC0 + ch] >> 1) & 7)
                                   : oi_none());
                    nsb_adds(&vb, "], [\"connection\", ");
                    js_oi(&vb, known[0xC0 + ch]
                                   ? oi_val(regs[0xC0 + ch] & 1)
                                   : oi_none());
                    nsb_adds(&vb, "], [\"operators\", [");
                    for (slot = 0; slot < 2; slot++) {
                        OplOp op = ops[slot];
                        int is_carrier = 0, s2;
                        if (slot)
                            nsb_adds(&vb, ", ");
                        for (s2 = 0; s2 < n_carriers; s2++)
                            if (carriers[s2] == slot)
                                is_carrier = 1;
                        if (is_carrier && op.f[6].has && has_level)
                            op.f[6].v -= (int)level;
                        js_opl_op(&vb, &op, 0);
                    }
                    nsb_adds(&vb, "]]]");
                    vp = vb.buf;
                    vidx = voice_intern(b, device, "fm", vp);
                    free(vp);
                    vcurve_add(&g->voice, c->sample, vidx);
                }
            }
            opl_rhythm_update(b, &rhythm, device,
                              (old_rhythm & 32) ? old_rhythm & 31 : 0,
                              (new_rhythm & 32) ? new_rhythm & 31 : 0,
                              regs, known, c->sample, (int)i,
                              reg == 0xBD);
        }
        {
            int j;
            for (j = 0; j < n_active_order; j++)
                opl_finish(b, device, active_order[j],
                           &active[active_order[j]], b->end_sample,
                           &index[active_order[j]]);
        }
        }
    }
}

void nfm_ymf262_build(Builder *b)
{
    size_t dev, i;
    int ch, slot;
    for (dev = 0; dev < b->n_devices; dev++) {
        int device = (int)dev;
        int regs[2][256], known[2][256];
        OplGate active[18];
        long index[18];
        int active_order[18], n_active_order = 0;
        OplRhythm rhythm;
        uint32_t clock;
        if (strcmp(b->devices[device].chip, "ymf262") != 0)
            continue;
        clock = b->devices[device].clock_hz;
        memset(regs, 0, sizeof regs);
        memset(known, 0, sizeof known);
        memset(active, 0, sizeof active);
        memset(index, 0, sizeof index);
        opl_rhythm_init(&rhythm);
        for (i = 0; i < b->n_controls; i++) {
            Control *c = &b->controls[i];
            int reg, bank, value, old_rhythm, new_rhythm;
            int pairs[2][3];
            int pb, pi;
            if (c->device != device || c->reg < 0)
                continue;
            reg = c->reg;
            bank = c->port;
            value = c->value;
            old_rhythm = regs[0][0xBD];
            regs[bank][reg] = value;
            known[bank][reg] = 1;
            new_rhythm = regs[0][0xBD];
            {
                int mask = known[1][4] ? regs[1][4] : 0;
                for (pb = 0; pb < 2; pb++)
                    for (pi = 0; pi < 3; pi++)
                        pairs[pb][pi] = (mask >> (pb * 3 + pi)) & 1;
            }
            for (ch = 0; ch < 18; ch++) {
                int b2 = ch / 9, local = ch % 9;
                int enabled;
                OplGate *g = &active[ch];
                OplOp ops[4];
                int carriers[3], n_carriers = 0, count, has_level;
                long level = 0;
                if (local >= 3 && local <= 5 &&
                    pairs[b2][local - 3]) {
                    if (g->on) {
                        int j;
                        opl_finish(b, device, ch, g, c->sample,
                                   &index[ch]);
                        for (j = 0; j < n_active_order; j++)
                            if (active_order[j] == ch) {
                                memmove(&active_order[j],
                                        &active_order[j + 1],
                                        (size_t)(n_active_order - j - 1) *
                                            sizeof(int));
                                n_active_order--;
                                break;
                            }
                    }
                    continue;
                }
                enabled = (regs[b2][0xB0 + local] & 32) &&
                          !(b2 == 0 && local >= 6 && (new_rhythm & 32));
                if (!enabled) {
                    if (g->on) {
                        int j;
                        opl_finish(b, device, ch, g, c->sample,
                                   &index[ch]);
                        for (j = 0; j < n_active_order; j++)
                            if (active_order[j] == ch) {
                                memmove(&active_order[j],
                                        &active_order[j + 1],
                                        (size_t)(n_active_order - j - 1) *
                                            sizeof(int));
                                n_active_order--;
                                break;
                            }
                    }
                    continue;
                }
                if (!g->on) {
                    g->on = 1;
                    g->start = c->sample;
                    active_order[n_active_order++] = ch;
                }
                count = pairs[b2][local] ? 4 : 2;
                for (slot = 0; slot < count; slot++) {
                    int owner, off;
                    if (pairs[b2][local]) {
                        owner = (slot % 2 == 0) ? local : local + 3;
                        off = OPL_OFFSETS[owner] + 3 * (slot / 2);
                    } else {
                        off = OPL_OFFSETS[local] + 3 * slot;
                    }
                    ops[slot] = opl_operator(regs[b2], known[b2], off,
                                             1);
                }
                if (pairs[b2][local]) {
                    int c0 = known[b2][0xC0 + local]
                                 ? regs[b2][0xC0 + local] & 1 : 0;
                    int c1 = known[b2][0xC0 + local + 3]
                                 ? regs[b2][0xC0 + local + 3] & 1 : 0;
                    if ((c0 | (c1 << 1)) == 3) {
                        carriers[0] = 1;
                        carriers[1] = 2;
                        carriers[2] = 3;
                        n_carriers = 3;
                    } else {
                        carriers[0] = 3;
                        n_carriers = 1;
                    }
                } else if (!known[b2][0xC0 + local]) {
                    carriers[0] = 1;
                    n_carriers = 1;
                } else if (regs[b2][0xC0 + local] & 1) {
                    carriers[0] = 0;
                    carriers[1] = 1;
                    n_carriers = 2;
                } else {
                    carriers[0] = 1;
                    n_carriers = 1;
                }
                has_level = 0;
                for (slot = 0; slot < n_carriers; slot++) {
                    OI tl = ops[carriers[slot]].f[6];
                    if (tl.has && (!has_level || tl.v < level)) {
                        level = tl.v;
                        has_level = 1;
                    }
                }
                {
                    int has_pitch = known[b2][0xA0 + local] &&
                                    known[b2][0xB0 + local] && clock;
                    double pitch = 0.0;
                    if (has_pitch) {
                        int high = regs[b2][0xB0 + local];
                        int fnum = regs[b2][0xA0 + local] |
                                   ((high & 3) << 8);
                        int block = (high >> 2) & 7;
                        pitch = (double)fnum * (double)clock /
                                (288.0 * ldexp(1.0, 20 - block));
                    }
                    dcurve_add(&g->pitch, c->sample, has_pitch, pitch);
                }
                icurve_add(&g->volume, c->sample, has_level, level);
                {
                    NStrBuf vb;
                    char *vp;
                    int vidx;
                    int conn_known = known[b2][0xC0 + local];
                    nsb_init(&vb);
                    nsb_adds(&vb, "[[\"feedback\", ");
                    js_oi(&vb, conn_known
                                   ? oi_val((regs[b2][0xC0 + local] >> 1) & 7)
                                   : oi_none());
                    nsb_adds(&vb, "], [\"connection\", ");
                    if (count == 4) {
                        int c0k = known[b2][0xC0 + local];
                        int c1k = known[b2][0xC0 + local + 3];
                        if (c0k && c1k)
                            nsb_addi(&vb,
                                     (regs[b2][0xC0 + local] & 1) |
                                         ((regs[b2][0xC0 + local + 3] & 1)
                                          << 1));
                        else
                            nsb_adds(&vb, "null");
                    } else {
                        js_oi(&vb, conn_known
                                       ? oi_val(regs[b2][0xC0 + local] & 1)
                                       : oi_none());
                    }
                    nsb_adds(&vb, "], [\"left\", ");
                    js_oi(&vb, conn_known
                                   ? oi_val((regs[b2][0xC0 + local] >> 5) & 1)
                                   : oi_none());
                    nsb_adds(&vb, "], [\"right\", ");
                    js_oi(&vb, conn_known
                                   ? oi_val((regs[b2][0xC0 + local] >> 4) & 1)
                                   : oi_none());
                    nsb_adds(&vb, "], [\"operators\", [");
                    for (slot = 0; slot < count; slot++) {
                        OplOp op = ops[slot];
                        int is_carrier = 0, s2;
                        if (slot)
                            nsb_adds(&vb, ", ");
                        for (s2 = 0; s2 < n_carriers; s2++)
                            if (carriers[s2] == slot)
                                is_carrier = 1;
                        if (is_carrier && op.f[6].has && has_level)
                            op.f[6].v -= (int)level;
                        js_opl_op(&vb, &op, 1);
                    }
                    nsb_adds(&vb, "]]]");
                    vp = vb.buf;
                    vidx = voice_intern(b, device, "fm", vp);
                    free(vp);
                    vcurve_add(&g->voice, c->sample, vidx);
                }
            }
            opl_rhythm_update(b, &rhythm, device,
                              (old_rhythm & 32) ? old_rhythm & 31 : 0,
                              (new_rhythm & 32) ? new_rhythm & 31 : 0,
                              regs[0], known[0], c->sample, (int)i,
                              reg == 0xBD && bank == 0);
        }
        {
            int order_copy[18];
            int n = n_active_order, j;
            memcpy(order_copy, active_order, (size_t)n * sizeof(int));
            for (j = 0; j < n; j++)
                opl_finish(b, device, order_copy[j],
                           &active[order_copy[j]], b->end_sample,
                           &index[order_copy[j]]);
        }
    }
}

/* ------------------------------------------------------------------ */
/* DCSG (py/native_imports/dcsg.py + _Builder.dcsg). Only the      */
/* segments feed the native dumps; writes/states are analysis      */
/* artifacts the C stage does not emit.                            */
/* ------------------------------------------------------------------ */

typedef struct {
    int regs[8];
    int known[8];
    int latch;              /* -1 = None */
    int stereo_mask;
    int noise_resets;
} DcsgState;

typedef struct {
    int instance, ch;
    uint64_t start, end;
    long segment_id;
    /* Signature / builder fields. */
    OI period;
    int period_known;
    OI attenuation;
    int left, right;
    OI noise;
    int coupled;
    OI tone2;
    int resets;
    int has_freq; double freq;
    int has_shift; double shift;
    int audible;
} DcsgSeg;

typedef struct {
    DcsgSeg *v;
    size_t n, cap;
} DcsgSegList;

static void dcsg_seg_compute(uint32_t clock_hz, int divider,
                               int sega_zero, int stereo,
                               const DcsgState *st, int ch, DcsgSeg *s)
{
    int noise_has, mask;
    memset(s, 0, sizeof *s);
    s->ch = ch;
    s->period = ch < 3 ? oi_val(st->regs[ch * 2]) : oi_none();
    s->period_known = ch < 3 ? st->known[ch * 2] : 0;
    s->attenuation = st->known[ch * 2 + 1] == 15
                         ? oi_val(st->regs[ch * 2 + 1]) : oi_none();
    noise_has = (st->known[6] & 7) == 7;
    s->noise = noise_has ? oi_val(st->regs[6]) : oi_none();
    s->tone2 = st->known[4] == 1023 ? oi_val(st->regs[4]) : oi_none();
    s->coupled = ch == 3 && noise_has && (st->regs[6] & 3) == 3;
    if (ch < 3 && s->period_known == 1023) {
        int period = st->regs[ch * 2];
        int divisor = period ? period : (sega_zero ? 0 : 1024);
        if (divisor) {
            s->has_freq = 1;
            s->freq = (double)clock_hz / (4.0 * divider * divisor);
        }
    } else if (ch == 3 && noise_has) {
        if (s->coupled && s->tone2.has) {
            int period = st->regs[4];
            int divisor = period ? period : (sega_zero ? 0 : 1024);
            if (divisor) {
                s->has_shift = 1;
                s->shift = (double)clock_hz / (4.0 * divider * divisor);
            }
        } else if (!s->coupled) {
            s->has_shift = 1;
            s->shift = (double)clock_hz /
                       (64.0 * divider * (1 << (st->regs[6] & 3)));
        }
    }
    mask = stereo ? st->stereo_mask : 255;
    s->left = (mask & (16 << ch)) != 0;
    s->right = (mask & (1 << ch)) != 0;
    if (ch != 3) {
        s->noise = oi_none();
        s->tone2 = oi_none();
    }
    s->resets = ch == 3 ? st->noise_resets : 0;
    s->audible = s->attenuation.has && s->attenuation.v < 15 &&
                 (s->left || s->right);
}

static int dcsg_sig_diff(const DcsgSeg *a, const DcsgSeg *b)
{
    return a->period.has != b->period.has || a->period.v != b->period.v ||
           a->period_known != b->period_known ||
           a->attenuation.has != b->attenuation.has ||
           a->attenuation.v != b->attenuation.v ||
           a->left != b->left || a->right != b->right ||
           a->noise.has != b->noise.has || a->noise.v != b->noise.v ||
           a->coupled != b->coupled ||
           a->tone2.has != b->tone2.has || a->tone2.v != b->tone2.v ||
           a->resets != b->resets ||
           a->has_freq != b->has_freq || a->freq != b->freq ||
           a->has_shift != b->has_shift || a->shift != b->shift;
}

static int dcsg_seg_cmp(const void *a, const void *b)
{
    /* segment_id still holds the append order at sort time:
     * Python's sort is stable, so it breaks (instance, ch,
     * start) ties. */
    const DcsgSeg *x = (const DcsgSeg *)a, *y = (const DcsgSeg *)b;
    if (x->instance != y->instance)
        return x->instance - y->instance;
    if (x->ch != y->ch)
        return x->ch - y->ch;
    if (x->start != y->start)
        return x->start < y->start ? -1 : 1;
    if (x->segment_id != y->segment_id)
        return x->segment_id < y->segment_id ? -1 : 1;
    return 0;
}

void nfm_dcsg_build(Builder *b, const NativeEvent *events,
                    size_t n_events)
{
    int active_chip = 0;
    size_t i;
    uint32_t clock_raw, clock_hz;
    int dual, flags, divider, sega_zero, stereo, ncr;
    DcsgState states[2];
    int initialized[2] = {0, 0};
    DcsgSeg active_seg[2][4];
    uint64_t active_start[2][4];
    DcsgSegList segs;
    int inst, ch;
    for (i = 0; i < b->n_devices; i++)
        if (strcmp(b->devices[i].chip, "dcsg") == 0)
            active_chip = 1;
    if (!active_chip)
        return;
    clock_raw = native_field(b, 0x0C, 4, 0x100);
    clock_hz = clock_raw & 0x3FFFFFFFu;
    dual = (clock_raw & 0x40000000u) != 0;
    flags = (int)native_field(b, 0x2B, 1, 0x151);
    divider = (flags & 8) ? 1 : 8;
    sega_zero = !(flags & 1);
    stereo = !(flags & 4);
    ncr = (flags & 16) != 0;
    memset(&segs, 0, sizeof segs);
    for (inst = 0; inst < (dual ? 2 : 1); inst++) {
        memset(&states[inst], 0, sizeof states[inst]);
        states[inst].latch = -1;
        states[inst].stereo_mask = 255;
        initialized[inst] = 1;
        for (ch = 0; ch < 4; ch++) {
            dcsg_seg_compute(clock_hz, divider, sega_zero, stereo,
                             &states[inst], ch, &active_seg[inst][ch]);
            active_seg[inst][ch].instance = inst;
            active_start[inst][ch] = 0;
        }
    }
    for (i = 0; i < n_events; i++) {
        const NativeEvent *e = &events[i];
        int cmd = e->command, data, instance, is_stereo;
        DcsgState *st;
        if (cmd != 0x50 && cmd != 0x30 && cmd != 0x4F && cmd != 0x3F)
            continue;
        data = b->raw[e->address + 1];
        instance = (cmd == 0x30 || cmd == 0x3F) ? 1 : 0;
        is_stereo = (cmd == 0x4F || cmd == 0x3F);
        if (!initialized[instance]) {
            memset(&states[instance], 0, sizeof states[instance]);
            states[instance].latch = -1;
            states[instance].stereo_mask = 255;
            initialized[instance] = 1;
            for (ch = 0; ch < 4; ch++) {
                dcsg_seg_compute(clock_hz, divider, sega_zero, stereo,
                                 &states[instance], ch,
                                 &active_seg[instance][ch]);
                active_seg[instance][ch].instance = instance;
                active_start[instance][ch] = 0;
            }
        }
        st = &states[instance];
        if (is_stereo) {
            st->stereo_mask = data;
        } else {
            int reg;
            if (data & 128)
                st->latch = (data >> 4) & 7;
            reg = st->latch;
            if (reg >= 0) {
                int previous = st->regs[reg];
                if (reg == 0 || reg == 2 || reg == 4) {
                    if (data & 128) {
                        st->regs[reg] = (st->regs[reg] & 0x3F0) |
                                        (data & 15);
                        st->known[reg] |= 15;
                    } else {
                        st->regs[reg] = (st->regs[reg] & 15) |
                                        ((data & 63) << 4);
                        st->known[reg] |= 0x3F0;
                    }
                } else {
                    st->regs[reg] = data & 15;
                    st->known[reg] = 15;
                }
                if (reg == 6) {
                    int reset = !ncr || ((previous ^ st->regs[6]) & 4);
                    st->noise_resets += reset ? 1 : 0;
                }
            }
        }
        for (ch = 0; ch < 4; ch++) {
            DcsgSeg candidate;
            dcsg_seg_compute(clock_hz, divider, sega_zero, stereo,
                             st, ch, &candidate);
            candidate.instance = instance;
            if (dcsg_sig_diff(&active_seg[instance][ch], &candidate)) {
                if (e->vgmticks > active_start[instance][ch]) {
                    DcsgSeg done = active_seg[instance][ch];
                    done.start = active_start[instance][ch];
                    done.end = e->vgmticks;
                    if (segs.n == segs.cap)
                        segs.v = (DcsgSeg *)xgrow(segs.v, &segs.cap,
                                                  sizeof *segs.v);
                    segs.v[segs.n++] = done;
                }
                candidate.start = e->vgmticks;
                candidate.end = e->vgmticks;
                active_seg[instance][ch] = candidate;
                active_start[instance][ch] = e->vgmticks;
            }
        }
    }
    for (inst = 0; inst < 2; inst++) {
        if (!initialized[inst])
            continue;
        for (ch = 0; ch < 4; ch++) {
            if (b->end_sample > active_start[inst][ch]) {
                DcsgSeg done = active_seg[inst][ch];
                done.start = active_start[inst][ch];
                done.end = b->end_sample;
                if (segs.n == segs.cap)
                    segs.v = (DcsgSeg *)xgrow(segs.v, &segs.cap,
                                              sizeof *segs.v);
                segs.v[segs.n++] = done;
            }
        }
    }
    /* Python's sort is stable; (instance, ch, start) with the
     * append order preserved for ties. qsort is not stable, so
     * decorate with the append index. */
    {
        size_t k;
        for (k = 0; k < segs.n; k++)
            segs.v[k].segment_id = (long)k;   /* append order */
        qsort(segs.v, segs.n, sizeof *segs.v, dcsg_seg_cmp);
        for (k = 0; k < segs.n; k++)
            segs.v[k].segment_id = (long)k;   /* sorted order */
    }
    /* _Builder.dcsg: audible segments grouped into gates. */
    for (inst = 0; inst < 2; inst++)
        for (ch = 0; ch < 4; ch++) {
            DcsgSeg **rows = NULL;
            size_t n_rows = 0, cap_rows = 0, g, gate_start = 0;
            long gate_index = 0;
            int device;
            size_t k;
            for (k = 0; k < segs.n; k++) {
                if (segs.v[k].instance != inst || segs.v[k].ch != ch ||
                    !segs.v[k].audible)
                    continue;
                if (n_rows == cap_rows)
                    rows = (DcsgSeg **)xgrow(rows, &cap_rows,
                                             sizeof *rows);
                rows[n_rows++] = &segs.v[k];
            }
            if (!n_rows) {
                free(rows);
                continue;
            }
            device = device_get(b, "dcsg", inst);
            for (g = 1; g <= n_rows; g++) {
                int split = g == n_rows ||
                            rows[g - 1]->end != rows[g]->start;
                size_t n_gate, m;
                const DcsgSeg *first, *last;
                uint64_t start, stop;
                DCurve pitch;
                ICurve volume;
                VCurve voice;
                Unit *u;
                char id[160];
                NStrBuf vb;
                char *vp;
                int vidx;
                if (!split)
                    continue;
                n_gate = g - gate_start;
                first = rows[gate_start];
                last = rows[g - 1];
                start = first->start;
                stop = last->end;
                memset(&pitch, 0, sizeof pitch);
                memset(&volume, 0, sizeof volume);
                memset(&voice, 0, sizeof voice);
                for (m = 0; m < n_gate; m++) {
                    const DcsgSeg *s = rows[gate_start + m];
                    dcurve_add(&pitch, s->start, s->has_freq, s->freq);
                    icurve_add(&volume, s->start, s->attenuation.has,
                               s->attenuation.v);
                }
                nsb_init(&vb);
                nsb_adds(&vb, "[[\"generator\", ");
                nsb_add_json_string(&vb, ch == 3 ? "noise" : "tone");
                nsb_adds(&vb, "], [\"noise_control\", ");
                if (ch == 3)
                    js_oi(&vb, first->noise);
                else
                    nsb_adds(&vb, "null");
                nsb_adds(&vb, "]]");
                vp = vb.buf;
                vidx = voice_intern(b, device,
                                    ch == 3 ? "noise" : "tone", vp);
                free(vp);
                vcurve_add(&voice, start, vidx);
                if (b->n_units == b->cap_units)
                    b->units = (Unit *)xgrow(b->units, &b->cap_units,
                                             sizeof *b->units);
                u = &b->units[b->n_units++];
                memset(u, 0, sizeof *u);
                snprintf(id, sizeof id, "%s:%s:%d:gate:%ld",
                         b->devices[device].device_id,
                         ch == 3 ? "noise" : "tone", ch, gate_index++);
                u->unit_id = nxstrdup(id);
                u->device = device;
                u->channel = ch;
                u->start = start;
                u->end = stop;
                u->pitch = pitch;
                u->volume = volume;
                u->voice = voice;
                u->section = ch == 3 ? "noise" : "tone";
                u->role = ch == 3 ? "unpitched" : "melody";
                u->params_json = nxstrdup(
                    "[[\"boundary_origin\", \"source_audibility\"], "
                    "[\"volume_domain\", \"native_attenuation\"], "
                    "[\"noise_controls_retained\", ");
                {
                    size_t len = strlen(u->params_json);
                    char *grown = (char *)malloc(len + 8);
                    strcpy(grown, u->params_json);
                    strcat(grown, ch == 3 ? "true]]" : "false]]");
                    free(u->params_json);
                    u->params_json = grown;
                }
                control_ids_collect(b, device, u->section, ch, start,
                                    stop, &u->cids, &u->n_cids,
                                    &u->cap_cids);
                {
                    NStrBuf ib;
                    nsb_init(&ib);
                    nsb_addc(&ib, '[');
                    for (m = 0; m < n_gate; m++) {
                        if (m)
                            nsb_adds(&ib, ", ");
                        nsb_addi(&ib, rows[gate_start + m]->segment_id);
                    }
                    nsb_addc(&ib, ']');
                    u->source_indices_json = ib.buf;
                }
                gate_start = g;
            }
            free(rows);
        }
    free(segs.v);
}

/* ------------------------------------------------------------------ */
/* OPN2 DAC PCM (opn2_target_vgm._decode_dac_stream +             */
/* native_pcm.add_opn2_pcm). The decoder's issue counts become     */
/* opn2_pcm_source_issue decisions, and the per-instance enable     */
/* inference / unknown-direct counts become their own decisions,    */
/* mirroring native_pcm.add_opn2_pcm.                               */
/* ------------------------------------------------------------------ */

#define DAC_ONE (1ULL << 32)

typedef struct {
    uint64_t tick;
    int value;
    long source_index;
    long offset;
    long step;
} DacSupply;

typedef struct {
    DacSupply *v;
    size_t n, cap;
} SupplyList;

typedef struct {
    int exists;
    int has_bank; long bank_id;
    int has_step; long step;
    int has_base; long base;
    int has_freq; uint32_t frequency;
    int has_offset; long offset;
    int has_count; long count;
    uint64_t phase;
    long index;
    int running;
    int valid;
    int instance;
    int has_usable; int usable;
    long start_event;
} DacStream;

typedef struct {
    DacStream streams[256];
    int order[256];        /* sids in first-setup order */
    int n_order;
    uint8_t *bank;
    size_t bank_len, bank_cap;
    long block_off[4096];
    long block_size[4096];
    int n_blocks;
    int quick;             /* sid, -1 none, -2 implicit */
    int implicit_exists;
    long implicit_offset;  /* -1 = None */
    long implicit_index;
    uint64_t cursor;
    SupplyList supplies;
    struct { const char *code; long count; } issues[16];
    int n_issues;
} DacDecoder;

static void dac_issue(DacDecoder *d, const char *code)
{
    int i;
    for (i = 0; i < d->n_issues; i++)
        if (strcmp(d->issues[i].code, code) == 0) {
            d->issues[i].count++;
            return;
        }
    if (d->n_issues < 16) {
        d->issues[d->n_issues].code = code;
        d->issues[d->n_issues].count = 1;
        d->n_issues++;
    }
}

static void dac_supply_push(SupplyList *l, uint64_t tick, int value,
                            long source_index, long offset, long step)
{
    DacSupply *s;
    if (l->n == l->cap)
        l->v = (DacSupply *)xgrow(l->v, &l->cap, sizeof *l->v);
    s = &l->v[l->n++];
    s->tick = tick;
    s->value = value;
    s->source_index = source_index;
    s->offset = offset;
    s->step = step;
}

typedef struct {
    uint64_t tick;
    int order;
    long start_event;
    int value;
    long offset;
    long step;
} DacReady;

static int dac_ready_cmp(const void *a, const void *b)
{
    const DacReady *x = (const DacReady *)a, *y = (const DacReady *)b;
    if (x->tick != y->tick)
        return x->tick < y->tick ? -1 : 1;
    return x->order - y->order;
}

static void dac_advance(DacDecoder *d, uint64_t end)
{
    DacReady *ready = NULL;
    size_t n_ready = 0, cap_ready = 0, i;
    int oi;
    for (oi = 0; oi < d->n_order; oi++) {
        DacStream *st = &d->streams[d->order[oi]];
        uint64_t increment, local;
        if (!st->running)
            continue;
        increment = ((uint64_t)st->frequency * DAC_ONE + 22050) /
                    44100;
        local = d->cursor;
        while (local < end && st->running) {
            uint64_t steps = (DAC_ONE - st->phase + increment - 1) /
                             increment;
            long bank_offset;
            if (steps < 1)
                steps = 1;
            if (steps > end - local) {
                st->phase += (end - local) * increment;
                break;
            }
            st->phase += steps * increment - DAC_ONE;
            bank_offset = st->offset + st->index * st->step;
            if (bank_offset < 0 ||
                bank_offset >= (long)d->bank_len) {
                dac_issue(d, "opn2_dac_stream_out_of_bank");
                st->running = 0;
                break;
            }
            if (n_ready == cap_ready)
                ready = (DacReady *)xgrow(ready, &cap_ready,
                                          sizeof *ready);
            ready[n_ready].tick = local + steps - 1;
            ready[n_ready].order = oi;
            ready[n_ready].start_event = st->start_event;
            ready[n_ready].value = d->bank[bank_offset];
            ready[n_ready].offset = bank_offset;
            ready[n_ready].step = st->step;
            n_ready++;
            st->index++;
            if (st->index == st->count)
                st->running = 0;
            local += steps;
        }
    }
    qsort(ready, n_ready, sizeof *ready, dac_ready_cmp);
    for (i = 0; i < n_ready; i++)
        dac_supply_push(&d->supplies, ready[i].tick, ready[i].value,
                        ready[i].start_event, ready[i].offset,
                        ready[i].step);
    free(ready);
    d->cursor = end;
}

/* bind_quick: resolve the quick context (a stream or the
 * implicit context), creating the implicit one when needed. */
static int dac_bind_quick(DacDecoder *d)
{
    int i, count = 0, found = -1;
    if (d->quick != -1)
        return d->quick;
    for (i = 0; i < d->n_order; i++)
        if (d->streams[d->order[i]].valid) {
            count++;
            found = d->order[i];
        }
    if (count == 1) {
        d->quick = found;
        return d->quick;
    }
    if (!d->implicit_exists) {
        d->implicit_exists = 1;
        d->implicit_offset = -1;
        d->implicit_index = 0;
        dac_issue(d, "opn2_dac_implicit_stream_context");
    }
    d->quick = -2;
    return d->quick;
}

static void dac_decode(Builder *b, const NativeEvent *events,
                       size_t n_events, DacDecoder *d)
{
    size_t i;
    memset(d, 0, sizeof *d);
    d->quick = -1;
    d->implicit_offset = -1;
    for (i = 0; i < n_events; i++) {
        const NativeEvent *e = &events[i];
        size_t pos = e->address;
        int cmd = e->command;
        const uint8_t *raw = b->raw;
        dac_advance(d, e->vgmticks);
        if (cmd == 0x67) {
            int kind = raw[pos + 2];
            uint32_t size = ((uint32_t)raw[pos + 3] |
                             ((uint32_t)raw[pos + 4] << 8) |
                             ((uint32_t)raw[pos + 5] << 16) |
                             ((uint32_t)raw[pos + 6] << 24)) &
                            0x7FFFFFFFu;
            if (kind == 0) {
                if (d->n_blocks < 4096) {
                    d->block_off[d->n_blocks] = (long)d->bank_len;
                    d->block_size[d->n_blocks] = (long)size;
                    d->n_blocks++;
                }
                if (d->bank_len + size > d->bank_cap) {
                    size_t need = d->bank_len + size;
                    size_t cap = d->bank_cap ? d->bank_cap : 65536;
                    while (cap < need)
                        cap *= 2;
                    d->bank = (uint8_t *)realloc(d->bank, cap);
                    d->bank_cap = cap;
                }
                memcpy(d->bank + d->bank_len, raw + pos + 7, size);
                d->bank_len += size;
            }
            continue;
        }
        if (cmd == 0x52 || cmd == 0x53 || cmd == 0xA2 || cmd == 0xA3)
            continue;
        if (cmd >= 0x90 && cmd <= 0x95) {
            int sid = raw[pos + 1];
            DacStream *st;
            if (sid == 255) {
                if (cmd == 0x94) {
                    int k;
                    for (k = 0; k < d->n_order; k++)
                        d->streams[d->order[k]].running = 0;
                }
                continue;
            }
            if (cmd == 0x90) {
                int target = raw[pos + 2], reg = raw[pos + 4];
                st = &d->streams[sid];
                if (!st->exists) {
                    memset(st, 0, sizeof *st);
                    st->exists = 1;
                    d->order[d->n_order++] = sid;
                }
                st->valid = (target & 0x7F) == 2 && reg == 0x2A;
                st->instance = (target & 0x80) != 0;
                if (!st->valid)
                    dac_issue(d, "opn2_dac_stream_unsupported_target");
                continue;
            }
            st = &d->streams[sid];
            if (!st->exists) {
                dac_issue(d,
                          "opn2_dac_stream_configuration_incomplete");
                continue;
            }
            if (cmd == 0x91) {
                st->has_bank = 1;
                st->bank_id = raw[pos + 2];
                st->has_step = 1;
                st->step = raw[pos + 3] ? raw[pos + 3] : 1;
                st->has_base = 1;
                st->base = raw[pos + 4];
                st->has_usable = 1;
                st->usable = raw[pos + 2] == 0;
                if (raw[pos + 2] != 0)
                    dac_issue(d, "opn2_dac_stream_unsupported_bank");
            } else if (cmd == 0x92) {
                st->has_freq = 1;
                st->frequency = (uint32_t)raw[pos + 2] |
                                ((uint32_t)raw[pos + 3] << 8) |
                                ((uint32_t)raw[pos + 4] << 16) |
                                ((uint32_t)raw[pos + 5] << 24);
            } else if (cmd == 0x94) {
                st->running = 0;
            } else if (cmd == 0x93 || cmd == 0x95) {
                st->running = 0;
                if (!st->valid || (st->has_usable && !st->usable))
                    continue;
                if (cmd == 0x95) {
                    int block_index = raw[pos + 2] |
                                      (raw[pos + 3] << 8);
                    if (raw[pos + 4])
                        dac_issue(d,
                                  "opn2_dac_stream_flags_unsupported");
                    if (block_index >= d->n_blocks) {
                        dac_issue(d, "opn2_dac_stream_out_of_bank");
                        continue;
                    }
                    st->has_offset = 1;
                    st->offset = d->block_off[block_index] +
                                 (st->has_base ? st->base : 0);
                    st->index = 0;
                    d->quick = sid;
                } else {
                    uint32_t offset, length;
                    int mode;
                    long step, count, start;
                    uint64_t increment;
                    if (!st->has_bank || !st->has_freq) {
                        dac_issue(d, "opn2_dac_stream_configuration_"
                                     "incomplete");
                        continue;
                    }
                    if (!st->frequency || st->frequency > 44100) {
                        dac_issue(d, "opn2_dac_stream_frequency_"
                                     "unsupported");
                        continue;
                    }
                    offset = (uint32_t)raw[pos + 2] |
                             ((uint32_t)raw[pos + 3] << 8) |
                             ((uint32_t)raw[pos + 4] << 16) |
                             ((uint32_t)raw[pos + 5] << 24);
                    mode = raw[pos + 6];
                    length = (uint32_t)raw[pos + 7] |
                             ((uint32_t)raw[pos + 8] << 8) |
                             ((uint32_t)raw[pos + 9] << 16) |
                             ((uint32_t)raw[pos + 10] << 24);
                    if (offset == 0xFFFFFFFFu) {
                        if (!st->has_offset) {
                            dac_issue(d, "opn2_dac_stream_"
                                         "configuration_incomplete");
                            continue;
                        }
                        offset = (uint32_t)st->offset;
                    }
                    step = st->has_step ? st->step : 1;
                    if (mode == 1)
                        count = (long)length;
                    else if (mode == 3)
                        count = (long)d->bank_len - (long)offset -
                                (st->has_base ? st->base : 0);
                    else {
                        dac_issue(d, "opn2_dac_stream_length_mode_"
                                     "unsupported");
                        continue;
                    }
                    if (mode == 3) {
                        count = count / step;
                        if (count < 0)
                            count = 0;
                    }
                    start = (long)offset +
                            (st->has_base ? st->base : 0);
                    if (count <= 0 || start < 0 ||
                        start >= (long)d->bank_len) {
                        dac_issue(d, "opn2_dac_stream_out_of_bank");
                        continue;
                    }
                    increment = ((uint64_t)st->frequency * DAC_ONE +
                                 22050) / 44100;
                    st->has_offset = 1;
                    st->offset = start;
                    st->has_count = 1;
                    st->count = count;
                    st->index = 0;
                    st->running = 1;
                    st->phase = DAC_ONE - increment;
                    st->start_event = (long)i;
                    st->step = step;
                }
            }
            continue;
        }
        if (cmd == 0xE0) {
            int ctx = dac_bind_quick(d);
            uint32_t offset = (uint32_t)raw[pos + 1] |
                              ((uint32_t)raw[pos + 2] << 8) |
                              ((uint32_t)raw[pos + 3] << 16) |
                              ((uint32_t)raw[pos + 4] << 24);
            if (ctx == -2) {
                d->implicit_offset = (long)offset;
                d->implicit_index = 0;
            } else {
                d->streams[ctx].has_offset = 1;
                d->streams[ctx].offset = (long)offset;
                d->streams[ctx].index = 0;
            }
            continue;
        }
        if (cmd >= 0x80 && cmd <= 0x8F) {
            int ctx = dac_bind_quick(d);
            long offset, index, step, bank_offset;
            if (ctx == -2) {
                if (d->implicit_offset < 0) {
                    dac_issue(d, "opn2_dac_play_without_stream");
                    continue;
                }
                d->quick = -2;
                offset = d->implicit_offset;
                index = d->implicit_index;
                step = 1;
            } else {
                DacStream *st = &d->streams[ctx];
                if (!st->has_offset) {
                    dac_issue(d, "opn2_dac_play_without_stream");
                    continue;
                }
                d->quick = ctx;
                offset = st->offset;
                index = st->index;
                step = st->has_step ? st->step : 1;
            }
            bank_offset = offset + index * step;
            if (bank_offset < 0 || bank_offset >= (long)d->bank_len) {
                dac_issue(d, "opn2_dac_stream_out_of_bank");
                continue;
            }
            dac_supply_push(&d->supplies, e->vgmticks,
                            d->bank[bank_offset], (long)i, bank_offset,
                            step);
            if (ctx == -2)
                d->implicit_index++;
            else
                d->streams[ctx].index++;
            continue;
        }
    }
    dac_advance(d, 1ULL << 62);
}

typedef struct {
    uint64_t at;
    long order;
    int reg, value;
    long identity;
    int is_stream;
    long offset, step;      /* valid when is_stream */
} DacRow;

static int dac_row_cmp(const void *a, const void *b)
{
    const DacRow *x = (const DacRow *)a, *y = (const DacRow *)b;
    if (x->at != y->at)
        return x->at < y->at ? -1 : 1;
    if (x->order != y->order)
        return x->order < y->order ? -1 : 1;
    return 0;
}

typedef struct {
    uint64_t at;
    long identity;
    int has_offset;
    long offset, step;
} DacTimelinePt;

static void opn2_pcm_finish(Builder *b, int device, int number,
                            uint64_t onset, uint64_t stop,
                            const DacRow *levels, size_t n_levels,
                            long initial, const long *sources,
                            size_t n_sources, int inferred,
                            const DacTimelinePt *timeline,
                            size_t n_timeline)
{
    PcmAsset *a;
    uint64_t cursor;
    long value;
    size_t i;
    NStrBuf pb;
    if (b->n_assets == b->cap_assets)
        b->assets = (PcmAsset *)xgrow(b->assets, &b->cap_assets,
                                      sizeof *b->assets);
    a = &b->assets[b->n_assets++];
    memset(a, 0, sizeof *a);
    {
        char id[160];
        snprintf(id, sizeof id, "%s:dac:%d",
                 b->devices[device].device_id, number);
        a->asset_id = nxstrdup(id);
    }
    a->device = device;
    a->start = onset;
    a->end = stop;
    a->rate_hz = 44100;
    a->rate_is_int = 1;
    /* _held_samples: zero-order hold on the sample grid. */
    a->n_samples = (size_t)(stop - onset);
    a->cap_samples = a->n_samples;
    a->samples = (int32_t *)malloc(
        (a->n_samples ? a->n_samples : 1) * sizeof(int32_t));
    cursor = onset;
    value = initial;
    {
        size_t out = 0;
        size_t k;
        for (k = 0; k < n_levels; k++) {
            uint64_t at = levels[k].at;
            long level = (long)(levels[k].value - 128) * 256;
            if (at < onset)
                at = onset;
            if (at > stop)
                at = stop;
            while (cursor < at) {
                a->samples[out++] = (int32_t)value;
                cursor++;
            }
            value = level;
        }
        while (cursor < stop) {
            a->samples[out++] = (int32_t)value;
            cursor++;
        }
        a->n_samples = out;
    }
    for (i = 0; i < n_sources; i++) {
        size_t j;
        int seen = 0;
        for (j = 0; j < a->n_ids; j++)
            if (a->source_ids[j] == sources[i])
                seen = 1;
        if (!seen) {
            if (a->n_ids == a->cap_ids)
                a->source_ids = (long *)xgrow(a->source_ids,
                                              &a->cap_ids,
                                              sizeof *a->source_ids);
            a->source_ids[a->n_ids++] = sources[i];
        }
    }
    nsb_init(&pb);
    nsb_adds(&pb, "[[\"source_encoding\", \"unsigned8_dac\"], "
                  "[\"reconstruction\", "
                  "\"original_sample_grid_zero_order_hold\"], "
                  "[\"dac_enable_gated\", ");
    nsb_adds(&pb, inferred ? "false" : "true");
    nsb_adds(&pb, "], [\"enable_basis\", ");
    nsb_adds(&pb, inferred ? "\"stream_playback_intent\""
                           : "\"observed_dac_enable\"");
    nsb_adds(&pb, "], [\"dac_timeline\", [");
    {
        size_t k;
        int first = 1;
        for (k = 0; k < n_timeline; k++) {
            const DacTimelinePt *p = &timeline[k];
            if (p->at < onset || p->at >= stop)
                continue;
            if (!first)
                nsb_adds(&pb, ", ");
            first = 0;
            nsb_addc(&pb, '[');
            nsb_addi(&pb, (long long)p->at);
            nsb_adds(&pb, ", ");
            nsb_addi(&pb, p->identity);
            nsb_adds(&pb, ", ");
            if (p->has_offset)
                nsb_addi(&pb, p->offset);
            else
                nsb_adds(&pb, "null");
            nsb_adds(&pb, ", ");
            if (p->has_offset)
                nsb_addi(&pb, p->step);
            else
                nsb_adds(&pb, "null");
            nsb_addc(&pb, ']');
        }
    }
    nsb_adds(&pb, "]]]");
    a->params_json = pb.buf;
}

void nfm_opn2_pcm_build(Builder *b, const NativeEvent *events,
                        size_t n_events)
{
    int has_opn2 = 0;
    size_t i;
    DacDecoder dec;
    int stream_instances[256];
    int valid_streams[256];
    int n_valid = 0, valid_sid = -1;
    int *second_starts;
    long *manual;
    int quick_instance = -1;
    DacRow *rows[2] = {NULL, NULL};
    size_t n_rows[2] = {0, 0}, cap_rows[2] = {0, 0};
    int inst;
    for (i = 0; i < b->n_devices; i++)
        if (strcmp(b->devices[i].chip, "opn2") == 0)
            has_opn2 = 1;
    if (!has_opn2)
        return;
    dac_decode(b, events, n_events, &dec);
    {
        /* Python: for issue, count in sorted(issues.items()). */
        int order[16], ii, jj;
        for (ii = 0; ii < dec.n_issues; ii++)
            order[ii] = ii;
        for (ii = 0; ii < dec.n_issues; ii++)
            for (jj = ii + 1; jj < dec.n_issues; jj++)
                if (strcmp(dec.issues[order[jj]].code,
                           dec.issues[order[ii]].code) < 0) {
                    int tmp = order[ii];
                    order[ii] = order[jj];
                    order[jj] = tmp;
                }
        for (ii = 0; ii < dec.n_issues; ii++) {
            JVal *decision = jv_array();
            jv_push(decision, jv_string("opn2_pcm_source_issue"));
            jv_push(decision,
                    jv_string(dec.issues[order[ii]].code));
            jv_push(decision, jv_int(dec.issues[order[ii]].count));
            builder_decide(b, decision);
        }
    }
    for (i = 0; i < 256; i++) {
        stream_instances[i] = -1;
        valid_streams[i] = 0;
    }
    second_starts = (int *)calloc(n_events ? n_events : 1,
                                  sizeof(int));
    manual = (long *)malloc((n_events ? n_events : 1) * sizeof(long));
    for (i = 0; i < n_events; i++)
        manual[i] = -1;
    for (i = 0; i < n_events; i++) {
        const NativeEvent *e = &events[i];
        size_t pos = e->address;
        int cmd = e->command;
        const uint8_t *raw = b->raw;
        if (cmd == 0x90) {
            int sid = raw[pos + 1];
            stream_instances[sid] = raw[pos + 2] >> 7;
            if ((raw[pos + 2] & 127) == 2 && raw[pos + 4] == 0x2A) {
                if (!valid_streams[sid]) {
                    valid_streams[sid] = 1;
                    n_valid++;
                    valid_sid = sid;
                }
            } else if (valid_streams[sid]) {
                valid_streams[sid] = 0;
                n_valid--;
            }
        } else if ((cmd == 0x93 || cmd == 0x95) &&
                   stream_instances[raw[pos + 1]] == 1) {
            second_starts[i] = 1;
        }
        if (cmd == 0x95)
            quick_instance = stream_instances[raw[pos + 1]] < 0
                                 ? 0 : stream_instances[raw[pos + 1]];
        if (cmd == 0xE0 || (cmd >= 0x80 && cmd <= 0x8F)) {
            if (quick_instance < 0)
                quick_instance = n_valid == 1
                                     ? stream_instances[valid_sid]
                                     : 0;
            manual[i] = quick_instance;
        }
        if (cmd != 0x52 && cmd != 0xA2)
            continue;
        {
            int reg = raw[pos + 1], value = raw[pos + 2];
            DacRow *r;
            if (reg != 0x2A && reg != 0x2B)
                continue;
            inst = cmd == 0xA2 ? 1 : 0;
            if (n_rows[inst] == cap_rows[inst])
                rows[inst] = (DacRow *)xgrow(rows[inst],
                                             &cap_rows[inst],
                                             sizeof *rows[inst]);
            r = &rows[inst][n_rows[inst]++];
            r->at = e->vgmticks;
            r->order = (long)i;
            r->reg = reg;
            r->value = value;
            r->identity = (long)i;
            r->is_stream = 0;
            r->offset = r->step = 0;
        }
    }
    for (i = 0; i < dec.supplies.n; i++) {
        const DacSupply *s = &dec.supplies.v[i];
        DacRow *r;
        long mi;
        if (s->tick >= b->end_sample)
            continue;
        mi = manual[s->source_index];
        inst = mi >= 0 ? (int)mi
                       : (second_starts[s->source_index] ? 1 : 0);
        if (n_rows[inst] == cap_rows[inst])
            rows[inst] = (DacRow *)xgrow(rows[inst], &cap_rows[inst],
                                         sizeof *rows[inst]);
        r = &rows[inst][n_rows[inst]++];
        r->at = s->tick;
        r->order = s->source_index;
        r->reg = 0x2A;
        r->value = s->value;
        r->identity = s->source_index;
        r->is_stream = 1;
        r->offset = s->offset;
        r->step = s->step;
    }
    for (inst = 0; inst < 2; inst++) {
        int device, enabled = -1, inferred = 0;
        int has_held = 0, held = 0;
        int has_onset = 0;
        uint64_t onset = 0;
        long initial = 0;
        int number = 0;
        long unknown_direct = 0;
        DacRow *levels = NULL;
        size_t n_levels = 0, cap_levels = 0;
        long *sources = NULL;
        size_t n_sources = 0, cap_sources = 0;
        DacTimelinePt *timeline = NULL;
        size_t n_timeline = 0, cap_timeline = 0;
        size_t k;
        if (!n_rows[inst])
            continue;
        device = device_get(b, "opn2", inst);
        qsort(rows[inst], n_rows[inst], sizeof *rows[inst],
              dac_row_cmp);
        for (k = 0; k < n_rows[inst]; k++) {
            const DacRow *r = &rows[inst][k];
            if (r->at > b->end_sample)
                continue;
            if (r->reg == 0x2B) {
                int new_enabled = (r->value & 128) != 0;
                if (enabled == 1 && !new_enabled) {
                    if (n_sources == cap_sources)
                        sources = (long *)xgrow(sources, &cap_sources,
                                                sizeof *sources);
                    sources[n_sources++] = r->identity;
                    if (has_onset && r->at > onset) {
                        opn2_pcm_finish(b, device, number++, onset,
                                        r->at, levels, n_levels,
                                        initial, sources, n_sources,
                                        inferred, timeline, n_timeline);
                    }
                    has_onset = 0;
                    n_levels = n_sources = n_timeline = 0;
                    inferred = 0;
                } else if (new_enabled && enabled != 1 && has_held) {
                    onset = r->at;
                    has_onset = 1;
                    initial = (long)(held - 128) * 256;
                    if (n_sources == cap_sources)
                        sources = (long *)xgrow(sources, &cap_sources,
                                                sizeof *sources);
                    sources[n_sources++] = r->identity;
                    if (n_timeline == cap_timeline)
                        timeline = (DacTimelinePt *)xgrow(
                            timeline, &cap_timeline, sizeof *timeline);
                    timeline[n_timeline].at = r->at;
                    timeline[n_timeline].identity = r->identity;
                    timeline[n_timeline].has_offset = 0;
                    timeline[n_timeline].offset = 0;
                    timeline[n_timeline].step = 0;
                    n_timeline++;
                }
                if (new_enabled && enabled != 1 && !has_held) {
                    if (n_sources == cap_sources)
                        sources = (long *)xgrow(sources, &cap_sources,
                                                sizeof *sources);
                    sources[n_sources++] = r->identity;
                }
                enabled = new_enabled;
            } else {
                held = r->value;
                has_held = 1;
                if (enabled < 0 && r->is_stream) {
                    JVal *decision = jv_array();
                    enabled = 1;
                    inferred = 1;
                    jv_push(decision, jv_string(
                        "opn2_pcm_stream_intent_without_observed_"
                        "enable"));
                    jv_push(decision,
                            jv_string(b->devices[device].device_id));
                    builder_decide(b, decision);
                } else if (enabled < 0) {
                    unknown_direct++;
                }
                if (enabled == 1) {
                    if (!has_onset) {
                        onset = r->at;
                        has_onset = 1;
                        initial = (long)(r->value - 128) * 256;
                    }
                    if (n_levels == cap_levels)
                        levels = (DacRow *)xgrow(levels, &cap_levels,
                                                 sizeof *levels);
                    levels[n_levels++] = *r;
                    if (n_timeline == cap_timeline)
                        timeline = (DacTimelinePt *)xgrow(
                            timeline, &cap_timeline, sizeof *timeline);
                    timeline[n_timeline].at = r->at;
                    timeline[n_timeline].identity = r->identity;
                    timeline[n_timeline].has_offset = r->is_stream;
                    timeline[n_timeline].offset = r->offset;
                    timeline[n_timeline].step = r->step;
                    n_timeline++;
                    if (n_sources == cap_sources)
                        sources = (long *)xgrow(sources, &cap_sources,
                                                sizeof *sources);
                    sources[n_sources++] = r->identity;
                }
            }
        }
        if (has_onset && b->end_sample > onset)
            opn2_pcm_finish(b, device, number++, onset, b->end_sample,
                            levels, n_levels, initial, sources,
                            n_sources, inferred, timeline, n_timeline);
        if (unknown_direct) {
            JVal *decision = jv_array();
            jv_push(decision,
                    jv_string("opn2_pcm_direct_enable_unknown"));
            jv_push(decision,
                    jv_string(b->devices[device].device_id));
            jv_push(decision, jv_int(unknown_direct));
            builder_decide(b, decision);
        }
        free(levels);
        free(sources);
        free(timeline);
        free(rows[inst]);
    }
    free(second_starts);
    free(manual);
    free(dec.bank);
    free(dec.supplies.v);
}
