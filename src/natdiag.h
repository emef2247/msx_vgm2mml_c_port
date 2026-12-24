/*
 * natdiag.h - Port of py/native_imports (inspect_source /
 * analyze_source) for milestone 9.
 *
 * Writes <stem>.native.commands.csv and <stem>.native.source.json
 * plus the per-chip native trace CSVs, and returns the analysis
 * report (the same dict embedded in native_music.json metadata)
 * together with the walked event list the other diagnostics need.
 */
#ifndef VGM2MML_NATDIAG_H
#define VGM2MML_NATDIAG_H

#include <stddef.h>
#include <stdint.h>

#include "jsonw.h"

typedef struct {
    size_t address;
    int command;
    uint64_t vgmticks;
    uint32_t wait;
} NatEvent;

typedef struct {
    NatEvent *events;
    size_t n_events;
    uint64_t source_end_sample;
    /* inspect_source header facts */
    uint32_t version;
    size_t data_start;
    uint32_t opm_clock_raw, opn2_clock_raw, opn_clock_raw;
    uint32_t dcsg_clock_raw, dcsg_feedback_raw, dcsg_shift_width_raw,
        dcsg_flags_raw;
    uint32_t ay_clock_raw, scc_clock_raw;
    uint32_t segapcm_clock_raw, segapcm_interface_raw, opna_clock_raw,
        opna_ssg_flags, extra_header_offset, msm6295_clock_raw,
        c140_clock_raw, c140_type, msm6258_clock_raw, msm6258_flags;
    char source_sha256[65];
    JVal *loop;          /* read_loop_metadata dict (owned) */
    JVal *report;        /* analyze_source report (owned) */
    char **active_chips; /* CHIPS order (owned strings) */
    size_t n_active;
} NatDiag;

void natdiag_free(NatDiag *diag);

/* Returns 0 on success.  On a malformed stream (the Python
 * command_times raises) returns -1 and sets *err to the Python
 * exception text (owned by the caller). */
int natdiag_run(const uint8_t *raw, size_t size, const char *outdir,
                const char *stem, NatDiag *out, char **err);

/* The same analysis without writing any diagnostic files (the
 * events, loop metadata and report are still built).  Used for a
 * projection's conversion input, whose native evidence belongs to
 * the original source. */
int natdiag_analyze(const uint8_t *raw, size_t size, NatDiag *out,
                    char **err);

/* The shared command_times walk on its own (caller frees the
 * event array with free()). */
int natdiag_events(const uint8_t *raw, size_t size, NatEvent **out,
                   size_t *n, char **err);

#endif /* VGM2MML_NATDIAG_H */
