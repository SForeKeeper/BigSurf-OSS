/* SPDX-License-Identifier: MIT
 * Bounded H264 equivalence, changing NV12, identical visible/padded dimensions.
 * CPU generation belongs only to this functional validation caller, not an
 * input pixel-copy fallback. cv-* modes use actual CoreVideo +64 IOSurfaces.
 */
#include "bva_ffmpeg.h"
#ifdef __APPLE__
#include "bva_iosurface.h"
#include <CoreVideo/CoreVideo.h>
#endif
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
static void noop(void *p) { (void)p; }
static int ready(void *p) { (void)p; return 0; }
static int describe(void *p, bva_layout *out) { *out = *(bva_layout *)p; return 0; }
static const bva_source_ops ops = {noop,ready,ready,describe,noop,noop};
#ifdef __APPLE__
static CVPixelBufferPoolRef cv_pool(void)
{
    int w = 1920, h = 1088, f = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    CFNumberRef wn = CFNumberCreate(NULL,kCFNumberIntType,&w);
    CFNumberRef hn = CFNumberCreate(NULL,kCFNumberIntType,&h);
    CFNumberRef fn = CFNumberCreate(NULL,kCFNumberIntType,&f);
    CFDictionaryRef empty = CFDictionaryCreate(NULL,NULL,NULL,0,&kCFTypeDictionaryKeyCallBacks,&kCFTypeDictionaryValueCallBacks);
    const void *keys[] = {kCVPixelBufferWidthKey,kCVPixelBufferHeightKey,kCVPixelBufferPixelFormatTypeKey,
        kCVPixelBufferIOSurfacePropertiesKey,kCVPixelBufferMetalCompatibilityKey};
    const void *values[] = {wn,hn,fn,empty,kCFBooleanTrue};
    CFDictionaryRef attrs = CFDictionaryCreate(NULL,keys,values,5,&kCFTypeDictionaryKeyCallBacks,&kCFTypeDictionaryValueCallBacks);
    CVPixelBufferPoolRef pool = NULL;
    if (CVPixelBufferPoolCreate(NULL,NULL,attrs,&pool) != kCVReturnSuccess) abort();
    CFRelease(attrs); CFRelease(empty); CFRelease(fn); CFRelease(hn); CFRelease(wn);
    return pool;
}
#endif
int main(int argc, char **argv)
{
    int corevideo = 0;
#ifdef __APPLE__
    corevideo = argc >= 5 && (!strcmp(argv[3],"cv-copied") || !strcmp(argv[3],"cv-imported"));
#else
    if (argc >= 4 && !strncmp(argv[3],"cv-",3)) {
        fputs("cv-* modes require Darwin CoreVideo IOSurfaces\n",stderr); return 1;
    }
#endif
    if ((argc != 5 && argc != 6) || (!corevideo && strcmp(argv[3],"copied") && strcmp(argv[3],"imported")) ||
        (strcmp(argv[4],"40") && strcmp(argv[4],"80"))) {
        fputs("usage: ffmpeg-generated device output.h264 copied|imported|cv-copied|cv-imported 40|80 [reference.nv12]\n",stderr); return 1;
    }
    FILE *reference = argc == 6 ? fopen(argv[5],"wbx") : NULL;
    if (argc == 6 && !reference) abort();
    bva_layout sources[160] = {0};
#ifdef __APPLE__
    bva_iosurface cv_sources[160] = {0};
    int producer_uses[160];
    CVPixelBufferRef pixels[160] = {0};
    CVPixelBufferPoolRef pool = corevideo ? cv_pool() : NULL;
#endif
    /* Four CoreVideo frames suffice for source-address/PSNR acceptance; the
     * existing 160-frame rate-control fixture keeps its original duration. */
    unsigned frames = corevideo ? 4 : 160;
    const char *lp_env = getenv("BVA_LOW_POWER");
    int mbps = atoi(argv[4]);
    bva_encoder *e = NULL;
    if (lp_env && *lp_env) {
        int lp = !strcmp(lp_env, "0") ? 0 : !strcmp(lp_env, "1") ? 1 : -1;
        if (lp < 0) {
            fprintf(stderr, "#781 invalid BVA_LOW_POWER=%s (expected 0 or 1)\n", lp_env);
            return 1;
        }
        e = bva_encoder_open(argv[1], argv[2], mbps, lp);
    } else {
        /* Try low-power encode first; Lunar Lake iHD exposes only VAEntrypointEncSlice
         * (low_power = 0), so fall back cleanly when VAEntrypointEncSliceLP fails. */
        bva_encoder_config cfg = {
            .device = argv[1], .output = argv[2], .mbps = mbps, .low_power = 1, .async_depth = 1,
        };
        if (bva_encoder_create(&e, &cfg) < 0)
            e = bva_encoder_open(argv[1], argv[2], mbps, 0);
    }
    const size_t page = (size_t)sysconf(_SC_PAGESIZE), ysize = 1920 * 1088;
    const size_t bytes = ((ysize * 3 / 2 + page - 1) / page) * page;
    for (unsigned n=0;n<frames;++n) {
        uint8_t *y, *uv;
        size_t pitch = 1920;
#ifdef __APPLE__
        if (corevideo) {
            if (CVPixelBufferPoolCreatePixelBuffer(NULL,pool,&pixels[n]) != kCVReturnSuccess ||
                CVPixelBufferLockBaseAddress(pixels[n],0) != kCVReturnSuccess) abort();
            IOSurfaceRef surface = CVPixelBufferGetIOSurface(pixels[n]);
            cv_sources[n] = (bva_iosurface){surface,ready,NULL};
            y = CVPixelBufferGetBaseAddressOfPlane(pixels[n],0);
            uv = CVPixelBufferGetBaseAddressOfPlane(pixels[n],1);
            pitch = CVPixelBufferGetBytesPerRowOfPlane(pixels[n],0);
            uintptr_t base = (uintptr_t)IOSurfaceGetBaseAddress(surface);
            size_t yo = (uintptr_t)y - base, uvo = (uintptr_t)uv - base;
            if (yo != 64 || pitch != 1920 || CVPixelBufferGetBytesPerRowOfPlane(pixels[n],1) != pitch ||
                uvo - yo != pitch * 1088) abort();
            fprintf(stderr,"#777 CoreVideo frame=%u visible=1920x1080 backing=1920x1088 pitch=%zu offsets=%zu,%zu alloc=%zu\n",
                n,pitch,yo,uvo,IOSurfaceGetAllocSize(surface));
        } else
#endif
        {
            void *data = NULL;
            if (posix_memalign(&data,page,bytes)) abort();
            memset(data,0,bytes);
            y = data; uv = y + ysize;
            sources[n]=(bva_layout){.base=(uintptr_t)data,.size=bytes,.page_size=page,
                .fourcc=VA_FOURCC_NV12,.width=1920,.height=1088,.planes=2,
                .pitch={1920,1920},.offset={0,ysize}};
        }
        for (unsigned row=0;row<1088;++row)
            for (unsigned col=0;col<1920;++col) y[row*pitch+col] = 16 + ((col/8+row/8+n*3)%220);
        for (unsigned row=0;row<544;++row)
            for (unsigned col=0;col<1920;col+=2) { uv[row*pitch+col]=64+(n%128); uv[row*pitch+col+1]=192-(n%128); }
        /* Validation-only reference export, not an encoder input pixel copy.
         * Only visible rows are written; padded backing remains 1088 rows. */
        if (reference) {
            for (unsigned row=0;row<1080;++row)
                if (fwrite(y+row*pitch,1,1920,reference) != 1920) abort();
            for (unsigned row=0;row<540;++row)
                if (fwrite(uv+row*pitch,1,1920,reference) != 1920) abort();
        }
#ifdef __APPLE__
        if (corevideo) {
            if (CVPixelBufferUnlockBaseAddress(pixels[n],0) != kCVReturnSuccess) abort();
            producer_uses[n] = IOSurfaceGetUseCount(cv_sources[n].surface);
            bva_encoder_nv12(e,&bva_iosurface_ops,&cv_sources[n],!strcmp(argv[3],"cv-copied"));
        } else
#endif
        bva_encoder_nv12(e,&ops,&sources[n],!strcmp(argv[3],"copied"));
    }
    bva_encoder_close(e); /* AVFrame refs drain before sources/pixels are released. */
    for (unsigned n=0;n<frames;++n) {
#ifdef __APPLE__
        if (corevideo) {
            /* The pixel buffer still owns its producer reference, so the
             * pre-import use count is the expected count after VA drains. */
            int uses = IOSurfaceGetUseCount(cv_sources[n].surface);
            fprintf(stderr, "CoreVideo frame=%u producer_uses=%d uses_after_close=%d\n",
                    n, producer_uses[n], uses);
            if (uses != producer_uses[n]) return 1;
            CVPixelBufferRelease(pixels[n]);
        } else
#endif
        free((void *)sources[n].base);
    }
#ifdef __APPLE__
    if (pool) CVPixelBufferPoolRelease(pool);
#endif
    if (reference) {
        if (fclose(reference)) abort();
        fprintf(stderr,"#777 validation_reference frames=%u visible=1920x1080 format=nv12 (CPU export only; not encoder input copies)\n",frames);
    }
    return 0;
}
