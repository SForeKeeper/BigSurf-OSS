// Runs the production -[BigSurfMTLDevice newBufferWithBytesNoCopy:length:options:deallocator:],
// -[BigSurfMTLBuffer initStandinWithDevice:bytesNoCopy:length:deallocator:], -setPurgeableState:, -contents,
// -didModifyRange:, -dealloc, nvmtl_buffer_sync_in, nvmtl_buffer_sync_out, nvmtl_submission_copies and
// nvmtl_early_copied against Vulkan buffer doubles that simulate host-pointer import refusal, discrete VRAM refusal,
// unmapped create failure, in-flight command-buffer retention, and struct-zeroing buffer retirement (#783).
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurfaceRef.h>
#include <os/lock.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { uintptr_t buf; void *map; size_t size, alloc; int imported; } nvk_buffer;
typedef struct { int unused; } nvk_image;
typedef struct { int unused; } nvk_queue;
typedef struct { nvk_image img; uint32_t key[12]; NSUInteger off, len; } nvmtl_park_t;
enum { NVP_SYNCIN = 1, NVP_SYNCOUT = 2 };

@interface BigSurfMTLHeap : NSObject <MTLHeap>
- (void)nvmtlGiveRange:(NSUInteger)offset length:(NSUInteger)length;
- (void)nvmtlReleaseSubAllocation:(NSUInteger)length;
@end
@interface BigSurfMTLBuffer : NSObject
// BUFFER_IVARS
- (instancetype)initStandinWithDevice:(id)device bytesNoCopy:(void *)bytes length:(NSUInteger)length deallocator:(void (^)(void *, NSUInteger))deallocator;
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)s;
- (MTLStorageMode)storageMode;
- (void *)contents;
- (id<MTLHeap>)heap;
- (NSUInteger)heapOffset;
- (NSUInteger)length;
- (void)didModifyRange:(NSRange)range;
@end
// BUFFER_EXTENSIONS

static void nvlog(const char *format, ...) { (void)format; }
static void nvtrace(const char *format, ...) { (void)format; }
static int nvmtl_trace_on(void) { return 0; }
// HEADER_HELPERS

@interface BigSurfMTLTexture : NSObject {
@public
    BigSurfMTLTexture *_parent;
    IOSurfaceRef _surf;
    BOOL _hostOn, _vramOn;
    NSUInteger _usage;
    BigSurfMTLBuffer *_backBuf;
}
@end
@implementation BigSurfMTLTexture
@end

@interface BigSurfMTLDevice : NSObject
- (id)newBufferWithLength:(NSUInteger)length options:(NSUInteger)options;
- (id)newBufferWithBytesNoCopy:(void *)bytes length:(NSUInteger)length options:(NSUInteger)options deallocator:(id)deallocator;
@end
static BigSurfMTLDevice *gNVMTLMainDevice;

static struct { int managed_single; } model;
static int refuseImport, refusePrivate, refuseShared, createUnmapped, readonlyRange;
static unsigned liveBindings, retiredBindings, imports, managedMarks, syncIns, syncOuts, managedCopies;
static unsigned callbacks;
static void *callbackPtr;
static NSUInteger callbackLen;
static unsigned char callbackByte0;
static __unsafe_unretained BigSurfMTLBuffer *observed;

static uint64_t nvmtl_perf_now(void) { return 0; }
static void nvmtl_perf_note(int kind, uint64_t t0, size_t bytes) {
    (void)t0; (void)bytes;
    if (kind == NVP_SYNCIN) syncIns++;
    else if (kind == NVP_SYNCOUT) syncOuts++;
}
static nvk_queue *nvmtl_device_queue(void) { static nvk_queue q; return &q; }
static int nvmtl_vk_copy_buffer(nvk_queue *q, nvk_buffer *src, size_t srcOff, nvk_buffer *dst, size_t dstOff, size_t size) {
    (void)q;
    assert(src && dst && src->map && dst->map && srcOff + size <= src->size && dstOff + size <= dst->size);
    memcpy((unsigned char *)dst->map + dstOff, (const unsigned char *)src->map + srcOff, size);
    managedCopies++;
    return 0;
}
static uint64_t nvmtl_vk_buffer_address(nvk_buffer *b) { return b->buf; }
static void nvmtl_purge_account(uint32_t prev, uint32_t now, uint64_t bytes) { (void)prev; (void)now; (void)bytes; }
static void nvmtl_purge_track(id r, MTLPurgeableState s) { (void)r; (void)s; }
static void nvmtl_managed_mark(BigSurfMTLBuffer *b, NSUInteger lo, NSUInteger hi) {
    assert(b && lo == 0 && hi == b->_b.size);
    managedMarks++;
}
static void nvmtl_vk_image_destroy(nvk_image *image) { (void)image; }
static void nvmtl_alloc_failed(const char *operation) { (void)operation; }
static size_t nvmtl_vk_host_import_align(void) { return 4096; }
static const typeof(model) *nvmtl_vk_mem_model(void) { return &model; }
static int nvmtl_host_range_readonly(const void *p, size_t n) { assert(p && n); return readonlyRange; }
static int nvmtl_vk_buffer_import_host(void *p, size_t n, nvk_buffer *out) {
    imports++;
    memset(out, 0, sizeof *out);
    if (refuseImport) return -1;
    *out = (nvk_buffer){ ++liveBindings, p, n, n, 1 };
    return 0;
}
static int nvmtl_vk_buffer_create(size_t n, int hostVisible, nvk_buffer *out) {
    memset(out, 0, sizeof *out);
    if (hostVisible ? refuseShared : refusePrivate) return -1;
    if (hostVisible && createUnmapped) {
        *out = (nvk_buffer){ ++liveBindings, NULL, n, n, 0 };
        return 0;
    }
    void *p = malloc(n); assert(p);
    *out = (nvk_buffer){ ++liveBindings, p, n, n, 0 };
    return 0;
}
static void nvmtl_vk_buffer_retire(nvk_buffer *b) {
    if (!b->buf) return;
    assert(liveBindings);
    if (!b->imported && b->map) free(b->map);
    liveBindings--; retiredBindings++;
    // Imported pages are unbound in anv_FreeMemory before nvmtl_vk_buffer_destroy zeroes the nvk_buffer struct.
    memset(b, 0, sizeof *b);
}

// SYNC_FUNCTIONS
// SUBMISSION_COPIES

@implementation BigSurfMTLBuffer
// STANDIN_METHOD
// PURGE_METHOD
// DEALLOC
// BUFFER_METHODS
@end
@implementation BigSurfMTLDevice
- (id)newBufferWithLength:(NSUInteger)length options:(NSUInteger)options {
    (void)options;
    BigSurfMTLBuffer *b = [BigSurfMTLBuffer new];
    if (nvmtl_vk_buffer_create(length, 1, &b->_b) || !b->_b.map) return nil;
    return b;
}
// CONSTRUCTOR
@end

static void reset(void) {
    assert(!liveBindings);
    refuseImport = refusePrivate = refuseShared = createUnmapped = readonlyRange = model.managed_single = 0;
    retiredBindings = imports = managedMarks = syncIns = syncOuts = managedCopies = callbacks = 0;
    callbackPtr = (void *)(uintptr_t)1; callbackLen = NSUIntegerMax; callbackByte0 = 0; observed = nil;
}

static void (^record_freeing(unsigned retired, BOOL freeInCallback))(void *, NSUInteger) {
    return ^(void *p, NSUInteger n) {
        assert(liveBindings == 0 && retiredBindings == retired);
        if (observed) {
            assert(!observed->_b.buf && !observed->_b.map && !observed->_b.size);
            assert(!observed->_shadow.buf && !observed->_shadow.map && !observed->_shadow.size);
            assert(!observed->_hostPtr && !observed->_hostLen);
        }
        callbacks++; callbackPtr = p; callbackLen = n;
        if (p && n) callbackByte0 = *(unsigned char *)p;
        if (freeInCallback && p) free(p);
    };
}

// Modes:
// 0: Shared direct zero-copy import
// 1: Discrete Managed >= 1 MiB writable shadow import + VRAM copy
// 2: Discrete Managed >= 1 MiB where VRAM copy is refused -> direct import
// 3: Copied fallback when host import is refused (e.g. unaligned pointer/length)
// 4: Read-only host range under Managed -> direct import
// 5: Unified-memory Managed (managed_single) -> direct import
static void check_nonnull_path(BigSurfMTLDevice *device, int mode) {
    reset();
    const NSUInteger n = (1u << 20) + (mode == 3 ? 64u : 0u);
    void *original = malloc(n); assert(original); memset(original, 0x6d, n);
    MTLResourceOptions options = (mode == 0 || mode == 3) ? MTLResourceStorageModeShared : MTLResourceStorageModeManaged;
    refusePrivate = mode == 2;
    refuseImport = mode == 3;
    readonlyRange = mode == 4;
    model.managed_single = mode == 5;
    const unsigned expectedBindings = mode == 1 ? 2 : 1;

    NSMutableSet *inFlight = [NSMutableSet new];
    @autoreleasepool {
        BigSurfMTLBuffer *b = [device newBufferWithBytesNoCopy:original length:n options:options deallocator:record_freeing(expectedBindings, YES)];
        assert(b && callbacks == 0 && liveBindings == expectedBindings);
        assert([b contents] == original && [b length] == n);
        assert(nvmtl_buf_cpu(b) == (mode == 3 ? b->_b.map : original));
        assert(b->_hostDeallocPtr == original && b->_hostDeallocLen == n);
        [inFlight addObject:b];

        const BOOL copyTracked = (mode == 1 || mode == 3);
        assert(nvmtl_early_copied(inFlight) == copyTracked);
        NSArray<BigSurfMTLBuffer *> *preCopies = nvmtl_submission_copies(inFlight, NO);
        assert((preCopies.count == 1 && preCopies[0] == b) == copyTracked);

        if (mode == 1) {
            assert(b->_shadow.map == original && b->_shadow.imported == 1);
            assert(b->_b.map != original && b->_b.imported == 0 && managedMarks == 1);
        } else {
            assert(!b->_shadow.buf && managedMarks == 0);
        }
        if (mode == 3) {
            // Copied fallback keeps _hostPtr/_hostLen: NonVolatile purgeability and per-submit memcpy sync.
            assert(b->_b.map != original && b->_b.imported == 0 && memcmp(b->_b.map, original, n) == 0);
            assert(b->_hostPtr == original && b->_hostLen == n);
            assert([b setPurgeableState:MTLPurgeableStateVolatile] == MTLPurgeableStateNonVolatile);
            assert([b setPurgeableState:MTLPurgeableStateKeepCurrent] == MTLPurgeableStateNonVolatile);
            ((unsigned char *)original)[0] = 0x3c;
        } else {
            // Imported and managed-shadow paths leave _hostPtr NULL: no memcpy sync and purge state stays operable.
            assert(!b->_hostPtr && !b->_hostLen && b->_b.imported == (mode != 1));
            assert([b setPurgeableState:MTLPurgeableStateVolatile] == MTLPurgeableStateNonVolatile);
            assert([b setPurgeableState:MTLPurgeableStateKeepCurrent] == MTLPurgeableStateVolatile);
        }

        observed = b;
        b = nil;
    }
    // Client dropped its reference while the submission part still holds `inFlight`: neither retirement nor callback may run yet.
    assert(callbacks == 0 && liveBindings == expectedBindings && retiredBindings == 0);
    @autoreleasepool {
        // Drive the submission worker's pre-submit sync_in, simulated GPU write, and post-submit sync_out while in flight.
        for (BigSurfMTLBuffer *buf in nvmtl_submission_copies(inFlight, NO)) nvmtl_buffer_sync_in(buf);
        if (mode == 3) assert(syncIns == 1 && ((unsigned char *)observed->_b.map)[0] == 0x3c);
        else assert(syncIns == 0);
        if (mode == 1) { ((unsigned char *)observed->_b.map)[0] = 0xa5; observed->_syncOut = 1; }
        else if (mode == 3) { ((unsigned char *)observed->_b.map)[0] = 0x7e; }
        for (BigSurfMTLBuffer *buf in nvmtl_submission_copies(inFlight, YES)) nvmtl_buffer_sync_out(buf);
        if (mode == 1) assert(managedCopies == 1 && syncOuts == 0);
        else if (mode == 3) assert(syncOuts == 1);
        else assert(managedCopies == 0 && syncOuts == 0);
        // Even if synchronization fields are cleared before teardown, dealloc still passes the original range.
        observed->_hostPtr = NULL; observed->_hostLen = 0;
        [inFlight removeAllObjects];
    }
    assert(callbacks == 1 && callbackPtr == original && callbackLen == n);
    if (mode == 1) assert(callbackByte0 == 0xa5);
    else if (mode == 3) assert(callbackByte0 == 0x7e);
    else assert(callbackByte0 == 0x6d);
    observed = nil;
}

int main(void) {
    @autoreleasepool {
        BigSurfMTLDevice *device = [BigSurfMTLDevice new];
        gNVMTLMainDevice = device;
        for (int mode = 0; mode < 6; mode++) check_nonnull_path(device, mode);

        // initStandinWithDevice:bytesNoCopy:length:deallocator: forwards to newBufferWithBytesNoCopy: and preserves arguments.
        for (int copied = 0; copied < 2; copied++) {
            reset();
            refuseImport = copied;
            const NSUInteger n = 4096;
            void *original = malloc(n); assert(original); memset(original, 0x42, n);
            @autoreleasepool {
                BigSurfMTLBuffer *b = [[BigSurfMTLBuffer alloc] initStandinWithDevice:nil bytesNoCopy:original length:n deallocator:record_freeing(1, YES)];
                assert(b && [b contents] == original && b->_b.imported == !copied);
                observed = b; b = nil;
            }
            assert(callbacks == 1 && callbackPtr == original && callbackLen == n && callbackByte0 == 0x42);
            observed = nil;
        }

        // NULL pointer stand-in: zero-filled owned storage, deallocator receives (NULL, original length) after retirement.
        reset();
        @autoreleasepool {
            BigSurfMTLBuffer *b = [device newBufferWithBytesNoCopy:NULL length:64 options:MTLResourceStorageModeShared deallocator:record_freeing(1, NO)];
            assert(b && callbacks == 0 && imports == 0 && liveBindings == 1);
            for (NSUInteger i = 0; i < 64; i++) assert(((unsigned char *)[b contents])[i] == 0);
            observed = b; b = nil;
        }
        assert(callbacks == 1 && callbackPtr == NULL && callbackLen == 64); observed = nil;

        // Invalid input returns nil without invoking the deallocator.
        for (int nullPointer = 0; nullPointer < 2; nullPointer++) {
            for (int invalid = 0; invalid < 3; invalid++) {
                reset();
                unsigned char input[64] = {0};
                NSUInteger n = invalid == 0 ? 0 : sizeof input;
                MTLResourceOptions options = invalid == 1 ? MTLResourceStorageModePrivate : invalid == 2 ? MTLResourceStorageModeMemoryless : MTLResourceStorageModeShared;
                @autoreleasepool {
                    assert(![device newBufferWithBytesNoCopy:nullPointer ? NULL : input length:n options:options deallocator:record_freeing(0, NO)]);
                }
                assert(callbacks == 0 && imports == 0 && liveBindings == 0 && retiredBindings == 0);
            }
        }

        // Allocation failures (both create refusal and unmapped create) return nil, retire any partial VkBuffer,
        // and never invoke the caller's deallocator because the caller retains ownership of its memory on nil return.
        for (int unmapped = 0; unmapped < 2; unmapped++) {
            for (int nullPointer = 0; nullPointer < 2; nullPointer++) {
                reset();
                refuseImport = 1;
                refuseShared = !unmapped;
                createUnmapped = unmapped;
                unsigned char input[64] = {0};
                @autoreleasepool {
                    assert(![device newBufferWithBytesNoCopy:nullPointer ? NULL : input length:sizeof input options:MTLResourceStorageModeShared deallocator:record_freeing(0, NO)]);
                }
                assert(callbacks == 0 && liveBindings == 0 && retiredBindings == (unsigned)unmapped);
            }
        }

        // Nil deallocator remains optional across imports and teardown.
        reset();
        @autoreleasepool {
            unsigned char input[64] = {0};
            BigSurfMTLBuffer *b = [device newBufferWithBytesNoCopy:input length:sizeof input options:MTLResourceStorageModeShared deallocator:nil];
            assert(b); b = nil;
        }
        assert(callbacks == 0 && retiredBindings == 1 && liveBindings == 0);
    }
    puts("PASS #783: 6 nonnull paths (submission copies + ASan free in deallocator + sync/purge checks), 2 standin paths, NULL stand-in, 6 invalid inputs, 4 allocation failures, optional callback");
    return 0;
}
