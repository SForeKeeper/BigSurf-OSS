// #971 GL2b: nvmtl_gl_native.h, the plugin's part of drawing for Apple's GL-over-Metal renderer without its index
// rewrite. Runs the header's code: the quad index patterns, the capability-table write and its guards, the switch.
//
// Build and run (x86_64, so the real renderer's x86_64 slice loads):
//   xcrun clang -target x86_64-apple-macos14.4 -O1 -Wall -Wextra -Werror tests/GlNativeTests.c -o GlNativeTests && ./GlNativeTests
// Exits 0 when every check holds.
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include "../plugin/nvmtl_gl_native.h"

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAILED %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

// ---- quads: the picture the triangle lists make, against the picture GL defines ----
// A flat-shaded picture on integer pixel centres. Triangles follow Vulkan: a triangle list's provoking vertex is its
// first index in first-vertex mode and its third in last-vertex mode; fill is the top-left rule. The reference fills
// each GL quad as one convex polygon with the colour of GL's provoking vertex for the convention.
enum { W = 96, H = 64 };
typedef struct { int x, y; } pt;
static long edge(pt a, pt b, int x, int y) { return (long)(b.x - a.x) * (y - a.y) - (long)(b.y - a.y) * (x - a.x); }
static int top_left(pt a, pt b) { return (a.y == b.y && b.x < a.x) || b.y < a.y; }
// inside the convex polygon p[0..n) (either winding), top-left rule on its edges
static int inside(const pt *p, int n, int x, int y)
{
    long area = 0;
    for (int i = 1; i + 1 < n; i++) area += edge(p[0], p[i], p[i + 1].x, p[i + 1].y);
    if (!area) return 0;
    for (int i = 0; i < n; i++) {
        pt a = p[i], b = p[(i + 1) % n];
        if (area < 0) { pt t = a; a = b; b = t; }
        const long e = edge(a, b, x, y);
        if (e < 0 || (e == 0 && !top_left(a, b))) return 0;
    }
    return 1;
}
static void fill(uint32_t *img, const pt *p, int n, uint32_t colour)
{
    for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) if (inside(p, n, x * 2 + 1, y * 2 + 1)) img[y * W + x] = colour;
}
static void draw_tris(uint32_t *img, const pt *v, const uint32_t *colour, const uint32_t *idx, uint32_t n, int last)
{
    for (uint32_t i = 0; i + 2 < n; i += 3) {
        const pt t[3] = { v[idx[i]], v[idx[i + 1]], v[idx[i + 2]] };
        fill(img, t, 3, colour[idx[i + (last ? 2 : 0)]]);
    }
}
// Signed doubled area: the triangles must keep the quad's winding (culling and front-face state depend on it).
static long area2(pt a, pt b, pt c) { return edge(a, b, c.x, c.y); }

static void quads_case(int strip, int last)
{
    // Vertices in doubled coordinates: quads that are convex, not parallelograms, and share edges.
    enum { NQ = 5 };
    pt v[24]; uint32_t colour[24]; uint32_t nv = 0;
    if (!strip) {
        for (int q = 0; q < NQ; q++) {
            const int x0 = 8 + q * 36, x1 = x0 + 36;
            const pt c[4] = { { x0, 10 + q * 4 }, { x1, 6 + q * 2 }, { x1 + 4, 100 - q * 6 }, { x0 - 2, 90 + q * 4 } };
            for (int k = 0; k < 4; k++) { v[nv] = c[k]; colour[nv] = 0xff000000u | (uint32_t)(q * 4 + k + 1) * 0x010307u; nv++; }
        }
    } else {
        for (int k = 0; k < NQ + 1; k++) {   // strip order: bottom, top, bottom, top ...
            v[nv] = (pt){ 8 + k * 30, 100 - k * 4 }; colour[nv] = 0xff000000u | (uint32_t)(nv + 1) * 0x010307u; nv++;
            v[nv] = (pt){ 12 + k * 30, 8 + k * 6 }; colour[nv] = 0xff000000u | (uint32_t)(nv + 1) * 0x010307u; nv++;
        }
    }
    const uint32_t nq = nvmtl_quad_count(nv, strip);
    CHECK(nq == NQ);
    static uint32_t ref[W * H], got[W * H], got16[W * H], got32[W * H];
    memset(ref, 0, sizeof ref); memset(got, 0, sizeof got); memset(got16, 0, sizeof got16); memset(got32, 0, sizeof got32);
    for (uint32_t q = 0; q < nq; q++) {
        // GL 4.1 compatibility 2.19 (flatshading), with GL_QUADS_FOLLOW_PROVOKING_VERTEX_CONVENTION true:
        // independent quad i: first 4i-3, last 4i; quad strip quad i: first 2i-1, last 2i+2 (1-based).
        pt poly[4]; uint32_t pv;
        if (!strip) { for (int k = 0; k < 4; k++) poly[k] = v[q * 4 + k]; pv = q * 4 + (last ? 3 : 0); }
        else { poly[0] = v[q * 2]; poly[1] = v[q * 2 + 1]; poly[2] = v[q * 2 + 3]; poly[3] = v[q * 2 + 2]; pv = q * 2 + (last ? 3 : 0); }
        fill(ref, poly, 4, colour[pv]);
    }
    // the pattern of a draw without indices
    uint32_t idx[NQ * 6];
    nvmtl_quad_pattern(idx, 0, nq, strip, last);
    draw_tris(got, v, colour, idx, nq * 6, last);
    CHECK(!memcmp(ref, got, sizeof ref));
    for (uint32_t q = 0; q < nq; q++) {
        const pt *a = &v[q * nvmtl_quad_step(strip)];
        const long quad = strip ? area2(a[0], a[1], a[3]) + area2(a[0], a[3], a[2]) : area2(a[0], a[1], a[2]) + area2(a[0], a[2], a[3]);
        for (int t = 0; t < 2; t++) {
            const uint32_t *i3 = &idx[q * 6 + t * 3];
            const long tri = area2(v[i3[0]], v[i3[1]], v[i3[2]]);
            CHECK(tri != 0 && (tri > 0) == (quad > 0));
        }
    }
    // a pattern that starts at a later quad is the same pattern
    uint32_t tail[6]; nvmtl_quad_pattern(tail, 3, 1, strip, last);
    CHECK(!memcmp(tail, idx + 18, sizeof tail));
    // an indexed draw: the same vertices reached through an index buffer in another order
    uint32_t perm[24]; pt pv2[24]; uint32_t pc[24];
    for (uint32_t i = 0; i < nv; i++) perm[i] = (i * 7 + 3) % nv;   // 7 is coprime with 20 and 12
    for (uint32_t i = 0; i < nv; i++) { pv2[perm[i]] = v[i]; pc[perm[i]] = colour[i]; }
    uint16_t in16[24], out16[NQ * 6]; uint32_t out32[NQ * 6], wide[NQ * 6];
    for (uint32_t i = 0; i < nv; i++) in16[i] = (uint16_t)perm[i];
    nvmtl_quad_convert(out16, in16, nq, strip, last, 2);
    for (uint32_t i = 0; i < nq * 6; i++) wide[i] = out16[i];
    draw_tris(got16, pv2, pc, wide, nq * 6, last);
    CHECK(!memcmp(ref, got16, sizeof ref));
    nvmtl_quad_convert(out32, perm, nq, strip, last, 4);
    draw_tris(got32, pv2, pc, out32, nq * 6, last);
    CHECK(!memcmp(ref, got32, sizeof ref));
    unsigned painted = 0; for (int i = 0; i < W * H; i++) painted += ref[i] != 0;
    CHECK(painted > 1000);
}
static void case_quads(void)
{
    for (int strip = 0; strip < 2; strip++) for (int last = 0; last < 2; last++) quads_case(strip, last);
    CHECK(nvmtl_quad_count(0, 0) == 0 && nvmtl_quad_count(3, 0) == 0 && nvmtl_quad_count(4, 0) == 1 && nvmtl_quad_count(11, 0) == 2);
    CHECK(nvmtl_quad_count(3, 1) == 0 && nvmtl_quad_count(4, 1) == 1 && nvmtl_quad_count(5, 1) == 1 && nvmtl_quad_count(6, 1) == 2);
    CHECK(nvmtl_quad_count(~0ull, 0) == 0x0fffffffu);   // 6 indices a quad never wrap 32 bits
    // the renderer's modes: 1 is GL's last vertex; 0 (first, or indices it rotated itself) and 2 (a fan under the first
    // convention) are Vulkan's first-vertex mode
    CHECK(nvmtl_gl_provoking_last(1) && !nvmtl_gl_provoking_last(0) && !nvmtl_gl_provoking_last(2) && !nvmtl_gl_provoking_last(~0ull));
}

// ---- the capability table write ----
// A double of a loaded image: a header with LC_UUID and __TEXT (one code section, one data section) at the start of
// a private mapping, and the two tables at the listed address.
enum { IMAGE = 0x60000 };
static struct mach_header_64 *image_new(const uint8_t uuid[16], uint64_t code_addr, uint64_t code_size)
{
    mach_vm_address_t at = 0;
    if (mach_vm_allocate(mach_task_self(), &at, IMAGE, VM_FLAGS_ANYWHERE) != KERN_SUCCESS) return NULL;
    struct mach_header_64 *mh = (struct mach_header_64 *)(uintptr_t)at;
    struct uuid_command *u = (struct uuid_command *)(mh + 1);
    struct segment_command_64 *t = (struct segment_command_64 *)(u + 1);
    struct section_64 *s = (struct section_64 *)(t + 1);
    *mh = (struct mach_header_64){ MH_MAGIC_64, CPU_TYPE_X86_64, 3, MH_BUNDLE, 2,
                                   sizeof *u + sizeof *t + 2 * sizeof *s, 0, 0 };
    u->cmd = LC_UUID; u->cmdsize = sizeof *u; memcpy(u->uuid, uuid, 16);
    t->cmd = LC_SEGMENT_64; t->cmdsize = sizeof *t + 2 * sizeof *s; strcpy(t->segname, "__TEXT");
    t->vmaddr = 0; t->vmsize = IMAGE; t->nsects = 2;
    strcpy(s[0].sectname, "__text"); strcpy(s[0].segname, "__TEXT"); s[0].addr = code_addr; s[0].size = code_size;
    s[0].flags = S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS;
    strcpy(s[1].sectname, "__const"); strcpy(s[1].segname, "__TEXT"); s[1].addr = 0x5bd20; s[1].size = 0x1000;
    return mh;
}
static void image_free(struct mach_header_64 *mh) { mach_vm_deallocate(mach_task_self(), (mach_vm_address_t)(uintptr_t)mh, IMAGE); }
static vm_prot_t prot_at(const void *p)
{
    mach_vm_address_t a = (mach_vm_address_t)(uintptr_t)p; mach_vm_size_t sz = 0; mach_port_t obj = MACH_PORT_NULL;
    vm_region_basic_info_data_64_t info; mach_msg_type_number_t n = VM_REGION_BASIC_INFO_COUNT_64;
    if (mach_vm_region(mach_task_self(), &a, &sz, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &n, &obj) != KERN_SUCCESS) return 0;
    return a <= (mach_vm_address_t)(uintptr_t)p ? info.protection : 0;
}
static void case_caps(void)
{
    const nvmtl_gl_renderer *known = &nvmtl_gl_renderers[0];
    const nvmtl_gl_renderer *which = NULL; kern_return_t kr = -1;
    {   // the listed build: bit 3 of the first word and nothing else; the page ends read-only
        struct mach_header_64 *mh = image_new(known->uuid, 0x1000, 0x50000);
        CHECK(mh != NULL); if (!mh) return;
        uint8_t *tab = (uint8_t *)mh + known->intel;
        memset(tab - 64, 0xa5, 64 + sizeof nvmtl_gl_intel_then_nvidia + 64);
        memcpy(tab, nvmtl_gl_intel_then_nvidia, sizeof nvmtl_gl_intel_then_nvidia);
        vm_protect(mach_task_self(), (vm_address_t)mh, IMAGE, FALSE, VM_PROT_READ | VM_PROT_EXECUTE);   // as __TEXT is mapped
        CHECK(nvmtl_gl_caps_apply(mh, nvmtl_gl_renderers, NVMTL_GL_RENDERERS, &which, &kr) == NVMTL_GLC_SET);
        CHECK(which == known && kr == KERN_SUCCESS);
        uint32_t word; memcpy(&word, tab, 4);
        CHECK(word == 0x14c);
        CHECK(!memcmp(tab + 4, nvmtl_gl_intel_then_nvidia + 4, sizeof nvmtl_gl_intel_then_nvidia - 4));   // NVIDIA's word stays 0x140
        int same = 1; for (int i = 1; i <= 64; i++) same &= tab[-i] == 0xa5 && tab[sizeof nvmtl_gl_intel_then_nvidia + i - 1] == 0xa5;
        CHECK(same);
        CHECK(prot_at(tab) == VM_PROT_READ);
        CHECK(prot_at((uint8_t *)mh + 0x2000) == (VM_PROT_READ | VM_PROT_EXECUTE));   // other pages keep their protection
        // asked again (a second device in the process): nothing to do
        CHECK(nvmtl_gl_caps_apply(mh, nvmtl_gl_renderers, NVMTL_GL_RENDERERS, &which, &kr) == NVMTL_GLC_ALREADY);
        memcpy(&word, tab, 4); CHECK(word == 0x14c);
        image_free(mh);
    }
    {   // another build of the renderer (an OS update): the same bytes at the same place are left alone
        uint8_t other[16]; memcpy(other, known->uuid, 16); other[15] ^= 1;
        struct mach_header_64 *mh = image_new(other, 0x1000, 0x50000);
        CHECK(mh != NULL); if (!mh) return;
        uint8_t *tab = (uint8_t *)mh + known->intel;
        memcpy(tab, nvmtl_gl_intel_then_nvidia, sizeof nvmtl_gl_intel_then_nvidia);
        CHECK(nvmtl_gl_caps_apply(mh, nvmtl_gl_renderers, NVMTL_GL_RENDERERS, &which, &kr) == NVMTL_GLC_UNKNOWN_BUILD);
        CHECK(which == NULL && !memcmp(tab, nvmtl_gl_intel_then_nvidia, sizeof nvmtl_gl_intel_then_nvidia));
        image_free(mh);
    }
    {   // the listed build with other bytes there: left alone, whichever byte differs
        for (unsigned at = 0; at < sizeof nvmtl_gl_intel_then_nvidia; at += 5) {
            struct mach_header_64 *mh = image_new(known->uuid, 0x1000, 0x50000);
            CHECK(mh != NULL); if (!mh) return;
            uint8_t *tab = (uint8_t *)mh + known->intel, before[sizeof nvmtl_gl_intel_then_nvidia];
            memcpy(tab, nvmtl_gl_intel_then_nvidia, sizeof nvmtl_gl_intel_then_nvidia);
            tab[at] ^= at ? 0x08 : 0x10;   // byte 0 with bit 3 alone is "already set"; any other change is a difference
            memcpy(before, tab, sizeof before);
            CHECK(nvmtl_gl_caps_apply(mh, nvmtl_gl_renderers, NVMTL_GL_RENDERERS, &which, &kr) == NVMTL_GLC_BYTES_DIFFER);
            CHECK(!memcmp(tab, before, sizeof before));
            image_free(mh);
        }
    }
    {   // code in the table's page: the write would take execute permission from it, so it is refused
        struct mach_header_64 *mh = image_new(known->uuid, 0x1000, 0x5b000);   // __text ends inside the table's page
        CHECK(mh != NULL); if (!mh) return;
        uint8_t *tab = (uint8_t *)mh + known->intel;
        memcpy(tab, nvmtl_gl_intel_then_nvidia, sizeof nvmtl_gl_intel_then_nvidia);
        CHECK(nvmtl_gl_caps_apply(mh, nvmtl_gl_renderers, NVMTL_GL_RENDERERS, &which, &kr) == NVMTL_GLC_CODE_PAGE);
        CHECK(tab[0] == 0x44);
        image_free(mh);
    }
    {   // not an image, and a table address past __TEXT
        uint8_t junk[256] = { 0 };
        CHECK(nvmtl_gl_caps_apply((const struct mach_header_64 *)(const void *)junk, nvmtl_gl_renderers, NVMTL_GL_RENDERERS, &which, &kr) == NVMTL_GLC_NO_UUID);
        CHECK(nvmtl_gl_caps_apply(NULL, nvmtl_gl_renderers, NVMTL_GL_RENDERERS, &which, &kr) == NVMTL_GLC_NO_UUID);
        const nvmtl_gl_renderer far = { { 1, 2, 3 }, IMAGE - 8, "double" };
        struct mach_header_64 *mh = image_new(far.uuid, 0x1000, 0x1000);
        CHECK(mh != NULL); if (!mh) return;
        CHECK(nvmtl_gl_caps_apply(mh, &far, 1, &which, &kr) == NVMTL_GLC_OUTSIDE);
        image_free(mh);
    }
    {   // the renderer installed on this machine, loaded as a GL application loads it. A build the table lists gets the
        // bit; any other build (this Mac's) is recognised as unknown and its tables are not touched.
        void *h = dlopen("/System/Library/Extensions/AppleMetalOpenGLRenderer.bundle/Contents/MacOS/AppleMetalOpenGLRenderer", RTLD_NOW | RTLD_LOCAL);
        Dl_info di; void *sym = h ? dlsym(h, "gldGetString") : NULL; if (h && !sym) sym = dlsym(h, "gldGetVersion");
        if (h && sym && dladdr(sym, &di) && di.dli_fbase) {
            const int r = nvmtl_gl_caps_apply((const struct mach_header_64 *)di.dli_fbase, nvmtl_gl_renderers, NVMTL_GL_RENDERERS, &which, &kr);
            fprintf(stderr, "caps: this machine's renderer: %s%s%s\n", nvmtl_gl_caps_text(r), which ? ", " : "", which ? which->build : "");
            CHECK(r == NVMTL_GLC_SET || r == NVMTL_GLC_ALREADY || r == NVMTL_GLC_UNKNOWN_BUILD);
            CHECK((r == NVMTL_GLC_UNKNOWN_BUILD) == (which == NULL));
        } else fprintf(stderr, "caps: this machine's renderer was not loaded (%s) - checked on doubles only\n", h ? "no exported symbol found" : dlerror());
    }
}

static void case_switch(void)
{
    CHECK(nvmtl_gl_native_decide(NULL, NULL) == NVMTL_GLN_ALL);
    CHECK(nvmtl_gl_native_decide("-v keepsyms=1", NULL) == NVMTL_GLN_ALL);
    CHECK(nvmtl_gl_native_decide("-v bigsurf-gl-native=0 keepsyms=1", NULL) == 0);
    CHECK(nvmtl_gl_native_decide("bigsurf-gl-native=1", NULL) == NVMTL_GLN_PROVOKING);
    CHECK(nvmtl_gl_native_decide("bigsurf-gl-native=2", NULL) == NVMTL_GLN_PRIMS);
    CHECK(nvmtl_gl_native_decide("bigsurf-gl-native=0", "3") == NVMTL_GLN_ALL);      // the environment wins
    CHECK(nvmtl_gl_native_decide("bigsurf-gl-native=3", "0") == 0);
    CHECK(nvmtl_gl_native_decide("xbigsurf-gl-native=0", NULL) == NVMTL_GLN_ALL);    // a whole token only
    CHECK(nvmtl_gl_native_decide("bigsurf-gl-native=7", NULL) == NVMTL_GLN_ALL);     // malformed: as if absent
    CHECK(nvmtl_gl_native_decide("bigsurf-gl-native=01", NULL) == NVMTL_GLN_ALL);
}

int main(void)
{
    case_quads(); case_caps(); case_switch();
    fprintf(stderr, "GlNativeTests: %s\n", failures ? "FAILED" : "ok");
    return failures ? 1 : 0;
}
