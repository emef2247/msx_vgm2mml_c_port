/* gzload.h - self-contained gzip (RFC 1952) decompression.
 *
 * The decoder is implemented in this project (gzload.c) with its
 * own DEFLATE (RFC 1951) inflate, so the C port needs no external
 * compression library on any build target (Linux, MinGW cross,
 * Windows native).  It mirrors py/vgm_io.py: callers trigger it on
 * the gzip magic bytes, never on the file name. */
#ifndef GZLOAD_H
#define GZLOAD_H

#include <stddef.h>
#include <stdint.h>

/* Decompress a complete gzip stream (one or more concatenated
 * members) held in memory.  On success returns 0 and stores a
 * malloc'd buffer and its length in *out_data / *out_size (the
 * caller frees).  On any format error (bad header, bad DEFLATE
 * block, CRC32 or ISIZE mismatch, truncation, trailing garbage)
 * returns -1, stores nothing, and writes a short message into
 * errbuf when one is given. */
int gz_decompress(const uint8_t *src, size_t src_len,
                  uint8_t **out_data, size_t *out_size,
                  char *errbuf, size_t errbuf_size);

#endif
