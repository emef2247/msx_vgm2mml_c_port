/*
 * nesatrace.h - Port of py/nesapu.py (analyze / Runtime / Trace.dump)
 * for the NES APU pre-projection (milestone 12).
 *
 * The trace is built from the shared command_times walk
 * (natdiag_events).  Event ids of -1 stand for Python's None.
 * The runtime below mirrors the one nativewave.c carries for the
 * native unit builder; the two are kept behavior-identical by the
 * per-route equivalence harnesses, the same arrangement as the
 * HuC6280 trace / native pair.
 */
#ifndef VGM2MML_NESATRACE_H
#define VGM2MML_NESATRACE_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    int channel;
    int kind;                   /* 0 pulse, 1 triangle, 2 noise, 3 fds */
    int audible;
    int period, duty, volume, lfsr_mode, noise_period_index;
    int control, sweep, wave_id;        /* wave_id -1 = none used */
    double mod_ratio;
} NesapuView;

typedef struct {
    long event_id, source_event_id;
    size_t address;
    long long vgmticks;
    int register_, value;
} NesapuWrite;

typedef struct {
    int channel;
    long long start_vgmticks, end_vgmticks;
    long start_event_id;        /* -1 = None */
    long end_event_id;          /* -1 = None */
    NesapuView state;
} NesapuSegment;

typedef struct {
    long long vgmticks;
    long address;
    long length_bytes;
    int rate_index, loop, level;
} NesapuDpcmEvent;

typedef struct {
    long long start_vgmticks, end_vgmticks;
    int cells[32];
    long volume;
    long event_index;
} NesapuSlice;

typedef struct {
    long long source_end_vgmticks;
    uint32_t clock_raw;
    long clock_hz;
    NesapuWrite *writes;
    size_t n_writes, cap_writes;
    NesapuSegment *segments;
    size_t n_segments, cap_segments;
    NesapuDpcmEvent *dpcm_events;
    size_t n_dpcm, cap_dpcm;
    NesapuSlice *slices;
    size_t n_slices, cap_slices;
    int (*fds_waves)[64];
    size_t n_fds_waves, cap_fds_waves;
    char **issues;
    size_t n_issues, cap_issues;
} NesapuTrace;

/* 1 when the stream carries any NES APU write (0xB4). */
int nesapu_has_apu(const uint8_t *raw, size_t size);

/* analyze(raw): returns 0 on success; on a malformed stream
 * returns -1 and sets *err to the Python exception text (owned). */
int nesapu_analyze(const uint8_t *raw, size_t size, NesapuTrace *trace,
                   char **err);
void nesapu_trace_free(NesapuTrace *trace);

/* Trace.dump: the five CSVs plus <stem>.nesapu.source.json. */
int nesapu_trace_dump(const NesapuTrace *trace, const char *outdir,
                      const char *stem);

/* lfsr_tick_cells: successive per-tick 32-cell waveforms of the APU
 * noise LFSR.  Returns a ticks*32 array of ints (owned by the
 * caller), or NULL when ticks <= 0. */
int *nesapu_lfsr_tick_cells(long clock_hz, int period_index, int mode,
                            long ticks);

extern const int nesapu_noise_periods[16];

#endif /* VGM2MML_NESATRACE_H */
