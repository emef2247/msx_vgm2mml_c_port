/*
 * sha256.h - SHA-256 (FIPS 180-4), written from the specification
 * for the C port. The native musical stage uses it for the voice
 * identity digests of py/native_source_music.py, which are
 * sha256 hex prefixes of JSON-serialised voice parameters.
 */
#ifndef VGM2MML_SHA256_H
#define VGM2MML_SHA256_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t h[8];
    uint64_t total;      /* Bytes fed so far */
    uint8_t  block[64];  /* Partial block buffer */
    size_t   block_len;
} Sha256;

void sha256_init(Sha256 *s);
void sha256_update(Sha256 *s, const uint8_t *data, size_t len);
/* Writes the 32-byte digest to out. The context is not reused. */
void sha256_final(Sha256 *s, uint8_t out[32]);

/* One-shot: first n hex digits (n <= 64) of the digest of data,
 * NUL-terminated into out (n + 1 bytes). */
void sha256_hex_prefix(const uint8_t *data, size_t len, char *out,
                       size_t digits);

#endif /* VGM2MML_SHA256_H */
