/*
 * natopm.h - Port of py/native_imports/opm.py (milestone 9):
 * OPM register-state reconstruction, state/segment CSV dumps.
 */
#ifndef VGM2MML_NATOPM_H
#define VGM2MML_NATOPM_H

#include <stddef.h>
#include <stdint.h>

#include "natdiag.h"

/* One registers-CSV row (also the _fm_trace output row). */
typedef struct {
    long long event_id;
    size_t address;
    int command;
    int instance;
    const char *chip_type;   /* "YM2151" / "YM2164" */
    uint32_t clock_hz, clock_raw;
    int ch;                  /* -1 = None (empty field) */
    int reg, data;
    uint64_t vgmticks;
    int port;                /* opna/opn2 only */
} FmRow;

/* Run the OPM analysis over the registers rows and write the
 * states/segments CSVs.  Returns 0 on success; on an analysis
 * error returns -1 and sets *err to the Python exception text. */
int natopm_dump(const FmRow *rows, size_t n_rows, uint64_t end_vgmticks,
                const char *states_path, const char *segments_path,
                char **err);

int natopm_register_channel(int reg, int data);

#endif /* VGM2MML_NATOPM_H */
