/* SPDX-License-Identifier: MIT */
// Production functions extracted by tools/test-va-nv12-offset.py; metadata-only host test.
#include <cassert>
#include <unistd.h>
#include <cstdio>
extern "C" {
#include "bva_input.h"
#include "bva_iosurface.h"
}
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <GmmLib/inc/GmmLib.h>
#include <CoreVideo/CoreVideo.h>
#include <IOSurface/IOSurface.h>
#define DDI_FUNC_ENTER
#define DDI_CHK_NULL(p,s,r) if(!(p)) return r
#define DDI_CHK_CONDITION(p,s,r) if(p) return r
#define DDI_ASSERTMESSAGE(...)
#define MOS_ALIGN_CEIL(v,a) (((v)+(a)-1)/(a)*(a))
enum { Media_Format_NV12,Media_Format_YV12,Media_Format_I420,Media_Format_IYUV,Media_Format_P010,Media_Format_P012,Media_Format_P016,Media_Format_NV21 };
enum { TILING_NONE,TILING_Y,TILING_X };
struct Desc {uint32_t uiPlanes,uiSize,uiOffsets[3];};
struct Surface {Desc *pSurfDesc; int format;};
using PDDI_MEDIA_SURFACE=Surface*;
struct MEDIA_SURFACE_ALLOCATE_PARAM {uint32_t pitch,width,cpTag; int format,tileFormat;};
struct MediaLibvaUtilNext {
 static GMM_RESOURCE_FORMAT ConvertMediaFmtToGmmFmt(int) {return GMM_FORMAT_NV12;}
 static VAStatus GenerateGmmParamsForNoneCompressionExternalSurface(GMM_RESCREATE_CUSTOM_PARAMS&,MEDIA_SURFACE_ALLOCATE_PARAM&,PDDI_MEDIA_SURFACE);
};
#include "builder.inc"
#include "plane_offsets.inc"
using MOS_STATUS=int;
using MOS_STREAM_HANDLE=void*;
using MOS_RESOURCE_MMC_MODE=int;
using MOS_TILE_MODE_GMM=int;
struct Resource {GMM_RESOURCE_INFO *pGmmResInfo; int Format; bool bUncompressedWriteNeeded;};
using MOS_RESOURCE_HANDLE=Resource*;
struct Off {uint64_t BaseOffset,XOffset,YOffset;};
struct Plane {uint64_t iSurfaceOffset,iXOffset,iYOffset,iLockSurfaceOffset;};
struct MosResourceInfo {
 uint64_t dwWidth,dwHeight,dwPitch,dwSize,dwDepth,dwLockPitch,dwQPitch,dwOffset,MipTailStartLOD,YoffsetForUplane,YoffsetForVplane;
 bool bCompressible,bIsCompressed,bGMMTileEnabled;
 int CompressionMode,TileModeGMM,TileType,Format;
 struct {struct {Off Y,U,V;} YUV;} RenderOffset;
 struct {struct {uint64_t Y,U,V;} YUV;} LockOffset;
 Plane YPlaneOffset,UPlaneOffset,VPlaneOffset;
};
#define MOS_STATUS_SUCCESS 0
#define MOS_STATUS_INVALID_PARAMETER 1
#define MOS_OS_FUNCTION_ENTER
#define MOS_UNUSED(x) (void)(x)
#define MOS_OS_CHK_NULL_RETURN(x) if(!(x)) return 1
#define GFX_ULONG_CAST(x) ((uint32_t)(x))
#define MOS_MAX(a,b) std::max<uint32_t>(a,b)
#define MEDIA_IS_SKU(a,b) false
#define MOS_MMC_DISABLED 0
#define MOS_MMC_MC 1
#define MOS_OS_ASSERTMESSAGE(...)
enum { MOS_TILE_YF,MOS_TILE_YS,MOS_TILE_Y,MOS_TILE_X,MOS_TILE_LINEAR };
struct MosUtilities {static void MosZeroMemory(void *p,size_t n){memset(p,0,n);}};
struct MosInterface {
 static void *GetSkuTable(void*) {return nullptr;}
 static MOS_STATUS GetResourceInfo(MOS_STREAM_HANDLE,MOS_RESOURCE_HANDLE,MosResourceInfo&);
};
#include "resource.inc"

static GMM_CLIENT_CONTEXT *client;
static unsigned imports, destroys;
static uint32_t expectedWidth, expectedHeight;
static VAStatus failCreate;
extern "C" VAStatus vaCreateSurfaces(VADisplay, unsigned format, unsigned w, unsigned h,
    VASurfaceID *id, unsigned count, VASurfaceAttrib *attrs, unsigned nattrs)
{
    assert(format == VA_RT_FORMAT_YUV420 && count == 1 && nattrs == 3);
    assert(w == expectedWidth && h == expectedHeight);
    auto *d = (VASurfaceAttribExternalBuffers *)attrs[2].value.value.p;
    assert(d->offsets[0] == 64 && d->pitches[0] == d->pitches[1]);
    assert(d->buffers[0] % 4096 == 0);
    Desc desc = {d->num_planes, d->data_size, {d->offsets[0], d->offsets[1], d->offsets[1]}};
    Surface surface = {&desc, Media_Format_NV12};
    MEDIA_SURFACE_ALLOCATE_PARAM params = {d->pitches[0], w, 0, Media_Format_NV12, TILING_NONE};
    GMM_RESCREATE_CUSTOM_PARAMS custom = {};
    custom.Usage = GMM_RESOURCE_USAGE_STAGING;
    custom.Flags.Info.Cacheable = 1;
    assert(MediaLibvaUtilNext::GenerateGmmParamsForNoneCompressionExternalSurface(custom, params, &surface) == VA_STATUS_SUCCESS);
    auto *gmm = client->CreateCustomResInfoObject(&custom);
    assert(gmm);
    ApplyExternalNv12PlaneOffsets(gmm, params, &surface);
    Resource resource = {gmm, Media_Format_NV12, false};
    MosResourceInfo details = {};
    assert(MosInterface::GetResourceInfo(nullptr, &resource, details) == MOS_STATUS_SUCCESS);
    // VDENC_PIPE_BUF_ADDR_STATE passes dwOffset as its raw source address;
    // VDENC_SRC_SURFACE_STATE passes the relative integral chroma rows.
    assert(details.dwOffset == 64);
    assert(details.RenderOffset.YUV.U.BaseOffset == d->offsets[1]);
    // NV12 has a single interleaved UV plane, queried as GMM_PLANE_U.
    assert(details.YoffsetForUplane == (d->offsets[1] - 64) / d->pitches[0]);
    assert(details.YoffsetForUplane == h);
    assert(details.dwOffset + details.YoffsetForUplane * details.dwPitch == d->offsets[1]);
    printf("CoreVideo %ux%u pitch=%u offsets=%u,%u rawBase=%llu uvRows=%llu\n", w, h,
        d->pitches[0], d->offsets[0], d->offsets[1], (unsigned long long)details.dwOffset,
        (unsigned long long)details.YoffsetForUplane);
    client->DestroyResInfoObject(gmm);
    ++imports;
    if (failCreate) return failCreate;
    *id = 42;
    return VA_STATUS_SUCCESS;
}
extern "C" VAStatus vaSyncSurface(VADisplay, VASurfaceID id)
{ assert(id == 42); return VA_STATUS_SUCCESS; }
extern "C" VAStatus vaDestroySurfaces(VADisplay, VASurfaceID *id, int n)
{ assert(n == 1 && *id == 42); ++destroys; return VA_STATUS_SUCCESS; }
static int ready(void *) { return 0; }
int main()
{
    // Linear uncompressed metadata only; zero tables are not hardware SKU data.
    SKU_FEATURE_TABLE sku = {}; WA_TABLE wa = {}; GT_SYSTEM_INFO gt = {};
    GMM_INIT_IN_ARGS in = {}; GMM_INIT_OUT_ARGS out = {};
    in.Platform.eProductFamily = IGFX_LUNARLAKE;
    in.Platform.eRenderCoreFamily = in.Platform.eDisplayCoreFamily = IGFX_XE2_LPG_CORE;
    in.pSkuTable = &sku; in.pWaTable = &wa; in.pGtSysInfo = &gt; in.ClientType = (GMM_CLIENT)3;
    assert(InitializeGmm(&in, &out) == GMM_SUCCESS);
    client = out.pGmmClientContext;
    for (auto dim : {std::pair<int,int>{128,64}, {1920,1080}, {1920,1088}}) {
        int w = dim.first, h = dim.second, format = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
        CFNumberRef wn = CFNumberCreate(nullptr, kCFNumberIntType, &w);
        CFNumberRef hn = CFNumberCreate(nullptr, kCFNumberIntType, &h);
        CFNumberRef fn = CFNumberCreate(nullptr, kCFNumberIntType, &format);
        CFDictionaryRef empty = CFDictionaryCreate(nullptr, nullptr, nullptr, 0,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        const void *keys[] = {kCVPixelBufferWidthKey,kCVPixelBufferHeightKey,
            kCVPixelBufferPixelFormatTypeKey,kCVPixelBufferIOSurfacePropertiesKey,kCVPixelBufferMetalCompatibilityKey};
        const void *values[] = {wn,hn,fn,empty,kCFBooleanTrue};
        CFDictionaryRef attrs = CFDictionaryCreate(nullptr,keys,values,5,
            &kCFTypeDictionaryKeyCallBacks,&kCFTypeDictionaryValueCallBacks);
        CVPixelBufferPoolRef pool = nullptr; CVPixelBufferRef pixels = nullptr;
        assert(CVPixelBufferPoolCreate(nullptr,nullptr,attrs,&pool) == kCVReturnSuccess);
        assert(CVPixelBufferPoolCreatePixelBuffer(nullptr,pool,&pixels) == kCVReturnSuccess);
        IOSurfaceRef surface = CVPixelBufferGetIOSurface(pixels); assert(surface);
        expectedWidth = w; expectedHeight = h;
        bva_iosurface source = {surface, ready, nullptr}; bva_input input = {};
        int producerUses = IOSurfaceGetUseCount(surface);
        assert(bva_input_open(&input,nullptr,&bva_iosurface_ops,&source) == BVA_OK);
        assert(IOSurfaceGetUseCount(surface) == producerUses + 1);
        // The input owns the IOSurface even after producer/pool references drain.
        CVPixelBufferRelease(pixels); CVPixelBufferPoolRelease(pool);
        assert(IOSurfaceGetUseCount(surface) == 1);
        assert(bva_input_close(&input) == BVA_OK);
        CFRelease(attrs); CFRelease(empty); CFRelease(fn); CFRelease(hn); CFRelease(wn);
    }
    assert(imports == 3 && destroys == 3);
    GmmAdapterDestroy(&out);
    puts("Nv12OffsetTests: actual production builder + post-create fix + GMM + MOS, real CoreVideo ownership passed");
}
