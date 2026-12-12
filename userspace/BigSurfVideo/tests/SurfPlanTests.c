// #441 Video V5: the copy plan (vt/bsv_surfplan.c) against CoreVideo's own IOSurface layouts. For each format and
// picture size of the clip set (and odd sizes, the cropped clips' windows, 4K), a pool buffer is made with the
// attributes the decoder gives VideoToolbox (vt/bsv_dec_vt.c pool_for); the plan's regions are applied with the
// addressing rule of vkCmdCopyImageToBuffer (texel (x, y) of the region lands at bufferOffset + (y * bufferRowLength
// + x) * texel size) from a synthetic picture into a copy of the surface, and the result must equal the window written
// sample by sample at CoreVideo's plane addresses, every other byte of the allocation untouched. Then layouts CoreVideo
// or a client-made pool can hand over that one copy cannot take must be refused, so the decoder falls back.
#include "../vt/bsv_surfplan.h"

#include <CoreVideo/CoreVideo.h>
#include <IOSurface/IOSurfaceRef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static CVPixelBufferRef make(OSType pf, int w, int h)
{
    CFNumberRef npf = CFNumberCreate(NULL, kCFNumberSInt32Type, &pf), nw = CFNumberCreate(NULL, kCFNumberIntType, &w),
                nh = CFNumberCreate(NULL, kCFNumberIntType, &h);
    CFDictionaryRef ios = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    const void *k[] = { kCVPixelBufferPixelFormatTypeKey, kCVPixelBufferWidthKey, kCVPixelBufferHeightKey, kCVPixelBufferIOSurfacePropertiesKey,
                        kCVPixelBufferMetalCompatibilityKey };
    const void *v[] = { npf, nw, nh, ios, kCFBooleanTrue };
    CFDictionaryRef a = CFDictionaryCreate(NULL, k, v, 5, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CVPixelBufferPoolRef pool = NULL; CVPixelBufferRef pb = NULL;
    if (!CVPixelBufferPoolCreate(NULL, NULL, a, &pool)) CVPixelBufferPoolCreatePixelBuffer(NULL, pool, &pb);
    if (pool) CVPixelBufferPoolRelease(pool);
    CFRelease(a); CFRelease(ios); CFRelease(npf); CFRelease(nw); CFRelease(nh);
    return pb;
}

// A synthetic picture: plane 0 img_w x img_h samples, plane 1 ((img_w+1)/2) x ((img_h+1)/2) Cb,Cr pairs, bps bytes a
// sample, rows packed.
static uint8_t sample(int plane, int x, int y, int b) { return (uint8_t)(plane * 97 + x * 31 + y * 17 + b * 7 + ((x * y) >> 3)); }

static void one(OSType pf, int img_w, int img_h, int x0, int y0, int w, int h)
{
    const int ten = pf == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange, bps = ten ? 2 : 1;
    const char *name = ten ? "x420" : "420v";
    CVPixelBufferRef pb = make(pf, w, h);
    CHECK(pb, "%s %dx%d: no pool buffer", name, w, h);
    if (!pb) return;
    CVPixelBufferLockBaseAddress(pb, 0);
    const size_t align = 4096;   // ANV's minImportedHostPointerAlignment (anv_physical_device.c: 4096)
    bsv_surf_layout l;
    CHECK(!bsv_surf_layout_of(pb, align, &l), "%s %dx%d: no layout", name, w, h);
    bsv_surf_plan p;
    const char *why = bsv_surf_plan_make(&l, align, ten, x0, y0, w, h, img_w, img_h, &p);
    CHECK(!why, "%s %dx%d at %d,%d of %dx%d: refused (%s)", name, w, h, x0, y0, img_w, img_h, why ? why : "");
    if (why) { CVPixelBufferUnlockBaseAddress(pb, 0); CVPixelBufferRelease(pb); return; }
    IOSurfaceRef s = CVPixelBufferGetIOSurface(pb);
    uint8_t *base = IOSurfaceGetBaseAddress(s);
    CHECK(p.map_len % align == 0 && p.map_len >= l.alloc && p.map_len - l.alloc < align, "%s %dx%d: map_len %llu alloc %zu", name, w, h,
          (unsigned long long)p.map_len, l.alloc);
    // Reference: the window written at CoreVideo's plane addresses.
    uint8_t *ref = malloc(p.map_len), *got = malloc(p.map_len);
    memset(ref, 0xA5, p.map_len); memset(got, 0xA5, p.map_len);
    for (int pl = 0; pl < 2; pl++) {
        const uint8_t *pa = CVPixelBufferGetBaseAddressOfPlane(pb, (size_t)pl);
        const size_t row = CVPixelBufferGetBytesPerRowOfPlane(pb, (size_t)pl), off = (size_t)(pa - base);
        const int pw = pl ? (w + 1) / 2 : w, ph = pl ? (h + 1) / 2 : h, px = pl ? x0 / 2 : x0, py = pl ? y0 / 2 : y0, comps = pl ? 2 : 1;
        for (int r = 0; r < ph; r++)
            for (int x = 0; x < pw * comps * bps; x++) {
                const int sx = px * comps * bps + x;
                ref[off + (size_t)r * row + (size_t)x] = sample(pl, sx / bps, py + r, sx % bps);
            }
    }
    // The plan through vkCmdCopyImageToBuffer's addressing.
    int inside = 1;
    for (int pl = 0; pl < 2; pl++) {
        const bsv_plane_copy *c = &p.p[pl];
        const int texel = bps * (pl ? 2 : 1);
        const int plane_w = pl ? (img_w + 1) / 2 : img_w, plane_h = pl ? (img_h + 1) / 2 : img_h;
        inside &= (int)(c->x + c->w) <= plane_w && (int)(c->y + c->h) <= plane_h && c->row_texels >= c->w;
        for (uint32_t r = 0; r < c->h; r++)
            for (uint32_t x = 0; x < c->w; x++)
                for (int b = 0; b < texel; b++) {
                    const uint64_t at = c->offset + ((uint64_t)r * c->row_texels + x) * (uint64_t)texel + (uint64_t)b;
                    if (at >= l.alloc) { inside = 0; continue; }
                    const int sx = (int)(c->x + x) * texel + b;
                    got[at] = sample(pl, sx / bps, (int)(c->y + r), sx % bps);
                }
    }
    CHECK(inside, "%s %dx%d at %d,%d: a region leaves the picture or the allocation", name, w, h, x0, y0);
    CHECK(!memcmp(ref, got, p.map_len), "%s %dx%d at %d,%d: the copy differs from CoreVideo's layout", name, w, h, x0, y0);
    free(ref); free(got);

    // Layouts one copy cannot take: each is refused.
    bsv_surf_layout m;
    m = l; m.misalign = 64;            CHECK(bsv_surf_plan_make(&m, align, ten, x0, y0, w, h, img_w, img_h, &p), "%s: base off the alignment taken", name);
    m = l; m.planes = 1;               CHECK(bsv_surf_plan_make(&m, align, ten, x0, y0, w, h, img_w, img_h, &p), "%s: one plane taken", name);
    m = l; m.off[1] += 1;              CHECK(bsv_surf_plan_make(&m, align, ten, x0, y0, w, h, img_w, img_h, &p), "%s: odd plane 1 offset taken", name);
    m = l; m.row[0] = (size_t)w * bps - (ten ? 2 : 1);
                                       CHECK(bsv_surf_plan_make(&m, align, ten, x0, y0, w, h, img_w, img_h, &p), "%s: row shorter than the window taken", name);
    if (ten) { m = l; m.row[0] += 1;   CHECK(bsv_surf_plan_make(&m, align, ten, x0, y0, w, h, img_w, img_h, &p), "x420: row not whole texels taken"); }
    m = l; m.alloc = l.off[1] + l.row[1] * ((size_t)(h + 1) / 2 - 1) + (size_t)((w + 1) / 2) * 2 * (size_t)bps - 1;   // last chroma byte
                                       CHECK(bsv_surf_plan_make(&m, align, ten, x0, y0, w, h, img_w, img_h, &p), "%s: rows past the allocation taken", name);
    m = l; m.off[1] = l.off[0] + l.row[0];
                                       CHECK(h == 1 || bsv_surf_plan_make(&m, align, ten, x0, y0, w, h, img_w, img_h, &p), "%s: overlapping planes taken", name);
    m = l; m.height[0] = (size_t)h - 1;
                                       CHECK(bsv_surf_plan_make(&m, align, ten, x0, y0, w, h, img_w, img_h, &p), "%s: buffer smaller than the window taken", name);
    CHECK(bsv_surf_plan_make(&l, align, ten, x0 + 1, y0, w - 1, h, img_w, img_h, &p), "%s: odd window offset taken", name);
    CHECK(bsv_surf_plan_make(&l, align, ten, x0 + 2, y0, w, h, img_w, img_h, &p) || x0 + 2 + w <= img_w, "%s: window past the picture taken", name);
    CHECK(bsv_surf_plan_make(&l, 0, ten, x0, y0, w, h, img_w, img_h, &p), "%s: no import alignment taken", name);
    CVPixelBufferUnlockBaseAddress(pb, 0);
    CVPixelBufferRelease(pb);
}

int main(void)
{
    // Picture (coded) size, window offset and window size: the clips of tools/build-video.py (FATE, AOM, the
    // VideoToolbox-encoded B-frame clips), the two cropped clips (CONFWIN_A_Sony_1 412x236 at 2,2 of 416x240;
    // CVFC1_Sony_C 300x168 at 26,60), odd sizes and the wallpaper's 3840x2160.
    static const int sz[][6] = {
        { 176, 144, 0, 0, 176, 144 }, { 416, 240, 0, 0, 416, 240 }, { 352, 288, 0, 0, 352, 288 }, { 160, 90, 0, 0, 160, 90 },
        { 226, 226, 0, 0, 226, 226 }, { 640, 360, 0, 0, 640, 360 }, { 320, 240, 0, 0, 320, 240 },
        { 416, 240, 2, 2, 412, 236 }, { 352, 240, 26, 60, 300, 168 }, { 320, 176, 0, 4, 300, 168 },
        { 176, 144, 0, 0, 175, 143 }, { 176, 144, 2, 0, 173, 141 }, { 2, 2, 0, 0, 1, 1 }, { 3840, 2160, 0, 0, 3840, 2160 },
        { 1920, 1088, 0, 0, 1920, 1080 },
    };
    const OSType pfs[] = { kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange };
    for (size_t i = 0; i < sizeof sz / sizeof sz[0]; i++)
        for (int f = 0; f < 2; f++) one(pfs[f], sz[i][0], sz[i][1], sz[i][2], sz[i][3], sz[i][4], sz[i][5]);
    printf("SurfPlanTests: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
