/* SHA-256 (FIPS 180-4) for bsxe-vk result hashes; portable C17 so the Linux oracle computes the same digests. */
#ifndef BSXE_SHA256_H
#define BSXE_SHA256_H

#include <stddef.h>
#include <stdint.h>

struct bsxe_sha256 {
    uint32_t h[8];
    uint64_t length;
    uint8_t block[64];
    size_t used;
};

void bsxe_sha256_init(struct bsxe_sha256 *ctx);
void bsxe_sha256_update(struct bsxe_sha256 *ctx, const void *data, size_t size);
/* Writes 64 lower-case hex digits and a NUL. */
void bsxe_sha256_final_hex(struct bsxe_sha256 *ctx, char hex[65]);
void bsxe_sha256_hex(const void *data, size_t size, char hex[65]);

#endif
