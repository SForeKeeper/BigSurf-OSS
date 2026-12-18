#ifndef NVMTL_LINK_KEY_H
#define NVMTL_LINK_KEY_H
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <CommonCrypto/CommonDigest.h>

// The key of one link (PLAN-icons IC-2): everything nvmtl_link_stage feeds the linker and the translator. The
// kernel's AIR digest, its stage and name, each body the linker may take (the symbol it supplies, the digest of the
// candidate's AIR, the candidate's specialized name) and the merged function constants (index, size, bytes). The
// order in which the app listed linked functions or constants does not change the key: both are sorted here, in place.
typedef struct { const char *symbol; uint8_t digest[32]; const char *spec; } nvmtl_link_cand;
typedef struct { uint32_t index, size; const uint8_t *bytes; } nvmtl_link_const;

static inline int nvmtl_link_cand_cmp(const nvmtl_link_cand *a, const nvmtl_link_cand *b) {
    int r = strcmp(a->symbol ? a->symbol : "", b->symbol ? b->symbol : "");
    if (!r) r = memcmp(a->digest, b->digest, sizeof a->digest);
    if (!r) r = strcmp(a->spec ? a->spec : "", b->spec ? b->spec : "");
    return r;
}
static inline int nvmtl_link_const_cmp(const nvmtl_link_const *a, const nvmtl_link_const *b) {
    if (a->index != b->index) return a->index < b->index ? -1 : 1;
    if (a->size != b->size) return a->size < b->size ? -1 : 1;
    return a->size ? memcmp(a->bytes, b->bytes, a->size) : 0;
}
static inline void nvmtl_link_key_str(CC_SHA256_CTX *c, const char *s) {
    const uint64_t n = s ? strlen(s) : 0;
    CC_SHA256_Update(c, &n, sizeof n);
    if (n) CC_SHA256_Update(c, s, (CC_LONG)n);
}
static inline void nvmtl_link_key(const uint8_t kernel[32], const char *stage, const char *name,
                                  nvmtl_link_cand *cand, size_t ncand, nvmtl_link_const *k, size_t nk, uint8_t out[32]) {
    for (size_t a = 1; a < ncand; a++)
        for (size_t b = a; b > 0 && nvmtl_link_cand_cmp(&cand[b - 1], &cand[b]) > 0; b--) {
            nvmtl_link_cand x = cand[b]; cand[b] = cand[b - 1]; cand[b - 1] = x; }
    for (size_t a = 1; a < nk; a++)
        for (size_t b = a; b > 0 && nvmtl_link_const_cmp(&k[b - 1], &k[b]) > 0; b--) {
            nvmtl_link_const x = k[b]; k[b] = k[b - 1]; k[b - 1] = x; }
    CC_SHA256_CTX c; CC_SHA256_Init(&c);
    CC_SHA256_Update(&c, "NVLK2KEY", 8);
    CC_SHA256_Update(&c, kernel, 32);
    nvmtl_link_key_str(&c, stage); nvmtl_link_key_str(&c, name);
    const uint64_t nc = ncand, nn = nk;
    CC_SHA256_Update(&c, &nc, sizeof nc);
    for (size_t i = 0; i < ncand; i++) {
        nvmtl_link_key_str(&c, cand[i].symbol); CC_SHA256_Update(&c, cand[i].digest, 32); nvmtl_link_key_str(&c, cand[i].spec); }
    CC_SHA256_Update(&c, &nn, sizeof nn);
    for (size_t i = 0; i < nk; i++) {
        CC_SHA256_Update(&c, &k[i].index, sizeof k[i].index); CC_SHA256_Update(&c, &k[i].size, sizeof k[i].size);
        if (k[i].size) CC_SHA256_Update(&c, k[i].bytes, k[i].size); }
    CC_SHA256_Final(out, &c);
}
#endif
