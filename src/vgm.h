/*
 * vgm.h - Minimal VGM file reader (milestone 1 of the C port).
 *
 * Parses the fixed VGM header and walks the command stream,
 * accumulating wait samples and counting commands. No chip state
 * or musical interpretation happens here; this is the C counterpart
 * of the Python pipeline's raw-VGM stage only.
 */
#ifndef VGM2MML_VGM_H
#define VGM2MML_VGM_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t version;       /* BCD-style version, e.g. 0x171 for 1.71 */
    uint32_t eof_offset;    /* Field at 0x04; file size = eof_offset + 4 */
    uint32_t gd3_offset;    /* Field at 0x14, relative to 0x14; 0 = absent */
    uint32_t data_offset;   /* Field at 0x34, relative to 0x34 (1.50+) */
    size_t   data_start;    /* Absolute offset of the command stream */
    uint32_t total_samples; /* Field at 0x18: declared stream length */
    uint32_t loop_offset;   /* Field at 0x1C, relative to 0x1C; 0 = none */
    uint32_t loop_samples;  /* Field at 0x20 */
    uint32_t ym2413_clock;  /* Field at 0x10, Hz; 0 = chip absent */
} VgmHeader;

typedef struct {
    uint64_t total_samples;  /* Sum of all waits walked */
    uint64_t ym2413_writes;  /* 0x51 commands seen */
    uint64_t other_commands; /* Commands neither waits, 0x51, nor 0x66 */
    int      found_end;      /* 1 if the 0x66 end command was reached */
    size_t   error_offset;   /* Stream offset of the failure, if any */
} VgmStats;

/* Load a whole file into memory. Returns NULL on failure. */
uint8_t *vgm_load(const char *path, size_t *out_size);

/* Parse and validate the fixed header. Returns 0 on success. */
int vgm_parse_header(const uint8_t *data, size_t size, VgmHeader *header);

/*
 * Walk the command stream from header->data_start until the 0x66 end
 * command, filling stats. The walk honors the same stepping rules as
 * the Python decoder (py/vgm_timing.py): fixed command lengths for
 * the VGM 1.71 command set, 0x67 data blocks skipped by their size
 * field, and the 0x64 command redefining the 0x62/0x63 wait lengths
 * for the rest of the stream. Commands outside the known set are
 * rejected, as in the Python decoder. Returns 0 on success.
 */
int vgm_walk(const uint8_t *data, size_t size, const VgmHeader *header,
             VgmStats *stats);

/*
 * Event callback for vgm_walk_events: invoked once per command,
 * including the terminating 0x66. vgmticks is the accumulated wait
 * samples BEFORE this command's own wait is added (one vgmtick is
 * one 44100 Hz sample), mirroring py/vgm_timing.py's CommandTime.
 * bytes points at the command byte; operand bytes follow it and are
 * guaranteed in bounds.
 */
typedef void (*VgmEventFn)(void *ctx, size_t offset, uint8_t cmd,
                            uint64_t vgmticks, const uint8_t *bytes);

/*
 * Walk the stream like vgm_walk, invoking fn for every command.
 * stats may be NULL; when given it is filled as in vgm_walk, with
 * total_samples set to the accumulated samples at the 0x66 command.
 */
int vgm_walk_events(const uint8_t *data, size_t size,
                    const VgmHeader *header, VgmEventFn fn, void *ctx,
                    VgmStats *stats);

#endif /* VGM2MML_VGM_H */
