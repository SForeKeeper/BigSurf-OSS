/* SPDX-License-Identifier: MIT
 * Test production layout, VA import and ownership transitions. VA calls are
 * doubles; IOSurface allocation/plane queries/locks are real on the host.
 */
#include "bva_input.h"
#include "bva_iosurface.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
static char events[128];
static unsigned nevents, creates;
static int fail_create, fail_sync, fail_destroy, fail_wait, fail_lock, fail_describe;
static bva_layout expected;
static void event(char c) { assert(nevents + 1 < sizeof(events)); events[nevents++] = c; events[nevents] = 0; }
VAStatus vaCreateSurfaces(VADisplay d, unsigned format, unsigned w, unsigned h,
                         VASurfaceID *ids, unsigned n, VASurfaceAttrib *a, unsigned na)
{
    (void)d;
    event('C'); ++creates;
    assert(n == 1 && na == 3 && w == expected.width && h == expected.height);
    assert(format == (expected.fourcc == VA_FOURCC_NV12 ? VA_RT_FORMAT_YUV420 : VA_RT_FORMAT_RGB32));
    assert(a[0].type == VASurfaceAttribPixelFormat && (unsigned)a[0].value.value.i == expected.fourcc);
    assert(a[1].type == VASurfaceAttribMemoryType && a[1].value.value.i == VA_SURFACE_ATTRIB_MEM_TYPE_USER_PTR);
    assert(a[2].type == VASurfaceAttribExternalBufferDescriptor);
    const VASurfaceAttribExternalBuffers *b = a[2].value.value.p;
    assert(b->buffers[0] == expected.base && b->data_size ==
        (expected.mapped_size ? expected.mapped_size : expected.size) && b->num_buffers == 1);
    assert(b->num_planes == expected.planes && !b->flags && !b->private_data);
    for (unsigned p = 0; p < b->num_planes; ++p)
        assert(b->pitches[p] == expected.pitch[p] && b->offsets[p] == expected.offset[p]);
    if (fail_create) return VA_STATUS_ERROR_ALLOCATION_FAILED;
    *ids = 42;
    return VA_STATUS_SUCCESS;
}
VAStatus vaSyncSurface(VADisplay d, VASurfaceID id)
{
    (void)d; assert(id == 42); event('S');
    return fail_sync ? VA_STATUS_ERROR_OPERATION_FAILED : VA_STATUS_SUCCESS;
}
VAStatus vaDestroySurfaces(VADisplay d, VASurfaceID *id, int n)
{
    (void)d; assert(n == 1 && *id == 42); event('D');
    return fail_destroy ? VA_STATUS_ERROR_OPERATION_FAILED : VA_STATUS_SUCCESS;
}
static void retain(void *p) { (void)p; event('R'); }
static int wait_for(void *p) { (void)p; event('W'); return fail_wait; }
static int lock(void *p) { (void)p; event('L'); return fail_lock; }
static int describe(void *p, bva_layout *l) { *l = *(bva_layout *)p; event('Q'); return fail_describe; }
static void unlock(void *p) { (void)p; event('U'); }
static void release(void *p) { (void)p; event('F'); }
static const bva_source_ops ops = {retain, wait_for, lock, describe, unlock, release};
static void reset(void)
{
    nevents = 0; events[0] = 0;
    fail_create = fail_sync = fail_destroy = fail_wait = fail_lock = fail_describe = 0;
}
static void descriptor_tests(void)
{
    VASurfaceAttribExternalBuffers d;
    uintptr_t pointer;
    bva_layout l = expected;
    assert(bva_input_descriptor(&l, &d, &pointer) == BVA_OK);
    assert(d.buffers == &pointer && pointer == l.base);
    l.offset[0] = 64; l.offset[1] += 64; l.size += 4096;
    assert(bva_input_descriptor(&l, &d, &pointer) == BVA_OK);
    assert(d.offsets[0] == 64 && d.offsets[1] == 16448 && pointer == l.base);
    l.offset[0]++; l.offset[1]++;
    assert(bva_input_descriptor(&l, &d, &pointer) == BVA_NEEDS_ALIAS);
    l = expected; l.pitch[1] += 128; l.size += 16384;
    assert(bva_input_descriptor(&l, &d, &pointer) == BVA_NEEDS_ALIAS);
    l = expected; l.offset[1] += 64; l.size += 4096;
    assert(bva_input_descriptor(&l, &d, &pointer) == BVA_NEEDS_ALIAS);
    l = expected; l.base += 64;
    assert(bva_input_descriptor(&l, &d, &pointer) == BVA_BAD_LAYOUT);
    l = expected; l.size--;
    assert(bva_input_descriptor(&l, &d, &pointer) == BVA_BAD_LAYOUT);
    l.mapped_size = expected.size;
    assert(bva_input_descriptor(&l, &d, &pointer) == BVA_OK && d.data_size == expected.size);
    l.size = expected.offset[1] + expected.pitch[1] * expected.height / 2 - 1;
    assert(bva_input_descriptor(&l, &d, &pointer) == BVA_BAD_LAYOUT); /* mapped tail is not pixels */
    l = expected; l.mapped_size = l.size - 4096;
    assert(bva_input_descriptor(&l, &d, &pointer) == BVA_BAD_LAYOUT);
    l = expected; l.mapped_size = l.size + 1;
    assert(bva_input_descriptor(&l, &d, &pointer) == BVA_BAD_LAYOUT);
    l = expected; l.size = 4096;
    assert(bva_input_descriptor(&l, &d, &pointer) == BVA_BAD_LAYOUT);
    l = expected; l.pitch[0] = 0;
    assert(bva_input_descriptor(&l, &d, &pointer) == BVA_BAD_LAYOUT);
    l = expected; l.width++;
    assert(bva_input_descriptor(&l, &d, &pointer) == BVA_BAD_LAYOUT);
    l = expected; l.offset[1] = 128;
    assert(bva_input_descriptor(&l, &d, &pointer) == BVA_BAD_LAYOUT);
    l = expected; l.pitch[0] = SIZE_MAX;
    assert(bva_input_descriptor(&l, &d, &pointer) == BVA_BAD_LAYOUT);
    l = expected; l.base = UINTPTR_MAX - 4095;
    assert(bva_input_descriptor(&l, &d, &pointer) == BVA_BAD_LAYOUT);
    l = expected; l.size = (size_t)UINT32_MAX + 1;
    assert(bva_input_descriptor(&l, &d, &pointer) == BVA_BAD_LAYOUT);
    l = expected; l.page_size = 6000;
    assert(bva_input_descriptor(&l, &d, &pointer) == BVA_BAD_LAYOUT);
    l = expected; l.fourcc = VA_FOURCC_P010;
    assert(bva_input_descriptor(&l, &d, &pointer) == BVA_BAD_LAYOUT);
}
static void lifetime_tests(void)
{
    bva_input in = {0}; reset();
    assert(bva_input_open(&in, NULL, &ops, &expected) == BVA_OK);
    assert(!strcmp(events, "RWLQC"));
    assert(bva_input_open(&in, NULL, &ops, &expected) == BVA_BUSY);
    assert(bva_input_close(&in) == BVA_OK && !in.active);
    assert(!strcmp(events, "RWLQCSDUF"));
    assert(bva_input_close(&in) == BVA_OK);
    reset(); fail_wait = 1;
    assert(bva_input_open(&in, NULL, &ops, &expected) == BVA_SOURCE_FAILED);
    assert(!strcmp(events, "RWF"));
    reset(); fail_lock = 1;
    assert(bva_input_open(&in, NULL, &ops, &expected) == BVA_SOURCE_FAILED);
    assert(!strcmp(events, "RWLF"));
    reset(); fail_describe = 1;
    assert(bva_input_open(&in, NULL, &ops, &expected) == BVA_SOURCE_FAILED);
    assert(!strcmp(events, "RWLQUF"));
    reset(); fail_create = 1;
    assert(bva_input_open(&in, NULL, &ops, &expected) == BVA_VA_FAILED);
    assert(!strcmp(events, "RWLQCUF"));
    reset();
    assert(bva_input_open(&in, NULL, &ops, &expected) == BVA_OK);
    fail_sync = 1;
    assert(bva_input_close(&in) == BVA_VA_FAILED && in.active);
    assert(in.layout.base == expected.base && in.layout.offset[1] == expected.offset[1]);
    assert(!strcmp(events, "RWLQCS"));
    fail_sync = 0; fail_destroy = 1;
    assert(bva_input_close(&in) == BVA_VA_FAILED && in.active);
    assert(in.layout.base == expected.base && in.layout.pitch[1] == expected.pitch[1]);
    assert(!strcmp(events, "RWLQCSSD"));
    fail_destroy = 0;
    assert(bva_input_close(&in) == BVA_OK);
    assert(!in.layout.base);
    assert(!strcmp(events, "RWLQCSSDSDUF"));
    reset();
    bva_layout bad = expected; bad.offset[0] = 65; bad.offset[1] += 65; bad.size += 4096;
    unsigned before = creates;
    assert(bva_input_open(&in, NULL, &ops, &bad) == BVA_NEEDS_ALIAS);
    assert(creates == before && !strcmp(events, "RWLQUF"));
}
static void setnum(CFMutableDictionaryRef d, CFStringRef key, int64_t value)
{
    CFNumberRef n = CFNumberCreate(NULL, kCFNumberSInt64Type, &value);
    CFDictionarySetValue(d, key, n); CFRelease(n);
}
static CFMutableDictionaryRef dict(void)
{
    return CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
}
static int producer_done(void *p) { ++*(unsigned *)p; return 0; }
static void actual_iosurface_tests(void)
{
    CFMutableDictionaryRef props = dict();
    setnum(props, kIOSurfaceWidth, 128); setnum(props, kIOSurfaceHeight, 64);
    setnum(props, kIOSurfaceBytesPerElement, 4); setnum(props, kIOSurfaceBytesPerRow, 512);
    setnum(props, kIOSurfacePixelFormat, 0x42475241);
    IOSurfaceRef surface = IOSurfaceCreate(props); CFRelease(props); assert(surface);
    unsigned waits = 0;
    bva_iosurface source = {surface, producer_done, &waits};
    expected = (bva_layout){.base = (uintptr_t)IOSurfaceGetBaseAddress(surface),
        .size = IOSurfaceGetAllocSize(surface), .page_size = (size_t)sysconf(_SC_PAGESIZE),
        .fourcc = VA_FOURCC_BGRA, .width = 128, .height = 64, .planes = 1,
        .pitch = {IOSurfaceGetBytesPerRow(surface), 0}};
    printf("actual BGRA: size=%zu pitch=%zu offset=0\n", expected.size, expected.pitch[0]);
    bva_input in = {0}; reset();
    assert(bva_input_open(&in, NULL, &bva_iosurface_ops, &source) == BVA_OK && waits == 1);
    assert(IOSurfaceGetUseCount(surface) == 1);
    assert(bva_input_close(&in) == BVA_OK && IOSurfaceGetUseCount(surface) == 0);
    CFRelease(surface);

    props = dict();
    setnum(props, kIOSurfaceWidth, 128); setnum(props, kIOSurfaceHeight, 64);
    setnum(props, kIOSurfacePixelFormat, 0x34323076);
    setnum(props, kIOSurfaceAllocSize, 28672);
    CFMutableDictionaryRef y = dict(), uv = dict();
    setnum(y, kIOSurfacePlaneWidth, 128); setnum(y, kIOSurfacePlaneHeight, 64);
    setnum(y, kIOSurfacePlaneBytesPerElement, 1); setnum(y, kIOSurfacePlaneBytesPerRow, 256);
    setnum(y, kIOSurfacePlaneOffset, 64); setnum(y, kIOSurfacePlaneSize, 16384);
    setnum(uv, kIOSurfacePlaneWidth, 64); setnum(uv, kIOSurfacePlaneHeight, 32);
    setnum(uv, kIOSurfacePlaneBytesPerElement, 2); setnum(uv, kIOSurfacePlaneBytesPerRow, 256);
    setnum(uv, kIOSurfacePlaneOffset, 16448); setnum(uv, kIOSurfacePlaneSize, 8192);
    const void *planes[] = {y, uv};
    CFArrayRef a = CFArrayCreate(NULL, planes, 2, &kCFTypeArrayCallBacks);
    CFDictionarySetValue(props, kIOSurfacePlaneInfo, a);
    surface = IOSurfaceCreate(props);
    CFRelease(a); CFRelease(y); CFRelease(uv); CFRelease(props); assert(surface);
    source.surface = surface;
    size_t yoffset = (uintptr_t)IOSurfaceGetBaseAddressOfPlane(surface, 0) - (uintptr_t)IOSurfaceGetBaseAddress(surface);
    size_t uvoffset = (uintptr_t)IOSurfaceGetBaseAddressOfPlane(surface, 1) - (uintptr_t)IOSurfaceGetBaseAddress(surface);
    printf("actual 420v: size=%zu pitches=%zu,%zu offsets=%zu,%zu\n", IOSurfaceGetAllocSize(surface),
        IOSurfaceGetBytesPerRowOfPlane(surface, 0), IOSurfaceGetBytesPerRowOfPlane(surface, 1), yoffset, uvoffset);
    assert(yoffset == 64 && uvoffset == 16448);
    size_t page = (size_t)sysconf(_SC_PAGESIZE), alloc = IOSurfaceGetAllocSize(surface);
    expected = (bva_layout){.base = (uintptr_t)IOSurfaceGetBaseAddress(surface),
        .size = alloc, .page_size = page,
        .mapped_size = (alloc + page - 1) & ~(page - 1),
        .fourcc = VA_FOURCC_NV12, .width = 128, .height = 64, .planes = 2,
        .pitch = {256, 256}, .offset = {yoffset, uvoffset}};
    unsigned before = creates;
    assert(bva_input_open(&in, NULL, &bva_iosurface_ops, &source) == BVA_OK);
    assert(creates == before + 1 && IOSurfaceGetUseCount(surface) == 1);
    assert(bva_input_close(&in) == BVA_OK && IOSurfaceGetUseCount(surface) == 0);
    CFRelease(surface);
}
int main(void)
{
    expected = (bva_layout){.base = 0x100000, .size = 32768, .page_size = 4096,
        .fourcc = VA_FOURCC_NV12, .width = 128, .height = 64, .planes = 2,
        .pitch = {256, 256}, .offset = {0, 16384}};
    descriptor_tests(); lifetime_tests(); actual_iosurface_tests();
    puts("InputTests: production layout/import/lifetime and real IOSurface tests passed");
    return 0;
}
