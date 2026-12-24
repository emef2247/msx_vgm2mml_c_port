/*
 * huctrace.h - Port of py/huc6280.py (analyze / Runtime / Trace.dump)
 * for the HuC6280 pre-projection (milestone 11).
 *
 * The trace is built from the shared command_times walk
 * (natdiag_events).  Waveform slots hold -1 for Python's None;
 * index/counter use -1 for None as well.  index_origin points at a
 * static string literal, as in the Python state dicts.
 */
#ifndef VGM2MML_HUCTRACE_H
#define VGM2MML_HUCTRACE_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    int frequency, control, balance, noise_control, dda;
    int waveform[32];           /* -1 = None */
    int waveform_known[32];
    int waveform_id;            /* -1 = None */
    int index;                  /* -1 = None */
    int counter;                /* -1 = None */
    const char *index_origin;
} HucChanState;

typedef struct {
    int selected_channel, global_balance, lfo_frequency, lfo_control;
    long long native_frame;
    HucChanState channels[8];
} HucSnapshot;

typedef struct {
    long event_id, source_event_id;
    size_t address;
    long long vgmticks;
    int register_, value, chip_instance;
} HucWrite;

typedef struct {
    HucWrite write;
    HucSnapshot state;
    int key_on_edge, dda_reset_edge;
} HucStateEvent;

typedef struct {
    int channel;
    long long start_vgmticks, end_vgmticks;
    long start_event_id;        /* -1 = None */
    long end_event_id;          /* -1 = None */
    HucChanState state;
    int global_balance, lfo_frequency, lfo_control;
    long long start_native_frame, end_native_frame;
    int end_index;              /* -1 = None */
    int end_counter;            /* -1 = None */
} HucSegmentFull;

typedef struct {
    long long source_end_vgmticks;
    uint32_t clock_raw;
    long clock_hz;
    HucWrite *writes;
    size_t n_writes, cap_writes;
    HucStateEvent *states;
    size_t n_states, cap_states;
    HucSegmentFull *segments;
    size_t n_segments, cap_segments;
    int (*waveforms)[32];
    size_t n_waveforms, cap_waveforms;
    HucSnapshot final_state;
    char **issues;
    size_t n_issues, cap_issues;
} HucTraceFull;

/* attenuation_levels() of py/huc6280.py. */
void huc_attenuation_levels(int control, int balance,
                            int global_balance, int out[2]);
/* VOLUME_TABLE of py/huc6280.py. */
void huc_volume_table(int table[32]);
/* ChannelState.mode: 0 disabled, 1 noise, 2 dda, 3 wave. */
int huc_channel_mode(const HucChanState *state, int channel);
const char *huc_mode_name(int mode);
int huc_segment_active(const HucSegmentFull *segment);
int huc_waveform_complete(const HucChanState *state);

/* analyze(raw): 0 on success, -1 with *err set (owned). */
int huc_analyze(const uint8_t *raw, size_t size, HucTraceFull *trace,
                char **err);
void huc_trace_free(HucTraceFull *trace);
/* Trace.dump(outdir, stem). */
int huc_trace_dump(const HucTraceFull *trace, const char *outdir,
                   const char *stem);

#endif /* VGM2MML_HUCTRACE_H */
