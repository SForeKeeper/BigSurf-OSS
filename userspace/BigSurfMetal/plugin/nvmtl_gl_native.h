#ifndef NVMTL_GL_NATIVE_H
#define NVMTL_GL_NATIVE_H
#include <stdint.h>
#include <string.h>
#include <mach/mach.h>
#include <mach-o/loader.h>
#include "nvmtl_early.h"

// #971 GL2b: draws from Apple's GL-over-Metal renderer (AppleMetalOpenGLRenderer) without its per-draw index rewrite.
//
// The renderer rewrites a draw's indices in a compute pass (fixIndexBuffer) when either holds:
//   (a) the GL mode is not in the device's mode mask. The mask starts with points, lines, line strips, triangles,
//       triangle strips and patches, and gains line loops, fans, quads, quad strips and polygons from
//       [MTLDevice supportsPrimitiveType:] 5-9.
//   (b) capability bit 3 ("the render encoder takes setProvokingVertexMode:") is clear and GL's provoking vertex is
//       the last one, which is GL's default.
// Bit 3 comes from a table GLDDeviceRec::initWithDisplayMask picks by strstr on [device vendorName]: "AMD"/"ATI" (and
// then the device's class name), "NVIDIA", "Intel", else supportsFamily: 1007 / 1005 (the two AGX tables). No device
// selector feeds bits 0-11. The vendor name also becomes GL_VENDOR for every GL application, and the tables with bit 3
// (AMD, AGX) carry capabilities this device lacks (separate front and back fill modes, the AGX encoder SPI), so the
// name stays "Intel" and bit 3 is set in the renderer's in-memory "Intel" table instead, for the renderer builds
// listed below only.
//
// Switch: bigsurf-gl-native=N (a whole kern.bootargs token, one digit; NVMTL_GL_NATIVE=N overrides it for a process).
// Absent or malformed = 3. Bit 1: the table write and setProvokingVertexMode:. Bit 2: fans, quads and quad strips
// answered by supportsPrimitiveType: and drawn by the render encoder. 0: the renderer rewrites as before.
enum { NVMTL_GLN_PROVOKING = 1, NVMTL_GLN_PRIMS = 2, NVMTL_GLN_ALL = 3 };
static inline int nvmtl_gl_native_decide(const char *boot_args, const char *env)
{
    const int m = nvmtl_early_mode_of(env ? env : nvmtl_early_boot_value(boot_args, "bigsurf-gl-native="));
    return m < 0 ? NVMTL_GLN_ALL : m;
}

// setProvokingVertexMode:'s argument, as the renderer sends it: 1 for GL_LAST_VERTEX_CONVENTION, 0 for
// GL_FIRST_VERTEX_CONVENTION, and 0 with indices its own rewrite already rotated. 2 is sent only for a fan the device
// draws itself under the first-vertex convention, where GL's provoking vertex is i + 1: Vulkan's first-vertex mode.
static inline int nvmtl_gl_provoking_last(uint64_t mode) { return mode == 1; }

// Metal's private primitive types the renderer draws with once supportsPrimitiveType: answers YES.
enum { NVMTL_PRIM_LINE_LOOP = 5, NVMTL_PRIM_FAN = 6, NVMTL_PRIM_QUADS = 7, NVMTL_PRIM_QUAD_STRIP = 8, NVMTL_PRIM_POLYGON = 9 };

// Quads and quad strips as triangle lists. The renderer's "Intel" table has bit 8 (quads follow the provoking vertex
// convention, GL_QUADS_FOLLOW_PROVOKING_VERTEX_CONVENTION), so a quad's provoking vertex is its first vertex under
// the first-vertex convention and its last under the last-vertex one. Both triangles of a quad keep the quad's
// winding and carry that vertex first (first-vertex mode) or last (last-vertex mode).
// Quad k of a list is vertices 4k..4k+3 in order; quad k of a strip is 2k, 2k+1, 2k+3, 2k+2 in order.
static inline uint32_t nvmtl_quad_count(uint64_t vertices, int strip)
{
    const uint64_t n = strip ? (vertices >= 4 ? (vertices - 2) / 2 : 0) : vertices / 4;
    return n > 0x0fffffffu ? 0x0fffffffu : (uint32_t)n;   // 6 indices a quad stay inside 32 bits
}
static inline uint32_t nvmtl_quad_step(int strip) { return strip ? 2u : 4u; }
static inline const uint8_t *nvmtl_quad_tris(int strip, int last)
{
    static const uint8_t t[2][2][6] = { { { 0, 1, 2, 0, 2, 3 }, { 0, 1, 3, 1, 2, 3 } },
                                        { { 0, 1, 3, 0, 3, 2 }, { 0, 1, 3, 2, 0, 3 } } };
    return t[strip ? 1 : 0][last ? 1 : 0];
}
// The index pattern of n quads starting at quad `first`, for a draw with no index buffer.
static inline void nvmtl_quad_pattern(uint32_t *out, uint32_t first, uint32_t n, int strip, int last)
{
    const uint8_t *t = nvmtl_quad_tris(strip, last); const uint32_t step = nvmtl_quad_step(strip);
    for (uint32_t k = 0; k < n; k++, out += 6) {
        const uint32_t base = (first + k) * step;
        for (int j = 0; j < 6; j++) out[j] = base + t[j];
    }
}
// n quads of an index buffer (elements of isz 2 or 4 bytes) as 6n triangle-list indices of the same size.
static inline void nvmtl_quad_convert(void *out, const void *in, uint32_t n, int strip, int last, unsigned isz)
{
    const uint8_t *t = nvmtl_quad_tris(strip, last); const uint32_t step = nvmtl_quad_step(strip);
    if (isz == 4) {
        const uint32_t *s = (const uint32_t *)in; uint32_t *d = (uint32_t *)out;
        for (uint32_t k = 0; k < n; k++, s += step, d += 6) for (int j = 0; j < 6; j++) d[j] = s[t[j]];
    } else {
        const uint16_t *s = (const uint16_t *)in; uint16_t *d = (uint16_t *)out;
        for (uint32_t k = 0; k < n; k++, s += step, d += 6) for (int j = 0; j < 6; j++) d[j] = s[t[j]];
    }
}

// The renderer builds whose "Intel" capability table this plugin may write, by the x86_64 slice's LC_UUID.
// intel: the __TEXT address of GLDDeviceRec::initWithDisplayMask(unsigned int)::intel, five 32-bit words
// { 0x144, 0, 64.0f, 16.0f, 0 }, directly followed by ::nvidia { 0x140, 0, 64.0f, 16.0f }. The write sets bit 3 of
// the first word. A build not listed here (an OS update) is left alone and the renderer rewrites as before.
typedef struct { uint8_t uuid[16]; uint32_t intel; const char *build; } nvmtl_gl_renderer;
static const nvmtl_gl_renderer nvmtl_gl_renderers[] = {
    { { 0x30, 0x2F, 0xFB, 0x72, 0xE5, 0xA0, 0x37, 0x79, 0xA0, 0x6F, 0x08, 0x1F, 0x6A, 0x59, 0x4F, 0xD9 }, 0x5be1c,
      "macOS 26.7.1 (25G241)" },
};
enum { NVMTL_GL_RENDERERS = sizeof nvmtl_gl_renderers / sizeof nvmtl_gl_renderers[0] };
static const uint8_t nvmtl_gl_intel_then_nvidia[36] = {
    0x44, 0x01, 0, 0,  0, 0, 0, 0,  0, 0, 0x80, 0x42,  0, 0, 0x80, 0x41,  0, 0, 0, 0,
    0x40, 0x01, 0, 0,  0, 0, 0, 0,  0, 0, 0x80, 0x42,  0, 0, 0x80, 0x41 };

enum { NVMTL_GLC_SET = 0,        // bit 3 written now
       NVMTL_GLC_ALREADY,        // the word already has it (and everything else matches)
       NVMTL_GLC_NO_UUID,        // not a 64-bit image with LC_UUID and __TEXT
       NVMTL_GLC_UNKNOWN_BUILD,  // its UUID is not in the table
       NVMTL_GLC_OUTSIDE,        // the table address is not inside __TEXT
       NVMTL_GLC_BYTES_DIFFER,   // the 36 bytes there are not the two tables
       NVMTL_GLC_CODE_PAGE,      // the page holds instructions: it would lose execute permission
       NVMTL_GLC_PROTECT };      // vm_protect refused (kr says how)
static inline const char *nvmtl_gl_caps_text(int r)
{
    static const char *const t[] = { "set", "already set", "no UUID or __TEXT in the image", "renderer build not in the table",
        "table address outside __TEXT", "bytes at the table address differ", "the table shares a page with code", "vm_protect refused" };
    return r >= 0 && r <= NVMTL_GLC_PROTECT ? t[r] : "?";
}
// Where the loaded image mh keeps the "Intel" table, checked. *word is set for SET-able and ALREADY results only.
static inline int nvmtl_gl_caps_find(const struct mach_header_64 *mh, const nvmtl_gl_renderer *tab, size_t ntab,
                                     uint8_t **word, const nvmtl_gl_renderer **which)
{
    *word = NULL; if (which) *which = NULL;
    if (!mh || mh->magic != MH_MAGIC_64) return NVMTL_GLC_NO_UUID;
    const uint8_t *uuid = NULL; const struct segment_command_64 *text = NULL;
    const struct load_command *lc = (const struct load_command *)(mh + 1);
    for (uint32_t i = 0, used = 0; i < mh->ncmds && used + sizeof *lc <= mh->sizeofcmds; i++) {
        if (lc->cmdsize < sizeof *lc || lc->cmdsize > mh->sizeofcmds - used) break;
        if (lc->cmd == LC_UUID && lc->cmdsize >= sizeof(struct uuid_command)) uuid = ((const struct uuid_command *)lc)->uuid;
        if (lc->cmd == LC_SEGMENT_64 && lc->cmdsize >= sizeof(struct segment_command_64) &&
            !strncmp(((const struct segment_command_64 *)lc)->segname, "__TEXT", 16)) text = (const struct segment_command_64 *)lc;
        used += lc->cmdsize; lc = (const struct load_command *)((const uint8_t *)lc + lc->cmdsize);
    }
    if (!uuid || !text) return NVMTL_GLC_NO_UUID;
    const nvmtl_gl_renderer *r = NULL;
    for (size_t k = 0; k < ntab; k++) if (!memcmp(tab[k].uuid, uuid, 16)) r = &tab[k];
    if (!r) return NVMTL_GLC_UNKNOWN_BUILD;
    if (which) *which = r;
    if (r->intel < text->vmaddr || r->intel - text->vmaddr > text->vmsize ||
        text->vmsize - (r->intel - text->vmaddr) < sizeof nvmtl_gl_intel_then_nvidia) return NVMTL_GLC_OUTSIDE;
    uint8_t *p = (uint8_t *)(uintptr_t)mh + (r->intel - text->vmaddr);   // the header is the start of __TEXT
    if ((p[0] | 0x08) != (nvmtl_gl_intel_then_nvidia[0] | 0x08) ||
        memcmp(p + 1, nvmtl_gl_intel_then_nvidia + 1, sizeof nvmtl_gl_intel_then_nvidia - 1)) return NVMTL_GLC_BYTES_DIFFER;
    const uintptr_t page = (uintptr_t)p & ~((uintptr_t)vm_page_size - 1);
    const struct section_64 *s = (const struct section_64 *)(text + 1);
    for (uint32_t k = 0; k < text->nsects && (const uint8_t *)(s + 1) <= (const uint8_t *)text + text->cmdsize; k++, s++) {
        if (!(s->flags & (S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS)) || !s->size) continue;
        const uintptr_t a = (uintptr_t)mh + (uintptr_t)(s->addr - text->vmaddr);
        if (a < page + vm_page_size && a + s->size > page) return NVMTL_GLC_CODE_PAGE;
    }
    *word = p;
    return (p[0] & 0x08) ? NVMTL_GLC_ALREADY : NVMTL_GLC_SET;
}
// Sets bit 3 of the image's "Intel" capability word. The page is made a private writable copy, written, and left
// read-only: a copied page mapped executable is a code-signing violation in a process that enforces it, and
// vm_protect(VM_PROT_COPY) drops execute from the copy's maximum protection (xnu vm_map_protect).
static inline int nvmtl_gl_caps_apply(const struct mach_header_64 *mh, const nvmtl_gl_renderer *tab, size_t ntab,
                                      const nvmtl_gl_renderer **which, kern_return_t *kr)
{
    uint8_t *word = NULL; if (kr) *kr = KERN_SUCCESS;
    const int f = nvmtl_gl_caps_find(mh, tab, ntab, &word, which);
    if (f != NVMTL_GLC_SET) return f;
    const vm_address_t page = (vm_address_t)word & ~((vm_address_t)vm_page_size - 1);
    kern_return_t k = vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
    if (k != KERN_SUCCESS) { if (kr) *kr = k; return NVMTL_GLC_PROTECT; }
    word[0] |= 0x08;
    k = vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ);
    if (kr) *kr = k;   // a refusal here leaves the page writable; the bit is set either way
    return NVMTL_GLC_SET;
}
#endif
