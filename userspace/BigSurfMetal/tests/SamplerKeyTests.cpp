#include <cassert>
#include <cstdint>
#include <cstdlib>
#include "../plugin/nvmtl_sampler_key.h"

static nvmtl_skey_desc pixel(uint32_t filter, float lod_max = 1000.0f) {
    nvmtl_skey_desc d{};
    d.pixel = 1; d.min_filter = d.mag_filter = filter; d.max_anisotropy = 1; d.lod_max = lod_max;
    return d;
}

int main() {
    nvmtl_skey_table *t = static_cast<nvmtl_skey_table *>(calloc(1, sizeof(nvmtl_skey_table)));
    {   // Equal descriptors intern to one id; a different one gets another.
        nvmtl_skey_desc a = pixel(1), b = pixel(1), c = pixel(0);
        const uint16_t ia = nvmtl_skey_intern(t, &a);
        assert(ia != NVMTL_SKEY_NONE);
        assert(nvmtl_skey_intern(t, &b) == ia);
        assert(nvmtl_skey_find(t, &b) == ia);
        assert(nvmtl_skey_intern(t, &c) != ia);
    }
    {   // Differing only in lod_max_clamp: two ids, one variant id; with the normalisation off, two variant ids.
        nvmtl_skey_desc a = pixel(1, 1000.0f), b = pixel(1, 4.0f);
        assert(nvmtl_skey_intern(t, &a) != nvmtl_skey_intern(t, &b));
        assert(nvmtl_skey_variant(t, &a, 0) == nvmtl_skey_variant(t, &b, 0));
        assert(nvmtl_skey_variant(t, &a, 1) != nvmtl_skey_variant(t, &b, 1));
        // lod_min_clamp is not normalised: it reaches the translator.
        nvmtl_skey_desc c = a; c.lod_min = 2.0f;
        assert(nvmtl_skey_variant(t, &a, 0) != nvmtl_skey_variant(t, &c, 0));
    }
    {   // The 32-id key differs when one slot changes, and a slot without an id makes it unusable.
        uint16_t v[16] = {}, f[16] = {};
        f[0] = 3; v[2] = 5;
        nvmtl_svar_key k1, k2;
        nvmtl_svar_key_make(v, f, &k1);
        nvmtl_svar_key_make(v, f, &k2);
        assert(nvmtl_svar_key_eq(&k1, &k2) && nvmtl_svar_key_usable(&k1));
        f[15] = 3; nvmtl_svar_key_make(v, f, &k2);
        assert(!nvmtl_svar_key_eq(&k1, &k2));
        f[15] = 0; v[0] = 3; nvmtl_svar_key_make(v, f, &k2);   // the same id in the other stage is another key
        assert(!nvmtl_svar_key_eq(&k1, &k2));
        v[0] = NVMTL_SKEY_NOID; nvmtl_svar_key_make(v, f, &k2);
        assert(!nvmtl_svar_key_usable(&k2));
    }
    {   // Table full: a new descriptor gets no id (the caller makes a fresh state); interned ones keep theirs.
        nvmtl_skey_desc a = pixel(1);
        const uint16_t ia = nvmtl_skey_find(t, &a);
        assert(ia != NVMTL_SKEY_NONE);
        uint32_t made = 0;
        for (uint32_t i = 0; i < 2 * NVMTL_SKEY_CAP; i++) {
            nvmtl_skey_desc d = pixel(1, (float)i + 0.5f);
            if (nvmtl_skey_intern(t, &d) != NVMTL_SKEY_NONE) made++;
        }
        assert(t->n == NVMTL_SKEY_CAP && made < 2 * NVMTL_SKEY_CAP);
        nvmtl_skey_desc fresh = pixel(7);
        assert(nvmtl_skey_intern(t, &fresh) == NVMTL_SKEY_NONE);
        assert(nvmtl_skey_find(t, &fresh) == NVMTL_SKEY_NONE);
        assert(nvmtl_skey_intern(t, &a) == ia && nvmtl_skey_find(t, &a) == ia);
    }
    free(t);
    return 0;
}
