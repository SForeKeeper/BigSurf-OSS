// SPDX-License-Identifier: MIT
// BigSurfIntelFramebuffer (#44) compiled from the production source against the
// tests/sdk IOKit stand-in, on the H4 Surface registry: GFX0 with BAR0, BAR2,
// the 2 MiB firmware range and DisplayEarly's RAM block 0xf1d4000 + 0x301000
// appended as range 3, a BigSurfDisplayEarly child that redirected, and the
// console at phys|1, 1024x768, stride 4096.
#include "../BigSurfFramebuffer.cpp"
#include <sys/errno.h>
#include <cstdio>
#include <atomic>
#include <thread>
#include <condition_variable>
#include <functional>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <stdexcept>
#include <chrono>
#include <algorithm>
#include <vector>
#include <memory>
#include <string>

static unsigned passed = 0, failed = 0;
static void require(bool ok, const char *message) { if (!ok) throw std::runtime_error(message); }
#define CHECK(...) require(bool((__VA_ARGS__)), #__VA_ARGS__)
static void test(const std::string &name, const std::function<void()> &body) {
    try { body(); ++passed; std::printf("{\"case\":\"%s\",\"verdict\":\"PASS\"}\n", name.c_str()); }
    catch (const std::exception &error) {
        ++failed;
        std::fprintf(stderr, "%s: %s\n", name.c_str(), error.what());
        std::printf("{\"case\":\"%s\",\"verdict\":\"FAIL\"}\n", name.c_str());
    }
    std::fflush(stdout);
}

namespace {
// A service whose metaclass and registry names are BigSurfDisplayEarly's (or not).
class FakeEarly final : public IOService {
public:
    explicit FakeEarly(const char *meta = "BigSurfDisplayEarly") : meta_(meta) { name = "BigSurfDisplayEarly"; }
    const OSMetaClass *getMetaClass() const override { return &meta_; }
private:
    OSMetaClass meta_;
};
struct Surface {
    IOPCIDevice gfx;
    FakeEarly early;
    IODeviceMemory *ram;
    Surface() {
        mockRegistry().clear();
        mockBootArgs() = {{"bigsurf-display", 2}, {"bigsurf-ram", 3}};
        gfx.deviceMemory = {new IODeviceMemory(0x2014000000, 0x1000000, kIOPCIConfigBaseAddress0),
                            new IODeviceMemory(0x2000000000, 0x10000000, kIOPCIConfigBaseAddress2),
                            new IODeviceMemory(0x80800000, 0x200000, 0),
                            new IODeviceMemory(0xf1d4000, 0x301000, 0)};
        ram = gfx.deviceMemory[3];
        early.setProperty("BigSurfRamScanout", "redirected");
        early.setProperty("BigSurfRamScanoutStep", "done");
        early.setProperty("BigSurfRamScanoutPhysical", 0xf1d4000ULL, 64);
        early.setProperty("BigSurfRamScanoutBytes", 0x301000ULL, 64);
        early.setProperty("BigSurfRamScanoutDeviceMemoryIndex", 3ULL, 32);
        gfx.children = {&early};
        PE_Video &video = IOService::getPlatform()->video;
        video = PE_Video{};
        video.v_baseAddr = 0xf1d4000UL | 1; video.v_rowBytes = 4096;
        video.v_width = 1024; video.v_height = 768; video.v_depth = 32; video.v_display = 1;
    }
    ~Surface() { mockRegistry().clear(); mockBootArgs().clear(); }
    std::string verdict() const { return gfx.string("BigSurfFramebufferAdopt"); }
};
// A larger handoff block used by KMS tests that import a full-panel framebuffer.
void withLargeRamBlock(Surface &s) {
    s.ram->length = 0x1519000;
    s.early.setProperty("BigSurfRamScanoutBytes", 0x1519000ULL, 64);
}
// The panel facts DisplayEarly publishes (Surface eDP-1: LGD 0x07ac,
// 2880x1920, 355.501 MHz, 3000 x 1975 = 60.00 Hz).
void withPanel(Surface &s, unsigned edidBlocks = 1) {
    auto list = new OSArray;
    for (unsigned long long v : {355501000ULL, 2880ULL, 3000ULL, 2928ULL, 2960ULL, 1920ULL, 1975ULL, 1925ULL, 1930ULL, 1ULL})
        list->add(new OSNumber(v, 64));
    s.early.setProperty("BigSurfPanelTiming", list); list->release();
    if (!edidBlocks) return;
    std::vector<uint8_t> edid(128 * edidBlocks);
    for (size_t i = 0; i < edid.size(); ++i) edid[i] = uint8_t(i * 7);
    auto data = new OSData(edid.data(), unsigned(edid.size()));
    s.early.setProperty("BigSurfPanelEdid", data); data->release();
}
struct FlipDone { std::atomic<unsigned> calls{0}; uint64_t tick = 0; };
void flipDone(void *ctx, uint64_t tick) { auto d = static_cast<FlipDone *>(ctx); d->tick = tick; ++d->calls; }
bsaccel::FlipRequest flipTo(uint64_t address, FlipDone &done, void *pin = reinterpret_cast<void *>(1)) {
    return bsaccel::FlipRequest{bsaccel::kFlipVersion, bsaccel::kBGRA, 2880, 1920, 11520, address ? pin : nullptr, address,
                                    flipDone, &done, nullptr, nullptr, {}};
}
// One vblank from the framebuffer's timer, at its deadline.
void tick(IOTimerEventSource *timer) { mockMachTime() = timer->deadline; mockTimerBegin(timer); mockTimerFire(timer); }
struct VBLTest { BigSurfIntelFramebuffer *fb=nullptr; void *handle=nullptr; unsigned count=0; bool unregister=false; };
void vblCallback(OSObject *,void *arg) {
    auto state=static_cast<VBLTest *>(arg); ++state->count;
    if (state->unregister) state->fb->unregisterInterrupt(state->handle);
}
struct VBLBlocking { std::mutex mutex; std::condition_variable cv; bool entered=false,resume=false; };
void vblBlockingCallback(OSObject *,void *arg) {
    auto state=static_cast<VBLBlocking *>(arg); std::unique_lock<std::mutex> lock(state->mutex);
    state->entered=true;state->cv.notify_all();state->cv.wait(lock,[&]{return state->resume;});
}
}

#include "KmsHeadTests.hpp"
#include "EdidTests.hpp"
#include "TakeoverFramebufferTests.hpp"
#include "DisplayPowerTests.hpp"
int main() {
    test("framebuffer.probe_requires_adopt_token_and_ram_redirect", [] {
        Surface s; BigSurfIntelFramebuffer fb; SInt32 score = 21000;
        CHECK(fb.probe(&s.gfx, &score) == &fb);
        mockBootArgs() = {{"bigsurf-ram", 3}}; CHECK(!fb.probe(&s.gfx, &score));
        mockBootArgs() = {{"bigsurf-display", 1}, {"bigsurf-ram", 3}}; CHECK(!fb.probe(&s.gfx, &score));
        mockBootArgs() = {{"bigsurf-display", 3}, {"bigsurf-ram", 3}}; CHECK(!fb.probe(&s.gfx, &score));
        mockBootArgs() = {{"bigsurf-display", 2}}; CHECK(!fb.probe(&s.gfx, &score));
        mockBootArgs() = {{"bigsurf-display", 2}, {"bigsurf-ram", 1}}; CHECK(!fb.probe(&s.gfx, &score));
        mockBootArgs() = {{"bigsurf-display", 2}, {"bigsurf-ram", 3}};
        IOService notPci; CHECK(!fb.probe(&notPci, &score));
    });
    test("framebuffer.not_ready_before_start", [] {
        BigSurfIntelFramebuffer fb; IODisplayModeInformation info; IODisplayModeID mode = 0;
        CHECK(fb.getDisplayModeCount() == 0 && fb.getConnectionCount() == 0);
        CHECK(fb.getInformationForDisplayMode(1, &info) == kIOReturnNotReady);
        CHECK(fb.getDisplayModes(&mode) == kIOReturnNotReady && !fb.getApertureRange(kIOFBSystemAperture));
        CHECK(fb.enableController() == kIOReturnNotReady && !fb.isConsoleDevice());
    });
    test("framebuffer.adopts_surface_h4_without_opening_gfx0", [] {
        Surface s; BigSurfIntelFramebuffer fb; CHECK(fb.start(&s.gfx));
        CHECK(s.verdict() == "adopted" && s.gfx.opens == 0);
        CHECK(fb.string("BigSurfDisplayCapability") == "adopted-early-ram");
        CHECK(fb.number("BigSurfFramebufferAperture") == 0xf1d4000 && fb.number("BigSurfFramebufferApertureBytes") == 0x301000);
        CHECK(fb.number("BigSurfFramebufferRangeIndex") == 3 && fb.number("IOFBMemorySize") == 0x301000);
        CHECK(fb.number("IOFB0Hz") == 1);
        CHECK(fb.isConsoleDevice() && fb.enableController() == kIOReturnSuccess);
        fb.stop(&s.gfx);
        CHECK(!fb.isConsoleDevice() && s.ram->retainCount == 1);
    });
    test("framebuffer.adopts_with_the_102_contract_either_open", [] {
        for (const char *open : {"yielded", "held"}) {
            Surface s; s.early.setProperty("BigSurfRamScanoutContract", 1ULL, 32);
            s.early.setProperty("BigSurfRamScanoutProviderOpen", open);
            BigSurfIntelFramebuffer fb; CHECK(fb.start(&s.gfx) && s.verdict() == "adopted" && s.gfx.opens == 0);
            fb.stop(&s.gfx);
        }
    });
    test("framebuffer.inherited_mode_virtual_returns", [] {
        Surface s; BigSurfIntelFramebuffer fb; CHECK(fb.start(&s.gfx));
        IODisplayModeID mode = 0; CHECK(fb.getDisplayModeCount() == 1);
        CHECK(fb.getDisplayModes(&mode) == kIOReturnSuccess && mode == 1);
        IODisplayModeInformation info; memset(&info, 0xa5, sizeof(info));
        CHECK(fb.getInformationForDisplayMode(1, &info) == kIOReturnSuccess);
        CHECK(info.flags == (kDisplayModeValidFlag | kDisplayModeSafeFlag | kDisplayModeDefaultFlag));
        CHECK(info.nominalWidth == 1024 && info.nominalHeight == 768 && info.maxDepthIndex == 0);
        CHECK(info.refreshRate == 0);
        CHECK(fb.getInformationForDisplayMode(2, &info) == kIOReturnBadArgument);
        IOPixelInformation pixel; memset(&pixel, 0xa5, sizeof(pixel));
        CHECK(fb.getPixelInformation(1, 0, kIOFBSystemAperture, &pixel) == kIOReturnSuccess);
        CHECK(pixel.bytesPerRow == 4096 && pixel.bitsPerPixel == 32 && pixel.pixelType == kIORGBDirectPixels);
        CHECK(pixel.componentCount == 3 && pixel.bitsPerComponent == 8);
        CHECK(pixel.componentMasks[0] == 0xff0000 && pixel.componentMasks[1] == 0xff00 && pixel.componentMasks[2] == 0xff);
        CHECK(!strcmp(pixel.pixelFormat, IO32BitDirectPixels) && pixel.activeWidth == 1024 && pixel.activeHeight == 768);
        CHECK(fb.getPixelInformation(1, 1, kIOFBSystemAperture, &pixel) == kIOReturnBadArgument);
        IOIndex depth = 1; CHECK(fb.getCurrentDisplayMode(&mode, &depth) == kIOReturnSuccess && mode == 1 && !depth);
        CHECK(fb.setDisplayMode(1, 0) == kIOReturnSuccess && fb.setDisplayMode(2, 0) == kIOReturnUnsupported);
        CHECK(fb.setDisplayMode(1, 1) == kIOReturnUnsupported);
        fb.stop(&s.gfx);
    });
    test("framebuffer.full_panel_block_and_mode", [] {
        // DisplayEarly's 0x1519000 block holds the 2880x1920 GOP mode and handoff tail page.
        Surface s; withLargeRamBlock(s); withPanel(s);
        PE_Video &v = IOService::getPlatform()->video; v.v_rowBytes = 11520; v.v_width = 2880; v.v_height = 1920;
        BigSurfIntelFramebuffer fb; CHECK(fb.start(&s.gfx) && s.verdict() == "adopted" && s.gfx.opens == 0);
        CHECK(fb.number("BigSurfFramebufferApertureBytes") == 0x1519000 && fb.number("IOFBMemorySize") == 0x1519000);
        // One inherited mode. HiDPI modes are macOS's display policy, not framebuffer source switches.
        IODisplayModeID modes[2] = {0, 0}; CHECK(fb.getDisplayModeCount() == 1);
        CHECK(fb.getDisplayModes(modes) == kIOReturnSuccess && modes[0] == 1 && modes[1] == 0);
        IODisplayModeInformation info; memset(&info, 0xa5, sizeof(info));
        CHECK(fb.getInformationForDisplayMode(1, &info) == kIOReturnSuccess);
        CHECK(info.nominalWidth == 2880 && info.nominalHeight == 1920 && info.refreshRate != 0);
        CHECK(info.flags == (kDisplayModeValidFlag | kDisplayModeSafeFlag | kDisplayModeDefaultFlag |
                             kDisplayModeNativeFlag | kDisplayModeValidForHiResFlag));
        CHECK(info.imageWidth == 0 && info.imageHeight == 0);
        IOPixelInformation pixel; CHECK(fb.getPixelInformation(1, 0, kIOFBSystemAperture, &pixel) == kIOReturnSuccess);
        CHECK(pixel.bytesPerRow == 11520 && pixel.activeWidth == 2880 && pixel.activeHeight == 1920);
        CHECK(fb.getApertureRange(kIOFBSystemAperture) == s.ram); s.ram->release();
        fb.stop(&s.gfx);
        // A smaller inherited console is valid but not the panel's native mode.
        Surface h2; withPanel(h2);
        BigSurfIntelFramebuffer small; CHECK(small.start(&h2.gfx));
        CHECK(small.getInformationForDisplayMode(1, &info) == kIOReturnSuccess &&
              info.flags == (kDisplayModeValidFlag | kDisplayModeSafeFlag | kDisplayModeDefaultFlag));
        small.stop(&h2.gfx);
        // A 1024x768-sized block under the native console is refused (IONDRV keeps GFX0).
        Surface shortBlock; PE_Video &w = IOService::getPlatform()->video;
        w.v_rowBytes = 11520; w.v_width = 2880; w.v_height = 1920;
        BigSurfIntelFramebuffer refused; CHECK(!refused.start(&shortBlock.gfx) && shortBlock.verdict() == "refused-console-extent");
    });
    test("framebuffer.aperture_is_the_early_range_one_reference_per_call", [] {
        Surface s; BigSurfIntelFramebuffer fb; CHECK(fb.start(&s.gfx));
        IODeviceMemory *memory = s.ram;
        CHECK(memory->retainCount == 2);
        CHECK(fb.getApertureRange(kIOFBSystemAperture) == memory && memory->retainCount == 3);
        CHECK(fb.getVRAMRange() == memory && memory->retainCount == 4);
        CHECK(!fb.getApertureRange(IOPixelAperture(1)) && memory->retainCount == 4);
        memory->release(); memory->release();
        fb.stop(&s.gfx); CHECK(memory->retainCount == 1);
        CHECK(!fb.getApertureRange(kIOFBSystemAperture));
    });
    test("framebuffer.refusals_leave_gfx0_to_iondrv", [] {
        struct Case { const char *expected; std::function<void(Surface &)> edit; };
        static IOFramebuffer other; static FakeEarly second; static FakeEarly impostor("BigSurfXe");
        const Case cases[] = {
            {"refused-other-framebuffer", [](Surface &) { mockRegistry() = {&other}; }},
            {"refused-no-early", [](Surface &s) { s.gfx.children.clear(); }},
            {"refused-no-early", [](Surface &s) { s.gfx.children = {&impostor}; }},
            {"refused-no-early", [](Surface &s) { s.early.name = "BigSurfDisplayEarlyX"; }},
            {"refused-many-early", [](Surface &s) { s.gfx.children.push_back(&second); }},
            {"refused-not-redirected", [](Surface &s) { s.early.setProperty("BigSurfRamScanout", "rolled-back"); }},
            {"refused-not-redirected", [](Surface &s) { s.early.setProperty("BigSurfRamScanout", 1ULL, 32); }},
            {"refused-step-not-done", [](Surface &s) { s.early.setProperty("BigSurfRamScanoutStep", "verify"); }},
            {"refused-missing-facts", [](Surface &s) { s.early.setProperty("BigSurfRamScanoutDeviceMemoryIndex", "3"); }},
            {"refused-console-in-bar", [](Surface &) {
                PE_Video &v = IOService::getPlatform()->video;
                v.v_baseAddr = 0x2000800000UL | 1; v.v_rowBytes = 12288; v.v_width = 2880; v.v_height = 1920; }},
            {"refused-console-base", [](Surface &) { IOService::getPlatform()->video.v_baseAddr = 0xffffff9000000000UL; }},
            {"refused-range-is-bar", [](Surface &s) { s.ram->tag = kIOPCIConfigBaseAddress3; }},
            {"refused-range-mismatch", [](Surface &s) { s.ram->length = 0x300000; }},
            {"refused-range-index", [](Surface &s) { s.gfx.deviceMemory.pop_back(); s.ram->release(); }},
            {"refused-no-bars", [](Surface &s) { s.gfx.deviceMemory[1]->tag = 0; }},
        };
        for (const auto &c : cases) {
            Surface s; c.edit(s);
            const int before = s.gfx.deviceMemory.size() == 4 ? s.ram->retainCount : 0;
            BigSurfIntelFramebuffer fb; CHECK(!fb.start(&s.gfx));
            if (s.verdict() != c.expected) throw std::runtime_error(std::string(c.expected) + " got " + s.verdict());
            CHECK(s.gfx.opens == 0 && !fb.isConsoleDevice() && !fb.getApertureRange(kIOFBSystemAperture));
            CHECK(s.gfx.deviceMemory.size() != 4 || s.ram->retainCount == before);
        }
    });
    test("framebuffer.enable_refuses_a_later_second_framebuffer", [] {
        Surface s; BigSurfIntelFramebuffer fb; CHECK(fb.start(&s.gfx));
        IOFramebuffer other; mockRegistry() = {&fb, &other};
        CHECK(fb.enableController() == kIOReturnNotReady);
        mockRegistry() = {&fb}; CHECK(fb.enableController() == kIOReturnSuccess);
        fb.stop(&s.gfx);
    });
    test("framebuffer.connection_enable_is_a_no_op_and_power_is_refused", [] {
        Surface s; BigSurfIntelFramebuffer fb; CHECK(fb.start(&s.gfx));
        uintptr_t value = 0;
        CHECK(fb.getAttributeForConnection(0, kConnectionEnable, &value) == kIOReturnSuccess && value == 1);
        CHECK(fb.setAttributeForConnection(0, kConnectionEnable, 0) == kIOReturnSuccess);
        CHECK(fb.setAttributeForConnection(0, kConnectionEnable, 1) == kIOReturnSuccess);
        CHECK(fb.setAttributeForConnection(0, kConnectionEnable, 2) == kIOReturnUnsupported);
        CHECK(fb.setAttributeForConnection(0, kConnectionPower, 0) == kIOReturnUnsupported);
        CHECK(fb.setAttributeForConnection(1, kConnectionEnable, 1) == kIOReturnBadArgument);
        fb.stop(&s.gfx);
    });
    test("boot-hold.disabled_and_timeout", [] {
        Surface s; BigSurfIntelFramebuffer fb; CHECK(fb.start(&s.gfx));
        CHECK(mockBusy()[&fb] == 0 && !mockLastTimer()); fb.stop(&s.gfx);
        BigSurfIntelFramebuffer held; mockBootArgs()["bigsurf-accel-boot"]=1; mockBootArgs()["bigsurfxe"]=1;
        bool acquiredBeforeSchedule=false;
        mockBusyNotifier()=[&](void *,int delta) { if (delta==1) acquiredBeforeSchedule=mockLastTimer() && !mockLastTimer()->pending; };
        CHECK(held.start(&s.gfx)); mockBusyNotifier()={}; CHECK(acquiredBeforeSchedule);
        auto timer=mockLastTimer(); CHECK(timer && timer->pending && timer->deadline==15000000000ULL);
        CHECK(mockBusy()[&held]==1 && held.retainCount==1); mockTimerBegin(timer); mockTimerFire(timer);
        CHECK(mockBusy()[&held]==0 && held.retainCount==1 && mockLastTimer()==timer);
        CHECK(held.isConsoleDevice()); held.stop(&s.gfx); CHECK(mockBusy()[&held]==0 && !mockLastTimer()); held.free();
    });
    test("boot-hold.actual_outcome_deadline_and_stop", [] {
        mockBootArgs()["bigsurf-accel-boot"]=1; mockBootArgs()["bigsurfxe"]=1;
        OSSymbol get(BigSurfBoot::getOutcome), finish(BigSurfBoot::finishOutcome), fail(BigSurfBoot::failOutcome);
        for (unsigned variant=0; variant<5; ++variant) {
            Surface s; mockBootArgs()["bigsurf-accel-boot"]=1; mockBootArgs()["bigsurfxe"]=1; BigSurfIntelFramebuffer fb; mockMachTime()=100000000; CHECK(fb.start(&s.gfx));
            BigSurfBoot::Outcome *out=nullptr;
            CHECK(fb.callPlatformFunction(&get,false,&out,nullptr,nullptr,nullptr)==0 && out);
            CHECK(out->deadline==15100000000ULL && BigSurfBoot::load(out)==BigSurfBoot::State::Pending);
            int drops=0; mockBusyNotifier()=[&](void *owner,int delta){if(owner==&fb && delta==-1)++drops;};
            if (variant==0) { mockMachTime()=out->deadline-1; CHECK(fb.callPlatformFunction(&finish,false,nullptr,nullptr,nullptr,nullptr)==0); CHECK(BigSurfBoot::load(out)==BigSurfBoot::State::Ready); }
            if (variant==1) { mockMachTime()=out->deadline; CHECK(fb.callPlatformFunction(&finish,false,nullptr,nullptr,nullptr,nullptr)==kIOReturnNotReady); CHECK(BigSurfBoot::load(out)==BigSurfBoot::State::Fallback); }
            if (variant==2) { CHECK(fb.callPlatformFunction(&fail,false,nullptr,nullptr,nullptr,nullptr)==kIOReturnNotReady); CHECK(BigSurfBoot::load(out)==BigSurfBoot::State::Fallback); }
            if (variant==3) { fb.stop(&s.gfx); CHECK(BigSurfBoot::load(out)==BigSurfBoot::State::Stopped); }
            if (variant==4) { auto timer=mockLastTimer(); mockMachTime()=out->deadline; mockTimerBegin(timer); mockTimerFire(timer); CHECK(BigSurfBoot::load(out)==BigSurfBoot::State::Fallback); }
            CHECK(drops==1 && mockBusy()[&fb]==0);
            CHECK(fb.callPlatformFunction(&finish,false,nullptr,nullptr,nullptr,nullptr)==kIOReturnNotReady);
            CHECK(drops==1); fb.stop(&s.gfx); CHECK(drops==1); mockBusyNotifier()={}; fb.free();
        }
    });
    test("boot-hold.terminal_observers_and_reentrant_stop", [] {
        for (int timeout=0; timeout<2; ++timeout) {
            Surface s; mockBootArgs()["bigsurf-accel-boot"]=1; mockBootArgs()["bigsurfxe"]=1;
            BigSurfIntelFramebuffer fb; CHECK(fb.start(&s.gfx)); auto timer=mockLastTimer();
            int messages=0,drops=0; const char *expected=timeout?"timeout":"stopped";
            mockMessageClients()=[&](void *owner,UInt32 type){ if(owner==&fb && type==BigSurfBoot::changedMessage){++messages; CHECK(fb.string("BigSurfBootHold")==expected);} };
            mockBusyNotifier()=[&](void *owner,int delta){if(owner==&fb && delta==-1){++drops; CHECK(fb.string("BigSurfBootHold")==expected); if(timeout)fb.stop(&s.gfx);}};
            if(timeout){mockTimerBegin(timer);mockTimerFire(timer);}else fb.stop(&s.gfx);
            CHECK(drops==1 && mockBusy()[&fb]==0 && messages>=1 && fb.retainCount==1);
            mockMessageClients()={};mockBusyNotifier()={};fb.free();
        }
    });
    test("boot-hold.cancel_and_running_callback_drain", [] {
        Surface s; mockBootArgs()["bigsurf-accel-boot"]=1; mockBootArgs()["bigsurfxe"]=1;
        BigSurfIntelFramebuffer cancelled; CHECK(cancelled.start(&s.gfx)); CHECK(mockBusy()[&cancelled]==1);
        cancelled.stop(&s.gfx); CHECK(mockBusy()[&cancelled]==0 && cancelled.retainCount==1 && !mockLastTimer()); cancelled.free();
        BigSurfIntelFramebuffer running; CHECK(running.start(&s.gfx)); auto timer=mockLastTimer(); mockTimerBegin(timer);
        running.stop(&s.gfx); CHECK(mockBusy()[&running]==0 && running.retainCount==1 && mockLastTimer()==timer);
        mockTimerFire(timer); CHECK(mockBusy()[&running]==0 && running.retainCount==1 && !mockLastTimer()); running.free();
    });
    test("boot-hold.timeout_notifier_reenters_stop", [] {
        Surface s; mockBootArgs()["bigsurf-accel-boot"]=1; mockBootArgs()["bigsurfxe"]=1;
        BigSurfIntelFramebuffer fb; CHECK(fb.start(&s.gfx)); auto timer=mockLastTimer();
        mockBusyNotifier()=[&](void *owner,int delta) { if(owner==&fb && delta==-1) fb.stop(&s.gfx); };
        mockTimerBegin(timer); mockTimerFire(timer); mockBusyNotifier()={};
        CHECK(mockBusy()[&fb]==0 && fb.retainCount==1 && !mockLastTimer()); fb.free();
    });
    test("boot-hold.threaded_timeout_excludes_stop", [] {
        Surface s; mockBootArgs()["bigsurf-accel-boot"]=1; mockBootArgs()["bigsurfxe"]=1;
        BigSurfIntelFramebuffer fb; CHECK(fb.start(&s.gfx)); auto timer=mockLastTimer(); mockTimerBegin(timer);
        std::mutex mutex; std::condition_variable cv; bool inDecrement=false, stopAttempted=false, resume=false;
        std::atomic<int> decrements{0}, superStops{0}; int stopsAtGate=0;
        mockBusyNotifier()=[&](void *owner,int delta) {
            if (owner==&fb && delta==-1) { ++decrements; std::unique_lock<std::mutex> lock(mutex); inDecrement=true; cv.notify_all(); cv.wait(lock,[&]{return resume;}); }
        };
        mockSuperStop()=[&]{++superStops;};
        std::thread timeout([&]{mockTimerFire(timer);});
        { std::unique_lock<std::mutex> lock(mutex); cv.wait(lock,[&]{return inDecrement;}); }
        mockBeforeWorkloopAction()=[&](void *) {
            std::lock_guard<std::mutex> lock(mutex);
            if (!stopAttempted) { stopsAtGate=superStops; stopAttempted=true; cv.notify_all(); }
        };
        std::thread stop([&]{fb.stop(&s.gfx);});
        bool stopWasExcluded = false;
        { std::unique_lock<std::mutex> lock(mutex); cv.wait(lock,[&]{return stopAttempted;}); stopWasExcluded = decrements==1; resume=true; }
        cv.notify_all(); timeout.join(); stop.join();
        mockBusyNotifier()={}; mockBeforeWorkloopAction()={}; mockSuperStop()={};
        CHECK(stopWasExcluded); CHECK(superStops>stopsAtGate && decrements==1 && mockBusy()[&fb]==0); CHECK(fb.retainCount==1 && !mockLastTimer()); fb.free();
    });
    test("boot-hold.threaded_stop_precedes_running_timeout", [] {
        Surface s; mockBootArgs()["bigsurf-accel-boot"]=1; mockBootArgs()["bigsurfxe"]=1;
        BigSurfIntelFramebuffer fb; CHECK(fb.start(&s.gfx)); auto timer=mockLastTimer(); mockTimerBegin(timer);
        std::mutex mutex; std::condition_variable cv; bool timeoutWaiting=false, resume=false;
        std::atomic<int> decrements{0}, superStops{0};
        mockBusyNotifier()=[&](void *owner,int delta) { if(owner==&fb && delta==-1) ++decrements; };
        mockBeforeWorkloopAction()=[&](void *reason) {
            if (reinterpret_cast<uintptr_t>(reason)==1) { std::unique_lock<std::mutex> lock(mutex); timeoutWaiting=true; cv.notify_all(); cv.wait(lock,[&]{return resume;}); }
        };
        mockSuperStop()=[&]{++superStops;};
        std::thread timeout([&]{mockTimerFire(timer);});
        { std::unique_lock<std::mutex> lock(mutex); cv.wait(lock,[&]{return timeoutWaiting;}); }
        std::thread stop([&]{fb.stop(&s.gfx);}); stop.join();
        const int stopsAfterStop=superStops;
        const bool stopCompletedFirst = stopsAfterStop>0 && decrements==1 && mockBusy()[&fb]==0 &&
                                        fb.retainCount==1 && mockLastTimer()==timer;
        { std::lock_guard<std::mutex> lock(mutex); resume=true; } cv.notify_all(); timeout.join();
        mockBusyNotifier()={}; mockBeforeWorkloopAction()={}; mockSuperStop()={};
        CHECK(stopCompletedFirst); CHECK(superStops==stopsAfterStop && decrements==1 && fb.retainCount==1 && !mockLastTimer()); fb.free();
    });
    test("boot-hold.resource_and_super_start_failure", [] {
        Surface s; mockBootArgs()["bigsurf-accel-boot"]=1; mockBootArgs()["bigsurfxe"]=1;
        BigSurfIntelFramebuffer noLock; mockLockFailure()=true; CHECK(noLock.start(&s.gfx)); mockLockFailure()=false;
        CHECK(mockBusy()[&noLock]==0 && !mockLastTimer()); noLock.stop(&s.gfx); noLock.free();
        BigSurfIntelFramebuffer noTimer; mockTimerFailure()=true; CHECK(noTimer.start(&s.gfx)); mockTimerFailure()=false;
        CHECK(mockBusy()[&noTimer]==0 && !mockLastTimer()); noTimer.stop(&s.gfx); noTimer.free();
        BigSurfIntelFramebuffer failed; mockSuperStartFailure()=true; CHECK(!failed.start(&s.gfx)); mockSuperStartFailure()=false;
        CHECK(mockBusy()[&failed]==0 && failed.retainCount==1 && !mockLastTimer()); failed.free();
    });
    test("framebuffer.vblank_grid_and_lifecycle", [] {
        Surface s; BigSurfIntelFramebuffer fb; CHECK(fb.start(&s.gfx)); CHECK(fb.number("IOFBDependentIndex")==0);
        auto index=dynamic_cast<OSNumber *>(fb.copyProperty("IOFBDependentIndex"));CHECK(index && index->bits==32);index->release();
        VBLTest v{&fb};void *handle=nullptr;CHECK(fb.registerForInterruptType(0,vblCallback,nullptr,&v,&handle)==kIOReturnUnsupported);
        CHECK(fb.registerForInterruptType(kIOFBVBLInterruptType,vblCallback,nullptr,&v,&handle)==0 && handle);
        v.handle=handle;auto timer=mockLastTimer();CHECK(timer && timer->pending);
        uint64_t first=timer->deadline;mockMachTime()=first+50000001;mockTimerBegin(timer);mockTimerFire(timer);
        CHECK(v.count==1 && fb.number("BigSurfVBLDelivered")==1 && timer->pending);
        CHECK(timer->deadline>mockMachTime() && (timer->deadline-first)%16666667==0);
        CHECK(fb.setInterruptState(handle,0)==0 && !timer->pending);
        CHECK(fb.setInterruptState(handle,1)==0 && timer->pending);
        v.unregister=true;mockMachTime()=timer->deadline;mockTimerBegin(timer);mockTimerFire(timer);
        CHECK(v.count==2 && !timer->pending);CHECK(fb.setInterruptState(handle,1)==kIOReturnBadArgument);
        fb.stop(&s.gfx);fb.free();
    });
    test("framebuffer.vblank_stop_waits_for_callback", [] {
        Surface s;BigSurfIntelFramebuffer fb;CHECK(fb.start(&s.gfx));VBLBlocking state;void *handle=nullptr;
        CHECK(fb.registerForInterruptType(kIOFBVBLInterruptType,vblBlockingCallback,nullptr,&state,&handle)==0);
        auto timer=mockLastTimer();mockMachTime()=timer->deadline;mockTimerBegin(timer);
        std::atomic<bool> attempting{false},stopped{false};
        std::thread callback([&]{mockTimerFire(timer);});
        {std::unique_lock<std::mutex> lock(state.mutex);state.cv.wait(lock,[&]{return state.entered;});}
        std::thread closer([&]{attempting=true;fb.stop(&s.gfx);stopped=true;});while(!attempting)std::this_thread::yield();
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        CHECK(!stopped);{std::lock_guard<std::mutex> lock(state.mutex);state.resume=true;}state.cv.notify_all();
        callback.join();closer.join();CHECK(stopped && !mockLastTimer());fb.free();
    });
    test("framebuffer.vblank_stop_cancels_pending", [] {
        Surface s;BigSurfIntelFramebuffer fb;CHECK(fb.start(&s.gfx));VBLTest v{&fb};void *handle=nullptr;
        CHECK(fb.registerForInterruptType(kIOFBVBLInterruptType,vblCallback,nullptr,&v,&handle)==0);
        auto timer=mockLastTimer();mockTimerBegin(timer);fb.stop(&s.gfx);mockTimerFire(timer);
        CHECK(v.count==0 && !mockLastTimer());fb.free();
    });
    test("vbl.two_registrations_both_called_a_disabled_one_not", [] {
        Surface s; BigSurfIntelFramebuffer fb; CHECK(fb.start(&s.gfx));
        CHECK(fb.number("BigSurfVBLRegistrations") == 0 && fb.string("BigSurfVBLSource") == "timer");
        VBLTest a{&fb}, b{&fb}; void *ha = nullptr, *hb = nullptr;
        CHECK(fb.registerForInterruptType(kIOFBVBLInterruptType, vblCallback, nullptr, &a, &ha) == 0);
        CHECK(fb.registerForInterruptType(kIOFBVBLInterruptType, vblCallback, nullptr, &b, &hb) == 0 && ha != hb);
        CHECK(fb.number("BigSurfVBLRegistrations") == 2);
        auto timer = mockLastTimer(); tick(timer); CHECK(a.count == 1 && b.count == 1);
        CHECK(fb.setInterruptState(hb, 0) == 0); tick(timer); CHECK(a.count == 2 && b.count == 1);
        CHECK(fb.setInterruptState(hb, 2) == kIOReturnBadArgument);
        VBLTest c{&fb}; void *hc = nullptr, *hd = nullptr, *he = nullptr;
        CHECK(fb.registerForInterruptType(kIOFBVBLInterruptType, vblCallback, nullptr, &c, &hc) == 0);
        CHECK(fb.registerForInterruptType(kIOFBVBLInterruptType, vblCallback, nullptr, &c, &hd) == 0);
        CHECK(fb.registerForInterruptType(kIOFBVBLInterruptType, vblCallback, nullptr, &c, &he) == kIOReturnNoResources);
        CHECK(fb.unregisterInterrupt(ha) == 0 && fb.number("BigSurfVBLRegistrations") == 3);
        CHECK(fb.unregisterInterrupt(ha) == kIOReturnBadArgument && fb.setInterruptState(ha, 1) == kIOReturnBadArgument);
        fb.stop(&s.gfx); fb.free();
    });
    test("vbl.unregister_during_dispatch", [] {
        Surface s; BigSurfIntelFramebuffer fb; CHECK(fb.start(&s.gfx));
        VBLTest a{&fb}, b{&fb}; void *ha = nullptr, *hb = nullptr;
        CHECK(fb.registerForInterruptType(kIOFBVBLInterruptType, vblCallback, nullptr, &a, &ha) == 0);
        CHECK(fb.registerForInterruptType(kIOFBVBLInterruptType, vblCallback, nullptr, &b, &hb) == 0);
        a.handle = hb; a.unregister = true; auto timer = mockLastTimer();
        tick(timer); CHECK(a.count == 1 && b.count == 0 && fb.number("BigSurfVBLRegistrations") == 1);
        a.handle = ha; tick(timer); CHECK(a.count == 2 && fb.number("BigSurfVBLRegistrations") == 0);
        CHECK(!timer->pending); // nothing enabled, no flip pending: the source stops
        fb.stop(&s.gfx); fb.free();
    });
    test("panel.timing_from_display_early_edid_waits_for_kms", [] {
        Surface s; withLargeRamBlock(s); withPanel(s, 2); BigSurfIntelFramebuffer fb; CHECK(fb.start(&s.gfx));
        CHECK(fb.number("IOFB0Hz") == ~0ULL);
        IODisplayModeInformation info;
        CHECK(fb.getInformationForDisplayMode(1, &info) == 0 && info.refreshRate == uint32_t((355501000ULL << 16) / (3000ULL * 1975)));
        CHECK(info.refreshRate >> 16 == 60);
        IOTimingInformation t; std::memset(&t, 0xff, sizeof t);
        CHECK(fb.getTimingInfoForDisplayMode(1, &t) == 0 &&
              t.flags == (kIODetailedTimingValid | kIOScalingInfoValid) && t.appleTimingID == kIOTimingIDInvalid);
        const auto &v = t.detailedInfo.v2;
        CHECK(v.pixelClock == 355501000 && v.minPixelClock == 355501000 && v.maxPixelClock == 355501000);
        CHECK(v.horizontalActive == 2880 && v.horizontalBlanking == 120 && v.horizontalSyncOffset == 48 && v.horizontalSyncPulseWidth == 32);
        CHECK(v.verticalActive == 1920 && v.verticalBlanking == 55 && v.verticalSyncOffset == 5 && v.verticalSyncPulseWidth == 5);
        CHECK(v.horizontalSyncConfig == kIOSyncPositivePolarity && v.verticalSyncConfig == 0);
        CHECK(v.horizontalScaled == 1024 && v.verticalScaled == 768);
        CHECK(fb.getTimingInfoForDisplayMode(2, &t) == kIOReturnBadArgument);
        uintptr_t value = 0;
        CHECK(fb.getAttributeForConnection(0, kConnectionSupportsHLDDCSense, &value) == kIOReturnUnsupported);
        UInt8 block[128]; IOByteCount length = sizeof block;
        CHECK(!fb.hasDDCConnect(0) && fb.getDDCBlock(0, 1, kIODDCBlockTypeEDID, 0, block, &length) == kIOReturnNotReady);
        // The vblank timer runs at the panel's period (3000 x 1975 / 355.501 MHz).
        VBLTest q{&fb}; void *h = nullptr;
        CHECK(fb.registerForInterruptType(kIOFBVBLInterruptType, vblCallback, nullptr, &q, &h) == 0);
        CHECK(mockLastTimer()->deadline - mockMachTime() == 3000ULL * 1975 * 1000000000ULL / 355501000);
        fb.stop(&s.gfx); fb.free();
    });
    test("panel.absent_facts_give_todays_answers", [] {
        for (int variant = 0; variant < 2; ++variant) {
            Surface s; withLargeRamBlock(s);
            if (variant) { // a malformed timing (9 fields) and no EDID are absent facts
                withPanel(s, 0); auto list = new OSArray; for (int i = 0; i < 9; ++i) list->add(new OSNumber(1000));
                s.early.setProperty("BigSurfPanelTiming", list); list->release();
            }
            BigSurfIntelFramebuffer fb; CHECK(fb.start(&s.gfx)); CHECK(fb.number("IOFB0Hz") == 1);
            IODisplayModeInformation info; CHECK(fb.getInformationForDisplayMode(1, &info) == 0 && info.refreshRate == 0);
            IOTimingInformation t; CHECK(fb.getTimingInfoForDisplayMode(1, &t) == kIOReturnUnsupported);
            uintptr_t value = 0; CHECK(fb.getAttributeForConnection(0, kConnectionSupportsHLDDCSense, &value) == kIOReturnUnsupported);
            UInt8 block[128]; IOByteCount length = sizeof block; CHECK(!fb.hasDDCConnect(0));
            CHECK(fb.getDDCBlock(0, 1, kIODDCBlockTypeEDID, 0, block, &length) == kIOReturnNotReady);
            fb.stop(&s.gfx); fb.free();
        }
    });
    test("copy-endpoint.v2_and_literal_copy", [] {
        Surface s; auto &v=IOService::getPlatform()->video; v.v_width=8;v.v_height=8;v.v_rowBytes=64;
        BigSurfIntelFramebuffer fb; CHECK(fb.start(&s.gfx)); OSSymbol info("nvScanoutInfo"), copy("BigSurfCopyScanout"), alloc("nvAllocVram"), unknown("unknown");
        NVRMVramRequest q{}; q.version=2; CHECK(fb.callPlatformFunction(&info,false,&q,nullptr,nullptr,nullptr)==0);
        CHECK(q.phys==0 && q.kva && q.width==8 && q.height==8 && q.pitch==64 && q.actualSize==s.ram->length);
        CHECK(fb.callPlatformFunction(&alloc,false,&q,nullptr,nullptr,nullptr)==kIOReturnUnsupported);
        CHECK(fb.callPlatformFunction(&unknown,false,&q,nullptr,nullptr,nullptr)==kIOReturnUnsupported);
        q.version=1; NVRMVramRequest invalid=q;
        CHECK(fb.callPlatformFunction(&info,false,&q,nullptr,nullptr,nullptr)==kIOReturnBadArgument);
        CHECK(q.version==invalid.version && q.kva==invalid.kva && q.width==invalid.width && q.actualSize==invalid.actualSize);q.version=2;
        unsigned char source[8*36]; for(unsigned i=0;i<sizeof source;++i)source[i]=static_cast<unsigned char>(i);
        bsaccel::CopyRequest request{1,bsaccel::kBGRA,source,sizeof source,8,8,36};
        CHECK(fb.callPlatformFunction(&copy,false,&request,nullptr,nullptr,nullptr)==0);
        auto dst=static_cast<unsigned char *>(q.kva);
        for(unsigned y=0;y<8;++y) { for(unsigned x=0;x<32;++x) CHECK(dst[y*64+x]==source[y*36+x]);
                                    for(unsigned x=32;x<64;++x) CHECK(dst[y*64+x]==0xa5); }
        CHECK(dst[8*64]==0xa5);
        request.version=0; CHECK(fb.callPlatformFunction(&copy,false,&request,nullptr,nullptr,nullptr)==kIOReturnBadArgument);
        request.version=1; request.format=0; CHECK(fb.callPlatformFunction(&copy,false,&request,nullptr,nullptr,nullptr)==kIOReturnUnsupported);
        request.format=bsaccel::kBGRA; request.source=nullptr; CHECK(fb.callPlatformFunction(&copy,false,&request,nullptr,nullptr,nullptr)==kIOReturnBadArgument);
        request.source=source; CHECK(fb.callPlatformFunction(&copy,false,&request,&q,&q,&q)==kIOReturnSuccess);
        request.sourceBytes=10; CHECK(fb.callPlatformFunction(&copy,false,&request,nullptr,nullptr,nullptr)==kIOReturnBadArgument);
        fb.stop(&s.gfx); std::memset(&q,0xff,sizeof q);q.version=2;
        CHECK(fb.callPlatformFunction(&info,false,&q,nullptr,nullptr,nullptr)==kIOReturnNotReady);
        CHECK(q.version==2 && !q.flags && !q.size && !q.actualSize && !q.phys && !q.kva && !q.handle &&
              !q.mappedTotal && !q.width && !q.height && !q.pitch && !q.allocationCookie);fb.free();
    });
    test("copy-endpoint.bad_map_preserves_cpu_framebuffer", [] {
        { Surface s; mockMapFault()=1; BigSurfIntelFramebuffer fb; CHECK(fb.start(&s.gfx));
            mockMapFault()=0; OSSymbol info("nvScanoutInfo");NVRMVramRequest q{};q.version=2;
            std::memset(&q,0xff,sizeof q);q.version=2;
            CHECK(fb.callPlatformFunction(&info,false,&q,nullptr,nullptr,nullptr)==kIOReturnNotReady);
            CHECK(q.version==2 && !q.flags && !q.size && !q.actualSize && !q.phys && !q.kva && !q.handle &&
                  !q.mappedTotal && !q.width && !q.height && !q.pitch && !q.allocationCookie);
            CHECK(fb.isConsoleDevice() && fb.setDisplayMode(1,0)==kIOReturnSuccess);fb.stop(&s.gfx);fb.free(); }
    });
    test("copy-endpoint.mode_waits_for_gated_action", [] {
        Surface s; auto &v=IOService::getPlatform()->video;v.v_width=8;v.v_height=8;v.v_rowBytes=64;
        BigSurfIntelFramebuffer fb;CHECK(fb.start(&s.gfx));OSSymbol copy("BigSurfCopyScanout");unsigned char source[8*32]{};
        bsaccel::CopyRequest request{1,bsaccel::kBGRA,source,sizeof source,8,8,32};
        std::mutex mutex;std::condition_variable cv;bool entered=false,go=false;
        mockMapAddressHook()=[&]{std::unique_lock<std::mutex> lock(mutex);if(!entered){entered=true;cv.notify_all();cv.wait(lock,[&]{return go;});}};
        std::atomic<bool> changing{false},changed{false};int copyRc=-1,modeRc=-1;
        std::thread writer([&]{copyRc=fb.callPlatformFunction(&copy,false,&request,nullptr,nullptr,nullptr);});
        {std::unique_lock<std::mutex> lock(mutex);cv.wait(lock,[&]{return entered;});}
        mockBeforeWorkloopAction()=[&](void *arg){if(arg && arg!=&request)changing=true;};
        std::thread changer([&]{modeRc=fb.setDisplayMode(1,0);changed=true;});while(!changing)std::this_thread::yield();
        CHECK(!changed);{std::lock_guard<std::mutex> lock(mutex);go=true;}cv.notify_all();writer.join();changer.join();mockBeforeWorkloopAction()={};mockMapAddressHook()={};
        CHECK(copyRc==0 && modeRc==0 && changed);fb.stop(&s.gfx);fb.free();
    });
    test("copy-endpoint.mode_refused_during_stop_cleanup", [] {
        Surface s; mockBootArgs()["bigsurf-heads"]=1; BigSurfIntelFramebuffer fb; CHECK(fb.start(&s.gfx)); CHECK(headsOf(s).empty());
        std::mutex mutex; std::condition_variable cv; bool inside=false,go=false; unsigned stops=0;
        mockSuperStop()=[&]{if(++stops!=2)return;std::unique_lock<std::mutex> lock(mutex);inside=true;cv.notify_all();cv.wait(lock,[&]{return go;});};
        std::thread closer([&]{fb.stop(&s.gfx);});
        {std::unique_lock<std::mutex> lock(mutex);cv.wait(lock,[&]{return inside;});}
        const IOReturn during=fb.setDisplayMode(1,0);
        {std::lock_guard<std::mutex> lock(mutex);go=true;}cv.notify_all();closer.join();mockSuperStop()={};
        CHECK(during==kIOReturnNotReady);CHECK(fb.setDisplayMode(1,0)==kIOReturnNotReady);fb.free();
    });
    test("copy-endpoint.stop_waits_for_gated_action", [] {
        Surface s; auto &v=IOService::getPlatform()->video; v.v_width=8;v.v_height=8;v.v_rowBytes=64;
        BigSurfIntelFramebuffer fb;CHECK(fb.start(&s.gfx)); OSSymbol copy("BigSurfCopyScanout");unsigned char source[8*32]{};
        bsaccel::CopyRequest request{1,bsaccel::kBGRA,source,sizeof source,8,8,32};
        std::mutex mutex; std::condition_variable cv;bool entered=false,go=false;
        mockMapAddressHook()=[&]{std::unique_lock<std::mutex> lock(mutex);if(!entered){entered=true;cv.notify_all();cv.wait(lock,[&]{return go;});}};
        std::atomic<bool> stopping{false},stopped{false};int rc=-1;
        std::thread writer([&]{rc=fb.callPlatformFunction(&copy,false,&request,nullptr,nullptr,nullptr);});
        {std::unique_lock<std::mutex> lock(mutex);cv.wait(lock,[&]{return entered;});}
        mockBeforeWorkloopAction()=[&](void *){stopping=true;};
        std::thread closer([&]{fb.stop(&s.gfx);stopped=true;});while(!stopping)std::this_thread::yield();
        CHECK(!stopped);{std::lock_guard<std::mutex> lock(mutex);go=true;}cv.notify_all();writer.join();closer.join();mockBeforeWorkloopAction()={};mockMapAddressHook()={};
        CHECK(rc==0 && stopped); CHECK(fb.callPlatformFunction(&copy,false,&request,nullptr,nullptr,nullptr)==kIOReturnNotReady);fb.free();
    });
    kmsHeadTests();
    edidTests();
    takeoverFramebufferTests();
    displayPowerTests();
    std::printf("{\"summary\":true,\"passed\":%u,\"failed\":%u}\n", passed, failed);
    return failed ? 1 : 0;
}
