// SPDX-License-Identifier: MIT
// The display-profile nub routes scanout imports to the KMS bridge. Without a probed display those selectors are
// unsupported; with one, the imported descriptor is owned by a DRM framebuffer. bsxe_kms_memory_map walks the
// descriptor's physical segments through the DMA layer and undoes everything on error.
#include "../core/Check.hpp"
#include "../../glue/xnu/uapi/BigSurfXeDrmNub.hpp"
#include "../../glue/include/bsxe_kms.h"
#include "../../glue/include/bsxe_kms_internal.h"
#include "../../glue/include/bsxe_scanout.h"
#include "../../glue/include/bsxe_surface_fence.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSSymbol.h>
#include <cerrno>
#include <cstring>
namespace {
IOPCIDevice gfx;
BigSurfXeDrmNub nub;
IOReturn invoke(const char *name, void *a = nullptr) {
    OSSymbol symbol(name); return nub.callPlatformFunction(&symbol, false, a, nullptr, nullptr, nullptr);
}
}
// IOService and transport fakes the nub links against
IOService *testAlloc() { return nullptr; }
bool IOService::init() { return true; }
bool IOService::setProperty(const char *, bool) { return true; }
bool IOService::attach(IOService *) { return true; }
bool IOService::start(IOService *) { return true; }
void IOService::detach(IOService *) {}
void IOService::registerService() {}
void IOService::removeProperty(const char *) {}
void IOService::terminate() {}
void IOService::release() {}
namespace bsxe { IOPCIDevice *pciBound() { return &gfx; } }
int nmx_xnu_uc_open(const char *, int *) { return 0; }
int nmx_xnu_uc_ioctl(int, unsigned long, void *) { return 0; }
void nmx_xnu_uc_close(int) {}
extern "C" int bsxe_surface_wait_arm(BsxeSurfaceWait *) { return 0; }
extern "C" void bsxe_surface_wait_end(void *) {}
extern "C" void bsxe_surface_fence_reset(void) {}
extern "C" void bsxe_boost_gate(int) {}
extern "C" int nmx_own_kind(uint64_t) { return 0; }   // #676: no page has an ownership record here
extern "C" int bsxe_sx_gt_freq(unsigned int, int, unsigned int *) { return 0; }
extern "C" int bsxe_uapi_client_busy(int, struct bsxe_busy_reading *) { return ENXIO; }   // #1050: no reading here
// the bridge (glue/xe), doubled
bool probed;
int binds, unbinds, bindResult, fbCreates, fbPuts, fbError;
struct drm_framebuffer { int id; } fakeFb;
extern "C" int bsxe_kms_display_probed(void) { return probed; }
extern "C" int bsxe_kms_bind(BsxeKmsBind *b) { ++binds; if (!b) return -EINVAL; return bindResult; }
extern "C" void bsxe_kms_unbind(void *) { ++unbinds; }
static int transactions, transactionResult; static uint32_t transactionSlot;
extern "C" int bsxe_kms_transaction(uint32_t slot) { ++transactions; transactionSlot = slot; return transactionResult; }
int headBinds, headBindRc = 1; uint32_t headBindSlot = 99;  // bsxe_display_head_bind (#108)
extern "C" void bsxe_display_head_bind(uint32_t slot, int ret) { ++headBinds; headBindSlot = slot; headBindRc = ret; }
uint32_t fbFormat;
extern "C" drm_framebuffer *bsxe_kms_fb_create(void *, uint32_t, uint32_t, uint64_t, uint32_t format, int *err) {
    ++fbCreates; fbFormat = format; *err = fbError; return fbError ? nullptr : &fakeFb;
}
// bsxe_kms_fb.c's format table (the bridge fixture runs the real one): bytes per pixel of the three formats
extern "C" int bsxe_kms_format_cpp(uint32_t f) {
    return f == BSXE_KMS_FORMAT_BGRA || f == BSXE_KMS_FORMAT_L10R ? 4 : f == BSXE_KMS_FORMAT_RGHA ? 8 : 0;
}
extern "C" void bsxe_kms_fb_put(drm_framebuffer *fb) { CHECK(fb == &fakeFb); ++fbPuts; }
// the DMA layer: device address = physical | 1 << 40; refuses physical addresses above 1 << 39
int dmaMaps, dmaLive;
int nmx_xnu_dma_map(void *pci, uint64_t pa, size_t size, uint64_t, uint64_t *dma, void **handle) {
    CHECK(pci == &gfx); CHECK(size % 4096 == 0);
    if (pa >= (1ull << 39)) return 1;
    ++dmaMaps; ++dmaLive; *dma = pa | (1ull << 40); *handle = &dmaLive; return 0;
}
void nmx_xnu_dma_unmap(void *handle) { CHECK(handle == &dmaLive); --dmaLive; }
// #676: the page layer counts the device pages the GPU may name while a run is mapped
int ownExtPages;
extern "C" void nmx_own_ext(uint64_t pa, uint64_t len, int add) {
    CHECK(pa & (1ull << 40)); CHECK(len % 4096 == 0);
    ownExtPages += (add ? 1 : -1) * int(len / 4096); CHECK(ownExtPages >= 0);
}

static void selectorsWithoutDisplay() {
    probed = false;
    BsxeScanoutPin pin = {BSXE_SCANOUT_PIN_VERSION, BSXE_SCANOUT_FORMAT_BGRA, &gfx, 64, 64, 256, nullptr, 0};
    CHECK_EQ(invoke("bsxeScanoutPin", &pin), kIOReturnUnsupported);
    CHECK_EQ(fbCreates, 0);
    bindResult = -EOPNOTSUPP;
    BsxeKmsBind b = {}; b.version = BSXE_KMS_VERSION;
    CHECK_EQ(invoke("bsxeKmsBind", &b), kIOReturnUnsupported);
    CHECK_EQ(headBinds, 1); CHECK_EQ(headBindSlot, 0u); CHECK_EQ(headBindRc, -EOPNOTSUPP);
    CHECK_EQ(invoke("bsxeKmsBind"), kIOReturnBadArgument);
    CHECK_EQ(headBinds, 1);  // no request: nothing to report
    CHECK_EQ(invoke("bsxeKmsUnbind"), kIOReturnBadArgument); CHECK_EQ(unbinds, 0);
    CHECK_EQ(invoke("bsxeDrmClose"), kIOReturnBadArgument);    // other selectors untouched
    // #989: without xe's display the announcement is a name the nub does not know, as on a nub before #989
    BsxeKmsTransaction t = {BSXE_KMS_TRANSACTION_VERSION, 0};
    CHECK_EQ(invoke("bsxeKmsTransaction", &t), kIOReturnUnsupported); CHECK_EQ(transactions, 0);
}

static void selectorsWithDisplay() {
    probed = true;
    BsxeScanoutPin pin = {BSXE_SCANOUT_PIN_VERSION, BSXE_SCANOUT_FORMAT_BGRA, &gfx, 64, 64, 256, nullptr, 77};
    CHECK_EQ(invoke("bsxeScanoutPin", &pin), kIOReturnSuccess);
    CHECK_EQ(fbCreates, 1); CHECK(pin.pin == &fakeFb); CHECK_EQ(pin.gpuAddress, 0u);
    CHECK_EQ(fbFormat, BSXE_KMS_FORMAT_BGRA);
    CHECK_EQ(invoke("bsxeScanoutUnpin", pin.pin), kIOReturnSuccess); CHECK_EQ(fbPuts, 1);
    // #128 X5b-1: an 'l10r' surface becomes a framebuffer of its own format; 'w30r' is refused with nothing made
    pin.format = BSXE_SCANOUT_FORMAT_L10R; pin.pin = nullptr;
    CHECK_EQ(invoke("bsxeScanoutPin", &pin), kIOReturnSuccess);
    CHECK_EQ(fbCreates, 2); CHECK_EQ(fbFormat, BSXE_KMS_FORMAT_L10R); CHECK(pin.pin == &fakeFb);
    CHECK_EQ(invoke("bsxeScanoutUnpin", pin.pin), kIOReturnSuccess); CHECK_EQ(fbPuts, 2);
    pin.format = 0x77333072u; pin.pin = &fakeFb;   // 'w30r'
    CHECK_EQ(invoke("bsxeScanoutPin", &pin), kIOReturnUnsupported);
    CHECK_EQ(fbCreates, 2); CHECK(pin.pin == nullptr);
    pin.format = BSXE_SCANOUT_FORMAT_BGRA;
    fbError = -EINVAL;
    CHECK_EQ(invoke("bsxeScanoutPin", &pin), kIOReturnBadArgument);
    fbError = -EIO;
    CHECK_EQ(invoke("bsxeScanoutPin", &pin), kIOReturnDMAError);
    fbError = 0;
    pin.version = 2;
    CHECK_EQ(invoke("bsxeScanoutPin", &pin), kIOReturnBadArgument);
    BsxeKmsBind b = {}; b.version = BSXE_KMS_VERSION;
    bindResult = 0; CHECK_EQ(invoke("bsxeKmsBind", &b), kIOReturnSuccess);
    bindResult = -EBUSY; CHECK_EQ(invoke("bsxeKmsBind", &b), kIOReturnBusy);
    bindResult = -EINVAL; CHECK_EQ(invoke("bsxeKmsBind", &b), kIOReturnBadArgument);
    bindResult = -ENOMEM; CHECK_EQ(invoke("bsxeKmsBind", &b), kIOReturnNoMemory);
    CHECK_EQ(invoke("bsxeKmsUnbind", &b), kIOReturnSuccess); CHECK_EQ(unbinds, 1);
    // #989: the announcement reaches the bridge with its slot; another version does not
    BsxeKmsTransaction t = {BSXE_KMS_TRANSACTION_VERSION, 2};
    CHECK_EQ(invoke("bsxeKmsTransaction", &t), kIOReturnSuccess); CHECK_EQ(transactions, 1); CHECK_EQ(transactionSlot, 2u);
    transactionResult = -ENODEV; CHECK_EQ(invoke("bsxeKmsTransaction", &t), kIOReturnNotReady);
    transactionResult = -EINVAL; CHECK_EQ(invoke("bsxeKmsTransaction", &t), kIOReturnBadArgument);
    CHECK_EQ(transactions, 3);
    t.version = BSXE_KMS_TRANSACTION_VERSION + 1;
    CHECK_EQ(invoke("bsxeKmsTransaction", &t), kIOReturnBadArgument);
    CHECK_EQ(invoke("bsxeKmsTransaction"), kIOReturnBadArgument); CHECK_EQ(transactions, 3);
}

static const volatile void *flushedVa; static size_t flushedLen; static int flushes;
namespace bsxe { void clflushRange(const volatile void *va, size_t len) { flushedVa = va; flushedLen = len; ++flushes; } }

// #986: the import's descriptor is mapped read-only, every byte of it written to memory, and the mapping released;
// a physical range (no descriptor) has nothing to flush.
static void memoryFlush() {
    IOMemoryDescriptor md;
    md.segments = {{0x100000, 0x3000}, {0x200000, 0x1000}};
    void *cookie = nullptr; const bsxe_kms_run *runs = nullptr; uint32_t count = 0;
    CHECK_EQ(bsxe_kms_memory_map(&md, 0, 0x4000, &cookie, &runs, &count), 0);
    CHECK_EQ(bsxe_kms_memory_flush(cookie), 0);
    CHECK_EQ(flushes, 1); CHECK(flushedVa == reinterpret_cast<const void *>(md.mapAddress)); CHECK_EQ(flushedLen, size_t(0x4000));
    CHECK_EQ(md.maps, 1); CHECK_EQ(md.mapsLive, 0); CHECK_EQ(md.mapOptions, kIOMapAnywhere | kIOMapReadOnly);
    md.failMap = true;
    CHECK_EQ(bsxe_kms_memory_flush(cookie), -ENOMEM); CHECK_EQ(flushes, 1);
    bsxe_kms_memory_unmap(cookie);
    CHECK_EQ(bsxe_kms_memory_flush(nullptr), -EINVAL);
    CHECK_EQ(bsxe_kms_memory_map(nullptr, 0x300000, 0x1000, &cookie, &runs, &count), 0);
    CHECK_EQ(bsxe_kms_memory_flush(cookie), -EINVAL); CHECK_EQ(flushes, 1);
    bsxe_kms_memory_unmap(cookie);
}

static void memoryMap() {
    IOMemoryDescriptor md;
    md.segments = {{0x100000, 0x3000}, {0x200000, 0x1000}};
    void *cookie = nullptr; const bsxe_kms_run *runs = nullptr; uint32_t count = 0;
    int live = ioMallocLive();
    CHECK_EQ(bsxe_kms_memory_map(&md, 0, 0x4000, &cookie, &runs, &count), 0);
    CHECK_EQ(count, 2u); CHECK_EQ(runs[0].addr, 0x100000ull | (1ull << 40)); CHECK_EQ(runs[0].bytes, 0x3000u);
    CHECK_EQ(runs[1].addr, 0x200000ull | (1ull << 40)); CHECK_EQ(md.retains, 1); CHECK_EQ(md.prepares, 1);
    CHECK_EQ(ownExtPages, 4);
    bsxe_kms_memory_unmap(cookie);
    CHECK_EQ(dmaLive, 0); CHECK_EQ(md.retains, 0); CHECK_EQ(md.completes, 1); CHECK_EQ(ioMallocLive(), live);
    CHECK_EQ(ownExtPages, 0);
    // a segment the DMA layer refuses: the first run is unmapped again and the descriptor released
    md.segments = {{0x100000, 0x1000}, {1ull << 39, 0x1000}};
    CHECK_EQ(bsxe_kms_memory_map(&md, 0, 0x2000, &cookie, &runs, &count), -EIO);
    CHECK_EQ(dmaLive, 0); CHECK_EQ(md.retains, 0); CHECK_EQ(md.completes, 2); CHECK_EQ(ioMallocLive(), live);
    CHECK_EQ(ownExtPages, 0);
    md.failPrepare = true;
    md.segments = {{0x100000, 0x1000}};
    CHECK_EQ(bsxe_kms_memory_map(&md, 0, 0x1000, &cookie, &runs, &count), -EIO);
    CHECK_EQ(md.retains, 0); CHECK_EQ(ioMallocLive(), live);
    md.failPrepare = false;
    CHECK_EQ(bsxe_kms_memory_map(&md, 0, 0x2000, &cookie, &runs, &count), -EINVAL);     // shorter than asked
    CHECK_EQ(bsxe_kms_memory_map(&md, 0, 0x1800, &cookie, &runs, &count), -EINVAL);     // not page sized
    md.segments = {{0x100800, 0x1000}};
    CHECK_EQ(bsxe_kms_memory_map(&md, 0, 0x1000, &cookie, &runs, &count), -EINVAL);     // unaligned page
    CHECK_EQ(dmaLive, 0); CHECK_EQ(md.retains, 0); CHECK_EQ(ioMallocLive(), live);
    // the firmware RAM block: one physical range
    CHECK_EQ(bsxe_kms_memory_map(nullptr, 0x40000000, 0x2000, &cookie, &runs, &count), 0);
    CHECK_EQ(count, 1u); CHECK_EQ(runs[0].addr, 0x40000000ull | (1ull << 40)); CHECK_EQ(runs[0].bytes, 0x2000u);
    bsxe_kms_memory_unmap(cookie);
    CHECK_EQ(dmaLive, 0); CHECK_EQ(ioMallocLive(), live);
    CHECK_EQ(bsxe_kms_memory_map(nullptr, 0, 0x2000, &cookie, &runs, &count), -EINVAL);
}

int main() {
    selectorsWithoutDisplay();
    selectorsWithDisplay();
    memoryMap();
    memoryFlush();
    return finishSuite("kms-nub");
}
