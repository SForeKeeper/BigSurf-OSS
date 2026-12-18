/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */

#pragma once
#include "nvmtl_framepacing.h"
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
#include "nvmtl_vk.h"
#include "nvmtl_dirty_rect.h"
#include "nvmtl_samples.h"

static inline NSMutableData *nvmtl_fc_storage(NSUInteger count) {
    const NSUInteger stride = 2 * sizeof(uint32_t) + sizeof(void *) + 16;
    if (!count || count > NSUIntegerMax / stride) return nil;
    return [NSMutableData dataWithLength:count * stride];
}
@class BigSurfMTLHeap;
#ifndef NVMTL_FS_ENTRY_KINDS
#define NVMTL_FS_ENTRY_KINDS 8   // NVMTLDevice.m's plugin entry kinds (NVMTL_EK_N, asserted there)
#endif
#ifndef NVMTL_FS_DRAW_N
#define NVMTL_FS_DRAW_N 9         // NVMTLDevice.m's draw counters (BS_DT_COUNT, asserted there)
#endif
@interface BigSurfMTLBuffer : NSObject <MTLBuffer> { @public nvk_buffer _b; MTLStorageMode _storage; BigSurfMTLHeap *_heap; NSUInteger _heapOffset;
    // Non-null only on the copied newBufferWithBytesNoCopy: fallback; drives per-submit memcpy sync,
    // NVMTL_EARLY_E9_RESOURCE, and NonVolatile setPurgeableState:.
    void *_hostPtr; size_t _hostLen;
    // Deallocator block and exact caller range from newBufferWithBytesNoCopy:, armed only after backing creation
    // succeeds and read in -dealloc after _b and _shadow are retired and zeroed (#783).
    id _hostDealloc; void *_hostDeallocPtr; NSUInteger _hostDeallocLen;
    BigSurfMTLHeap *_subHeap; NSUInteger _subCharge; BOOL _aliased;
    nvk_buffer _shadow; int _syncOut; int _zshadow;
    NSUInteger _dirtyLo, _dirtyHi; } @end
#include <sched.h>
static inline void nvmtl_buf_settle(BigSurfMTLBuffer *b) {
    if (!__atomic_load_n(&b->_zshadow, __ATOMIC_ACQUIRE)) return;
    int owed = 1;
    if (__atomic_compare_exchange_n(&b->_zshadow, &owed, 2, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        if (b->_shadow.map) memset(b->_shadow.map, 0, b->_shadow.size);
        __atomic_store_n(&b->_zshadow, 0, __ATOMIC_RELEASE); return; }
    while (__atomic_load_n(&b->_zshadow, __ATOMIC_ACQUIRE) == 2) sched_yield();
}
static inline void *nvmtl_buf_cpu(BigSurfMTLBuffer *b) { nvmtl_buf_settle(b); return b->_shadow.map ? b->_shadow.map : b->_b.map; }
@interface BigSurfMTLTexture : NSObject <MTLTexture> {
  @public nvk_image _i; nvk_queue *_q; IOSurfaceRef _surf; MTLPixelFormat _fmt; NSUInteger _plane;
  BigSurfMTLHeap *_heap; NSUInteger _heapOffset;
  BigSurfMTLHeap *_subHeap; NSUInteger _subCharge;
  BOOL _aliased;
  BigSurfMTLTexture *_parent;
  void *_sampledDepthView;
  void *_ownView;
  uint32_t _mips;
  BigSurfMTLTexture *_viewParent;
  uint32_t _viewType, _viewSlices, _relativeLevel, _relativeSlice;
  uint32_t _baseSlice, _baseLevel;
  uint32_t _surfSeed, _surfGen; BOOL _surfSynced, _surfOwned;
  nvk_buffer _vramBuf; BOOL _vramOn;
  nvk_buffer _hostBuf; BOOL _hostOn; BOOL _hostRO; /* #676: the pages are mapped read-only: bound read-only, never written */ BOOL _surfMapRO; /* #676: a private image of a surface this process maps read-only: never published by CPU writes */
  BOOL _stex;
  uint64_t _resid;
  NSUInteger _usage;
  BigSurfMTLBuffer *_backBuf; NSUInteger _backOff, _backBPR;
}
- (nvk_image *)nvi;
- (void *)nvview;
- (void *)nvsampleview;
- (void)nvmtlSurfaceIn;
- (BOOL)nvmtlSurfaceOut;
- (BOOL)nvmtlSurfaceOut:(nvmtl_rect)dirty;   // reads back `dirty` only, once the surface holds a full readback
@end
@interface BigSurfMTLFunction : NSObject <MTLFunction> { @public NSData *_spirv; NSString *_fname; NSString *_stage; NSString *_air; NSDictionary *_fc; NSArray *_embedded; unsigned char _bcHash[32]; BOOL _bcHashed;
  NSDictionary *_refl; NSDictionary *_airNames; NSArray *_arguments;
  id _lib; id _fcv; NSString *_specName; BOOL _needsLink;
  BOOL _tessHeld;   /* #218: a post-tessellation vertex function a nir route holds back until a pipeline is made from it */
  NSData *_rc; /* nvmtl_recipe_constant[] of _fc with Metal data types, for a recipe; nil when unknown */
  NSString *_refusal; /* #891: the translator refused this entry when it was made (no module); pipelines report it */ } @end
// #891: Metal returns a function for every name a library holds; a back-end failure is reported by the pipeline made
// from it. The translator's refusal of fn when it was made, or nil (also for an object that is not ours).
NSString *nvmtl_function_refusal(id fn);
NSDictionary *nvmtl_function_reflection(BigSurfMTLFunction *function);
// #105 N6.3 shader route seam (NVMTLShaderRoute.m; nvmtl_shader_route.h). Under spirv each returns the old result.
int nvmtl_shader_route(void);
const char *nvmtl_shader_route_text(void);
NSData *nvmtl_shader_module(id lib, NSString *name, NSString *stage, NSString *ll, NSData *air, NSDictionary *constants,
                            const uint32_t *idx, const uint32_t *sz, const uint8_t *const *pay, size_t n, NSData *rc,
                            BOOL specialized, NSString **why);
NSData *nvmtl_route_spirv_module(BigSurfMTLFunction *fn, NSString **why);
int nvmtl_route_render(BigSurfMTLFunction *__strong *vf, BigSurfMTLFunction *__strong *ff, int noFrag, NSError **err);
int nvmtl_route_render_retry(BigSurfMTLFunction *__strong *vf, BigSurfMTLFunction *__strong *ff, int noFrag);
BigSurfMTLFunction *nvmtl_route_link_stage(BigSurfMTLFunction *fn, NSArray *cands, int *overridden, NSString **why);
// A linked function of a NIR-route link: the symbol the caller's references use, its entry name, AIR bitcode and library.
@interface NVMTLRouteLinked : NSObject { @public NSString *_symbol, *_function; NSData *_bitcode; id _lib; } @end
// #218 / #362: under a nir route a post-tessellation vertex function is held back (no module, no refusal, no fallback)
// until a pipeline is made from it: nvmtl_route_tess_hold says whether newFunctionWithName holds entry `name`;
// nvmtl_route_tess_pipeline, at render pipeline creation, refuses it under nir (one counted refusal per pipeline) and
// under nir-fallback swaps in the function made again on the old path (SPIR-V, counted there). 0 to go on.
BOOL nvmtl_route_tess_hold(NSString *ll, NSString *name, NSString *stage);
int nvmtl_route_tess_pipeline(BigSurfMTLFunction *__strong *vf, NSError **err);
void nvmtl_route_link_override(BigSurfMTLFunction *fn, BigSurfMTLFunction *spirv, int hit);   // #619
void nvmtl_route_override_init(void);   // #619: reads the override list once, under a nir route (+load)
NSData *nvmtl_library_bitcode(id lib, NSString *name);   // a library entry's or visible function's AIR bitcode
void nvmtl_route_link_twin(BigSurfMTLFunction *fn, BigSurfMTLFunction *spirv);
void nvmtl_route_link_why(BigSurfMTLFunction *spirv, NSString *why);
NSData *nvmtl_route_link(BigSurfMTLFunction *vf, BigSurfMTLFunction *ff, int *failed);
NSData *nvmtl_route_bound_fragment(BigSurfMTLFunction *vf, BigSurfMTLFunction *ff, nvk_bound_render *bound);
int nvmtl_route_has_index1(NSData *blob);
int nvmtl_route_compute(BigSurfMTLFunction *__strong *f, nvk_pipeline *p, NSError **err);
id nvmtl_route_compute_variant(BigSurfMTLFunction *fn, NSDictionary *samplers, NSDictionary *tgLen, NSString **why);
int nvmtl_route_sampler_stages(BigSurfMTLFunction *vf, NSDictionary *vS, BigSurfMTLFunction *ff, NSDictionary *fS, int spirv,
                               NSData **v, NSData **f, NSString **why);
NSArray<NSArray *> *nvmtl_route_static_samplers(BigSurfMTLFunction *fn);
BOOL nvmtl_route_declared(NSData *blob, uint64_t decl[2][8]);
// #105 N6.5: a pipeline built under a nir route, counted by the kind of module it runs (call only under nir routes).
// #105 N4: and listed by its entries (vertex nil for a kernel, other: the fragment or kernel entry) and whether it is
// a pixel-sampler variant (pixel, or inside nvmtl_route_pixel_scope(1) on this thread).
void nvmtl_route_count_pipeline(int compute, NSData *module, NSString *vertex, NSString *other, int pixel);
void nvmtl_route_pixel_scope(int on);
NSDictionary *nvmtl_air_names(BigSurfMTLFunction *function);
uint64_t nvmtl_resid_for_texture(id t);
void nvmtl_resid_texture_gone(uint64_t token);
uint64_t nvmtl_resid_for_sampler(id s);
// #128 X5/X6g: one log line the first time a (role, pixel format, IOSurface FourCC) combination is used in the process.
void nvmtl_format_first_use(const char *role, MTLPixelFormat f, IOSurfaceRef surf, uint32_t vkfmt, const char *route);
@interface BigSurfMTLType : NSObject { @public MTLDataType _dataType; } @end
@interface BigSurfMTLVertexAttribute : NSObject { @public NSString *_name; NSUInteger _index; MTLDataType _dataType; } @end
@interface BigSurfMTLTextureReferenceType : BigSurfMTLType { @public MTLDataType _texDataType; MTLTextureType _texType; MTLBindingAccess _access; BOOL _depth; } @end
@interface BigSurfMTLStructType : BigSurfMTLType { @public NSArray *_members; } @end
@interface BigSurfMTLPointerType : BigSurfMTLType { @public MTLDataType _elem; MTLBindingAccess _access; NSUInteger _align, _size; BOOL _isArgBuf; BigSurfMTLStructType *_elemStruct; } @end
@interface BigSurfMTLStructMember : NSObject { @public NSString *_name; NSUInteger _offset; MTLDataType _dataType; NSUInteger _argIndex;
  BigSurfMTLStructType *_struct; BigSurfMTLTextureReferenceType *_texRef; BigSurfMTLPointerType *_ptr; } @end
@interface BigSurfMTLArgument : NSObject { @public NSString *_name; MTLArgumentType _type; MTLBindingAccess _access; NSUInteger _index; BOOL _active;
  NSUInteger _arrayLength, _bufAlign, _bufSize; MTLDataType _bufDataType; BigSurfMTLStructType *_bufStruct; BigSurfMTLPointerType *_bufPtr;
  MTLTextureType _texType; MTLDataType _texDataType; BOOL _depth; } @end
@interface BigSurfMTLRenderPipelineReflection : NSObject { @public NSArray *_v, *_f, *_o, *_m; } @end
@interface BigSurfMTLComputePipelineReflection : NSObject { @public NSArray *_a; } @end
NSArray<BigSurfMTLArgument *> *nvmtl_arguments_for_function(BigSurfMTLFunction *fn);
BigSurfMTLArgument *nvmtl_argument_for_buffer(BigSurfMTLFunction *fn, NSUInteger index);
id nvmtl_render_reflection(MTLRenderPipelineDescriptor *d);
id nvmtl_compute_reflection(id<MTLFunction> fn);
id<MTLFunction> nvmtl_link_kernel(MTLComputePipelineDescriptor *d, NSError **err);
id<MTLFunction> nvmtl_link_stage(id<MTLFunction> k, MTLLinkedFunctions *lf, NSArray *dylibs, NSError **err);
void nvmtl_render_keep_linked(id ps, id<MTLFunction> vf, id<MTLFunction> ff);
void nvmtl_note_compile_dylibs(id lib, NSArray *libraries);
id nvmtl_new_dylib(id<MTLLibrary> lib, NSError **err);
id nvmtl_new_dylib_url(NSURL *url, NSError **err);
id nvmtl_new_binary_archive(MTLBinaryArchiveDescriptor *d, NSError **err);
NSString *nvmtl_archive_refusal(NSArray *archives, NSString *key);
NSString *nvmtl_archive_key_compute(id<MTLFunction> f);
NSString *nvmtl_archive_key_render(MTLRenderPipelineDescriptor *d);
static inline uint32_t nvmtl_vk_layers_for_desc(uint32_t t, uint32_t n, uint32_t depth) { return t == 7 ? (depth ? depth : 1u) : nvmtl_vk_layers_for_type(t, n); }

@interface BigSurfMTLArgumentEncoder : NSObject <MTLArgumentEncoder> {
  @public NSArray<NSDictionary *> *_fields; NSDictionary *_fieldByIndex;
  int64_t *_offAt; NSUInteger _offN;
  BigSurfMTLBuffer *_dst; NSUInteger _dstOffset; NSString *_label;
  NSUInteger _airSize, _airAlign;
} @end
extern id gNVMTLMainDevice;
@interface BigSurfMTLLibrary : NSObject <MTLLibrary> { @public NSDictionary<NSString *, NSData *> *_fns; NSMutableDictionary<NSString *, NSData *> *_compiledFns; NSDictionary<NSString *, NSString *> *_stages, *_airs; NSArray<NSString *> *_externs;
    NSMutableDictionary<NSString *, NSDictionary *> *_fcIndices;   // R2-W: named-constant index map per function, from _airs
  NSData *_raw; id _appleTwin; BOOL _twinTried; NSString *_rawPath; } @end
@interface BigSurfMTLRenderPipelineState : NSObject <MTLRenderPipelineState> { @public nvk_pipeline _p;
  nvk_bound_render *_boundRender;
  NSString *_vname, *_fname, *_blend, *_vdesc; MTLRenderPipelineDescriptor *_descriptor; NSMutableDictionary *_samplerVariants;
  BigSurfMTLFunction *_linkedVert, *_linkedFrag; } @end
@interface BigSurfMTLCommandQueue : NSObject <MTLCommandQueue> {
  @public nvk_queue _q; id _dev; id _completionQueue; dispatch_queue_t _callbackOrderQueue; NSMutableArray *_reservations; dispatch_semaphore_t _capacity; NSUInteger _capacityCount;
} @end
// Apple's Metal HUD (nvmtl_framepacing.h): the FramePacing hooks and whether this process sends them (NVMTLObjects.m).
extern nvmtl_fp_hooks g_nvmtl_fp; extern int g_nvmtl_fp_on;
void nvmtl_fp_refresh(void);   // at command queue creation
uint64_t nvmtl_fp_mat_now(double seconds);
@interface BigSurfMTLCommandBuffer : NSObject <MTLCommandBuffer> {
  NSError *_cbError;
  NSMutableDictionary *_userDictionary;
  @public nvk_cmdbuf _c; BigSurfMTLCommandQueue *_queue; BOOL _committed; BOOL _capacityHeld; MTLCommandBufferStatus _cbstatus;
  BigSurfMTLTexture *_present;
  NSMutableArray *_presentations;
  NSMutableArray *_handlers;
  NSMutableArray *_scratch;
  NSMutableSet *_resources;
  NSMutableSet *_surfDirty;
  nvmtl_rect_tab _surfRects;   // root texture -> what this buffer writes of each surface in _surfDirty (#421: no object per write)
  unsigned _parkClearFolded;   // Total across sealed Vulkan recordings, including parts submitted before commit.
  uint64_t _bsTraceID, _bsCreated;   // _bsCreated: mach tick of -[BigSurfMTLCommandQueue commandBuffer]
  // #428 frame stats: the largest colour target of this buffer's render passes (pixels; 0 with none) and its
  // VkFormat, the render passes, and the encoding thread's draws at commit
  uint32_t _fsW, _fsH, _fsFmt, _fsPasses, _fsDraws;
  // the passes that clear colour 0, how the largest target is backed (0 a private tiled image, 1 an IOSurface's
  // pages mapped linear, 2 the family's VRAM), and target pixels summed over the passes: all, cleared, on mapped pages
  uint32_t _fsClears, _fsKind;
  uint32_t _fsSurf, _fsFcc;   // the largest target's IOSurface ID and pixel format (0 when it is no IOSurface)
  uint64_t _fsPx, _fsClearPx, _fsHostPx;
  uint64_t _fsCommit;   // #920: mach tick of the commit (its GPU time counts in that flip interval)
  nvmtl_fp_cb _fp;      // FramePacing calls sent for Apple's Metal HUD (nvmtl_framepacing.h)
  BOOL _fsMainOpen;     // #920: made on the main thread and counted open until its commit or release
  unsigned _gsubOwn;    // #921: this buffer's parts submitted ahead and not yet finished (__atomic)
  uint64_t _bsCreatedCpu, _bsCreatedThread;   // SB-2: the creating thread's CPU time and id then
  uint64_t _fsEntry[NVMTL_FS_ENTRY_KINDS];    // #880: the creating thread's entry ticks by kind then (WindowServer)
  nvmtl_fence_trace _fsFence;   // #880 spans survive sealing or restarting a Vulkan submission part
  uint64_t _fsDraw[NVMTL_FS_DRAW_N];          // #880: and its draw counters then (bs_draw_tl)
  uint32_t _bsRead[16]; unsigned _bsReadN;     // #428 V2: IOSurface IDs this buffer's P13 records named (trace on only)
  nvmtl_samples _samples;                      // #763: the IOSurfaces this buffer read, for the BigSurfEncode record
  NSMutableDictionary *_videoReads;            // #963: sampled video surfaces and their seed at first read
  NSMutableSet *_surfOverwrites; // contents defined by writes recorded in this command buffer
  unsigned _nEnc, _nEnd, _nHandlers, _nStatus, _nEnqueue, _nLabel, _nPresent, _nWait;
  unsigned _nEncSealed;
  CFTimeInterval _gpuStart, _gpuEnd;
  CFTimeInterval _legacyKernelStart, _legacyKernelEnd;
  nvmtl_gpu_interval _gpuTiming; BOOL _gpuTimingSeen, _gpuTimingInvalid;
  NSMutableArray *_parts, *_scheduledHandlers;
  NSUInteger _nextPart;
  NSUInteger _nextSubmit;
  BOOL _aheadComplete;     // nvmtlSubmitAhead left with every part submitted
  id _reservation;
  NSCondition *_completionCondition;
  dispatch_group_t _callbackGroup, _scheduledGroup;
  pthread_t _schedWaiter;   // #416: the thread in commitAndWaitUntilSubmitted, while its commit runs
  BOOL _schedSyncing;       // #416: that thread runs the scheduled handlers (under _completionCondition)
  NSArray *_schedDeferred;  // #416: those handlers, run after the commit has left the class lock
  NSArray *_schedLateDone;  // #416: completed handlers that arrived while _schedSyncing, queued after them
  BOOL _wasScheduled, _executionDone, _completionReady;
  unsigned _surfaceHolds;   // parts whose surface writes are not yet submitted with a recorded fence
  NSMutableArray *_signals;
  NSMutableArray *_waits;
}
- (void)nvmtlReserveQueue;
- (void)nvmtlReleaseReservation;
- (void)nvmtlRecordWait:(id)event value:(uint64_t)value;
- (void)nvmtlRecordSignal:(id)event value:(uint64_t)value;
- (void)nvmtlSubmitWithEvents;
- (BOOL)nvmtlAdvancePart;
- (BOOL)nvmtlSubmitAhead;
- (void)nvmtlReleaseCapacity;
- (void)nvmtlRecordEncodingError:(NSError *)error;
- (void)nvmtlFinishCallbacks;
- (void)nvmtlRunDeferredScheduled;
@end
@interface BigSurfMTLDepthStencilState : NSObject <MTLDepthStencilState> { @public int _write; int _compare;
  int _stencil; uint32_t _sf[6], _sb[6]; } @end
@interface BigSurfMTLSamplerState : NSObject <MTLSamplerState> { @public nvk_sampler _s; NSDictionary *_pixelState; uint64_t _resid; } @end
@interface BigSurfMTLFence : NSObject <MTLFence> { @public id<MTLDevice> _dev; NSString *_label; } @end
@interface BigSurfMTLResidencySet : NSObject <MTLResidencySet> { @public id<MTLDevice> _dev; NSString *_label; NSMutableArray *_allocs; } @end
@interface BigSurfMTLEvent : NSObject <MTLEvent> { @public id<MTLDevice> _dev; NSString *_label; uint64_t _value; NSCondition *_condition; } @end
@interface BigSurfMTLSharedEvent : NSObject <MTLSharedEvent> { @public id<MTLDevice> _dev; NSString *_label; uint64_t _value; NSCondition *_condition; NSMutableArray *_notifications; } @end
@interface BigSurfMTLHeap : NSObject <MTLHeap> {
  @public id<MTLDevice> _dev; NSUInteger _size; NSUInteger _used;
  MTLStorageMode _storage; MTLCPUCacheMode _cache; NSString *_label;
  nvk_heap _hm; MTLHeapType _type;
}
- (void)nvmtlReleaseSubAllocation:(NSUInteger)bytes;
- (void)nvmtlGiveRange:(NSUInteger)off length:(NSUInteger)len;
@end
@interface BigSurfMTLComputePipelineState : NSObject <MTLComputePipelineState> { @public nvk_pipeline _p; BigSurfMTLFunction *_function; NSMutableDictionary *_samplerVariants;
    BOOL _icb;
} @end
@interface BigSurfMTLIndirectCommand : NSObject <MTLIndirectRenderCommand, MTLIndirectComputeCommand> {
  @public id _ps; NSMutableArray *_vbufs; NSMutableArray *_fbufs;
  MTLPrimitiveType _type; NSUInteger _start, _count, _instances, _baseInstance;
  id _ibuf; NSUInteger _ioff; MTLIndexType _itype; NSInteger _baseVertex;
  BOOL _indexed, _armed;
  MTLCullMode _cull; BOOL _hasCull;
  MTLWinding _winding; BOOL _hasWinding;
  MTLTriangleFillMode _fill; BOOL _hasFill;
  MTLDepthClipMode _clip; BOOL _hasClip;
  id _ds; float _bias, _slope, _clamp; BOOL _hasBias;
  id _cps; NSMutableArray *_kbufs; MTLSize _grid, _tg; BOOL _isCompute;
} @end
@interface BigSurfMTLIndirectCommandBuffer : NSObject <MTLIndirectCommandBuffer> {
  @public NSMutableArray<BigSurfMTLIndirectCommand *> *_cmds; id<MTLDevice> _dev; NSString *_label;
} @end
@interface BigSurfMTLComputeCommandEncoder : NSObject <MTLComputeCommandEncoder> {
  @public BigSurfMTLCommandBuffer *_cb; BigSurfMTLComputePipelineState *_ps; NSMutableArray *_scratch; NSMutableDictionary *_samplers;
  NSMutableDictionary *_tgLen;
  NSMutableDictionary *_bufAt;
  NSMutableSet *_resources;
  NSMutableDictionary *_sassTextures, *_sassSamplers;   // by Metal index, for kernels run from machine code
} @end
@interface BigSurfMTLBlitCommandEncoder : NSObject <MTLBlitCommandEncoder> { @public BigSurfMTLCommandBuffer *_cb; } @end
@interface BigSurfMTLAccelerationStructure : BigSurfMTLBuffer <MTLAccelerationStructure> { @public nvk_accel _as; nvk_buffer _uid; uint32_t _iftAdd; } @end
@interface BigSurfMTLAccelerationStructureCommandEncoder : NSObject <MTLAccelerationStructureCommandEncoder> { @public BigSurfMTLCommandBuffer *_cb; } @end
uint32_t nvmtl_geoms_from_descriptor(id desc, nvmtl_geom *out, uint32_t max, int *instance, uint32_t *instance_count, NSMutableSet *track);
#include "nvmtl_res_keep.h"
#define NVMTL_BUFSLOTS NVMTL_RES_KEEP_SLOTS   // Metal buffer argument indices 0..30, and 31
@interface BigSurfMTLRenderCommandEncoder : NSObject <MTLRenderCommandEncoder> {
  @public BigSurfMTLCommandBuffer *_cb; BigSurfMTLTexture *_target; float _clear[4]; BOOL _begun;
  BigSurfMTLTexture *_resolve; uint32_t _passSamples;
  int _cull; uint32_t _passFmt; int _passDepth;
  uint32_t _load; BOOL _hasVP, _hasSC; float _vp[6]; uint32_t _sc[4];
  NSDictionary *_vsampState[16], *_fsampState[16]; uint16_t _vsampSet, _fsampSet;   // #123 fix 5 (bigsurf-metal-opt 0x08): pixel state per sampler index
  NSMutableDictionary *_vertexSamplers, *_fragmentSamplers;   // without bit 0x08 (kit 021): pixel states keyed by the index's decimal string
  // DP8: the buffer bound at each vertex and fragment index (embedded handles are read through it), and which of
  // them are in _cb->_resources (nvmtl_res_keep.h).
  BigSurfMTLBuffer *_vbuf[NVMTL_BUFSLOTS], *_fbuf[NVMTL_BUFSLOTS]; NSUInteger _voff[NVMTL_BUFSLOTS], _foff[NVMTL_BUFSLOTS];
  uint32_t _boundFragmentSlots, _boundFragmentBytes;
  uint16_t _boundFragmentLength[32];
  nvmtl_res_keep _keep;
  BigSurfMTLRenderPipelineState *_ps;
  NSMutableArray *_scratch;
  BigSurfMTLDepthStencilState *_ds;
  BigSurfMTLBuffer *_tfb; NSUInteger _tfbOff, _tfbStride; float _tfScale; BOOL _tfScaleSet;
  BigSurfMTLBuffer *_visBuf;
  uint32_t _visSlot; NSUInteger _visOffset;
  BOOL _visActive, _visPending;
  NSMutableArray *_visRecords;
  nvk_pass _pass; nvk_rtsig _passSig; BOOL _hasRef, _refused;
} @end
@interface BigSurfMTLRenderCommandEncoder ()
- (BOOL)nvmtlBuildPass:(MTLRenderPassDescriptor *)d;
- (BOOL)nvmtlBeginPassLoad:(uint32_t)load;
- (void)nvmtlApplyDepthStencil;
@end

NSArray<NSDictionary *> *nvmtl_embedded_bindings(BigSurfMTLFunction *function);
// The buffers bound by index: a render encoder's arrays (bufs/offs, NVMTL_BUFSLOTS each) or a compute encoder's map.
// #460: map is unretained (the compute encoder's own dictionary, alive for the call), so the view is a plain C struct
// and passing it costs no retain and release per stage and draw.
typedef struct { BigSurfMTLBuffer *__unsafe_unretained const *bufs; const NSUInteger *offs; NSDictionary *__unsafe_unretained map; } nvmtl_bufview;
static inline nvmtl_bufview nvmtl_bufview_map(NSDictionary *map) { return (nvmtl_bufview){ NULL, NULL, map }; }
void nvmtl_bind_embedded(BigSurfMTLCommandBuffer *cb, uint32_t set, BigSurfMTLFunction *fn, nvmtl_bufview bound);
// #405 E: the same for a render pipeline's stage (0 vertex, 1 fragment), from what the pipeline keeps of its function
// (nvmtl_ps_embedded); *kept is the static-sampler list already in the command buffer's resource set, or nil.
void nvmtl_bind_embedded_ps(BigSurfMTLCommandBuffer *cb, uint32_t set, BigSurfMTLRenderPipelineState *ps, int stage, nvmtl_bufview bound,
                            NSArray *__strong *kept);
// #971: the same for a compute pipeline's function (its _function when the pipeline first dispatches)
void nvmtl_bind_embedded_cps(BigSurfMTLCommandBuffer *cb, uint32_t set, BigSurfMTLComputePipelineState *ps, nvmtl_bufview bound);
uint64_t nvmtl_resid_for_texture(id t);
uint64_t nvmtl_resid_for_sampler(id s);

@interface BigSurfMTLParallelRenderCommandEncoder : NSObject <MTLParallelRenderCommandEncoder> { @public BigSurfMTLCommandBuffer *_cb; MTLRenderPassDescriptor *_desc;
  NSMutableArray *_subs; NSLock *_lock; BOOL _ended; NSString *_label; } @end

@interface BigSurfMTLCounter : NSObject <MTLCounter> @end
@interface BigSurfMTLCounterSet : NSObject <MTLCounterSet> { @public NSArray *_counters; } @end
@interface BigSurfMTLCounterSampleBuffer : NSObject <MTLCounterSampleBuffer> {
  @public void *_pool; NSUInteger _count; MTLStorageMode _storage; NSString *_label; id<MTLDevice> _dev; } @end
id<MTLCounterSet> nvmtl_timestamp_counter_set(void);

@interface BigSurfMTLBuffer () { @public NSString *_label; MTLResourceOptions _ropt;
  int _resRefs, _rstate, _lruReg, _wantOn; uint64_t _lastUse;
  uint64_t _useEp;
  BOOL _texSeen;
} @end
@interface BigSurfMTLTexture () { @public NSString *_label; MTLResourceOptions _ropt; BOOL _shareable; BOOL _fbo;
  MTLTextureSwizzleChannels _swz; BOOL _hasSwz; void *_swzView;
  void *_tbView, *_tbAlias; BOOL _tbStorage;
  int _resRefs;
  int _nviews;
  int _rstate;
  uint64_t _lastUse;
  int _lruReg, _wantOn;
  uint64_t _useEp;
} @end
void nvmtl_texture_desc_swizzle(BigSurfMTLTexture *t, MTLTextureDescriptor *d);
#include <os/lock.h>
// #460: _memo is a direct-mapped cache of members, written under _lk by -addObject: and emptied under _lk whenever a
// member leaves, so a pointer found there is a member (ANV's per-batch BO set is a bitset for the same reason: adding
// a BO that is already there costs one test). nvmtl_resset_add skips the message, lock and hash probe on a hit.
#define NVMTL_RESSET_MEMO 64
@interface BigSurfMTLResSet : NSMutableSet { @public NSMutableSet *_s; os_unfair_lock _lk; uint64_t _gen; /* bumped when members leave */
    void *_memo[NVMTL_RESSET_MEMO]; }
- (BigSurfMTLResSet *)nvmtlTakeAll;
@end
static inline unsigned nvmtl_resset_slot(const void *o) { const uintptr_t p = (uintptr_t)o; return (unsigned)((p >> 4) ^ (p >> 11)) & (NVMTL_RESSET_MEMO - 1); }
static inline void nvmtl_resset_add(BigSurfMTLResSet *__unsafe_unretained rs, id __unsafe_unretained o)
{
    if (!o) return;
    if (__atomic_load_n(&rs->_memo[nvmtl_resset_slot((__bridge const void *)o)], __ATOMIC_ACQUIRE) == (__bridge void *)o) return;
    [rs addObject:o];
}
@interface BigSurfMTLFunction () { @public NSString *_label; } @end
// machine code compiled ahead of time for this function (NVMTLSass.m), nil otherwise
@interface BigSurfMTLFunction () { @public id _sassKernel; } @end
@interface BigSurfMTLLibrary () { @public NSString *_label; } @end
@interface BigSurfMTLCommandQueue () { @public NSString *_label; } @end
@interface BigSurfMTLCommandBuffer () { @public NSString *_label; uint64_t _rep; } @end
@interface BigSurfMTLCommandBuffer () { @public NSMutableSet *_stTwins; } @end
// #123 early submit (nvmtl_early.h; nvmtlEarlyPoint: in NVMTLEventSync.m). _early is this buffer's part of the
// record; _earlySince: render passes ended since the last early point taken; _earlySeals: points taken;
// _earlyPerm: permanent refusal bits; _earlyFirst/_earlyLast: mach ticks of the first and last point taken.
@interface BigSurfMTLCommandBuffer () { @public nvmtl_early_rec _early; unsigned _earlySince, _earlySeals, _earlyPerm;
  uint64_t _earlyFirst, _earlyLast;
  unsigned _earlySubmitted;   // parts submitted before commit
  BOOL _earlyInPoint;         // inside nvmtlEarlyPoint: (its submit may release holds before commit)
  double _earlyCommitSec;     // CLOCK_UPTIME_RAW seconds at commit, for the GPUStartTime clamp
} @end
@interface BigSurfMTLCommandQueue () { @public unsigned _earlyIndex; } @end
// The early window's generation when a part holding the resource went early (early_late for textures,
// early_conflicts for both).
@interface BigSurfMTLBuffer () { @public uint64_t _earlyGen; } @end
@interface BigSurfMTLTexture () { @public uint64_t _earlyGen; } @end
enum { NVMTL_EARLY_ENC_RENDER, NVMTL_EARLY_ENC_BLIT, NVMTL_EARLY_ENC_COMPUTE, NVMTL_EARLY_ENC_PARALLEL, NVMTL_EARLY_ENC_ACCEL };
@interface BigSurfMTLCommandBuffer (EventSubmission)
- (void)nvmtlEarlyPoint:(unsigned)kind;
- (void)nvmtlEarlyAbandon;
@end
@interface BigSurfMTLTexture () { @public nvk_image _stTwin; BOOL _stTwinTried; } @end
@interface BigSurfMTLDepthStencilState () { @public NSString *_label; } @end
@interface BigSurfMTLSamplerState () { @public NSString *_label; } @end
@interface BigSurfMTLComputePipelineState () { @public NSString *_label; } @end
@interface BigSurfMTLComputePipelineState () { @public uint64_t _resid; NSUInteger _attrT, _askT; } @end
// _sassKernel: machine code that runs before the Vulkan pipeline; _sassOnly: there is no Vulkan pipeline
@interface BigSurfMTLComputePipelineState () { @public id _sassKernel; BOOL _sassOnly; } @end
// #971: the function's static-sampler and embedded lists, kept by the pipeline as a render pipeline keeps its stages'
// (#405 E), so a dispatch makes no associated-object lookup; _cembNone: both lists are empty
@interface BigSurfMTLComputePipelineState () { @public BigSurfMTLFunction *_cembFn; NSArray *_cembSamp, *_cembPlan; int _cembReady; BOOL _cembNone; } @end
@interface BigSurfMTLRenderPipelineState () { @public uint64_t _resid; } @end
@interface BigSurfMTLIndirectCommandBuffer () { @public uint64_t _resid; } @end
@interface BigSurfMTLIndirectCommand () - (void)nvmtlCopyFrom:(BigSurfMTLIndirectCommand *)o; @end
NSUInteger nvmtl_air_max_tg(BigSurfMTLFunction *fn);
@interface BigSurfMTLRenderCommandEncoder () { @public NSString *_label; } @end
@interface BigSurfMTLRenderCommandEncoder () { @public uint32_t _vstride[NVMTL_NVIN]; uint32_t _vstrideSet; } @end
@interface BigSurfMTLComputeCommandEncoder () { @public NSString *_label; } @end
@interface BigSurfMTLBlitCommandEncoder () { @public NSString *_label; } @end
@interface BigSurfMTLAccelerationStructureCommandEncoder () { @public NSString *_label; } @end
@interface BigSurfMTLHeap () { @public MTLHazardTrackingMode _hazard; } @end
@interface BigSurfMTLIndirectCommandBuffer () { @public MTLResourceOptions _opts; } @end
@interface BigSurfMTLBuffer () { @public uint32_t _purge; } @end
@interface BigSurfMTLTexture () { @public uint32_t _purge; } @end
@interface BigSurfMTLHeap () { @public uint32_t _purge; } @end
#include <os/lock.h>
@interface BigSurfMTLHeap () { @public NSUInteger *_fr; uint32_t _nfr, _cfr; os_unfair_lock _fl; BOOL _backed; } @end
@interface BigSurfMTLBuffer () { @public BOOL _subPlaced; } @end
typedef struct { nvk_image img; uint32_t key[12]; NSUInteger off, len; } nvmtl_park_t;
@interface BigSurfMTLTexture () { @public BOOL _subPlaced, _parkable; uint32_t _pkey[12]; NSUInteger _pkLen; } @end
@interface BigSurfMTLHeap () { @public nvmtl_park_t *_pk; uint32_t _npk; } @end
@interface BigSurfMTLBuffer () { @public nvmtl_park_t *_bpk; uint32_t _nbpk; os_unfair_lock _bpl; } @end
@interface BigSurfMTLTexture () { @public BOOL _bparkable; } @end
@interface BigSurfMTLTexture () { @public BOOL _tparkable; nvmtl_tex_park_key _tpkey; } @end   // R6 texture park
@interface BigSurfMTLTexture () { @public BOOL _pubOnce; } @end
// #676: YES (and counted) when t maps an IOSurface's pages read-only (_hostRO on its root): the GPU binding is
// read-only, so a blit or replaceRegion into it is dropped. what == NULL counts a dropped CPU publish (_surfMapRO).
// Count of drops: nvmtl_ro_write_drops.
BOOL nvmtl_tex_ro_refuses(BigSurfMTLTexture *t, const char *what);
unsigned long long nvmtl_ro_write_drops(void);   // a root: its surface holds a full readback
@interface BigSurfMTLRenderCommandEncoder () { @public nvmtl_rect _wr; BOOL _wrBounded; } @end   // what the draws write of _target
@interface BigSurfMTLRenderCommandEncoder () { @public BOOL _pvLast; } @end   // #971: setProvokingVertexMode: asked for the last vertex
static void nvmtl_heap_park(BigSurfMTLHeap *h, nvk_image *img, const uint32_t *key, NSUInteger off, NSUInteger len);
void nvmtl_heap_back(BigSurfMTLHeap *h, NSUInteger size, int shared);
@interface BigSurfMTLIndirectCommandBuffer () { @public uint32_t _purge; } @end
static inline MTLPurgeableState nvmtl_purge(uint32_t *st, MTLPurgeableState s) {
    if (s < MTLPurgeableStateKeepCurrent || s > MTLPurgeableStateEmpty) {
        static int said; if (!said++) nvlog("setPurgeableState: %lu is no MTLPurgeableState - answered as KeepCurrent", (unsigned long)s);
        s = MTLPurgeableStateKeepCurrent;
    }
    uint32_t prev = s == MTLPurgeableStateKeepCurrent ? __atomic_load_n(st, __ATOMIC_ACQUIRE) : __atomic_exchange_n(st, (uint32_t)s, __ATOMIC_ACQ_REL);
    return prev ? (MTLPurgeableState)prev : MTLPurgeableStateNonVolatile;
}
static inline kern_return_t nvmtl_owner_check(task_id_token_t tok) {
    mach_port_t p = MACH_PORT_NULL;
    if (task_identity_token_get_task_port(tok, TASK_FLAVOR_NAME, &p) != KERN_SUCCESS) return kIOReturnBadArgument;
    mach_port_deallocate(mach_task_self(), p);
    return KERN_SUCCESS;
}
static inline MTLCPUCacheMode nvmtl_res_cache(BigSurfMTLHeap *hp, MTLResourceOptions o) { return hp ? hp->_cache : (MTLCPUCacheMode)(o & 0xF); }
static inline MTLHazardTrackingMode nvmtl_res_hazard(BigSurfMTLHeap *hp, MTLResourceOptions o) {
    if (hp) return hp->_hazard == MTLHazardTrackingModeTracked ? MTLHazardTrackingModeTracked : MTLHazardTrackingModeUntracked;
    return ((o >> MTLResourceHazardTrackingModeShift) & 0x3) == MTLHazardTrackingModeUntracked ? MTLHazardTrackingModeUntracked : MTLHazardTrackingModeTracked;
}
extern unsigned nvmtl_apps1_resolve_miss, nvmtl_apps1_resolve_extra, nvmtl_apps1_ds_resolve_miss;
@interface MTLSharedTextureHandle (NVMTLSPI)
- (instancetype)initWithIOSurface:(IOSurfaceRef)surface label:(NSString *)label;
- (IOSurfaceRef)ioSurface;
@end
@interface MTLIOAccelDevice (NVMTLApps1)
- (id<MTLTexture>)newSharedTextureWithHandle:(MTLSharedTextureHandle *)handle;
@end

NSDictionary *nvmtl_index_argument_fields(NSArray *fields);
// #100 D4 draw path DP4/DP6: interned sampler descriptors (nvmtl_sampler_key.h). A pixel sampler carries its variant
// id; the render encoder keeps one per sampler slot and remembers the last (pipeline, ids) -> variant it bound.
#include "nvmtl_sampler_key.h"
@interface BigSurfMTLSamplerState () { @public nvmtl_skey_desc _kd; uint16_t _vid; } @end
@interface BigSurfMTLRenderPipelineState () { @public NSMutableDictionary *_svarById; } @end
// #405 E: per stage (0 vertex, 1 fragment) the function the draws bind embedded resources for, its static samplers and
// argument-buffer plan (both computed once per function and never changed), kept at the first draw; _embReady says so.
// #460: _embNone says a stage has neither (the draw then touches no Objective-C object for it); a stage with at most
// NVMTL_EMB_FAST static samplers and no plan keeps them as C pointers too (_embNS, _embSI slots, _embSP samplers, which
// _embSamp holds), so its draws bind them without enumerating the array.
#define NVMTL_EMB_FAST 8
@interface BigSurfMTLRenderPipelineState () { @public BigSurfMTLFunction *_embFn[2]; NSArray *_embSamp[2], *_embPlan[2]; int _embReady;
    uint8_t _embNone[2], _embNS[2]; uint32_t _embSI[2][NVMTL_EMB_FAST]; nvk_sampler *_embSP[2][NVMTL_EMB_FAST]; } @end
// #405 E: what this encoder last put into its command buffer's resource set while the set's _gen stayed _resGen: the
// selected pipeline and each stage's static-sampler list. Members leave only with a _gen change, so equal means present.
@interface BigSurfMTLRenderCommandEncoder () { @public uint64_t _resGen; __unsafe_unretained id _resSel; NSArray *_resSamp[2]; } @end
@interface BigSurfMTLRenderCommandEncoder () { @public uint16_t _vsamp[16], _fsamp[16]; nvmtl_svar_key _memoKey;
  BigSurfMTLRenderPipelineState *_memoPs, *_memoSel; int _tr; } @end
