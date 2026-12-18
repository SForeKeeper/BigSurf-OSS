// #629: the actual patched iHD functions are compiled below, not a cache model.
// Doubles implement BO mapping/fence ownership and synchronous byte copies only.
#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <type_traits>
#include <vector>

using VAStatus = int;
using MOS_STATUS = int;
using MOS_BUFMGR = int;
using MOS_TILE_TYPE = int;
constexpr int VA_STATUS_SUCCESS=0, VA_STATUS_ERROR_UNKNOWN=1, VA_STATUS_ERROR_INVALID_SURFACE=2,
 VA_STATUS_ERROR_INVALID_BUFFER=3, VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT=4, VA_STATUS_ERROR_INVALID_CONTEXT=5,
 MOS_STATUS_SUCCESS=0, DEVICE_TYPE_XE=1, DEVICE_TYPE_I915=2, TILING_NONE=0,
 Media_Format_RGBP=1, Media_Format_P016=2, Media_Format_Buffer=3, Media_Format_CPU=4,
 MOS_LOCKFLAG_READONLY=1, MOS_LOCKFLAG_WRITEONLY=2, MOS_LOCKFLAG_NO_SWIZZLE=4,
 RESOURCE_2D=2, GMM_PLANE_U=0, GMM_PLANE_V=1, MCPY_METHOD_BALANCE=0;
#define DDI_FUNC_ENTER
#define DDI_CHK_NULL(p, msg, result) do { if (!(p)) return result; } while (0)
#define DDI_VERBOSEMESSAGE(...)
#define DDI_NORMALMESSAGE(...)
#define DDI_ASSERTMESSAGE(...)
#define MOS_Delete(p) delete (p)
#define MOS_NewArray(t, n) new (std::nothrow) t[n]
#define MOS_DeleteArray(p) delete[] (p)
#define MOS_FreeMemory(p) std::free(p)
#define MEDIA_IS_SKU(p, f) ((p)->f)
struct Sku { bool FtrUseSwSwizzling=false, FtrLocalMemory=false; };
struct Gmm {
 int format=3, type=1, width=64, height=1, pitch=64, size=64;
 std::array<int,2> x{7,11}, y{13,17};
 int GetResourceFormat(){return format;} int GetResourceType(){return type;}
 int GetBaseWidth(){return width;} int GetBaseHeight(){return height;}
 int GetRenderPitch(){return pitch;} int GetSizeSurface(){return size;}
 int GetPlanarXOffset(int p){return x[p];} int GetPlanarYOffset(int p){return y[p];}
 void OverrideSurfaceFormat(int v){format=v;} void OverrideSurfaceType(int v){type=v;}
 void OverrideBaseWidth(int v){width=v;} void OverrideBaseHeight(int v){height=v;}
 void OverridePitch(int v){pitch=v;} void OverridePlanarXOffset(int p,int v){x[p]=v;}
 void OverridePlanarYOffset(int p,int v){y[p]=v;}
 std::array<int,9> shape(){return {format,type,width,height,pitch,x[0],y[0],x[1],y[1]};}
};
static int allocs, frees, mappings, maps, unmaps, waits, readWaits, copies, swCopies, liveGmm;
static bool failAlloc, failMap, failFactory, failWrapper;
static int failCopy;
struct GmmClient { void DestroyResInfoObject(Gmm *g){ assert(g); --liveGmm; delete g; } };
static Gmm *newGmm(){ ++liveGmm; return new Gmm; }
struct Bo {
 std::vector<uint8_t> bytes=std::vector<uint8_t>(64);
 void *virt=nullptr; size_t size=64; int mapCount=0; bool mapped=false, pending=false, reading=false, shadow=false;
};
// mos_bo_map_xe: every map waits for the last write; a write map also waits for GPU readers.
static int mos_bo_map(Bo *b, int write){
 ++maps;
 if (b->pending) { ++waits; b->pending=false; }
 if (write && b->reading) { ++readWaits; b->reading=false; }
 if (failMap && b->shadow) { failMap=false; return -1; }
 if (!b->mapped) { b->mapped=true; ++mappings; }
 ++b->mapCount; b->virt=b->bytes.data(); return 0;
}
static void mos_bo_unmap(Bo *b){
 ++unmaps;
 if (b->shadow) assert(b->mapCount>0);
 if (b->mapCount>0) --b->mapCount;
 if (!b->mapCount) b->virt=nullptr;
}
static void mos_bo_unmap_gtt(Bo *b){mos_bo_unmap(b);}
static void mos_bo_unreference(Bo *b){
 if (!b) return;
 assert(b->mapCount==0);
 if (b->pending) {++waits; b->pending=false;}
 if (b->shadow) ++frees;
 delete b;
}
struct OsContextSpecificNext {int type=DEVICE_TYPE_XE; int GetDeviceType(){return type;}};
struct Context {
 void *m_osDeviceContext=nullptr; MOS_BUFMGR *pDrmBufMgr=nullptr; GmmClient *pGmmClientContext=nullptr;
 Sku SkuTable; bool bIsAtomSOC=false;
 struct Aux {void UnmapResource(Gmm *,Bo *){}} *m_auxTableMgr=nullptr;
 int fd=0, iDeviceId=0, WaTable=0, m_gtSystemInfo=0, platform=0,
 pMediaMemDecompState=0, pfnMemoryDecompress=0, pfnMediaMemoryCopy=0, pfnMediaMemoryCopy2D=0,
 m_userSettingPtr=0;
 int *pGtSystemInfo=&m_gtSystemInfo;
 void *pMediaCopyState=nullptr;
};
struct DDI_MEDIA_BUFFER {
 Context *pMediaCtx=nullptr; Gmm *pGmmResourceInfo=nullptr; Bo *bo=nullptr;
 bool bUseSysGfxMem=false,bMapped=false; int iSize=0,format=Media_Format_Buffer;
 uint8_t *pData=nullptr;
};
using PDDI_MEDIA_BUFFER=DDI_MEDIA_BUFFER*;
struct DDI_MEDIA_SURFACE {
 Context *pMediaCtx=nullptr; Gmm *pGmmResourceInfo=nullptr; Bo *bo=nullptr;
 DDI_MEDIA_BUFFER *pShadowBuffer=nullptr; uint8_t *pSystemShadow=nullptr,*pData=nullptr;
 bool bMapped=false; int iRefCount=0,TileType=1,format=0, iWidth=1280,iRealHeight=720,iPitch=1280,
 data_size=0; uint32_t uiMapFlag=0; void *pSurfDesc=nullptr;
};
template<typename T> static T *makeObject(){
 if constexpr (std::is_same_v<T,DDI_MEDIA_BUFFER>) { if(failWrapper){failWrapper=false;return nullptr;} }
 return new (std::nothrow) T;
}
#define MOS_New(t) makeObject<t>()
namespace MosUtilities { static int MosAtomicIncrement(int *p){return ++*p;} }
struct MOS_RESOURCE { Gmm *pGmmResInfo=nullptr; Bo *bo=nullptr; int Format=0; };
struct PERF_DATA {};
using PDDI_MEDIA_CONTEXT=Context*;
struct MOS_CONTEXT {
 MOS_BUFMGR *bufmgr=nullptr; int fd=0,iDeviceId=0; Sku m_skuTable;
 int m_waTable=0,m_gtSystemInfo=0,m_platform=0;
 int *ppMediaMemDecompState=nullptr;
 int pfnMemoryDecompress=0,pfnMediaMemoryCopy=0,pfnMediaMemoryCopy2D=0;
 PERF_DATA *pPerfData=nullptr; Context::Aux *m_auxTableMgr=nullptr; GmmClient *pGmmClientContext=nullptr;
 void *m_osDeviceContext=nullptr; int m_userSettingPtr=0;
};
struct MediaLibvaCommonNext {
 static void MediaBufferToMosResource(DDI_MEDIA_BUFFER *b,MOS_RESOURCE *r){r->pGmmResInfo=b->pGmmResourceInfo;r->bo=b->bo;}
 static void MediaSurfaceToMosResource(DDI_MEDIA_SURFACE *s,MOS_RESOURCE *r){r->pGmmResInfo=s->pGmmResourceInfo;r->bo=s->bo;r->Format=s->format;}
};
struct MediaCopyBaseState {
 int SurfaceCopy(MOS_RESOURCE *s,MOS_RESOURCE *t,int){
  ++copies;
  // A retained shadow's generic metadata must be made planar for each copy.
  assert(s->pGmmResInfo->type==RESOURCE_2D && t->pGmmResInfo->type==RESOURCE_2D);
  if(failCopy && --failCopy==0) return -1;
  t->bo->bytes=s->bo->bytes; t->bo->pending=true; s->bo->reading=true; return 0;
 }
};
struct McpyDeviceNext {static void *CreateFactory(MOS_CONTEXT *){
 static MediaCopyBaseState state; return failFactory ? nullptr : &state;
}};
struct MediaLibvaUtilNext {
 static void FreeSurface(DDI_MEDIA_SURFACE *); static void FreeBuffer(DDI_MEDIA_BUFFER *);
 static void *LockSurface(DDI_MEDIA_SURFACE *,uint32_t);
 static void *LockSurfaceInternal(DDI_MEDIA_SURFACE *,uint32_t);
 static void UnlockSurface(DDI_MEDIA_SURFACE *);
 static int CreateShadowResource(DDI_MEDIA_SURFACE *);
 static int SwizzleSurfaceByHW(DDI_MEDIA_SURFACE *,bool=false);
 static int SwizzleSurface(Context *,Gmm *,void *src,int,uint8_t *dst,bool back){
  ++swCopies; if(back) std::memcpy(src,dst,64);else std::memcpy(dst,src,64); return 0;
 }
 static int AllocateBuffer(int,int size,DDI_MEDIA_BUFFER *b,MOS_BUFMGR *,bool){
  b->pGmmResourceInfo=newGmm();
  if(failAlloc){failAlloc=false;return VA_STATUS_ERROR_UNKNOWN;}
  b->bo=new Bo;b->bo->shadow=true;b->iSize=size;++allocs;return 0;
 }
 static void UnlockBuffer(DDI_MEDIA_BUFFER *){assert(false);}
};
constexpr uint32_t VA_MAPBUFFER_FLAG_READ=1, VA_MAPBUFFER_FLAG_WRITE=2;
struct MediaLibvaInterfaceNext { static uint32_t MapBuffer2LockFlags(uint32_t); };
#include "shadow_cache_production.inc"

struct Fixture {
 OsContextSpecificNext device; GmmClient client; Context ctx; DDI_MEDIA_SURFACE s;
 Fixture(){
  ctx.m_osDeviceContext=&device;ctx.pGmmClientContext=&client;s.pMediaCtx=&ctx;
  s.pGmmResourceInfo=newGmm();s.pGmmResourceInfo->type=RESOURCE_2D;
  s.pGmmResourceInfo->format=8;s.pGmmResourceInfo->width=1280;
  s.pGmmResourceInfo->height=720;s.pGmmResourceInfo->pitch=1280;s.bo=new Bo;
 }
 ~Fixture(){if(s.bo) MediaLibvaUtilNext::FreeSurface(&s);}
 void destroy(){MediaLibvaUtilNext::FreeSurface(&s);s.bo=nullptr;}
 uint8_t *lock(uint32_t flag=MOS_LOCKFLAG_READONLY|MOS_LOCKFLAG_WRITEONLY){
  return static_cast<uint8_t*>(MediaLibvaUtilNext::LockSurface(&s,flag));
 }
 void unlock(){MediaLibvaUtilNext::UnlockSurface(&s);}
};
static void reset(){
 assert(liveGmm==0);allocs=frees=mappings=maps=unmaps=waits=readWaits=copies=swCopies=0;
 failAlloc=failMap=failFactory=failWrapper=false;failCopy=0;
}
int main(){
 // Repeated uploads: initial content is copied in, CPU writes copy back, then
 // a GPU-side change appears at the next lock. Same BO and CPU map are reused.
 reset();{
  Fixture f; Bo *cached=nullptr;
  for(int i=1;i<=20;i++){
   std::fill(f.s.bo->bytes.begin(),f.s.bo->bytes.end(),uint8_t(i));
   auto p=f.lock();assert(p && p[0]==i && p[63]==i);
   if(!cached) cached=f.s.pShadowBuffer->bo;
   assert(cached==f.s.pShadowBuffer->bo && cached->mapCount==1 && !cached->pending);
   assert((f.s.pShadowBuffer->pGmmResourceInfo->shape()==Gmm{}.shape()));
   std::memset(p,i+40,64);f.unlock();
   assert(f.s.bo->bytes[0]==i+40 && cached->mapCount==0);
   assert((f.s.pShadowBuffer->pGmmResourceInfo->shape()==Gmm{}.shape()));
  }
  assert(allocs==1 && mappings==1 && maps==20 && copies==40 && waits>=20);
  f.destroy();assert(frees==1);
 }
 // #780: vaMapBuffer2 passes the caller's access; DEFAULT (0) keeps vaMapBuffer's read-write lock.
 assert(MediaLibvaInterfaceNext::MapBuffer2LockFlags(0)==(MOS_LOCKFLAG_READONLY|MOS_LOCKFLAG_WRITEONLY));
 assert(MediaLibvaInterfaceNext::MapBuffer2LockFlags(VA_MAPBUFFER_FLAG_WRITE)==MOS_LOCKFLAG_WRITEONLY);
 assert(MediaLibvaInterfaceNext::MapBuffer2LockFlags(VA_MAPBUFFER_FLAG_READ)==MOS_LOCKFLAG_READONLY);
 assert(MediaLibvaInterfaceNext::MapBuffer2LockFlags(VA_MAPBUFFER_FLAG_READ|VA_MAPBUFFER_FLAG_WRITE)==
  (MOS_LOCKFLAG_READONLY|MOS_LOCKFLAG_WRITEONLY));
 // #780: a write-only upload lock does not copy the tiled surface out; each unlock still copies the
 // CPU writes back, and the next write map waits for that copy-back to finish reading the shadow.
 reset();{
  Fixture f;
  for(int i=1;i<=20;i++){
   std::fill(f.s.bo->bytes.begin(),f.s.bo->bytes.end(),uint8_t(200));
   auto p=f.lock(MOS_LOCKFLAG_WRITEONLY);assert(p);
   assert(copies==i-1 && readWaits==i-1);
   std::memset(p,i,64);f.unlock();
   assert(copies==i && f.s.bo->bytes[0]==i && f.s.bo->bytes[63]==i);
  }
  assert(allocs==1 && mappings==1 && maps==20 && swCopies==0);
  f.destroy();assert(frees==1);
 }
 // Decode's read-only shared path still refreshes the shadow, waits for the
 // copy, and preserves both copy directions. Destroying while locked balances it.
 reset();{
  Fixture f;f.s.bo->bytes[0]=77;auto p=f.lock(MOS_LOCKFLAG_READONLY);
  assert(p[0]==77);f.destroy();assert(copies==2 && frees==1);
 }
 // Nested locks retain one mapping and only the final unlock copies back.
 reset();{
  Fixture f;auto p=f.lock();assert(f.lock()==p && maps==1);
  f.unlock();assert(f.s.bMapped && copies==1);f.unlock();assert(copies==2);
 }
 // Destroying a multiply locked surface must drain the final mapping as well.
 reset();{
  Fixture f;assert(f.lock());assert(f.lock());f.destroy();assert(frees==1 && copies==2);
 }
 // Metadata is restored even when a hardware submission fails.
 reset();{
  Fixture f;assert(f.lock());const auto shape=f.s.pShadowBuffer->pGmmResourceInfo->shape();
  failCopy=1;assert(MediaLibvaUtilNext::SwizzleSurfaceByHW(&f.s)!=VA_STATUS_SUCCESS);
  assert(f.s.pShadowBuffer->pGmmResourceInfo->shape()==shape);f.unlock();
 }
 // A failed copy-back discards instead of retaining an uncertain shadow.
 reset();{
  Fixture f;assert(f.lock());failCopy=1;f.unlock();
  assert(!f.s.pShadowBuffer && frees==1);assert(f.lock());f.unlock();assert(allocs==2);
 }
 // Hardware wrapper/allocation/copy/map/factory failures all reach software
 // fallback without leaving a hardware shadow, then recover on the next lock.
 for(int which=0;which<5;which++){
  reset();{
   Fixture f;
   if(which==0)failWrapper=true;if(which==1)failAlloc=true;
   if(which==2)failCopy=1;if(which==3)failMap=true;if(which==4)failFactory=true;
   auto p=f.lock();assert(p && !f.s.pShadowBuffer && swCopies==1);
   f.unlock();assert(swCopies==2);failFactory=false;
   assert(f.lock());assert(f.s.pShadowBuffer);f.unlock();
  }
 }
 // I915 preserves existing allocate/free behavior; forced SW and linear paths
 // do not acquire a retained hardware shadow.
 reset();{
  Fixture f;f.device.type=DEVICE_TYPE_I915;
  for(int i=0;i<2;i++){assert(f.lock());f.unlock();assert(!f.s.pShadowBuffer);}
  assert(allocs==2 && frees==2 && mappings==2);
 }
 reset();{
  Fixture f;f.ctx.SkuTable.FtrUseSwSwizzling=true;
  assert(f.lock());f.unlock();assert(allocs==0 && swCopies==2);
 }
 reset();{
  Fixture f;f.s.TileType=TILING_NONE;assert(f.lock());f.unlock();assert(allocs==0 && copies==0);
 }
 reset();{
  Fixture f;f.s.iPitch=1279;assert(f.lock());f.unlock();assert(allocs==0 && swCopies==2);
 }
 assert(liveGmm==0);std::puts("ShadowCacheTests: production lifecycle, contents, fences, metadata and failure paths pass");
}
