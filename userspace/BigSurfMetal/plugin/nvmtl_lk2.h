#ifndef NVMTL_LK2_H
#define NVMTL_LK2_H
#include <stdint.h>
#include <stddef.h>
#include <string.h>

// An lk2 file (PLAN-icons IC-2): one link's result. "NVLK2\0\0\0", u32 SPIR-V length, u32 linked AIR length, the
// SPIR-V, the linked AIR text (no terminator). Little-endian, as the machine writes it.
#define NVMTL_LK2_MAGIC "NVLK2\0\0\0"
#define NVMTL_LK2_HEAD 16u

static inline size_t nvmtl_lk2_size(uint32_t spv_len, uint32_t air_len) {
    return NVMTL_LK2_HEAD + (size_t)spv_len + air_len;
}
// Writes the file image into out (nvmtl_lk2_size bytes).
static inline void nvmtl_lk2_pack(uint8_t *out, const void *spv, uint32_t spv_len, const void *air, uint32_t air_len) {
    memcpy(out, NVMTL_LK2_MAGIC, 8);
    memcpy(out + 8, &spv_len, 4); memcpy(out + 12, &air_len, 4);
    if (spv_len) memcpy(out + NVMTL_LK2_HEAD, spv, spv_len);
    if (air_len) memcpy(out + NVMTL_LK2_HEAD + spv_len, air, air_len);
}
// 1 with pointers into bytes for a well-formed file: the magic, both lengths inside the file, SPIR-V of at least the
// 20-byte header, a multiple of 4, starting with the SPIR-V magic word, and some AIR text. 0 otherwise.
static inline int nvmtl_lk2_unpack(const void *bytes, size_t len, const uint8_t **spv, uint32_t *spv_len,
                                   const char **air, uint32_t *air_len) {
    const uint8_t *b = (const uint8_t *)bytes;
    if (!b || len < NVMTL_LK2_HEAD || memcmp(b, NVMTL_LK2_MAGIC, 8)) return 0;
    uint32_t sl, al; memcpy(&sl, b + 8, 4); memcpy(&al, b + 12, 4);
    if ((uint64_t)NVMTL_LK2_HEAD + sl + al != len) return 0;
    if (sl < 20 || sl % 4 || !al) return 0;
    uint32_t magic; memcpy(&magic, b + NVMTL_LK2_HEAD, 4);
    if (magic != 0x07230203u) return 0;
    *spv = b + NVMTL_LK2_HEAD; *spv_len = sl; *air = (const char *)(b + NVMTL_LK2_HEAD + sl); *air_len = al;
    return 1;
}
static inline int nvmtl_lk2_accept(const void *bytes, size_t len) {
    const uint8_t *s; const char *a; uint32_t sl, al;
    return nvmtl_lk2_unpack(bytes, len, &s, &sl, &a, &al);
}
#endif
