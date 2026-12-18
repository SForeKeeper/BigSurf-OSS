// SPDX-License-Identifier: MIT
// SHA-256 (FIPS 180-4) for the stage-1 re-hash of the embedded GuC firmware and the scanout PTE hash.
#ifndef BSXE_SHA256_HPP
#define BSXE_SHA256_HPP

#include "Core.hpp"

namespace bsxe {

constexpr size_t kSha256Bytes = 32;

class Sha256 {
public:
    Sha256() { reset(); }
    void reset();
    void update(const void *data, size_t size);
    void final(uint8_t out[kSha256Bytes]);

private:
    void block(const uint8_t *p);
    uint32_t h_[8];
    uint8_t buf_[64];
    size_t used_;
    uint64_t bits_;
};

void sha256(const void *data, size_t size, uint8_t out[kSha256Bytes]);
// Lowercase hex, 64 characters plus NUL (cap >= 65).
bool sha256Hex(const uint8_t digest[kSha256Bytes], char *out, size_t cap);
// Parses 64 hex characters (either case); false otherwise.
bool sha256FromHex(const char *hex, uint8_t out[kSha256Bytes]);

}  // namespace bsxe

#endif
