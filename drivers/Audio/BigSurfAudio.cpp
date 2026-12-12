// SPDX-License-Identifier: BSD-3-Clause
// Audio kext. The match (IOPCIMatch in Info.plist) is data; A1 read the
// controller as 8086:a828, class 0x040100, which is the match. The boot argument selects
// how far the driver goes, so a Surface run of one stage cannot run the next:
//   bigsurfaudio=1  Audio A2: controller reset and SoundWire link discovery
//   bigsurfaudio=2  Audio A3: link 0 power-up, enumeration and RT1320 identity
//   bigsurfaudio=3  Audio A5: the amplifier's ACPI init table, left muted in PS3
//   bigsurfaudio=4  Audio A4: microphone capture (A5's amplifier table, then the SmartMic
//                   table, DP8/DP10, HDA stream); no speaker step: PDE23 stays in PS3
//                   and FU21 muted
//   bigsurfaudio=6  Audio A6: the speaker path armed, muted in PS3. Nothing plays at
//                   start. One 2 s 1 kHz tone, measured on the capture, per
//                   administrator setProperties {BigSurfAudioTone = true}.
//                   {BigSurfAudioPS0 = true} runs the muted PS0 phase alone
//   bigsurfaudio=7  Audio A7 (AuxKC build only): one IOAudioDevice with the output
//                   engine (DP1, FU21 up to the ceiling in force) and the capture
//                   engine, volume and mute controls; no tone
//   bigsurfaudio=8  Audio A8 (AuxKC build only): A7 plus the power callbacks
//                   (power-down before a hibernation, re-initialisation on restore)
// Output level: stage 15's SOF output starts at Level::kZeroDb
// in every build, diagnostics or not (FU21 0x0000 and unity after the DRC,
// Linux's defaults); a latched fault drops it to level 0 until an administrator
// raises it, 3 dB at most a request, while
// an idle SoundWire detach keeps the level across
// re-initialisation. Only the legacy Speaker of stages 6-8 (diagnostics builds)
// starts at level 0 (Audio A7a). The level is the kext's own state, not a boot
// argument.
// Any other value declines in probe; Stages.hpp lists each stage's steps. A4 runs
// a 2 s self-test capture at start, and in the AuxKC build an input-only
// IOAudioDevice (AudioEngine.cpp) runs it on demand.
#include "BigSurfAudio.hpp"
#include "Capture.hpp"
#include "HdaController.hpp"
#include "LogRing.hpp"
#include "Rt1320.hpp"
#include "Power.hpp"
#include "Speaker.hpp"
#include "SoundWire.hpp"
#include "SofCaptureTopology.hpp"
#include "SofDrcLibrary.hpp"
#include "SofMicStream.hpp"
#include "SofPlaybackStream.hpp"
#include "SofOutputControls.hpp"
#include "SofDsp.hpp"
#include "Stages.hpp"
#if BIGSURF_AUDIO_IOAUDIO
#include "AudioEngine.hpp"
#endif
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOCommandGate.h>
#include <IOKit/IODMACommand.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOFilterInterruptEventSource.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/acpi/IOACPIPlatformDevice.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>

OSDefineMetaClassAndStructors(BigSurfAudioDriver, IOService)

using namespace BigSurfAudio;

namespace {

// --- evaluated ACPI objects seen through AcpiNode -------------------------
AcpiKind kindOf(const void *h) {
    auto o = static_cast<const OSObject *>(h);
    if (OSDynamicCast(OSNumber, o)) return AcpiKind::Integer;
    if (OSDynamicCast(OSString, o)) return AcpiKind::String;
    if (OSDynamicCast(OSData, o)) return AcpiKind::Buffer;
    if (OSDynamicCast(OSArray, o)) return AcpiKind::Package;
    return AcpiKind::None;
}
uint64_t integerOf(const void *h) { return OSDynamicCast(OSNumber, static_cast<const OSObject *>(h))->unsigned64BitValue(); }
const char *stringOf(const void *h, size_t *n) {
    auto s = OSDynamicCast(OSString, static_cast<const OSObject *>(h));
    *n = s->getLength();
    return s->getCStringNoCopy();
}
const uint8_t *bufferOf(const void *h, size_t *n) {
    auto d = OSDynamicCast(OSData, static_cast<const OSObject *>(h));
    *n = d->getLength();
    return static_cast<const uint8_t *>(d->getBytesNoCopy());
}
size_t countOf(const void *h) { return OSDynamicCast(OSArray, static_cast<const OSObject *>(h))->getCount(); }
const void *elementOf(const void *h, size_t i) {
    return OSDynamicCast(OSArray, static_cast<const OSObject *>(h))->getObject(unsigned(i));
}
// Constant-initialised: no static constructor.
const AcpiOps kOps = {kindOf, integerOf, stringOf, bufferOf, countOf, elementOf};
AcpiNode node(const OSObject *o) { AcpiNode n; n.handle = o; n.ops = &kOps; return n; }

// Evaluates names on one ACPI device; keeps every result alive until destroyed.
struct Evaluator {
    IOACPIPlatformDevice *device;
    OSArray *held = OSArray::withCapacity(4);
    ~Evaluator() { OSSafeReleaseNULL(held); }
    AcpiNode evaluate(const char *name) {
        OSObject *o = nullptr;
        if (!held || device->evaluateObject(name, &o) != kIOReturnSuccess || !o) return AcpiNode();
        held->setObject(o);
        o->release();
        return node(o);
    }
    AcpiScope scope() {
        AcpiScope s;
        s.context = this;
        s.resolve = [](void *c, const char *name) { return static_cast<Evaluator *>(c)->evaluate(name); };
        return s;
    }
};

bool address(IOACPIPlatformDevice *d, UInt64 &adr) { return d->evaluateInteger("_ADR", &adr) == kIOReturnSuccess; }

// The ACPI plane below HDAS for findSoundWireController (AcpiProperties.cpp),
// which holds the scan: on this machine HDAS > IDA@10000000 > SNDW@40000000,
// with UAOL@50000000 beside SNDW. A plane entry that is no ACPI device is
// passed over.
PlaneDevice planeDevice(IORegistryEntry *entry) {
    PlaneDevice d;
    d.context = entry;
    d.address = [](void *c, uint64_t &adr) {
        auto device = OSDynamicCast(IOACPIPlatformDevice, static_cast<IORegistryEntry *>(c));
        UInt64 v = 0;
        if (!device || !address(device, v)) return false;
        adr = v;
        return true;
    };
    d.child = [](void *c, unsigned index) {
        IORegistryEntry *found = nullptr;
        if (OSIterator *it = static_cast<IORegistryEntry *>(c)->getChildIterator(gIOACPIPlane)) {
            unsigned i = 0;
            while (OSObject *o = it->getNextObject()) {
                auto e = OSDynamicCast(IORegistryEntry, o);
                if (e && i++ == index) { found = e; break; }
            }
            it->release();
        }
        return found ? planeDevice(found) : PlaneDevice();   // the plane keeps its entries while HDAS is held
    };
    return d;
}

IOACPIPlatformDevice *findController(IORegistryEntry *hdas) {
    return OSDynamicCast(IOACPIPlatformDevice,
                         static_cast<IORegistryEntry *>(findSoundWireController(planeDevice(hdas)).context));
}

// --- hardware ----------------------------------------------------------------
struct KernelMmio final : Mmio {
    volatile uint8_t *base;
    uint32_t read32(uint32_t o) override { return *reinterpret_cast<volatile uint32_t *>(base + o); }
    uint16_t read16(uint32_t o) override { return *reinterpret_cast<volatile uint16_t *>(base + o); }
    void write32(uint32_t o, uint32_t v) override { *reinterpret_cast<volatile uint32_t *>(base + o) = v; }
    void write16(uint32_t o, uint16_t v) override { *reinterpret_cast<volatile uint16_t *>(base + o) = v; }
    uint8_t read8(uint32_t o) override { return base[o]; }
    void write8(uint32_t o, uint8_t v) override { base[o] = v; }
};
struct KernelPci final : PciConfig {
    IOPCIDevice *pci = nullptr;
    uint32_t read32(uint8_t o) override { return pci->extendedConfigRead32(o); }
    void write32(uint8_t o, uint32_t v) override { pci->extendedConfigWrite32(o, v); }
};
struct KernelDelay final : Delay {
    // usleep_range(min, max): IOSleep sleeps whole milliseconds, IODelay spins.
    void sleep(uint32_t minUs, uint32_t) override { if (minUs >= 1000) IOSleep(minUs / 1000); else IODelay(minUs); }
    uint64_t nowUs() override {
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
        return ns / 1000;
    }
};

// Waits on the command gate: commandSleep releases it, so the interrupt action
// (work loop) and the status-work thread call run while a transfer waits.
struct GateExecutor final : Executor {
    IOCommandGate *gate = nullptr;
    thread_call_t call = nullptr;
    bool wait(Completion &c, uint32_t timeoutUs) override {
        if (c.done) return true;
        uint64_t deadline = 0;
        clock_interval_to_deadline(timeoutUs, kMicrosecondScale, &deadline);
        while (!c.done)
            if (gate->commandSleep(&c, deadline, THREAD_UNINT) == THREAD_TIMED_OUT) break;
        return c.done;
    }
    void complete(Completion &c) override {
        c.done = true;
        gate->commandWakeup(&c, false);
    }
    void scheduleStatusWork() override { thread_call_enter(call); }
};

constexpr uint32_t kProbeTimeoutUs = 5000 * 1000;   // RT1320_PROBE_TIMEOUT (rt1320-sdw.c:3640, 3651)

// --- the kext's log lines --------------------------------------------------------
// Every line goes to IOLog as before and into a ring the driver publishes as
// BigSurfAudioLog (an array of the last LogRing::kLines lines, oldest first) with
// BigSurfAudioLogLines, the number ever logged:
//   ioreg -r -c BigSurfAudioDriver -d 1 -a | plutil -extract 0.BigSurfAudioLog json -o - -
// The lock and the ring live from the driver's start to the kext's unload.
#if BIGSURF_AUDIO_DIAGNOSTICS
IOLock *gLogLock = nullptr;
LogRing *gLog = nullptr;
IOService *gLogOwner = nullptr;      // the started driver; nullptr outside start..stop

void logSetOwner(IOService *owner) {
    if (!gLogLock) gLogLock = IOLockAlloc();
    if (!gLogLock) return;
    IOLockLock(gLogLock);
    if (!gLog) gLog = static_cast<LogRing *>(IOMallocZero(sizeof(LogRing)));
    gLogOwner = owner;
    IOLockUnlock(gLogLock);
}

void klogf(const char *format, ...) __printflike(1, 2);
void klogf(const char *format, ...) {
    va_list ap, copy;
    va_start(ap, format);
    va_copy(copy, ap);
    IOLogv(format, ap);
    va_end(ap);
    if (gLogLock) {
        char text[LogRing::kLineBytes];
        vsnprintf(text, sizeof(text), format, copy);
        IOLockLock(gLogLock);
        if (gLog) {
            gLog->add(text);
            OSArray *lines = gLogOwner ? OSArray::withCapacity(gLog->count()) : nullptr;
            for (unsigned i = 0; lines && i < gLog->count(); ++i)
                if (OSString *line = OSString::withCString(gLog->at(i))) { lines->setObject(line); line->release(); }
            if (lines) {
                gLogOwner->setProperty("BigSurfAudioLog", lines);
                gLogOwner->setProperty("BigSurfAudioLogLines", gLog->added, 32);
                lines->release();
            }
        }
        IOLockUnlock(gLogLock);
    }
    va_end(copy);
}
#else
void logSetOwner(IOService *) {}
void klogf(const char *, ...) __printflike(1, 2);
void klogf(const char *, ...) {}
#endif

// --- report keys ---------------------------------------------------------------
void put(OSDictionary *d, const char *key, uint64_t v, unsigned bits = 32) {
    if (OSNumber *n = OSNumber::withNumber(v, bits)) { d->setObject(key, n); n->release(); }
}
void put(OSDictionary *d, const char *key, const char *s) {
    if (OSString *v = OSString::withCString(s)) { d->setObject(key, v); v->release(); }
}
void put(OSDictionary *d, const char *key, OSObject *o) { if (o) { d->setObject(key, o); o->release(); } }

const char *linkType(const MultiLink &l) {
    if (!l.alt) return "HDA";
    switch (l.elid) {
    case Hda::ML_ID_SDW: return "SoundWire";
    case Hda::ML_ID_SSP: return "SSP";
    case Hda::ML_ID_DMIC: return "DMIC";
    case Hda::ML_ID_UAOL: return "UAOL";
    }
    return "other";
}

OSDictionary *controllerKeys(const ControllerReport &r) {
    OSDictionary *d = OSDictionary::withCapacity(24);
    if (!d) return nullptr;
    put(d, "Status", statusName(r.status));
    put(d, "GCAP", r.gcap);
    put(d, "VMAJ", r.vmaj, 8);
    put(d, "VMIN", r.vmin, 8);
    put(d, "OutputStreams", r.outputStreams, 8);
    put(d, "InputStreams", r.inputStreams, 8);
    put(d, "GCTL", r.gctl);
    put(d, "ResetPolls", r.resetPolls);
    put(d, "CapabilityCount", r.capabilityCount, 8);
    put(d, "CapML", r.capML);
    put(d, "CapPP", r.capPP);
    put(d, "CapSPIB", r.capSPIB);
    put(d, "CapDRSM", r.capDRSM);
    put(d, "CapGTS", r.capGTS);
    put(d, "MultiLinkCount", r.multiLinkCount);
    OSArray *links = OSArray::withCapacity(r.multiLinkCount);
    for (unsigned i = 0; links && i < r.multiLinkCount && i < kMaxMultiLinks; ++i) {
        const MultiLink &l = r.links[i];
        OSDictionary *e = OSDictionary::withCapacity(6);
        if (!e) continue;
        put(e, "Type", linkType(l));
        put(e, "LCAP", l.lcap);
        put(e, "LEPTR", l.leptr);
        put(e, "Sublinks", l.sublinks, 8);
        OSArray *ids = OSArray::withCapacity(l.sublinks);
        for (unsigned s = 0; ids && s < l.sublinks && s < kMaxSublinks; ++s)
            if (OSNumber *n = OSNumber::withNumber(l.lsdiid[s], 16)) { ids->setObject(n); n->release(); }
        put(e, "LSDIID", ids);
        links->setObject(e);
        e->release();
    }
    put(d, "Links", links);
    put(d, "SoundWireSublinks", r.soundWireSublinks, 8);
    return d;
}

OSDictionary *acpiKeys(const ControllerReport &r) {
    OSDictionary *d = OSDictionary::withCapacity(8);
    if (!d) return nullptr;
    put(d, "Status", BigSurfAudio::statusName(r.acpiStatus));
    put(d, "Revision", r.acpi.revision);
    put(d, "ManagerList", r.acpi.managerList);
    put(d, "Count", r.acpi.count);
    put(d, "LinkMask", r.acpi.linkMask);
    OSArray *links = OSArray::withCapacity(kMaxLinks);
    for (unsigned i = 0; links && i < kMaxLinks; ++i) {
        if (!(r.acpi.managerList & (1u << i))) continue;
        const LinkProperties &l = r.acpi.links[i];
        OSDictionary *e = OSDictionary::withCapacity(16);
        if (!e) continue;
        put(e, "Link", i);
        put(e, "Enabled", l.enabled, 8);
        put(e, "QuirkMask", l.quirkMask);
        put(e, "IPClock", l.ipClock);
        put(e, "MCLK", l.mclkFreq);
        put(e, "MaxClock", l.maxClockFreq);
        OSArray *f = OSArray::withCapacity(l.clockFreqCount);
        for (unsigned k = 0; f && k < l.clockFreqCount; ++k)
            if (OSNumber *n = OSNumber::withNumber(l.clockFreqs[k], 32)) { f->setObject(n); n->release(); }
        put(e, "ClockFrequencies", f);
        put(e, "FrameRate", l.defaultFrameRate);
        put(e, "Rows", l.defaultRow);
        put(e, "Columns", l.defaultCol);
        put(e, "DynamicFrame", l.dynamicFrame, 8);
        put(e, "ErrorThreshold", l.errThreshold);
        put(e, "ClockStopModes", l.clockStopModes);
        put(e, "DOAIS", l.doais, 16);
        put(e, "DODS", l.dods, 16);
        links->setObject(e);
        e->release();
    }
    put(d, "Links", links);
    return d;
}

// The peripherals ACPI describes under SNDW and their SDCA functions, decoded
// with the A0 decoder from the evaluated objects (no SoundWire access).
OSArray *peripheralKeys(IOACPIPlatformDevice *sndw) {
    OSArray *out = OSArray::withCapacity(2);
    OSIterator *it = sndw->getChildIterator(gIOACPIPlane);
    while (out && it) {
        auto p = OSDynamicCast(IOACPIPlatformDevice, it->getNextObject());
        if (!p) break;
        UInt64 adr = 0;
        if (!address(p, adr)) continue;
        const PeripheralAddress a = decodePeripheralAddress(adr);
        OSDictionary *e = OSDictionary::withCapacity(8);
        if (!e) continue;
        put(e, "Name", p->getName());
        put(e, "ADR", adr, 64);
        put(e, "Link", a.link, 8);
        put(e, "Manufacturer", a.mfg, 16);
        put(e, "Part", a.part, 16);
        put(e, "Class", a.classId, 8);
        Evaluator pe{p};
        uint32_t revision = 0;
        put(e, "SDCARevisionStatus", BigSurfAudio::statusName(decodePeripheralRevision(pe.evaluate("_DSD"), revision)));
        put(e, "SDCARevision", revision);
        OSArray *functions = OSArray::withCapacity(2);
        OSIterator *fit = p->getChildIterator(gIOACPIPlane);
        while (functions && fit) {
            auto f = OSDynamicCast(IOACPIPlatformDevice, fit->getNextObject());
            if (!f) break;
            UInt64 fadr = 0;
            if (!address(f, fadr)) continue;
            Evaluator fe{f};
            FunctionProperties props;
            const AcpiStatus s = decodeFunction(fadr, fe.evaluate("_DSD"), fe.scope(), revision, Rt1320::kInitWindows,
                                                Rt1320::kInitWindowCount, props);
            OSDictionary *fd = OSDictionary::withCapacity(4);
            if (!fd) continue;
            put(fd, "Status", BigSurfAudio::statusName(s));
            put(fd, "Function", props.number, 8);
            put(fd, "Type", props.type);
            put(fd, "InitWrites", props.init.count);
            functions->setObject(fd);
            fd->release();
        }
        OSSafeReleaseNULL(fit);
        put(e, "Functions", functions);
        out->setObject(e);
        e->release();
    }
    OSSafeReleaseNULL(it);
    return out;
}

// The ACPI peripherals of link 0 for enumeration (sdw_acpi_find_slaves, slave.c:166-218).
void addPeripherals(IOACPIPlatformDevice *sndw, SoundWireLink &link) {
    OSIterator *it = sndw->getChildIterator(gIOACPIPlane);
    while (it) {
        auto p = OSDynamicCast(IOACPIPlatformDevice, it->getNextObject());
        if (!p) break;
        UInt64 adr = 0;
        if (!address(p, adr)) continue;
        // sdw_drv_probe's prop for the peripheral: its _DSD as sdw_slave_read_prop
        // reads it, then the rt1320 driver's read_prop. Every peripheral this
        // driver binds is an RT1320 (rt1320-sdw.c:3620-3623 lists both classes).
        Evaluator pe{p};
        link.addPeripheral(adr, Rt1320::clockStopProps(decodePeripheralSimpleClockStop(pe.evaluate("_DSD"))));
    }
    OSSafeReleaseNULL(it);
}

OSDictionary *idKeys(const SlaveId &id) {
    OSDictionary *d = OSDictionary::withCapacity(5);
    if (!d) return nullptr;
    put(d, "Version", id.version, 8);
    put(d, "Unique", id.unique, 8);
    put(d, "Manufacturer", id.mfg, 16);
    put(d, "Part", id.part, 16);
    put(d, "Class", id.classId, 8);
    return d;
}

OSDictionary *soundWireKeys(SoundWireLink &link, LinkStatus status, bool initialized, const Rt1320::Identity &id) {
    OSDictionary *d = OSDictionary::withCapacity(16);
    if (!d) return nullptr;
    const LinkConfig &c = link.config();
    const LinkCounters &n = link.counters();
    put(d, "Status", statusName(status));
    put(d, "Initialized", initialized, 8);
    put(d, "AttachUs", link.attachUs(), 64);
    OSDictionary *cfg = OSDictionary::withCapacity(16);
    if (cfg) {
        put(cfg, "MCLK", c.mclk);
        put(cfg, "MaxClock", c.maxClock);
        put(cfg, "CurrDrFreq", c.currDrFreq);
        put(cfg, "SyncPrd", c.syncprd);
        put(cfg, "ClockSource", c.clockSource);
        put(cfg, "Divider", c.divider);
        put(cfg, "Rows", c.row);
        put(cfg, "Columns", c.col);
        put(cfg, "FrameShape", c.frameShape);
        put(cfg, "SSPInterval", c.sspInterval);
        put(cfg, "LCTL", c.lctl);
        put(cfg, "LSYNC", c.lsync);
        put(cfg, "LVSCTL", c.lvsctl);
        put(cfg, "ACTMCTL", c.actmctl, 16);
        put(cfg, "MCPConfig", c.mcpConfig);
        put(cfg, "MCPControl", c.mcpControl);
        put(cfg, "IPMCPConfig", c.ipMcpConfig);
        put(cfg, "IPMCPControl", c.ipMcpControl);
        put(cfg, "IntMask", c.intMask);
        put(d, "Config", cfg);
    }
    OSDictionary *cnt = OSDictionary::withCapacity(20);
    if (cnt) {
        put(cnt, "Interrupts", n.interrupts);
        put(cnt, "RXWatermark", n.rxWatermark);
        put(cnt, "Parity", n.parity);
        put(cnt, "ControlClash", n.controlClash);
        put(cnt, "DataClash", n.dataClash);
        put(cnt, "SlaveInterrupts", n.slaveInterrupts);
        put(cnt, "StatusWork", n.statusWork);
        put(cnt, "AttachCheck", n.attachCheck);
        put(cnt, "Commands", n.commands);
        put(cnt, "Acked", n.acked);
        put(cnt, "NAK", n.nak);
        put(cnt, "Ignored", n.ignored);
        put(cnt, "Timeouts", n.timeouts);
        put(cnt, "MessageWaits", n.messageWaits);
        put(cnt, "DeviceIDReads", n.deviceIdReads);
        put(cnt, "HWResetPolls", n.hwResetPolls);
        put(cnt, "SelfClearing", n.selfClearing);
        put(cnt, "PowerPolls", n.powerPolls);
        put(cnt, "SyncPolls", n.syncPolls);
        put(cnt, "Alerts", n.alerts);
        put(cnt, "PeripheralParity", n.peripheralParity);
        put(cnt, "PeripheralBusClash", n.peripheralBusClash);
        put(d, "Counters", cnt);
    }
    put(d, "SlaveStat", link.slaveStat());
    put(d, "LastDeviceID", idKeys(link.lastDeviceId()));
    put(d, "UnmatchedDevice", link.unmatchedDevice(), 8);
    OSArray *ps = OSArray::withCapacity(kMaxPeripherals);
    for (unsigned i = 0; ps && i < link.peripheralCount(); ++i) {
        const Peripheral &p = *link.peripheral(i);
        OSDictionary *e = idKeys(p.id);
        if (!e) continue;
        put(e, "DeviceNumber", p.devNum, 8);
        put(e, "SlaveStatus", unsigned(p.status), 8);
        put(e, "Initialized", p.initialized, 8);
        put(e, "InitFailed", p.initFailed, 8);
        put(e, "InitResult", xferName(p.initResult));
        put(e, "ClockBase", p.clockBase, 8);
        put(e, "ClockScale", p.clockScale, 8);
        put(e, "InitialINT1", p.initialInt1, 8);
        ps->setObject(e);
        e->release();
    }
    put(d, "Peripherals", ps);
    OSDictionary *rt = OSDictionary::withCapacity(10);
    if (rt) {
        put(rt, "Read", id.done, 8);
        put(rt, "Status", xferName(id.status));
        put(rt, "Version", id.version, 8);
        put(rt, "DevID", id.devId, 16);
        put(rt, "FunctionStatus", id.functionStatus, 8);
        put(rt, "PDE23Actual", id.pde23Actual, 8);
        put(rt, "FU21MuteL", id.fu21Mute[0], 8);
        put(rt, "FU21MuteR", id.fu21Mute[1], 8);
        put(rt, "Attaches", id.attaches);
        put(rt, "Detaches", id.detaches);
        put(d, "RT1320", rt);
    }
    return d;
}

// Audio A5 (SmartAmp) and A4 (SmartMic): the init table of function TYPE of each
// link 0 peripheral, by class, copied out of the evaluated _DSD buffer
// (find_sdca_init_table, sdca_functions.c:208-252, keeps it with the function data
// the same way).
void loadInitTables(IOACPIPlatformDevice *sndw, OSData *tables[2], uint32_t type) {
    OSIterator *it = sndw->getChildIterator(gIOACPIPlane);
    while (it) {
        auto p = OSDynamicCast(IOACPIPlatformDevice, it->getNextObject());
        if (!p) break;
        UInt64 adr = 0;
        if (!address(p, adr)) continue;
        const PeripheralAddress a = decodePeripheralAddress(adr);
        if (a.link != 0 || a.classId > 1 || tables[a.classId]) continue;
        Evaluator pe{p};
        uint32_t revision = 0;
        if (decodePeripheralRevision(pe.evaluate("_DSD"), revision) != AcpiStatus::Ok) continue;
        OSIterator *fit = p->getChildIterator(gIOACPIPlane);
        while (fit) {
            auto f = OSDynamicCast(IOACPIPlatformDevice, fit->getNextObject());
            if (!f) break;
            UInt64 fadr = 0;
            if (!address(f, fadr)) continue;
            Evaluator fe{f};
            FunctionProperties props;
            if (decodeFunction(fadr, fe.evaluate("_DSD"), fe.scope(), revision, Rt1320::kInitWindows,
                               Rt1320::kInitWindowCount, props) != AcpiStatus::Ok ||
                props.type != type || !props.init.count)
                continue;
            tables[a.classId] = OSData::withBytes(props.init.data, unsigned(props.init.count * 5));
            break;
        }
        OSSafeReleaseNULL(fit);
    }
    OSSafeReleaseNULL(it);
}

// Audio A5a: one SAPU 29 reading. The two value keys exist only for a reading
// that succeeded; SAPU29Read<SUFFIX> names the result ("ok", "not-read" or the
// failed transfer, with the control's address).
void sapuKeys(OSDictionary *d, const Rt1320::SapuReading &s, const char *suffix) {
    char key[48];
    if (s.valid) {
        snprintf(key, sizeof(key), "SAPU29ProtectionMode%s", suffix);
        put(d, key, s.mode, 8);
        snprintf(key, sizeof(key), "SAPU29ProtectionStatus%s", suffix);
        put(d, key, s.status, 8);
    }
    snprintf(key, sizeof(key), "SAPU29Read%s", suffix);
    put(d, key, !s.attempted ? "not-read" : s.valid ? "ok" : xferName(s.result));
    if (s.attempted && !s.valid) {
        snprintf(key, sizeof(key), "SAPU29ReadAddress%s", suffix);
        put(d, key, s.failedAddress, 32);
    }
}
// The speaker's readings: the last one while the stream ran, and the one after its stop.
void sapuKeys(OSDictionary *d, const SpeakerReport &r) {
    sapuKeys(d, r.sapuStreaming, "");
    sapuKeys(d, r.sapuAfterStop, "AfterStop");
    put(d, "SAPU29Reads", r.sapuReads);
    put(d, "SAPU29ReadFailures", r.sapuFailures);
    put(d, "SAPU29ModeSeen", r.sapuModeSeen, 8);
    put(d, "SAPU29StatusSeen", r.sapuStatusSeen, 8);
}

void ps0Keys(OSDictionary *d, const Ps0Report &s);
// Audio A6: the PS0-only command (BigSurfAudioPS0): its result, the volume it
// wrote first, the phase's keys as the tone publishes them, the stop path's
// readback after the return to PS3, and the fault latch.
void ps0OnlyKeys(OSDictionary *d, Ps0OnlyResult res, const SpeakerReport &r) {
    put(d, "Result", ps0OnlyResultName(res));
    put(d, "Commands", r.ps0Only.commands);
    put(d, "Refused", r.ps0Only.refused);
    put(d, "FaultLatched", r.faultLatched, 8);
    put(d, "FaultLatchReason", reasonName(r.latchReason));
    if (res != Ps0OnlyResult::Ok && res != Ps0OnlyResult::Failed) return;   // refused: nothing ran
    put(d, "VolumeStep", r.volumeStep, 8);
    put(d, "VolumeValue", r.volumeValue, 16);
    put(d, "VolumeReadL", r.volumeRead[0], 16);
    put(d, "VolumeReadR", r.volumeRead[1], 16);
    ps0Keys(d, r.ps0);
    put(d, "MuteAfterPS3L", r.ps0Only.muteAfter[0], 8);
    put(d, "MuteAfterPS3R", r.ps0Only.muteAfter[1], 8);
    put(d, "PDE23AfterPS3", r.ps0Only.pde23After, 8);
    put(d, "Status", statusName(r.status));
    put(d, "FailedStep", r.failedStep);
    put(d, "FailedResult", xferName(r.failedResult));
    put(d, "FailedAddress", r.failedAddress);
    put(d, "StopReason", reasonName(r.stopReason));
    put(d, "StopStep", r.stopStep);
    put(d, "StopResult", xferName(r.stopResult));
}

// Audio A6c: the last PS0 phase (the preset's PS0-phase entries written at PDE23
// PS0, muted, before the first start after an amplifier init).
void ps0Keys(OSDictionary *d, const Ps0Report &s) {
    put(d, "PS0Phase", ps0StatusName(s.status));
    put(d, "PS0PhaseRuns", s.runs);
    put(d, "PS0PhaseEntries", s.entries, 64);
    put(d, "PS0PhaseWritten", s.written, 64);
    put(d, "PS0PhaseReadbackCount", s.readCount, 64);
    put(d, "PS0PhaseReadbackMismatches", s.mismatches, 64);
    put(d, "PS0PhaseMuteBeforeL", s.muteBefore[0], 8);
    put(d, "PS0PhaseMuteBeforeR", s.muteBefore[1], 8);
    put(d, "PS0PhaseMuteAfterL", s.muteAfter[0], 8);
    put(d, "PS0PhaseMuteAfterR", s.muteAfter[1], 8);
    put(d, "PS0PhaseKR0IntReady", s.kr0, 8);
    put(d, "PS0PhasePDE23During", s.pde23During, 8);
    put(d, "PS0PhasePDE23After", s.pde23After, 8);
    put(d, "PS0PhasePS0Polls", s.ps0Polls);
    put(d, "PS0PhasePS3Polls", s.ps3Polls);
    put(d, "PS0PhaseFailedResult", xferName(s.failedResult));
    put(d, "PS0PhaseFailedAddress", s.failedAddress, 32);
    put(d, "PS0PhaseMismatchValue", s.mismatchValue, 8);
    put(d, "PS0PhaseUs", s.durationUs, 64);
}

// Every listed mismatch: the sequence entry, its address, the sequence's last value
// for it and the value read.
OSArray *mismatchArray(const Rt1320::MismatchList &l) {
    OSArray *a = OSArray::withCapacity(unsigned(l.listed()) + 1);
    for (size_t i = 0; a && i < l.listed(); ++i) {
        OSDictionary *e = OSDictionary::withCapacity(4);
        if (!e) continue;
        put(e, "Index", l.item[i].index, 16);
        put(e, "Address", l.item[i].address);
        put(e, "Written", l.item[i].written, 8);
        put(e, "Read", l.item[i].read, 8);
        a->setObject(e);
        e->release();
    }
    return a;
}
// PREFIX + "List" and, when the list could not hold them all, PREFIX + "NotListed".
void mismatchKeys(OSDictionary *d, const char *prefix, const Rt1320::MismatchList &l) {
    char key[48];
    snprintf(key, sizeof(key), "%sList", prefix);
    put(d, key, mismatchArray(l));
    snprintf(key, sizeof(key), "%sNotListed", prefix);
    put(d, key, l.notListed(), 64);
}
// The passive readout's registers (Rt1320::analogReadoutEntry): address, Linux's
// value, the read's result and, when it was answered, the value.
OSArray *analogArray(const Rt1320::AnalogReadout &r) {
    OSArray *a = OSArray::withCapacity(unsigned(Rt1320::kAnalogReadoutCount));
    for (size_t i = 0; a && i < Rt1320::kAnalogReadoutCount; ++i) {
        OSDictionary *e = OSDictionary::withCapacity(4);
        if (!e) continue;
        put(e, "Address", Rt1320::analogReadoutEntry(i).address);
        put(e, "Linux", Rt1320::analogReadoutEntry(i).value, 8);
        put(e, "Read", xferName(r.result[i]));
        if (r.result[i] == Xfer::Ok) put(e, "Value", r.value[i], 8);
        a->setObject(e);
        e->release();
    }
    return a;
}
void analogKeys(OSDictionary *d, const char *key, const Rt1320::AnalogReadout &r) {
    if (!r.attempted) return;
    char name[48];
    put(d, key, analogArray(r));
    snprintf(name, sizeof(name), "%sFailures", key);
    put(d, name, r.failures);
    snprintf(name, sizeof(name), "%sDifferences", key);
    put(d, name, r.differences);
}

OSDictionary *ampKeys(const Rt1320::AmpReport &a) {
    OSDictionary *d = OSDictionary::withCapacity(64);
    if (!d) return nullptr;
    put(d, "Status", Rt1320::statusName(a.status));
    put(d, "Attempts", a.attempts);
    put(d, "Reinits", a.reinits);
    put(d, "Rewritten", a.rewritten, 8);
    put(d, "Withdrawn", a.withdrawn, 8);
    put(d, "Class", a.classId, 8);
    put(d, "VC", a.vc, 8);
    put(d, "Entries", a.entries, 64);
    put(d, "Written", a.written, 64);
    put(d, "FailedIndex", a.failedIndex, 64);
    put(d, "FailedAddress", a.failedAddress);
    put(d, "FailedResult", xferName(a.failedResult));
    put(d, "MCUWaitIndex", a.mcuWaitIndex, 64);
    put(d, "KR0Polls", a.kr0Polls);
    put(d, "KR0IntReady", a.kr0, 8);
    put(d, "FunctionStatusBefore", a.functionStatusBefore, 8);
    put(d, "FunctionStatusAfter", a.functionStatusAfter, 8);
    put(d, "PDE23Before", a.pde23Before, 8);
    put(d, "PDE23AtMCUReady", a.pde23AtMcu, 8);
    put(d, "PDE23After", a.pde23After, 8);
    put(d, "FU21MuteL", a.fu21Mute[0], 8);
    put(d, "FU21MuteR", a.fu21Mute[1], 8);
    put(d, "TableHash", a.tableHash, 64);
    put(d, "ReadbackHash", a.readbackHash, 64);
    put(d, "ReadbackComplete", a.readbackComplete, 8);
    sapuKeys(d, a.sapu, "");
    // The rewrite of Linux's cached registers on the attach after the bus reset
    // that follows the VC preset, and SAPU 29 once it is through.
    put(d, "ResyncEntries", a.resyncEntries, 64);
    put(d, "ResyncWritten", a.resyncWritten, 64);
    if (a.resyncEntries) sapuKeys(d, a.sapuAfterResync, "AfterResync");
    put(d, "PS0PhaseDone", a.ps0Done, 8);
    // ReadbackCount addresses were compared (ComparedHash is the table's value
    // for them), ReadbackExcluded were read and not compared (Rt1320Readback.hpp).
    put(d, "ComparedHash", a.comparedHash, 64);
    put(d, "ReadbackCount", a.readbackCount, 64);
    put(d, "ReadbackExcluded", a.readbackExcluded, 64);
    put(d, "ReadbackMismatches", a.readbackMismatches, 64);
    put(d, "FirstMismatchIndex", a.firstMismatchIndex, 64);
    put(d, "FirstMismatchAddress", a.firstMismatchAddress);
    put(d, "FirstMismatchValue", a.firstMismatchValue, 8);
    mismatchKeys(d, "ReadbackMismatch", a.readbackList);
    put(d, "ReadbackExcludedMismatches", a.readbackExcludedList.count, 64);
    mismatchKeys(d, "ReadbackExcludedMismatch", a.readbackExcludedList);
    if (a.verifies) {
        put(d, "Verifies", a.verifies);
        put(d, "VerifyFailures", a.verifyFailures);
        put(d, "VerifyWithdrewAmplifier", a.withdrawn, 8);
        put(d, "VerifyHash", a.verifyHash, 64);
        put(d, "VerifyCount", a.verifyCount, 64);
        put(d, "VerifyExcluded", a.verifyExcluded, 64);
        put(d, "VerifyMismatches", a.verifyMismatches, 64);
        mismatchKeys(d, "VerifyMismatch", a.verifyList);
        put(d, "VerifyExcludedMismatches", a.verifyExcludedList.count, 64);
        mismatchKeys(d, "VerifyExcludedMismatch", a.verifyExcludedList);
        analogKeys(d, "AnalogReadbackAtVerify", a.verifyAnalog);
    }
    // Audio A6c: the PS0 phase's block, the MCU parameter entries and the nine analog registers.
    if (a.ps0.entries) {
        put(d, "PS0BlockEntries", a.ps0.entries, 64);
        put(d, "PS0BlockWritten", a.ps0.written, 64);
        put(d, "PS0BlockTableEntries", a.ps0.tableEntries, 64);
        put(d, "PS0BlockAnalogWritten", a.ps0.analogWritten, 64);
        put(d, "PS0BlockCompared", a.ps0.readCount, 64);
        put(d, "PS0BlockExcluded", a.ps0.excluded, 64);
        put(d, "PS0BlockMismatches", a.ps0.mismatches, 64);
        put(d, "PS0BlockAnalogMismatches", a.ps0.analogMismatches, 64);
        mismatchKeys(d, "PS0BlockMismatch", a.ps0.mismatchList);
        put(d, "PS0BlockExcludedMismatches", a.ps0.excludedList.count, 64);
        mismatchKeys(d, "PS0BlockExcludedMismatch", a.ps0.excludedList);
        put(d, "PS0BlockResult", xferName(a.ps0.result));
        put(d, "PS0BlockFailedAddress", a.ps0.failedAddress);
    }
    // the passive readout after this attach's init, after the PS0 phase and
    // once while the speakers play.
    analogKeys(d, "AnalogReadback", a.analogAfterInit);
    analogKeys(d, "AnalogReadbackAfterPS0", a.analogAfterPs0);
    analogKeys(d, "AnalogReadbackWhilePlaying", a.analogWhilePlaying);
    if (a.kr0AfterMicRead) put(d, "KR0IntReadyAfterSmartMic", a.kr0AfterMic, 8);
    put(d, "DurationUs", a.durationUs, 64);
    return d;
}
// One register dump (Rt1320::RegisterDump) under KEY: the values and, beside
// them, one byte per address that is 1 when its read was answered, both in
// Rt1320::kDumpRanges' order and KEY + "Read" long.
void dumpKeys(OSDictionary *d, const char *key, const Rt1320::RegisterDump &r) {
    if (!r.started) return;
    char name[48];
    put(d, key, OSData::withBytes(r.value, unsigned(r.next)));
    snprintf(name, sizeof(name), "%sAnswered", key);
    put(d, name, OSData::withBytes(r.answered, unsigned(r.next)));
    snprintf(name, sizeof(name), "%sRead", key);
    put(d, name, r.next, 64);
    snprintf(name, sizeof(name), "%sFailures", key);
    put(d, name, r.failures);
}
// The amplifier's report with the codec's register dumps: after the
// init at PS3 and of the last stream, and the inclusive address ranges both
// follow, as pairs of 32-bit numbers in host byte order.
OSDictionary *ampKeys(const Rt1320::Driver &codec) {
    OSDictionary *d = ampKeys(codec.amp());
    if (!d) return d;
    // The bus stop and start that follow the VC init (Driver::resumeAfterInit);
    // FunctionStatus of the SoundWire keys is then the reading after that reset.
    const Rt1320::ResumeReport &u = codec.resume();
    put(d, "ResumeAttempted", u.attempted, 8);
    if (u.attempted) {
        // Linux on this machine: ResumeClockStop "ok" with one message, the
        // ClockStopNow broadcast (ResumeClockStopPrepared 0), and
        // ResumeContextKept 0 (the start reset the bus).
        put(d, "ResumeClockStop", statusName(u.clockStop.status));
        put(d, "ResumeClockStopPrepared", u.clockStop.prepared);
        put(d, "ResumeClockStopPreparePolls", u.clockStop.preparePolls);
        put(d, "ResumeClockStopPrepare", xferName(u.clockStop.prepare));
        put(d, "ResumeClockStopNow", xferName(u.clockStop.now));
        put(d, "ResumeContextKept", u.clockStop.contextKept, 8);
        put(d, "ResumeLinkDown", statusName(u.linkDown));
        put(d, "ResumeLinkUp", statusName(u.linkUp));
        put(d, "ResumeReattached", u.reattached, 8);
        put(d, "ResumeUs", u.durationUs, 64);
    }
    if (!codec.initDump().started && !codec.playingDump().started) return d;
    put(d, "RegisterDumpRanges", OSData::withBytes(Rt1320::kDumpRanges, sizeof(Rt1320::kDumpRanges)));
    dumpKeys(d, "RegisterDumpAfterInit", codec.initDump());
    dumpKeys(d, "RegisterDumpWhilePlaying", codec.playingDump());
    return d;
}

// The A5 log lines: every mismatch of a list, then the analog readout.
void logMismatches(const char *what, const Rt1320::MismatchList &l) {
    for (size_t i = 0; i < l.listed(); ++i)
        klogf("BigSurfAudio: A5 %s %llu/%llu entry %u %#x wrote %#x read %#x\n", what, (unsigned long long)(i + 1),
              (unsigned long long)l.count, l.item[i].index, l.item[i].address, l.item[i].written, l.item[i].read);
}
void logAnalog(const char *when, const Rt1320::AnalogReadout &r) {
    if (!r.attempted) return;
    // Two lines, the nine analog registers and the rest: one line of all of them
    // is longer than the log ring keeps (LogRing::kLineBytes).
    const size_t ends[] = {Rt1320::kVcAnalogTailCount, Rt1320::kAnalogReadoutCount};
    size_t i = 0;
    for (const size_t end : ends) {
        char text[240];
        size_t n = 0;
        text[0] = 0;
        for (; i < end && n < sizeof(text); ++i) {
            const int w = r.result[i] == Xfer::Ok
                ? snprintf(text + n, sizeof(text) - n, " %#x=%#x", Rt1320::analogReadoutEntry(i).address, r.value[i])
                : snprintf(text + n, sizeof(text) - n, " %#x=%s", Rt1320::analogReadoutEntry(i).address, xferName(r.result[i]));
            if (w > 0) n += size_t(w);
        }
        klogf("BigSurfAudio: A5 analog %s failures %u differences %u:%s\n", when, r.failures, r.differences, text);
    }
}

OSDictionary *micKeys(const Rt1320::MicInitReport &m) {
    OSDictionary *d = OSDictionary::withCapacity(10);
    if (!d) return nullptr;
    put(d, "Status", Rt1320::statusName(m.status));
    put(d, "Attempts", m.attempts);
    put(d, "Class", m.classId, 8);
    put(d, "Entries", m.entries, 64);
    put(d, "Written", m.written, 64);
    put(d, "HeldBack", m.heldBack, 64);
    put(d, "FailedIndex", m.failedIndex, 64);
    put(d, "FailedAddress", m.failedAddress);
    put(d, "FailedResult", xferName(m.failedResult));
    put(d, "FunctionStatus", m.functionStatus, 8);
    put(d, "TableHash", m.tableHash, 64);
    return d;
}

OSArray *channelArray(const uint32_t *v) {
    OSArray *a = OSArray::withCapacity(Cap::kChannels);
    for (unsigned c = 0; a && c < Cap::kChannels; ++c)
        if (OSNumber *n = OSNumber::withNumber(v[c], 32)) { a->setObject(n); n->release(); }
    return a;
}

OSDictionary *controlKeys(const ControlCounters &c) {
    OSDictionary *d = OSDictionary::withCapacity(8);
    if (!d) return nullptr;
    put(d, "Requests", c.requests);
    put(d, "Applied", c.applied);
    put(d, "Recorded", c.recorded);
    put(d, "OutOfRange", c.outOfRange);
    put(d, "Detached", c.detached);
    put(d, "Failed", c.failed);
    put(d, "RestoreClamped", c.clamped);
    put(d, "Last", resultName(c.last));
    return d;
}

OSDictionary *captureKeys(const Capture &cap, const LinkCounters &n) {
    const CaptureReport &r = cap.report();
    const SdwStreamReport &s = cap.sdw().report();
    OSDictionary *d = OSDictionary::withCapacity(48);
    if (!d) return nullptr;
    put(d, "Status", statusName(r.status));
    put(d, "Starts", r.starts);
    put(d, "FailedStep", r.failedStep);
    put(d, "FailedResult", xferName(r.failedResult));
    put(d, "FailedAddress", r.failedAddress);
    put(d, "HDAResult", resultName(r.hdaResult));
    put(d, "PCMSCAP", r.pcmscap, 16);
    put(d, "PCMSyCM", r.pcmsycm, 16);
    put(d, "PCMSyCMAfterStop", r.pcmsycmAfterStop, 16);
    // port prepare (sdw_prepare_stream) and the bus it chose
    put(d, "PortPrepare", xferName(s.result));
    put(d, "PortPrepareStep", s.failedStep);
    put(d, "PortPrepareAddress", s.failedAddress);
    put(d, "BusConfigFailed", s.busConfigFailed, 8);
    put(d, "ClockBase", s.clockBase, 8);
    put(d, "CurrDrFreq", s.currDrFreq);
    put(d, "Rows", s.row);
    put(d, "Cols", s.col);
    put(d, "FrameCtrl", s.frameCtrl, 8);
    put(d, "Divider", s.divider);
    put(d, "Scale", s.scale, 8);
    put(d, "HWidth", s.hwidth);
    put(d, "BankSwitches", n.bankSwitches);
    put(d, "BankSwitchTimeouts", n.bankSwitchTimeouts);
    put(d, "BankSwitchResponse", n.bankSwitchResponse);
    // DAPM
    put(d, "PDE11Actual", r.pde11Actual, 8);
    put(d, "PDE11Polls", r.pde11Polls);
    put(d, "PDE11Us", r.pde11Us, 64);
    put(d, "PDE11AfterStop", r.pde11AfterStop, 8);
    // the stream
    put(d, "StreamInterrupts", r.streamInterrupts);
    put(d, "Periods", r.periods);
    put(d, "Wraps", r.wraps);
    put(d, "Frames", r.frames, 64);
    put(d, "FrameRateMilliHz", r.frameRateMilliHz);
    put(d, "Position", r.position);
    put(d, "LPIB", r.lpib);
    put(d, "FIFOErrors", cap.hda().counters().fifoErrors);
    put(d, "DescriptorErrors", cap.hda().counters().descErrors);
    put(d, "RMS", channelArray(r.rms));
    put(d, "Peak", channelArray(r.peak));
    put(d, "RMSWindows", r.rmsWindows);
    put(d, "BitsSeen", r.bitsSeen);
    put(d, "Stalls", r.stalls);
    put(d, "Parity", n.parity);
    put(d, "Clash", n.controlClash + n.dataClash);
    put(d, "StreamParity", r.parity);
    put(d, "StreamClash", r.clash);
    // the stop path
    put(d, "StopReason", reasonName(r.stopReason));
    put(d, "StopStep", r.stopStep);
    put(d, "StopResult", xferName(r.stopResult));
    put(d, "StopHDA", resultName(r.stopHda));
    put(d, "ForcedRelease", r.forcedRelease, 8);
    put(d, "RunUs", r.runUs, 64);
    put(d, "Stops", r.stops);
    put(d, "StopsPS3", r.stopsPs3);
    // Audio A7 controls
    put(d, "VolumeStep", r.volumeStep, 8);
    OSArray *reads = OSArray::withCapacity(4);
    for (unsigned c = 0; reads && c < 4; ++c)
        if (OSNumber *num = OSNumber::withNumber(r.volumeRead[c], 16)) { reads->setObject(num); num->release(); }
    put(d, "VolumeRead", reads);
    put(d, "UserMute", r.userMute, 8);
    put(d, "MuteRead", r.muteRead, 8);
    put(d, "Controls", controlKeys(r.controls));
    return d;
}

// Audio A6a: the high-pass every output sample passed, and the mean of what went
// in and came out since the stream start (S24 units, signed, as text).
void highPassKeys(OSDictionary *d, const OutputStageReport &o) {
    put(d, "HighPass", Hp::kName);
    OSArray *words = OSArray::withCapacity(7);
    for (unsigned i = 0; words && i < 7; ++i)
        if (OSNumber *n = OSNumber::withNumber(Hp::kWords[i], 32)) { words->setObject(n); n->release(); }
    put(d, "HighPassCoefficients", words);
    put(d, "HighPassFrames", o.frames, 64);
    put(d, "HighPassRestarts", o.restarts);
    put(d, "HighPassSaturated", o.saturated, 64);
    put(d, "Erases", o.erases);                    // Audio A6a: the engine's erase head in the DMA buffer
    put(d, "ErasedFrames", o.erasedFrames, 64);
    put(d, "EraseRestarts", o.eraseRestarts);
    const char *names[4] = {"InputMeanL", "InputMeanR", "OutputMeanL", "OutputMeanR"};
    const int32_t means[4] = {o.inputMean(0), o.inputMean(1), o.outputMean(0), o.outputMean(1)};
    for (unsigned i = 0; i < 4; ++i) {
        char text[16];
        snprintf(text, sizeof(text), "%d", means[i]);
        put(d, names[i], text);
    }
}

// Audio A6: the watchdog off the work loop (HangWatchdog.hpp). HangChecks advances
// by 50 a second while a stream runs; HangMaxBeatAgeUs is the oldest heartbeat a
// check has seen (it fires above HangBoundUs).
void hangKeys(OSDictionary *d, const Speaker &spk) {
    const HangReport h = spk.hang().report();
    put(d, "HangBoundUs", Spk::kHangUs);
    put(d, "HangCheckUs", Spk::kHangCheckUs);
    put(d, "HangChecks", h.checks, 64);
    put(d, "HangMaxBeatAgeUs", h.maxAgeUs);
    put(d, "HangFires", h.fires);
    put(d, "HangFiredUs", h.firedUs, 64);
    put(d, "HangFireAgeUs", h.fireAgeUs);
    put(d, "HangRunClearedUs", h.stoppedUs, 64);
    put(d, "HangSDCTLAfter", h.ctlAfter);
    put(d, "HangStops", spk.report().hangStops);
}

// Audio A7a: the output ceiling (BigSurfAudioCeiling, and in the speaker keys).
void ceilingKeys(OSDictionary *d, const SpeakerReport &r, unsigned maxLevel = Level::kMax) {
    put(d, "Level", r.level, 8);
    put(d, "LevelMax", maxLevel, 8);
    char text[16];
    snprintf(text, sizeof(text), "%d", Level::sampleCentiDb(r.level));
    put(d, "SampleGainCentiDb", text);
    put(d, "FU21CeilingStep", r.ceilingStep, 8);
    put(d, "FU21CeilingValue", Rt1320::fu21Value(r.ceilingStep), 16);
    put(d, "Raises", r.raises);
    put(d, "RaiseRefusals", r.raiseRefusals);
    put(d, "Lowers", r.lowers);
    put(d, "Resets", r.resets);
    put(d, "ResetEvents", r.resetEvents);
    put(d, "LastReset", reasonName(r.lastReset));
    put(d, "LastRequest", ceilingResultName(r.lastCeiling));
    put(d, "FaultPending", r.verifyPending, 8);
    // The fault latch: set by a fault stop, cleared only by BigSurfAudioFaultClear.
    put(d, "FaultLatched", r.faultLatched, 8);
    put(d, "FaultLatchReason", reasonName(r.latchReason));
    put(d, "FaultLatches", r.latches);
    put(d, "FaultLatchClears", r.latchClears);
    put(d, "LatchedEngineStarts", r.silentStarts);
    put(d, "LatchedToneRefusals", r.latchRefusals);
    put(d, "StreamMutedByLatch", r.silent, 8);
}

OSDictionary *speakerKeys(const Speaker &spk, const Capture &cap) {
    const SpeakerReport &r = spk.report();
    const CaptureReport &c = cap.report();
    const SdwStreamReport &s = spk.sdw().report();
    OSDictionary *d = OSDictionary::withCapacity(48);
    if (!d) return nullptr;
    put(d, "Status", statusName(r.status));
    put(d, "Starts", r.starts);
    put(d, "FailedStep", r.failedStep);
    put(d, "FailedResult", xferName(r.failedResult));
    put(d, "FailedAddress", r.failedAddress);
    put(d, "HDAResult", resultName(r.hdaResult));
    put(d, "PCMSyCM", r.pcmsycm, 16);
    put(d, "PCMSyCMAfterStop", r.pcmsycmAfterStop, 16);
    put(d, "LOSIDV", r.losidv, 16);
    put(d, "LOSIDVAfterStop", r.losidvAfterStop, 16);
    put(d, "PortPrepare", xferName(s.result));
    put(d, "PortPrepareStep", s.failedStep);
    put(d, "HWidth", s.hwidth);
    // the volume and DAPM
    put(d, "VolumeStep", r.volumeStep, 8);
    put(d, "VolumeValue", r.volumeValue, 16);
    put(d, "VolumeReadL", r.volumeRead[0], 16);
    put(d, "VolumeReadR", r.volumeRead[1], 16);
    put(d, "KR0", r.kr0, 8);
    put(d, "KR0Polls", r.kr0Polls);
    put(d, "MuteBeforeL", r.muteBefore[0], 8);
    put(d, "MuteBeforeR", r.muteBefore[1], 8);
    put(d, "PDE23Actual", r.pde23Actual, 8);
    put(d, "PDE23Polls", r.pde23Polls);
    put(d, "PDE23Us", r.pde23Us, 64);
    // the stream
    put(d, "StreamInterrupts", r.streamInterrupts);
    put(d, "Periods", r.periods);
    put(d, "Wraps", r.wraps);
    put(d, "Frames", r.frames, 64);
    put(d, "ToneFrames", r.toneFramesWritten, 64);
    put(d, "ToneDMAPeakL", r.toneDmaPeak[0]);
    put(d, "ToneDMAPeakR", r.toneDmaPeak[1]);
    put(d, "ToneSoundWireBank", r.toneBank, 8);
    put(d, "ToneManagerChannels", r.toneManagerChannels);
    put(d, "ToneDP1Channels", r.toneDp1Channels, 8);
    put(d, "ToneMuteL", r.toneMutes[0], 8);
    put(d, "ToneMuteR", r.toneMutes[1], 8);
    put(d, "MaxIrqGapUs", r.maxIrqGapUs);
    put(d, "Underruns", r.underruns);
    put(d, "IrqLost", r.irqLost);
    put(d, "Position", r.position);
    put(d, "LPIB", r.lpib);
    put(d, "FIFOErrors", spk.hda().counters().fifoErrors);
    put(d, "StreamParity", r.parity);
    put(d, "StreamClash", r.clash);
    // the microphones' 1 kHz level before and during the tone
    put(d, "CaptureStartupLevel", channelArray(c.startupTone));
    put(d, "CaptureStartupRMS", channelArray(c.startupRms));
    put(d, "CaptureStartupFrames", c.startupToneFrames);
    put(d, "PreToneLevel", channelArray(c.preTone));
    put(d, "PreToneRMS", channelArray(c.preToneRms));
    put(d, "ToneLevel", channelArray(c.tone));
    put(d, "ToneRMS", channelArray(c.toneRms));
    put(d, "PreToneFrames", c.preToneFrames);
    put(d, "ToneWindowFrames", c.toneFrames);
    // the stop path
    put(d, "StopReason", reasonName(r.stopReason));
    put(d, "StopStep", r.stopStep);
    put(d, "StopResult", xferName(r.stopResult));
    put(d, "StopHDA", resultName(r.stopHda));
    put(d, "MuteAfterStopL", r.muteAfterStop[0], 8);
    put(d, "MuteAfterStopR", r.muteAfterStop[1], 8);
    put(d, "PDE23AfterStop", r.pde23AfterStop, 8);
    put(d, "PDE23StopPolls", r.pde23StopPolls);
    put(d, "StopRetries", r.stopRetries);
    put(d, "StopsNotSilent", r.stopsNotSilent);
    put(d, "StopsFinishedOnAttach", r.stopsFinishedOnAttach);
    sapuKeys(d, r);
    ps0Keys(d, r.ps0);
    put(d, "StartsInterrupted", r.startsInterrupted);
    put(d, "StartsBusy", r.startsBusy);
    put(d, "StopsJoined", r.stopsJoined);
    put(d, "ForcedRelease", r.forcedRelease, 8);
    put(d, "ToneUs", r.toneUs, 64);
    put(d, "RunUs", r.runUs, 64);
    highPassKeys(d, spk.output());
    hangKeys(d, spk);
    ceilingKeys(d, r);
    return d;
}

// Audio A7: the output engine's live keys (BigSurfAudioSpeaker).
OSDictionary *outputKeys(const Speaker &spk, const Rt1320::AmpReport &a, const LinkCounters &n) {
    const SpeakerReport &r = spk.report();
    OSDictionary *d = OSDictionary::withCapacity(56);
    if (!d) return nullptr;
    put(d, "EngineState", spk.streaming() ? "running" : "stopped");
    put(d, "Status", statusName(r.status));
    put(d, "Starts", r.starts);
    put(d, "FailedStep", r.failedStep);
    put(d, "FailedResult", xferName(r.failedResult));
    put(d, "FailedAddress", r.failedAddress);
    put(d, "HDAResult", resultName(r.hdaResult));
    put(d, "PortPrepare", xferName(spk.sdw().report().result));
    put(d, "HWidth", spk.sdw().report().hwidth);
    put(d, "PCMSyCM", r.pcmsycm, 16);
    put(d, "PCMSyCMAfterStop", r.pcmsycmAfterStop, 16);
    put(d, "LOSIDV", r.losidv, 16);
    put(d, "LOSIDVAfterStop", r.losidvAfterStop, 16);
    // the volume, the switches and the power domain
    put(d, "CeilingStep", r.ceilingStep, 8);
    put(d, "VolumeStep", r.volumeStep, 8);
    put(d, "VolumeValue", r.volumeValue, 16);
    put(d, "VolumeReadL", r.volumeRead[0], 16);
    put(d, "VolumeReadR", r.volumeRead[1], 16);
    put(d, "VolumeReadStep", Rt1320::fu21Step(r.volumeRead[0]), 8);
    put(d, "UserMute", r.userMute, 8);
    put(d, "MuteBeforeL", r.muteBefore[0], 8);
    put(d, "MuteBeforeR", r.muteBefore[1], 8);
    put(d, "MuteReadL", r.muteRead[0], 8);
    put(d, "MuteReadR", r.muteRead[1], 8);
    put(d, "KR0", r.kr0, 8);
    put(d, "PDE23Actual", r.pde23Actual, 8);
    put(d, "PDE23Polls", r.pde23Polls);
    put(d, "PDE23Us", r.pde23Us, 64);
    // the stream: the rate from LPIB over the running time
    put(d, "FrameRateMilliHz", r.frameRateMilliHz);
    put(d, "Frames", r.frames, 64);
    put(d, "Periods", r.periods);
    put(d, "Wraps", r.wraps);
    put(d, "Position", r.position);
    put(d, "LPIB", r.lpib);
    put(d, "MaxIrqGapUs", r.maxIrqGapUs);
    put(d, "Underruns", r.underruns);
    put(d, "IrqLost", r.irqLost);
    put(d, "FIFOErrors", spk.hda().counters().fifoErrors);
    put(d, "StreamParity", r.parity);
    put(d, "StreamClash", r.clash);
    put(d, "NAK", n.nak);
    // the stop path
    put(d, "StopReason", reasonName(r.stopReason));
    put(d, "StopStep", r.stopStep);
    put(d, "StopResult", xferName(r.stopResult));
    put(d, "MuteAfterStopL", r.muteAfterStop[0], 8);
    put(d, "MuteAfterStopR", r.muteAfterStop[1], 8);
    put(d, "PDE23AfterStop", r.pde23AfterStop, 8);
    put(d, "ForcedRelease", r.forcedRelease, 8);
    put(d, "Stops", r.stops);
    put(d, "StopsPS3", r.stopsPs3);
    put(d, "StopRetries", r.stopRetries);
    put(d, "StopsNotSilent", r.stopsNotSilent);
    put(d, "StopsFinishedOnAttach", r.stopsFinishedOnAttach);
    sapuKeys(d, r);
    ps0Keys(d, r.ps0);
    put(d, "StartsInterrupted", r.startsInterrupted);
    put(d, "StartsBusy", r.startsBusy);
    put(d, "StopsJoined", r.stopsJoined);
    put(d, "Faults", r.faults);
    put(d, "VerifyPending", r.verifyPending, 8);
    put(d, "VerifyRefusals", r.verifyRefusals);
    put(d, "AmpVerifies", a.verifies);
    put(d, "AmpVerifyFailures", a.verifyFailures);
    put(d, "AmpVerifyHash", a.verifyHash, 64);
    put(d, "AmpVerifyMismatches", a.verifyMismatches, 64);
    put(d, "AmpVerifyFirstMismatchAddress", a.verifyFirstMismatchAddress);
    put(d, "AmpTableHash", a.tableHash, 64);
    highPassKeys(d, spk.output());
    hangKeys(d, spk);
    ceilingKeys(d, r);
    put(d, "Controls", controlKeys(r.controls));
    return d;
}

// Audio A8: the counters of the power-downs and restores (BigSurfAudioPower).
OSDictionary *powerKeys(const PowerReport &p, const Rt1320::AmpReport &a) {
    OSDictionary *d = OSDictionary::withCapacity(24);
    if (!d) return nullptr;
    put(d, "PowerDowns", p.powerDowns);
    put(d, "Resumes", p.resumes);
    put(d, "ResumeFailures", p.resumeFailures);
    put(d, "AbsentAfterResume", p.absentAfterResume);
    put(d, "StreamsStopped", p.streamsStopped);
    put(d, "Down", p.down, 8);
    put(d, "LastReason", reasonName(p.lastReason));
    put(d, "LinkDown", statusName(p.linkDown));
    put(d, "ControllerDown", statusName(p.controllerDown));
    put(d, "PDE23AtDown", p.pde23AtDown, 8);
    put(d, "PDE11AtDown", p.pde11AtDown, 8);
    put(d, "INTCTLAtDown", p.intctlAtDown, 32);
    put(d, "LastResume", resumeName(p.lastResume));
    put(d, "PCIPowerAtResume", pciPowerName(p.pciAtResume.result));
    put(d, "PMCSRAtResume", p.pciAtResume.pmcsrBefore, 16);
    put(d, "ControllerUp", statusName(p.controllerUp));
    put(d, "LinkUp", statusName(p.linkUp));
    put(d, "ReenumerationUs", p.reenumerationUs, 64);
    put(d, "MaxReenumerationUs", p.maxReenumerationUs, 64);
    put(d, "RestoreUs", p.restoreUs, 64);
    put(d, "Amp", Rt1320::statusName(p.amp));
    put(d, "Mic", Rt1320::statusName(p.mic));
    put(d, "AmpRewritten", p.ampRewritten, 8);
    put(d, "HashMatch", p.hashMatch, 8);
    put(d, "AmpReinits", a.reinits);
    return d;
}

constexpr uint64_t kLiveUs = 1000 * 1000;   // the live keys once a second while a stream runs

// IOReturn for a control result: IOAudioControl keeps its old value on an error.
IOReturn controlReturn(ControlResult r) {
    switch (r) {
    case ControlResult::Applied:
    case ControlResult::Recorded: return kIOReturnSuccess;
    case ControlResult::OutOfRange: return kIOReturnBadArgument;
    case ControlResult::Detached: return kIOReturnOffline;
    case ControlResult::RestoreClamped: return kIOReturnNotPermitted;
    case ControlResult::Failed: return kIOReturnIOError;
    }
    return kIOReturnError;
}

uint32_t stageArgument() {
    uint32_t stage = 0;
    if (!PE_parse_boot_argn("bigsurfaudio", &stage, sizeof(stage))) return 0;
    return stage;
}
// bigsurfaudiodump=1: the codec takes its register dumps in this boot
// (Rt1320::Driver::enableRegisterDump).
bool registerDumpArgument() {
    uint32_t v = 0;
    return BIGSURF_AUDIO_DIAGNOSTICS && PE_parse_boot_argn("bigsurfaudiodump", &v, sizeof(v)) && v;
}

}  // namespace

// Audio A4: the capture stop a detach, a bus error or a stalled position asks for
// runs from a thread call that enters the command gate, never from the interrupt
// action (its transfers wait on the gate the action would hold).
struct KernelStopper final : StopScheduler {
    thread_call_t call = nullptr;
    void scheduleStop() override { if (call) thread_call_enter(call); }
};

struct HalStops {
    IOService *device = nullptr;
    bool input = false, output = false;
};

// Audio A7: a stream stopped under a running output engine stops the engine,
// from a thread call (the engine's gate is not taken under ours).
struct KernelEngineListener final : EngineListener {
    thread_call_t call = nullptr;
    volatile SInt32 stopWanted = 0;
    void engineStopped(StopReason) override {
        OSIncrementAtomic(&stopWanted);
        if (call) thread_call_enter(call);
    }
};

// Audio A6: the periodic check of the watchdog off the work loop
// (HangWatchdog.hpp), a thread call of its own. Speaker starts it at each stream
// start; it then queues itself every Spk::kHangCheckUs while the watchdog is
// active and lapses when the stop path has disarmed it.
struct KernelHangTimer final : HangTimer {
    thread_call_t call = nullptr;
    void startChecks() override {
        if (!call) return;
        uint64_t deadline = 0;
        clock_interval_to_deadline(Spk::kHangCheckUs, kMicrosecondScale, &deadline);
        thread_call_enter_delayed(call, deadline);
    }
};

// What the A3 path keeps alive after start: interrupts and the status work use it.
struct BigSurfAudioDriver::Runtime {
    KernelMmio mmio;
    KernelDelay delay;
    KernelPci pci;                            // Audio A8: TCSEL/PGCTL and clock gating
    KernelEngineListener engines;             // Audio A7
    GateExecutor exec;
    ControllerReport hda;
    SoundWireLink link;
    Rt1320::Driver codec;
    KernelStopper stopper;
    KernelHangTimer hangTimer;                // Audio A6
    Capture *capture = nullptr;               // Audio A4
    Speaker *speaker = nullptr;               // Audio A6
    Sof::PlaybackStream *halPlayback = nullptr;
    ToneCommand *tone = nullptr;              // Audio A6b: stage 6 only (no IOAudioDevice owns the stream)
    Power *power = nullptr;                   // Audio A8
    LinkStatus status = LinkStatus::NotRun;
    bool initialized = false;
    unsigned liveUpdates = 0;                 // Audio A4: the BigSurfAudioCapture refreshes
    unsigned ps0RunsLogged = 0;               // Audio A6c: the PS0 phase whose block was last logged
    uint64_t liveUs = 0;
    OSData *tables[2] = {nullptr, nullptr};   // Audio A5 init tables by class
    OSData *micTables[2] = {nullptr, nullptr};   // Audio A4 SmartMic tables by class
    InitTable init[2], micInit[2];
    Runtime(volatile uint8_t *base, const ControllerReport &r)
        : hda(r), link(mmio, delay, exec, hda, 0, hda.acpi.links[0]), codec(link, delay) {
        mmio.base = base;
        link.setDriver(&codec);
    }
    ~Runtime() {
        delete power;
        delete tone;
        delete speaker;
        delete halPlayback;
        delete capture;
        for (unsigned c = 0; c < 2; ++c) {
            OSSafeReleaseNULL(tables[c]);
            OSSafeReleaseNULL(micTables[c]);
        }
    }
    static const InitTable *view(OSData *d, InitTable &t) {
        if (!d) return nullptr;
        t.data = static_cast<const uint8_t *>(d->getBytesNoCopy());
        t.count = d->getLength() / 5;
        return &t;
    }
    void useTables() { codec.setInitTables(view(tables[0], init[0]), view(tables[1], init[1])); }
    void useMicTables() { codec.setMicTables(view(micTables[0], micInit[0]), view(micTables[1], micInit[1])); }
    void makeCapture() {
        capture = new Capture(link, codec, hda.acpi.links[0], mmio, delay, exec, hda, stopper);
        if (!capture) return;
        link.setClient(capture);
        codec.setDetachListener(capture);
    }
    // Audio A6: the speaker takes the link's notifications and passes them to the capture.
    void makeSpeaker() {
        speaker = new Speaker(link, codec, hda.acpi.links[0], mmio, delay, exec, hda, stopper, capture);
        if (!speaker) return;
        link.setClient(speaker);
        codec.setDetachListener(speaker);
    }
    void makeTone() { tone = new ToneCommand(link, codec, *capture, *speaker); }
    void makePower() { power = new Power(link, codec, capture, speaker, mmio, pci, delay, hda); }
};

IOService *BigSurfAudioDriver::probe(IOService *provider, SInt32 *score) {
    const StageEntry *stage = stageFor(stageArgument());
    if (!stage) return nullptr;
#if !BIGSURF_AUDIO_IOAUDIO
    if (stage->steps & kStepDevice) return nullptr;   // A7/A8 need IOAudioFamily (the AuxKC build)
#endif
    return IOService::probe(provider, score);
}

bool BigSurfAudioDriver::filter(OSObject *owner, IOFilterInterruptEventSource *) {
    auto self = static_cast<BigSurfAudioDriver *>(owner);
    return self->rt_ && self->rt_->link.primary();
}

void BigSurfAudioDriver::interruptAction(OSObject *owner, IOInterruptEventSource *, int) {
    auto self = static_cast<BigSurfAudioDriver *>(owner);
    if (self->rt_) self->rt_->link.thread();
}

// cdns_update_slave_status_work runs from a work queue in Linux; here from a
// thread call that enters the command gate.
void BigSurfAudioDriver::statusWorkCall(void *driver, void *) {
    auto self = static_cast<BigSurfAudioDriver *>(driver);
    OSIncrementAtomic(&self->statusRunning_);
    self->gate_->runAction(&BigSurfAudioDriver::gated, reinterpret_cast<void *>(1));
    OSDecrementAtomic(&self->statusRunning_);
}

void BigSurfAudioDriver::stopWorkCall(void *driver, void *) {
    auto self = static_cast<BigSurfAudioDriver *>(driver);
    OSIncrementAtomic(&self->stopRunning_);
    HalStops hal;
    self->gate_->runAction(&BigSurfAudioDriver::gated, reinterpret_cast<void *>(3), &hal);
#if BIGSURF_AUDIO_IOAUDIO
    if (hal.device && !self->stopping_) {
        if (hal.output) BigSurfAudioEngine::stopOutputEngine(hal.device);
        if (hal.input) BigSurfAudioEngine::stopInputEngine(hal.device);
        if (hal.output) self->syncOutputControl();
    }
#endif
    OSSafeReleaseNULL(hal.device);
    OSDecrementAtomic(&self->stopRunning_);
}

// Audio A7: the output engine stopped on its own gate, outside ours, when a fault
// stopped the stream under it. Audio A7a: the volume control then follows the
// ceiling (its maximum, and its value when the driver brought the volume down).
void BigSurfAudioDriver::engineWorkCall(void *driver, void *) {
    auto self = static_cast<BigSurfAudioDriver *>(driver);
    OSIncrementAtomic(&self->engineRunning_);
#if BIGSURF_AUDIO_IOAUDIO
    if (!self->stopping_ && self->audioDevice_ && self->rt_) {
        if (self->rt_->engines.stopWanted) {
            self->rt_->engines.stopWanted = 0;
            BigSurfAudioEngine::stopOutputEngine(self->audioDevice_);
        }
        self->syncOutputControl();
    }
#endif
    OSDecrementAtomic(&self->engineRunning_);
}

// Audio A6: the watchdog off the work loop. This thread call takes no gate and
// no lock: one check (two words compared; a fire zeroes the DMA buffer and, a
// check later, clears the stream's RUN bit by MMIO). A fire queues the ordinary
// stop thread call, which waits for the gate as long as the hang lasts; the
// stop path then mutes, requests PS3 and ends as a fault (StopReason::Hang).
void BigSurfAudioDriver::hangWorkCall(void *driver, void *) {
    auto self = static_cast<BigSurfAudioDriver *>(driver);
    OSIncrementAtomic(&self->hangRunning_);
    Runtime *rt = self->rt_;
    if (rt && rt->speaker) {
        HangWatchdog &w = rt->speaker->hang();
        if (w.check(rt->delay.nowUs())) {
            if (self->stopCall_) thread_call_enter(static_cast<thread_call_t>(self->stopCall_));
            const HangReport h = w.report();
            IOLog("BigSurfAudio: A6 hang watchdog fired: no stream period served for %u us (bound %u); the DMA buffer "
                  "is zeroed, RUN is cleared at the next check, the stop path runs when the gate lives (fire %u)\n",
                  h.fireAgeUs, Spk::kHangUs, h.fires);
        }
        if (w.active()) rt->hangTimer.startChecks();
    }
    if (rt && rt->halPlayback) {
        if (rt->halPlayback->checkPlaybackHang() && self->stopCall_)
            thread_call_enter(static_cast<thread_call_t>(self->stopCall_));
        if (rt->halPlayback->playbackHangActive()) rt->hangTimer.startChecks();
    }
    OSDecrementAtomic(&self->hangRunning_);
}

void BigSurfAudioDriver::scheduleOutputControlSync() {
    if (engineCall_ && !stopping_) thread_call_enter(static_cast<thread_call_t>(engineCall_));
}

// Audio A7a: the output volume control's range ends at the FU21 ceiling in force.
void BigSurfAudioDriver::syncOutputControl() {
#if BIGSURF_AUDIO_IOAUDIO
    if (audioDevice_ && gate_ && (steps_ & kStepSofHalOutput)) {
        UInt32 values[4] = {};
        if (gate_->runAction(&BigSurfAudioDriver::gated, reinterpret_cast<void *>(32), values) == kIOReturnSuccess)
            BigSurfAudioEngine::syncOutputVolume(audioDevice_, values[0], values[1], SInt32(values[2]),
                                                 values[3] != 0);
        return;
    }
    if (audioDevice_ && rt_ && rt_->speaker) {
        const unsigned ceiling = rt_->speaker->ceiling();
        syncedCeiling_ = ceiling;
        BigSurfAudioEngine::syncOutputVolume(audioDevice_, ceiling, rt_->speaker->volumeStep(), 0,
                                             rt_->speaker->report().faultLatched);
    }
#endif
}

// Audio A7a: the ceiling's keys, alone at the top level so a reader finds them
// in any stage. Called with the report already read (the values are plain words).
void BigSurfAudioDriver::publishCeiling() {
    if (!BIGSURF_AUDIO_DIAGNOSTICS) return;
    if (!rt_ || !rt_->speaker) return;
    if (OSDictionary *d = OSDictionary::withCapacity(16)) {
        ceilingKeys(d, rt_->speaker->report());
        setProperty("BigSurfAudioCeiling", d);
        d->release();
    }
    // The volume control follows on the engine's gate, outside ours.
    if (audioDevice_ && engineCall_ && rt_->speaker->ceiling() != syncedCeiling_)
        thread_call_enter(static_cast<thread_call_t>(engineCall_));
}

// The work loop's timer: the gate is held, the checks read positions and times
// only and schedule any stop. 250 ms for the capture alone; 10 ms while the
// output engine runs (its 50 ms stream-interrupt bound). Once a second it
// refreshes the live keys.
void BigSurfAudioDriver::watchdogFired(OSObject *owner, IOTimerEventSource *sender) {
    auto self = static_cast<BigSurfAudioDriver *>(owner);
    if (self->steps_ & kStepSofHal) {
        if (const uint32_t period = self->serviceSofHal()) sender->setTimeoutUS(period);
        return;
    }
    if (!BIGSURF_AUDIO_DIAGNOSTICS) return;
    Runtime *rt = self->rt_;
    Capture *cap = rt ? rt->capture : nullptr;
    Speaker *spk = rt ? rt->speaker : nullptr;
    const bool capOn = cap && cap->streaming(), spkOn = spk && spk->streaming();
    if (!capOn && !spkOn) return;
    if (capOn) cap->watchdog();
    if (spkOn) spk->watchdog();
    const uint64_t now = rt->delay.nowUs();
    if (now - rt->liveUs >= kLiveUs) {
        rt->liveUs = now;
        self->publishLive("running");
    }
    sender->setTimeoutUS(checkPeriodUs(capOn, spkOn));
}

// Audio A4: the capture keys of the running (or last) engine stream as the
// top-level BigSurfAudioCapture property, so ioreg follows the IOAudioEngine
// after the self-test's BigSurfAudio.Capture was published. Called under the gate.
// Audio A7/A8: also the output engine (BigSurfAudioSpeaker) and the power
// counters (BigSurfAudioPower).
void BigSurfAudioDriver::publishLive(const char *why) {
    if (!BIGSURF_AUDIO_DIAGNOSTICS) return;
    Capture *cap = rt_ ? rt_->capture : nullptr;
    if (!cap) return;
    ++rt_->liveUpdates;
    if (OSDictionary *d = captureKeys(*cap, rt_->link.counters())) {
        put(d, "Updated", why);
        put(d, "Updates", rt_->liveUpdates);
        setProperty("BigSurfAudioCapture", d);
        d->release();
    }
    if (rt_->speaker && (steps_ & kStepDevice))
        if (OSDictionary *d = outputKeys(*rt_->speaker, rt_->codec.amp(), rt_->link.counters())) {
            put(d, "Updated", why);
            put(d, "Updates", rt_->liveUpdates);
            put(d, "Amplifier", ampKeys(rt_->codec.amp()));   // as now: PS0 block, verification, analog readouts
            setProperty("BigSurfAudioSpeaker", d);
            d->release();
        }
    if (rt_->power)
        if (OSDictionary *d = powerKeys(rt_->power->report(), rt_->codec.amp())) {
            put(d, "Updated", why);
            setProperty("BigSurfAudioPower", d);
            d->release();
        }
}

// Gated actions: 0 startup, 1 status work, 2 report keys, 3 deferred capture stop,
// 4 capture self-test, 5 capture keys, 6 engine start, 7 engine stop, 8 the A6
// tone command (setProperties only), 9 speaker keys, 10 the speaker's stop path
// (driver stop, shutdown).
IOReturn BigSurfAudioDriver::gated(OSObject *owner, void *function, void *arg, void *arg2, void *) {
    auto self = static_cast<BigSurfAudioDriver *>(owner);
    const uintptr_t action = reinterpret_cast<uintptr_t>(function);
    if (action == 22) {
        if (arg) self->resetSofCalibration(static_cast<StopReason>(reinterpret_cast<uintptr_t>(arg)));
        self->stopSof();
        return kIOReturnSuccess;
    }
    Runtime *rt = self->rt_;
    if (!rt) return kIOReturnNotReady;
    Capture *cap = rt->capture;
    switch (action) {
#if BIGSURF_AUDIO_DIAGNOSTICS
    case 23:
        self->probeSofMic(*static_cast<const DmaRegion *>(arg), static_cast<OSDictionary *>(arg2));
        return kIOReturnSuccess;
    case 24:
        self->probeSofPlayback(*static_cast<const DmaRegion *>(arg), static_cast<OSDictionary *>(arg2));
        return kIOReturnSuccess;
    case 25:
        return self->probeSofCue();
#endif
    case 32:
        return self->sofCalibrationControl(static_cast<UInt32 *>(arg));
    case 33: {   // DSP raise with an expected level and an absolute target.
        const unsigned request = unsigned(reinterpret_cast<uintptr_t>(arg));
        if (!Sof::validCeilingRequest(request)) return kIOReturnBadArgument;
        return self->sofCalibration(true, Sof::ceilingRaiseTarget(request), int(Sof::ceilingRaiseFrom(request)));
    }

    case 26:
        return self->startSofInput(static_cast<WrapHook *>(arg));
    case 27:
        return self->stopSofInput();
    case 28:
        *static_cast<UInt32 *>(arg) = self->sofInputFrame();
        return kIOReturnSuccess;
    case 29:
        return self->startSofOutput(static_cast<WrapHook *>(arg));
    case 30:
        return self->stopSofOutput();
    case 31:
        *static_cast<UInt32 *>(arg) = rt->halPlayback ? rt->halPlayback->currentFrame() : 0;
        return kIOReturnSuccess;
    case 1: {
        const auto attaches = rt->codec.identity().attaches, detaches = rt->codec.identity().detaches;
        const unsigned resets = rt->speaker ? rt->speaker->report().resetEvents : 0;
        rt->link.statusWork();
        // an idle SoundWire detach keeps stage 15's output level; refresh
        // BigSurfAudioCeiling so attach and re-initialisation counters stay current.
        if (attaches != rt->codec.identity().attaches || detaches != rt->codec.identity().detaches)
            self->publishSofCalibration();
        // Audio A7a: legacy Speaker resets its ceiling on detach.
        if (rt->speaker && rt->speaker->report().resetEvents != resets) self->publishCeiling();
        return kIOReturnSuccess;
    }
    case 2: {   // report keys, read under the gate
        if (!BIGSURF_AUDIO_DIAGNOSTICS) return kIOReturnSuccess;
        OSDictionary *sw = soundWireKeys(rt->link, rt->status, rt->initialized, rt->codec.identity());
        if (sw && (rt->tables[0] || rt->tables[1])) put(sw, "Amplifier", ampKeys(rt->codec));
        if (sw && (rt->micTables[0] || rt->micTables[1])) put(sw, "SmartMic", micKeys(rt->codec.mic()));
        put(static_cast<OSDictionary *>(arg), "SoundWire", sw);
        return kIOReturnSuccess;
    }
    case 3:
        if (self->steps_ & kStepSofHal) {
            const auto out = self->stopSofOutput(true);
            const auto in = self->stopSofInput(true);
            if (arg && !self->stopping_ && self->audioDevice_ &&
                (self->sofRetireHal_ || out != kIOReturnNotReady || in != kIOReturnNotReady)) {
                auto &hal = *static_cast<HalStops *>(arg);
                hal.output = self->sofRetireHal_ || out != kIOReturnNotReady;
                hal.input = self->sofRetireHal_ || in != kIOReturnNotReady;
                self->sofRetireHal_ = false;
                hal.device = self->audioDevice_;
                hal.device->retain();
            }
        }
        if (rt->speaker) rt->speaker->deferredStop();
        if (cap) {
            const bool was = cap->streaming();
            cap->deferredStop();
            if (was && !cap->streaming()) self->publishLive("stopped");
        }
        self->publishCeiling();   // a fault stop took it back to level 0
        return kIOReturnSuccess;
    case 4:   // the self-test: start, 2 s of capture, the stop path
        if (!BIGSURF_AUDIO_DIAGNOSTICS) return kIOReturnUnsupported;
        if (!cap) return kIOReturnNotReady;
        if (cap->start() == CaptureStatus::Running) {
            cap->runFor(Cap::kSelfTestUs);
            cap->stop(StopReason::Request);
        }
        return kIOReturnSuccess;
    case 5:
        if (!BIGSURF_AUDIO_DIAGNOSTICS) return kIOReturnUnsupported;
        if (cap) {
            OSDictionary *d = captureKeys(*cap, rt->link.counters());
            // The amplifier after the capture, read from the part: the capture
            // never writes AF04, so PDE23 is PS3 and both FU21 mutes read 1.
            if (Peripheral *p = d ? rt->link.attached() : nullptr) {
                uint8_t v = 0;
                if (rt->link.read(*p, Rt1320::kPde23Actual, v) == Xfer::Ok) put(d, "AmplifierPDE23Actual", v, 8);
                if (rt->link.read(*p, Rt1320::kFu21Mute1, v) == Xfer::Ok) put(d, "AmplifierFU21MuteL", v, 8);
                if (rt->link.read(*p, Rt1320::kFu21Mute2, v) == Xfer::Ok) put(d, "AmplifierFU21MuteR", v, 8);
            }
            put(static_cast<OSDictionary *>(arg), "Capture", d);
        }
        return kIOReturnSuccess;
    case 6:
        if (!cap) return kIOReturnNotReady;
        cap->setWrapHook(static_cast<WrapHook *>(arg));
        if (cap->start() != CaptureStatus::Running) {
            self->publishLive("start-failed");
            return kIOReturnNotResponding;
        }
        rt->liveUs = rt->delay.nowUs();
        self->publishLive("started");
        // The 10 ms output check keeps running when the output engine also streams.
        if (self->watchdog_ && !(rt->speaker && rt->speaker->streaming()))
            self->watchdog_->setTimeoutUS(Cap::kWatchdogUs);
        return kIOReturnSuccess;
    case 11: {   // Audio A7: the output engine starts
        if (!rt->speaker) return kIOReturnNotReady;
        rt->speaker->setEngine(static_cast<WrapHook *>(arg), &rt->engines);
        const SpeakerStatus st = rt->speaker->startEngine();
        if (st != SpeakerStatus::Running) {
            self->publishLive("start-failed");
            // Busy: a tone, or another thread's start or stop, holds the stream; nothing was started.
            return st == SpeakerStatus::NoPeripheral ? kIOReturnOffline
                   : st == SpeakerStatus::Busy ? kIOReturnBusy : kIOReturnNotResponding;
        }
        rt->liveUs = rt->delay.nowUs();
        self->publishLive("started");
        if (self->watchdog_) self->watchdog_->setTimeoutUS(Spk::kPollUs);
        return kIOReturnSuccess;
    }
    case 12:   // Audio A7: the output engine stops (a no-op after a fault stopped it)
        if (rt->speaker && rt->speaker->active()) {
            rt->speaker->stop(StopReason::Request);
            self->publishLive("stopped");
        }
        return kIOReturnSuccess;
    case 13: {   // Audio A7: a control's new value
        const uintptr_t id = reinterpret_cast<uintptr_t>(arg);
        const unsigned v = unsigned(reinterpret_cast<uintptr_t>(arg2));
        if (self->steps_ & kStepSofHalOutput) return self->sofControl(UInt32(id), v);
        ControlResult res = ControlResult::Failed;
        if (id == kOutputVolume && rt->speaker) res = rt->speaker->requestVolume(v);
        else if (id == kOutputMute && rt->speaker) res = rt->speaker->setMute(v != 0);
        else if (id == kInputVolume && cap) res = cap->setVolume(v);
        else if (id == kInputMute && cap) res = cap->setMute(v != 0);
        else return kIOReturnUnsupported;
        self->publishLive("control");
        return controlReturn(res);
    }
    case 18:   // Audio A7a: the live keys after a ceiling request
        if (!BIGSURF_AUDIO_DIAGNOSTICS) return kIOReturnUnsupported;
        self->publishLive("ceiling");
        return kIOReturnSuccess;
    case 14:   // Audio A8: the power-down's first step, the streams' stop paths (FU21 mute, PDE23 PS3 first)
        if (!rt->power) return kIOReturnNotReady;
        if (self->watchdog_) self->watchdog_->cancelTimeout();
        rt->power->stopStreams(static_cast<StopReason>(reinterpret_cast<uintptr_t>(arg)));
        return kIOReturnSuccess;
    case 19:   // Audio A8b: its last step, with the interrupt source disabled: the bus, the controller
        if (!rt->power) return kIOReturnNotReady;
        rt->power->busDown();
        self->publishLive("power-down");
        self->publishCeiling();
        {   // the unified log keeps this line across the shutdown or hibernation
            const PowerReport &p = rt->power->report();
            const SpeakerReport k = rt->speaker ? rt->speaker->report() : SpeakerReport();
            klogf("BigSurfAudio: A8 power-down %s %u streams %u PDE23 %u PDE11 %u link %s controller %s INTCTL %#x "
                  "speaker-stops %u/%u capture-stops %u/%u\n",
                  reasonName(p.lastReason), p.powerDowns, p.streamsStopped, p.pde23AtDown, p.pde11AtDown,
                  statusName(p.linkDown), statusName(p.controllerDown), p.intctlAtDown, k.stopsPs3, k.stops,
                  cap ? cap->report().stopsPs3 : 0, cap ? cap->report().stops : 0);
        }
        return kIOReturnSuccess;
    case 15: {   // Audio A8: the restore
        if (!rt->power) return kIOReturnNotReady;
        const ResumeResult res = rt->power->restore(kProbeTimeoutUs);
        rt->initialized = res != ResumeResult::PciPower && res != ResumeResult::Controller && res != ResumeResult::Link &&
                          res != ResumeResult::PeripheralAbsent;
        self->publishLive("restore");
        self->publishCeiling();   // Audio A7a: level 0 since the power-down; the volume control follows now
        const PowerReport &p = rt->power->report();
        klogf("BigSurfAudio: A8 restore %s %u controller %s link %s reenum %llu us amp %s mic %s rewritten %d hash %d "
              "restore %llu us\n",
              resumeName(res), p.resumes, statusName(p.controllerUp), statusName(p.linkUp),
              (unsigned long long)p.reenumerationUs, Rt1320::statusName(p.amp), Rt1320::statusName(p.mic),
              p.ampRewritten, p.hashMatch, (unsigned long long)p.restoreUs);
        return kIOReturnSuccess;
    }
    case 8:   // Audio A6b: one tone per command; ARG receives the result
        if (!BIGSURF_AUDIO_DIAGNOSTICS) return kIOReturnUnsupported;
        if (!rt->tone) return kIOReturnUnsupported;
        *static_cast<ToneResult *>(arg) = rt->tone->run();
        return kIOReturnSuccess;
    case 21: {   // Audio A6: the muted PS0 phase alone; ARG receives the result, ARG2 (a dictionary) its keys
        if (!BIGSURF_AUDIO_DIAGNOSTICS) return kIOReturnUnsupported;
        if (!rt->tone) return kIOReturnUnsupported;
        const Ps0OnlyResult res = rt->tone->runPs0();
        *static_cast<Ps0OnlyResult *>(arg) = res;
        if (auto d = static_cast<OSDictionary *>(arg2)) {
            ps0OnlyKeys(d, res, rt->speaker->report());
            // The block's mismatch lists and the analog readout after the phase.
            put(d, "Amplifier", ampKeys(rt->codec.amp()));
        }
        return kIOReturnSuccess;
    }
    case 9:
        if (!BIGSURF_AUDIO_DIAGNOSTICS) return kIOReturnUnsupported;
        if (cap && rt->speaker) {
            put(static_cast<OSDictionary *>(arg), "Speaker", speakerKeys(*rt->speaker, *cap));
            // The amplifier's keys as they are now: the PS0 phase's block and the analog
            // readout after it are newer than BigSurfAudio.SoundWire.Amplifier.
            put(static_cast<OSDictionary *>(arg), "Amplifier", ampKeys(rt->codec.amp()));
        }
        return kIOReturnSuccess;
    case 10: {   // a shutdown before A8, or the driver's stop: both streams' stop paths
        const StopReason why = static_cast<StopReason>(reinterpret_cast<uintptr_t>(arg));
        if (self->watchdog_) self->watchdog_->cancelTimeout();
        if (rt->speaker) rt->speaker->powerOff(why);   // Audio A7a: the ceiling back at level 0 either way
        if (cap) cap->stop(why);
        self->publishCeiling();
        return kIOReturnSuccess;
    }
    case 16:   // Audio A7a: raise the ceiling by ARG levels; ARG2 receives the result
        if (rt->halPlayback) return self->sofCalibration(true, unsigned(reinterpret_cast<uintptr_t>(arg)));
        if (!BIGSURF_AUDIO_DIAGNOSTICS) return kIOReturnUnsupported;
        if (!rt->speaker) return kIOReturnUnsupported;
        *static_cast<CeilingResult *>(arg2) = rt->speaker->raiseCeiling(unsigned(reinterpret_cast<uintptr_t>(arg)));
        return kIOReturnSuccess;
    case 20:   // the fault latch: the administrator's clear; ARG receives whether it was set
        if (!BIGSURF_AUDIO_DIAGNOSTICS) return kIOReturnUnsupported;
        if (!rt->speaker) return kIOReturnUnsupported;
        *static_cast<bool *>(arg) = rt->speaker->clearFault();
        return kIOReturnSuccess;
    case 17:   // Audio A7a: lower the ceiling to level ARG
        if (rt->halPlayback) return self->sofCalibration(false, unsigned(reinterpret_cast<uintptr_t>(arg)));
        if (!rt->speaker) return kIOReturnUnsupported;
        *static_cast<CeilingResult *>(arg2) = rt->speaker->lowerCeiling(unsigned(reinterpret_cast<uintptr_t>(arg)));
        return kIOReturnSuccess;
    case 7:
        // The capture stops. The timer is the output engine's too (its lost stream
        // interrupt check): it goes on, at the output's period, while that streams.
        if (self->watchdog_ && !checkPeriodUs(false, rt->speaker && rt->speaker->streaming()))
            self->watchdog_->cancelTimeout();
        if (cap) {
            const bool was = cap->streaming();
            cap->stop(StopReason::Request);
            if (was) self->publishLive("stopped");
        }
        return kIOReturnSuccess;
    default:
        break;
    }
    // intel_link_startup and the wait of the codec probe (intel_auxdevice.c:383-448).
    rt->link.enableControllerInterrupts();
    rt->status = rt->link.startup();
    if (rt->status == LinkStatus::Ok) rt->initialized = rt->link.waitForInitialization(kProbeTimeoutUs);
    // Linux's first runtime suspend and resume of a VC amplifier, once its init
    // is in: the clock stop, the bus reset, the second attach and the rewrite of Linux's cached
    // registers (Rt1320::Driver::resumeAfterInit). No speaker or capture exists
    // yet, so nothing else uses the link while it is down.
    if (rt->initialized) {
        rt->initialized = rt->codec.resumeAfterInit(kProbeTimeoutUs);
        rt->status = rt->link.status();
    }
    return kIOReturnSuccess;
}

// The controller's interrupt as a filter interrupt on our work loop: the MSI
// vector, or the legacy line when the function has none (hda.c:864-888;
// chooseInterrupt), and the status-work (and A4 stop) thread calls.
// A1 found no interrupt property on the function and MSI not enabled:
// IOPCIFamily resolves a function's interrupt sources on the first query of
// them (IOPCIDevice::getProperty, IOPCIFamily-726.100.6 IOPCIDevice.cpp:1838-1861)
// and sets MSI Enable, INTx Disable and bus lead when the vector is registered
// (IOPCIMessagedInterruptController::registerInterrupt -> enableDeviceMSI,
// :93-135, :655-688); the control word is read back here. With no source
// at all nothing is registered and the caller starts no bus: the amplifier
// stays as its reset left it, muted in PS3.
bool BigSurfAudioDriver::startInterrupts(OSDictionary *report) {
    workLoop_ = IOWorkLoop::workLoop();
    if (!workLoop_) return false;
    gate_ = IOCommandGate::commandGate(this);
    if (!gate_ || workLoop_->addEventSource(gate_) != kIOReturnSuccess) return false;
    uint32_t types[8];
    unsigned count = 0;
    for (int type = 0; count < 8 && pci_->getInterruptType(int(count), &type) == kIOReturnSuccess; ++count)
        types[count] = uint32_t(type);
    const InterruptChoice choice = chooseInterrupt(types, count);
    if (BIGSURF_AUDIO_DIAGNOSTICS) put(report, "InterruptSources", count);
    if (BIGSURF_AUDIO_DIAGNOSTICS) put(report, "Interrupt", interruptKindName(choice.kind));
    if (choice.kind == InterruptKind::None) return false;
    if (BIGSURF_AUDIO_DIAGNOSTICS) put(report, "InterruptIndex", unsigned(choice.index));
    interrupt_ = IOFilterInterruptEventSource::filterInterruptEventSource(this, &BigSurfAudioDriver::interruptAction,
                                                                          &BigSurfAudioDriver::filter, pci_, choice.index);
    if (!interrupt_ || workLoop_->addEventSource(interrupt_) != kIOReturnSuccess) return false;
    statusCall_ = thread_call_allocate(&BigSurfAudioDriver::statusWorkCall, this);
    if (!statusCall_) return false;
    stopCall_ = thread_call_allocate(&BigSurfAudioDriver::stopWorkCall, this);
    if (!stopCall_) return false;
    engineCall_ = thread_call_allocate(&BigSurfAudioDriver::engineWorkCall, this);
    if (!engineCall_) return false;
    watchdog_ = IOTimerEventSource::timerEventSource(this, &BigSurfAudioDriver::watchdogFired);
    if (!watchdog_ || workLoop_->addEventSource(watchdog_) != kIOReturnSuccess) return false;
    rt_->exec.gate = gate_;
    rt_->exec.call = static_cast<thread_call_t>(statusCall_);
    rt_->stopper.call = static_cast<thread_call_t>(stopCall_);
    rt_->engines.call = static_cast<thread_call_t>(engineCall_);
    interrupt_->enable();
    // The MSI capability's control word after the enable (A1: 0x80 before it).
    UInt8 msi = 0;
    pci_->findPCICapability(kIOPCIMSICapability, &msi);
    const unsigned control = msi ? pci_->configRead16(msi + 2) : 0;
    if (BIGSURF_AUDIO_DIAGNOSTICS) put(report, "MSIControl", control, 16);
    if (BIGSURF_AUDIO_DIAGNOSTICS) put(report, "PCICommand", pci_->configRead16(kIOPCIConfigCommand), 16);
    // A messaged source whose capability is not enabled delivers nothing.
    return choice.kind != InterruptKind::Msi || (control & 1);
}

// One contiguous region below 4 GiB, mapped for this PCI controller.
bool BigSurfAudioDriver::allocateDmaRegion(uint32_t size, DmaRegion &region) {
    dma_ = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous,
                                                            size, 0x00000000fffff000ull);
    if (!dma_) return false;
    dmaCommand_ = IODMACommand::withSpecification(kIODMACommandOutputHost64, 32, 0, IODMACommand::kMapped, 0, 1,
                                                  reinterpret_cast<IOMapper *>(pci_), nullptr);
    if (!dmaCommand_ || dmaCommand_->setMemoryDescriptor(dma_) != kIOReturnSuccess) return false;
    IODMACommand::Segment64 seg = {};
    UInt64 offset = 0;
    UInt32 count = 1;
    if (dmaCommand_->gen64IOVMSegments(&offset, &seg, &count) != kIOReturnSuccess || count != 1 || seg.fLength < size)
        return false;
    region = {seg.fIOVMAddr, static_cast<uint8_t *>(dma_->getBytesNoCopy()), size};
    bzero(region.cpu, size);
    return true;
}

bool BigSurfAudioDriver::allocateDma() {
    const uint32_t capture = Cap::kBdlBytes + Cap::kBufferBytes;
    const uint32_t size = capture + (rt_->speaker ? Spk::kBdlBytes + Spk::kBufferBytes : 0);
    DmaRegion region;
    if (!allocateDmaRegion(size, region)) return false;
    rt_->capture->setBuffers({region.device, region.cpu, Cap::kBdlBytes},
                             {region.device + Cap::kBdlBytes, region.cpu + Cap::kBdlBytes, Cap::kBufferBytes});
    // Audio A6: the speaker's BDL (page aligned) and buffer after the capture's.
    if (rt_->speaker)
        rt_->speaker->setBuffers({region.device + capture, region.cpu + capture, Spk::kBdlBytes},
                                 {region.device + capture + Spk::kBdlBytes, region.cpu + capture + Spk::kBdlBytes,
                                  Spk::kBufferBytes});
    return true;
}

void BigSurfAudioDriver::freeDma() {
    if (dmaCommand_) {
        dmaCommand_->clearMemoryDescriptor();
        OSSafeReleaseNULL(dmaCommand_);
    }
    OSSafeReleaseNULL(dma_);
}

struct BigSurfAudioDriver::SofRuntime {
    IOMemoryMap *map = nullptr;
    Sof::Session session;
    bool probing = false, stopRequested = false, pcmDmaSafe = true;
    Sof::Pcm4Topology topology;
    Sof::Pcm2Topology speakerTopology;
    Sof::DrcLibraryState library = Sof::DrcLibraryState::Empty;
    Sof::MicStream *halMic = nullptr;
    DmaRegion halArena;
#if BIGSURF_AUDIO_DIAGNOSTICS
    bool cueAttempted = false, cuePassed = false;
#endif
    Level::RaiseWindow calibrationWindow;
    SpeakerReport calibrationReport;
    // Starts at Level::kZeroDb in every build and stage (Sof::OutputControls).
    // resetSofCalibration (a fault or the driver's stop) and
    // sofCalibration (an administrator's command) are the only writers of its level.
    Sof::OutputControls outputControls;
    bool inputMuted = false, quarantining = false;
    bool outputFault = false;
    // BigSurfAudioOutputError holds the status of the first publishSofOutputState
    // that ran with outputFault set; later ones leave it.
    bool outputErrorKept = false;
    unsigned inputVolume = Cap::kFu113InitialStep;

    // What outputFault was set on, for BigSurfAudioCeiling (publishSofCalibration).
    // recordOutputFault fills it once, under the driver gate, where the latch is
    // handled: after the stream's stop, so the report holds that stop's readbacks,
    // and before quarantineSof, whose StopReason::Control reset would otherwise
    // stand as the reason.
    struct OutputFaultReadout {
        bool recorded = false;
        StopReason reason = StopReason::None;     // calibrationReport.lastReset as the latch was set
        uint64_t uptimeUs = 0;                    // Delay::nowUs then: the stop has finished
        uint8_t pdeAfter = 0xff, muteAfter[2] = {0xff, 0xff};
        bool ampQuiet = false;
        Rt1320::SapuReading sapu;                 // the stream's last SAPU 29 read (PlaybackReport::sapu)
        uint32_t fifo = 0, descriptor = 0;
    } outputFaultReadout;
    void recordOutputFault(const Sof::PlaybackReport &stream, uint64_t nowUs) {
        auto &f = outputFaultReadout;
        if (f.recorded) return;
        f.recorded = true;
        f.reason = calibrationReport.lastReset;
        f.uptimeUs = nowUs;
        f.pdeAfter = stream.pdeAfter;
        f.muteAfter[0] = stream.muteAfter[0];
        f.muteAfter[1] = stream.muteAfter[1];
        f.ampQuiet = stream.ampQuiet;
        f.sapu = stream.sapu;
        f.fifo = stream.fifo;
        f.descriptor = stream.descriptor;
    }
};

namespace {
#if BIGSURF_AUDIO_DIAGNOSTICS
class SofCueCapture final : public Sof::CueCapture, public StopScheduler {
    Sof::MicStream &mic_;
    const DmaRegion &ring_;
    Delay &delay_;
    bool fault_ = false;
    uint64_t lastProgress_;
    uint32_t periods_ = 0;
public:
    SofCueCapture(Sof::MicStream &mic, const DmaRegion &ring, Delay &delay)
        : mic_(mic), ring_(ring), delay_(delay), lastProgress_(delay.nowUs()) {}
    void began() { lastProgress_ = delay_.nowUs(); }
    void scheduleStop() override { fault_ = true; }
    bool healthy() override {
        if (fault_ || !mic_.running() || mic_.faulted()) return false;
        if (periods_ != mic_.report().periods) {
            periods_ = mic_.report().periods;
            lastProgress_ = delay_.nowUs();
        }
        return delay_.nowUs() - lastProgress_ < Spk::kIrqLostUs;
    }
    Sof::CueSpectrum spectrum() override {
        if (!healthy() || periods_ * Sof::kPcm4PeriodBytes <
            (Sof::kCueWindowFrames + Sof::kCueReadGuardFrames) * Sof::kCueFrameBytes) return {};
        return Sof::cueSpectrum(ring_.cpu, ring_.size / Sof::kCueFrameBytes, mic_.currentFrame());
    }
    void readBins(Sof::CueBins *windows, unsigned count, unsigned frames) override {
        if (!healthy() || uint64_t(periods_) * Sof::kPcm4PeriodBytes <
            uint64_t(frames * count + Sof::kCueReadGuardFrames) * Sof::kCueFrameBytes) return;
        const auto head = mic_.currentFrame();
        for (unsigned i = 0; i < count; ++i)
            windows[i] = Sof::cueBins(ring_.cpu, ring_.size / Sof::kCueFrameBytes, head, frames,
                                     (count - 1 - i) * frames);
    }
};

OSArray *cueBinKeys(const Sof::CueBins *windows, unsigned count) {
    OSArray *result = OSArray::withCapacity(count);
    if (!result) return nullptr;
    for (unsigned i = 0; i < count; ++i)
        if (OSDictionary *d = OSDictionary::withCapacity(12)) {
            const auto &w = windows[i];
            put(d, "Frames", w.frames);
            put(d, "CaptureHead", w.head);
            put(d, "OlderFrames", w.olderFrames);
            put(d, "ElapsedUs", w.elapsedUs);
            put(d, "Hz980L", w.amplitude[0][0]);
            put(d, "Hz1000L", w.amplitude[0][1]);
            put(d, "Hz1020L", w.amplitude[0][2]);
            put(d, "RmsL", w.rms[0]);
            put(d, "Hz980R", w.amplitude[1][0]);
            put(d, "Hz1000R", w.amplitude[1][1]);
            put(d, "Hz1020R", w.amplitude[1][2]);
            put(d, "RmsR", w.rms[1]);
            result->setObject(d);
            d->release();
        }
    return result;
}

#endif

class DrcIpc final : public Sof::LibraryTransport {
    Sof::IpcTransport &ipc_;
public:
    explicit DrcIpc(Sof::IpcTransport &ipc) : ipc_(ipc) {}
    Sof::LibraryReply request(uint32_t primary) override {
        const auto reply = ipc_.send(primary, 0, nullptr, 0, nullptr, 0);
        if (reply.status == Sof::IpcStatus::Ok) return Sof::LibraryReply::Ok;
        if (reply.status != Sof::IpcStatus::FirmwareError) return Sof::LibraryReply::Indeterminate;
        if (reply.firmwareStatus() == 2 || reply.firmwareStatus() == 15)
            return Sof::LibraryReply::Unsupported;
        return Sof::LibraryReply::Rejected;
    }
};

uint32_t sofWord(const uint8_t *p) {
    return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}

}  // namespace

void BigSurfAudioDriver::stopSof() {
    if (!sof_) return;
    if (sof_->outputControls.level()) resetSofCalibration(StopReason::DriverStop);
    if (sof_->probing) {
        sof_->stopRequested = true;
        return;
    }
    if (sof_->halMic) {
        stopSofOutput();
        stopSofInput();
        delete sof_->halMic;
        sof_->halMic = nullptr;
    }
    if (watchdog_) watchdog_->cancelTimeout();
    KernelMmio hda, dsp;
    hda.base = reinterpret_cast<volatile uint8_t *>(bar0_->getVirtualAddress());
    dsp.base = reinterpret_cast<volatile uint8_t *>(sof_->map->getVirtualAddress());
    KernelDelay delay;
    sofPoweredDown_ = Sof::shutdown(hda, dsp, delay, sof_->session, sof_->pcmDmaSafe);
    klogf("BigSurfAudio: SOF session stopped, powered down %u\n", unsigned(sofPoweredDown_));
    setProperty("BigSurfAudioSOFOnline", false);
    OSSafeReleaseNULL(sof_->map);
    delete sof_;
    sof_ = nullptr;
}

void BigSurfAudioDriver::serviceSof(OSObject *owner, IOTimerEventSource *timer) {
    auto *self = static_cast<BigSurfAudioDriver *>(owner);
    if (!self->sof_) return;
    SofRuntime &rt = *self->sof_;
    KernelMmio dsp;
    dsp.base = reinterpret_cast<volatile uint8_t *>(rt.map->getVirtualAddress());
    KernelDelay delay;
    Sof::IpcTransport ipc(dsp, delay, rt.session);
    const uint32_t before = rt.session.notifications;
    ipc.serviceIdle();
    if (before != rt.session.notifications) {
        self->setProperty("BigSurfAudioSOFNotifications", rt.session.notifications, 32);
        self->setProperty("BigSurfAudioSOFLastNotification", rt.session.lastNotification, 32);
    }
    if (rt.session.ipcUsable) timer->setTimeoutMS(100);
    else self->stopSof();
}

void BigSurfAudioDriver::startSof(const ControllerReport &controller, OSDictionary *report, uint32_t steps) {
    const bool persistent = (steps & kStepSofIpc) != 0;
    const bool playback = (steps & (kStepSofPlayback | kStepSofCue | kStepSofHalOutput)) != 0;
    const bool routed = playback || (steps & (kStepSofMic | kStepSofHal)) != 0;
    size_t bytes = 0;
    const uint8_t *image = sofFirmware(bytes);
    const Sof::Firmware f = Sof::parseFirmware(image, bytes);
    Sof::BootReport r;
    if (!image) r.status = Sof::Status::NoImage;
    else if (!f.payload || f.bytes > UINT32_MAX - Sof::kBdlBytes) r.status = Sof::Status::BadImage;
    else if (IOMemoryMap *bar4 = pci_->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress4)) {
        DmaRegion region;
        bool holdDma = false;
        if (bar4->getLength() >= Sof::kBarBytes && allocateDmaRegion(Sof::kBdlBytes + f.bytes, region)) {
            KernelMmio hda, dsp;
            hda.base = reinterpret_cast<volatile uint8_t *>(bar0_->getVirtualAddress());
            dsp.base = reinterpret_cast<volatile uint8_t *>(bar4->getVirtualAddress());
            KernelDelay delay;
            pci_->setBusMasterEnable(true);
            Sof::Session session;
            const DmaRegion bdl{region.device, region.cpu, Sof::kBdlBytes};
            const DmaRegion payload{region.device + Sof::kBdlBytes, region.cpu + Sof::kBdlBytes, f.bytes};
            r = Sof::boot(hda, dsp, delay, controller, bar0_->getLength(), bar4->getLength(), f,
                          bdl, payload, persistent ? &session : nullptr);
            holdDma = !r.dmaStopped || !r.streamReleased;
            // Keep the controller bus-master enabled from the ROM loader
            // through the firmware queries and library DMA, as in SOF HDA.
            // A loader that failed to quiesce must lose bus mastering now.
            if (!session.active) pci_->setBusMasterEnable(false);
            if (session.active) {
                Sof::IpcTransport ipc(dsp, delay, session);
                Sof::IpcReply config, modules;
                char reportedVersion[32] = {};
                constexpr size_t queryBytes = 16384;
                auto *mailbox = static_cast<uint8_t *>(IOMallocZero(queryBytes));
                bool versionOk = false;
                uint32_t moduleCount = 0;
                if (mailbox) {
                    config = ipc.getBaseConfig(7, mailbox, Sof::IpcTransport::kMailboxBytes);
                    uint16_t actual[4] = {};
                    if (config.status == Sof::IpcStatus::Ok &&
                        Sof::parseFirmwareConfigVersion(mailbox, config.bytes, actual)) {
                        snprintf(reportedVersion, sizeof(reportedVersion), "%u.%u.%u.%u",
                                 actual[0], actual[1], actual[2], actual[3]);
                        versionOk = actual[0] == f.version[0] && actual[1] == f.version[1] &&
                                    actual[2] == f.version[2] && actual[3] == f.version[3];
                    }
                    modules = ipc.getBaseConfig(9, mailbox, queryBytes);
                    if (modules.status == Sof::IpcStatus::Ok && modules.bytes >= 4) {
                        const uint32_t reported = sofWord(mailbox);
                        if (reported <= (modules.bytes - 4) / 4) moduleCount = reported;
                    }
                    IOFree(mailbox, queryBytes);
                }
                size_t topologyBytes = 0, libraryBytes = 0;
                const uint8_t *topology = sofMicTopology(topologyBytes);
                const uint8_t *library = sofDrcLibrary(libraryBytes);
                const auto preparedTopology = Sof::parsePcm4Topology(topology, topologyBytes);
                Sof::Pcm2Topology speakerTopology;
                if (playback) {
                    size_t speakerBytes = 0;
                    const auto *speaker = sofSpeakerTopology(speakerBytes);
                    speakerTopology = Sof::parsePcm2Topology(speaker, speakerBytes);
                }
                Sof::LibraryReport loaded;
                Sof::DrcLibraryState state = Sof::DrcLibraryState::Empty;
                if (versionOk && moduleCount && preparedTopology.valid() &&
                    (!playback || speakerTopology.valid()) && session.ipcUsable) {
                    DrcIpc adapter(ipc);
                    loaded = Sof::loadDrcLibrary(hda, delay, controller, bar0_->getLength(),
                                                 Sof::parseDrcLibrary(library, libraryBytes), bdl, payload,
                                                 adapter, state);
                    holdDma = !loaded.dmaStopped || !loaded.streamReleased;
                }
                const uint16_t queryPciCommand = BIGSURF_AUDIO_DIAGNOSTICS ? pci_->configRead16(kIOPCIConfigCommand) : 0;
                pci_->setBusMasterEnable(false);
                const bool ready = loaded.status == Sof::LibraryStatus::Loaded;
                if (ready && routed) {
                    // The SoundWire path sets up its own interrupt work loop.
                    sof_ = new SofRuntime;
                } else if (ready) {
                    workLoop_ = IOWorkLoop::workLoop();
                    if (workLoop_) {
                        gate_ = IOCommandGate::commandGate(this);
                        watchdog_ = IOTimerEventSource::timerEventSource(this, &BigSurfAudioDriver::serviceSof);
                    }
                    if (gate_ && watchdog_ && workLoop_->addEventSource(gate_) == kIOReturnSuccess &&
                        workLoop_->addEventSource(watchdog_) == kIOReturnSuccess) sof_ = new SofRuntime;
                    if (!sof_) stopInterrupts();
                }
                if (sof_) {
                    sof_->map = bar4;
                    bar4->retain();
                    sof_->session = session;
                    sof_->topology = preparedTopology;
                    sof_->speakerTopology = speakerTopology;
                    sof_->library = state;
                }
                if (!sof_) r.poweredDown = Sof::shutdown(hda, dsp, delay, session, !holdDma);
                if (BIGSURF_AUDIO_DIAGNOSTICS) if (OSDictionary *d = OSDictionary::withCapacity(22)) {
                    put(d, "Status", sof_ ? "capture-prepared" : "failed");
                    put(d, "FirmwareConfig", Sof::statusName(config.status));
                    put(d, "FirmwareConfigBytes", config.bytes, 64);
                    put(d, "FirmwareVersion", reportedVersion);
                    put(d, "ModulesInfo", Sof::statusName(modules.status));
                    put(d, "ModulesInfoBytes", modules.bytes, 64);
                    put(d, "ModuleCount", moduleCount);
                    put(d, "ConfigReply", config.primary);
                    put(d, "ConfigReplyExtension", config.extension);
                    put(d, "ModulesReply", modules.primary);
                    put(d, "ModulesReplyExtension", modules.extension);
                    put(d, "Pcm4Topology", preparedTopology.valid(), 8);
                    if (playback) put(d, "Pcm2Topology", speakerTopology.valid(), 8);
                    put(d, "DrcStatus", unsigned(loaded.status), 8);
                    put(d, "DrcPrepareReply", unsigned(loaded.prepareReply), 8);
                    put(d, "DrcLoadReply", unsigned(loaded.loadReply), 8);
                    put(d, "DrcDmaStopped", loaded.dmaStopped, 8);
                    put(d, "DrcStreamReleased", loaded.streamReleased, 8);
                    put(d, "PCICommand", queryPciCommand, 16);
                    const auto &timeout = session.timeout;
                    if (timeout.elapsedUs) {
                        put(d, "TimeoutUs", timeout.elapsedUs);
                        put(d, "TimeoutSubmitted", timeout.submitted, 8);
                        put(d, "TimeoutAccepted", timeout.accepted, 8);
                        put(d, "TimeoutIrq", timeout.irq);
                        put(d, "TimeoutIpcControl", timeout.control);
                        put(d, "TimeoutTx", timeout.tx);
                        put(d, "TimeoutDone", timeout.done);
                        put(d, "TimeoutRx", timeout.rx);
                        put(d, "TimeoutRxAck", timeout.rxAck);
                    }
                    put(d, "Notifications", session.notifications);
                    put(d, "LastNotification", session.lastNotification);
                    put(d, "LastNotificationExtension", session.lastExtension);
                    put(report, "SOFIPC", d);
                }
                if (!BIGSURF_AUDIO_DIAGNOSTICS && !sof_) put(report, "Error", "DSP configuration failed");
            }
        }
        if (!holdDma) freeDma();
        bar4->release();
    }

    if (!BIGSURF_AUDIO_DIAGNOSTICS && !r.firmwareReady) put(report, "Error", Sof::statusName(r.status));
    if (BIGSURF_AUDIO_DIAGNOSTICS) if (OSDictionary *d = OSDictionary::withCapacity(12)) {
        put(d, "Status", Sof::statusName(r.status));
        put(d, "Stream", resultName(r.stream));
        put(d, "FirmwareBytes", bytes, 64);
        put(d, "PayloadBytes", f.bytes);
        char version[32];
        snprintf(version, sizeof(version), "%u.%u.%u.%u", f.version[0], f.version[1], f.version[2], f.version[3]);
        put(d, "ImageVersion", version);
        put(d, "ROMEntered", r.romEntered, 8);
        put(d, "LastROMStatus", r.lastRom);
        put(d, "ROMError", r.romError);
        put(d, "FirmwareReady", r.firmwareReady, 8);
        put(d, "Notification", r.notification);
        put(d, "NotificationExtension", r.extension);
        put(d, "DMAStopped", r.dmaStopped, 8);
        put(d, "StreamReleased", r.streamReleased, 8);
        put(d, "PoweredDown", r.poweredDown, 8);
        put(report, "SOF", d);
    }
    klogf("BigSurfAudio: SOF %s loader %s ROM %#x error %#x notification %#x/%#x ready %u DMA stopped %u down %u\n",
          Sof::statusName(r.status), resultName(r.stream), r.lastRom, r.romError, r.notification, r.extension,
          unsigned(r.firmwareReady), unsigned(r.dmaStopped), unsigned(r.poweredDown));
}

// Audio A4 after enumeration: the self-test capture and its keys, then (AuxKC
// build) the IOAudioDevice. The device is published only after a self-test that ran.
#if BIGSURF_AUDIO_DIAGNOSTICS
void BigSurfAudioDriver::startSofMic(OSDictionary *report) {
    if (!sof_ || !gate_) return;
    DmaRegion region;
    if (!allocateDmaRegion(Sof::kBdlBytes + Sof::kPcm4BufferBytes, region)) {
        put(report, "SOFMicStatus", "dma-allocation");
        freeDma();
        return;
    }
    OSIncrementAtomic(&commandsRunning_);
    gate_->runAction(&BigSurfAudioDriver::gated, reinterpret_cast<void *>(23), &region, report);
    if (sof_ && sof_->pcmDmaSafe) freeDma();
    OSDecrementAtomic(&commandsRunning_);
}

#endif

bool BigSurfAudioDriver::publishSofDevice(OSDictionary *report) {
#if BIGSURF_AUDIO_IOAUDIO
    auto &rt = *rt_;
    auto &sof = *sof_;
    const auto input = Sof::selectMicDma(rt.mmio, rt.hda, bar0_->getLength());
    constexpr uint32_t streamBytes = Sof::kBdlBytes + Sof::kPcm4BufferBytes;
    const bool output = (steps_ & kStepSofHalOutput) != 0;
    // A delayed HAL clip cannot write into the separately cued speaker ring.
    if (!input.valid() || !allocateDmaRegion((output ? 3 : 2) * streamBytes, sof.halArena)) {
        put(report, "AudioDevice", "SOF-input-no-dma");
        return false;
    }
    sof.halMic = new Sof::MicStream(rt.link, rt.codec, rt.hda.acpi.links[0], rt.mmio, rt.delay, rt.hda, input);
    if (!sof.halMic) {
        put(report, "AudioDevice", "SOF-input-no-memory");
        return false;
    }
    if (output) {
        const auto endpoints = Sof::selectPlaybackDma(rt.mmio, rt.hda, bar0_->getLength());
        if (!endpoints.valid()) {
            put(report, "AudioDevice", "SOF-output-no-dma");
            return false;
        }
        rt.halPlayback = new Sof::PlaybackStream(rt.link, rt.codec, rt.hda.acpi.links[0], rt.mmio, rt.delay, rt.hda,
                                                 endpoints);
        if (!rt.halPlayback) {
            put(report, "AudioDevice", "SOF-output-no-memory");
            return false;
        }
        hangCall_ = thread_call_allocate(&BigSurfAudioDriver::hangWorkCall, this);
        if (!hangCall_) {
            put(report, "AudioDevice", "SOF-output-no-watchdog");
            return false;
        }
        rt.hangTimer.call = static_cast<thread_call_t>(hangCall_);
    }
    // Prove startup and quiescence before publication. HAL starts only on demand.
    if (gate_->runAction(&BigSurfAudioDriver::gated, reinterpret_cast<void *>(26)) != kIOReturnSuccess ||
        gate_->runAction(&BigSurfAudioDriver::gated, reinterpret_cast<void *>(27)) != kIOReturnSuccess) {
        put(report, "AudioDevice", "SOF-input-route-failed");
        return false;
    }
    BigSurfAudioEngine::Backend backend{};
    backend.input.stream = {
        this, {Sof::kPcm4Channels, Sof::kPcm4RingFrames, Sof::kPcm4HostValidBits},
        [](void *context, WrapHook *hook) {
            auto *driver = static_cast<BigSurfAudioDriver *>(context);
            OSIncrementAtomic(&driver->commandsRunning_);
            const auto r = driver->gate_->runAction(&BigSurfAudioDriver::gated, reinterpret_cast<void *>(26), hook);
            OSDecrementAtomic(&driver->commandsRunning_);
            return r;
        },
        [](void *context) {
            auto *driver = static_cast<BigSurfAudioDriver *>(context);
            OSIncrementAtomic(&driver->commandsRunning_);
            const auto r = driver->gate_->runAction(&BigSurfAudioDriver::gated, reinterpret_cast<void *>(27));
            OSDecrementAtomic(&driver->commandsRunning_);
            return r;
        },
        [](void *context) {
            auto *driver = static_cast<BigSurfAudioDriver *>(context);
            UInt32 frame = 0;
            driver->gate_->runAction(&BigSurfAudioDriver::gated, reinterpret_cast<void *>(28), &frame);
            return frame;
        },
    };
    static_assert(Sof::kBdlBytes == Cap::kBdlBytes, "The frontend buffer skips one BDL page");
    backend.input.buffer = [](void *context) { return static_cast<BigSurfAudioDriver *>(context)->captureBuffer(); };
    BigSurfAudioEngine::Options options;
    if (output) {
        backend.output.stream = {
            this, {Sof::kPcm2Channels, Sof::kPcm2RingFrames, 32},
            [](void *context, WrapHook *hook) {
                auto *driver = static_cast<BigSurfAudioDriver *>(context);
                OSIncrementAtomic(&driver->commandsRunning_);
                const auto r = driver->gate_->runAction(&BigSurfAudioDriver::gated, reinterpret_cast<void *>(29), hook);
                OSDecrementAtomic(&driver->commandsRunning_);
                return r;
            },
            [](void *context) {
                auto *driver = static_cast<BigSurfAudioDriver *>(context);
                OSIncrementAtomic(&driver->commandsRunning_);
                const auto r = driver->gate_->runAction(&BigSurfAudioDriver::gated, reinterpret_cast<void *>(30));
                OSDecrementAtomic(&driver->commandsRunning_);
                return r;
            },
            [](void *context) {
                auto *driver = static_cast<BigSurfAudioDriver *>(context);
                UInt32 frame = 0;
                driver->gate_->runAction(&BigSurfAudioDriver::gated, reinterpret_cast<void *>(31), &frame);
                return frame;
            },
        };
        backend.output.write = [](void *context, const SInt32 *samples, UInt32 first, UInt32 frames) {
            auto *driver = static_cast<BigSurfAudioDriver *>(context);
            driver->rt_->halPlayback->writeOutput(samples, first, frames);
        };
        backend.output.erase = [](void *context, UInt32 first, UInt32 frames) {
            auto *driver = static_cast<BigSurfAudioDriver *>(context);
            driver->rt_->halPlayback->eraseOutput(first, frames);
        };
        options.device = options.output = options.outputMuted = true;
        options.outputCeiling = sof.outputControls.ceiling();
        options.outputInitial = sof.outputControls.volume();
        options.outputDbOffset = Level::sampleCentiDb(sof.outputControls.level()) * 65536 / 100;
        options.inputInitial = Cap::kFu113InitialStep;
        publishSofOutputState("muted-idle");
        publishSofCalibration();
    }
    audioDevice_ = BigSurfAudioEngine::publish(this, options, backend);
    put(report, "AudioDevice", audioDevice_ ? (output ? "SOF-duplex-published" : "SOF-input-published") :
                                             "SOF-publish-failed");
    return audioDevice_ != nullptr;
#else
    (void) report;
    return false;
#endif
}

IOReturn BigSurfAudioDriver::startSofInput(WrapHook *hook) {
    if (!sof_ || !sof_->halMic || stopping_ || sof_->stopRequested || !sof_->session.ipcUsable)
        return kIOReturnNotReady;
    auto &sof = *sof_;
    if (sof.probing || sof.halMic->running()) return kIOReturnBusy;
    sof.probing = true;
    KernelMmio dsp;
    dsp.base = reinterpret_cast<volatile uint8_t *>(sof.map->getVirtualAddress());
    Sof::IpcTransport ipc(dsp, rt_->delay, sof.session);
    const auto &region = sof.halArena;
    const bool verifiedPlayback = rt_->halPlayback && rt_->halPlayback->outputActive();
    const auto status = sof.halMic->startCapture(sof.topology, ipc, {region.device, region.cpu, Sof::kBdlBytes},
                          {region.device + Sof::kBdlBytes, region.cpu + Sof::kBdlBytes, Sof::kPcm4BufferBytes},
                          hook, rt_->stopper, verifiedPlayback, sof.inputMuted);
    const bool volumeOk = status == Sof::MicStreamStatus::Ready &&
                          (!rt_->halPlayback || sof.halMic->setCaptureVolume(sof.inputVolume));
    finishSofHalOperation();
    if (sof.stopRequested || stopping_) {
        stopSofInput();
        return kIOReturnAborted;
    }
    if (volumeOk) {
        if (!rt_->halPlayback || !rt_->halPlayback->running()) watchdog_->setTimeoutUS(Cap::kWatchdogUs);
        publishSofInputState("running");
        return kIOReturnSuccess;
    }
    if (stopSofInput() != kIOReturnSuccess) return kIOReturnIOError;
    publishSofInputState(status == Sof::MicStreamStatus::Ready ? "volume-readback" : Sof::statusName(status), true);
    return kIOReturnNotReady;
}

IOReturn BigSurfAudioDriver::stopSofInput(bool faultOnly) {
    if (!sof_ || !sof_->halMic) return faultOnly ? kIOReturnNotReady : kIOReturnSuccess;
    auto &sof = *sof_;
    if (faultOnly && (!sof.halMic->faulted() || !sof.halMic->running() || sof.probing)) return kIOReturnNotReady;
    if (sof.probing) return kIOReturnBusy;
    sof.probing = true;
    KernelMmio dsp;
    dsp.base = reinterpret_cast<volatile uint8_t *>(sof.map->getVirtualAddress());
    Sof::IpcTransport ipc(dsp, rt_->delay, sof.session);
    const bool clean = sof.halMic->stopCapture(ipc);
    finishSofHalOperation();
    if (!clean) {
        const auto &r = sof.halMic->report();
        sof.pcmDmaSafe &= r.hostStopped && r.linkStopped && r.dmaReleased;
        quarantineSof();
    }
    publishSofInputState(clean ? (faultOnly ? "fault-stopped" : "stopped") : "quarantined", faultOnly || !clean);
    return clean ? kIOReturnSuccess : kIOReturnIOError;
}

UInt32 BigSurfAudioDriver::sofInputFrame() {
    return sof_ && sof_->halMic ? sof_->halMic->currentFrame() : 0;
}

IOReturn BigSurfAudioDriver::startSofOutput(WrapHook *hook) {
    if (!sof_ || !rt_->halPlayback || stopping_ || sof_->stopRequested || sof_->outputFault ||
        !sof_->session.ipcUsable) return kIOReturnNotReady;
    auto &sof = *sof_;
    if (sof.probing || rt_->halPlayback->running()) return kIOReturnBusy;
    sof.probing = true;
    KernelMmio dsp;
    dsp.base = reinterpret_cast<volatile uint8_t *>(sof.map->getVirtualAddress());
    Sof::IpcTransport ipc(dsp, rt_->delay, sof.session);
    constexpr uint32_t offset = Sof::kBdlBytes + Sof::kPcm4BufferBytes;
    const auto &arena = sof.halArena;
    const DmaRegion bdl{arena.device + offset, arena.cpu + offset, Sof::kBdlBytes};
    const DmaRegion ring{bdl.device + Sof::kBdlBytes, bdl.cpu + Sof::kBdlBytes, Sof::kPcm4BufferBytes};
    const bool started = rt_->halPlayback->startPlayback(bdl, ring, sof.speakerTopology, ipc, hook, rt_->stopper,
                                                        sof.outputControls.level(), sof.outputControls.volume(),
                                                        sof.outputControls.requestedMute());
    finishSofHalOperation();
    if (!started || sof.stopRequested || stopping_) {
        if (!started) sof.outputFault = true;
        resetSofCalibration(!started ? StopReason::StartFailed : StopReason::DriverStop);
        stopSofOutput();
        return kIOReturnIOError;
    }
    watchdog_->setTimeoutMS(20);
    rt_->hangTimer.startChecks();
    publishSofOutputState("running");
    publishSofCalibration();
    return kIOReturnSuccess;
}

IOReturn BigSurfAudioDriver::stopSofOutput(bool faultOnly) {
    if (!sof_ || !rt_->halPlayback) return faultOnly ? kIOReturnNotReady : kIOReturnSuccess;
    auto &sof = *sof_;
    auto &playback = *rt_->halPlayback;
    if (faultOnly && (!playback.faulted() || sof.probing || sof.outputFault)) return kIOReturnNotReady;
    if (sof.probing) return kIOReturnBusy;
    sof.probing = true;
    KernelMmio dsp;
    dsp.base = reinterpret_cast<volatile uint8_t *>(sof.map->getVirtualAddress());
    Sof::IpcTransport ipc(dsp, rt_->delay, sof.session);
    if (faultOnly || playback.faulted()) resetSofCalibration(playback.faultReason());
    else if (stopping_ && sof.outputControls.level()) resetSofCalibration(StopReason::DriverStop);
    const bool clean = playback.stopPlayback(ipc);
    finishSofHalOperation();
    if (faultOnly || playback.faulted() || !clean) {
        sof.outputFault = true;
        const auto reason = playback.faultReason();
        resetSofCalibration(reason == StopReason::None ? StopReason::Control : reason);
    }
    // Also reached with the latch set by the caller: a failed start and a failed
    // calibration set it, reset the level and then run this stop.
    if (sof.outputFault) sof.recordOutputFault(playback.report(), rt_->delay.nowUs());
    if (!clean) {
        const auto &r = playback.report();
        sof.pcmDmaSafe &= r.hostStopped && r.linkStopped && r.dmaReleased;
        quarantineSof();
    }
    publishSofOutputState(clean ? (sof.outputFault ? "fault-stopped" : "stopped") : "quarantined");
    publishSofCalibration();
    return clean ? kIOReturnSuccess : kIOReturnIOError;
}

void BigSurfAudioDriver::quarantineSof() {
    auto &sof = *sof_;
    sof.stopRequested = true;
    resetSofCalibration(StopReason::Control);
    if (sof.quarantining) return;
    sof.quarantining = true;
    // Silence the amplifier before removing PCI bus mastering/MSI. Try to
    // release both directions while SoundWire completion IRQs still work.
    stopSofOutput();
    stopSofInput();
    rt_->mmio.write32(Hda::INTCTL, 0);
    pci_->setBusMasterEnable(false);
    sof.quarantining = false;
    if (!sofRetireHal_) {
        sofRetireHal_ = true;
        rt_->stopper.scheduleStop();
    }
}

IOReturn BigSurfAudioDriver::sofControl(UInt32 id, unsigned value) {
    if (!sof_ || !rt_->halPlayback || stopping_ || sof_->stopRequested) return kIOReturnNotReady;
    auto &sof = *sof_;
    if (sof.probing) return kIOReturnBusy;
    const bool volume = id == kOutputVolume || id == kInputVolume;
    const bool output = id == kOutputVolume || id == kOutputMute;
    if (id != kOutputVolume && id != kOutputMute && id != kInputVolume && id != kInputMute)
        return kIOReturnUnsupported;
    if (volume ? value > (output ? sof.outputControls.ceiling() : Rt1320::kFu113MaxStep) : value > 1)
        return kIOReturnBadArgument;
    sof.probing = true;
    bool ok = true;
    if (output) {
        auto &playback = *rt_->halPlayback;
        const bool interlocked = sof.outputFault || playback.faulted();
        KernelMmio dsp;
        dsp.base = reinterpret_cast<volatile uint8_t *>(sof.map->getVirtualAddress());
        Sof::IpcTransport ipc(dsp, rt_->delay, sof.session);
        const bool live = playback.running();
        if (volume) {
            ok = sof.outputControls.setVolume(value, interlocked, live,
                                             [&](unsigned step) { return playback.setOutputLevel(ipc, step); });
        } else {
            ok = sof.outputControls.setMute(value != 0, interlocked, live, [&](bool muted, unsigned step) {
                return (muted || playback.setOutputLevel(ipc, step)) && playback.setOutputMute(ipc, muted);
            });
        }
    } else if (!output && sof.halMic->running()) {
        ok = volume ? sof.halMic->setCaptureVolume(value) : sof.halMic->setCaptureMute(value != 0);
    }
    finishSofHalOperation();
    if (!ok) {
        if (output) resetSofCalibration(StopReason::Control);
        return kIOReturnIOError;
    }
    if (output) {
        publishSofOutputState("control");
        publishSofCalibration();
    } else {
        if (volume) sof.inputVolume = value;
        else sof.inputMuted = value != 0;
        publishSofInputState("control");
    }
    return kIOReturnSuccess;
}

uint32_t BigSurfAudioDriver::serviceSofHal() {
    if (stopping_ || !sof_) return 0;
    auto *input = sof_->halMic;
    auto *output = rt_->halPlayback;
    const bool capturing = input && input->running();
    const bool playing = output && output->running();
    const uint32_t period = playing ? 20000 : capturing ? Cap::kWatchdogUs : 0;
    if (!period || sof_->probing) return period;
    OSIncrementAtomic(&commandsRunning_);
    sof_->probing = true;
    if (capturing) input->serviceCapture();
    if (playing) output->servicePlayback();
    finishSofHalOperation();
#if BIGSURF_AUDIO_DIAGNOSTICS
    if (playing && output->outputActive() && output->report().periods && output->takeFirstActiveOutputReading())
        publishSofOutputState("active-pcm");
    // About a second after the unmute (Spk::kProtectionPollUs): the first report of
    // this start whose SAPU 29 and amplifier readouts were taken while the speakers play.
    if (playing && output->takeFirstProtectionPoll()) publishSofOutputState("active-polled");
#endif

    OSDecrementAtomic(&commandsRunning_);
    return period;
}

IOReturn BigSurfAudioDriver::sofCalibrationControl(UInt32 *values) {
    if (!sof_ || !rt_->halPlayback) return kIOReturnNotReady;
    const auto &controls = sof_->outputControls;
    values[0] = controls.ceiling();
    values[1] = controls.volume();
    values[2] = UInt32(Level::sampleCentiDb(controls.level()) * 65536 / 100);
    values[3] = sof_->outputFault || rt_->halPlayback->faulted();
    return kIOReturnSuccess;
}

void BigSurfAudioDriver::publishSofCalibration() {
    if (!sof_ || !rt_->halPlayback) return;
    auto &report = sof_->calibrationReport;
    report.level = sof_->outputControls.level();
    report.ceilingStep = sof_->outputControls.ceiling();
    report.volumeStep = sof_->outputControls.volume();
    report.verifyPending = report.faultLatched = sof_->outputFault || rt_->halPlayback->faulted();
    if (OSDictionary *d = OSDictionary::withCapacity(32)) {
#if BIGSURF_AUDIO_DIAGNOSTICS
        ceilingKeys(d, report, Level::kZeroDb);
#else
        put(d, "Level", report.level, 8);
        put(d, "FU21CeilingStep", report.ceilingStep, 8);
        put(d, "FU21CeilingValue", Rt1320::fu21Value(report.ceilingStep), 16);
        put(d, "RequestedVolumeStep", report.volumeStep, 8);
        put(d, "FaultLatched", report.faultLatched, 8);
        put(d, "Resets", report.resets);
#endif
        const auto &id = rt_->codec.identity();
        const auto &amp = rt_->codec.amp();
        put(d, "Attaches", id.attaches);
        put(d, "Detaches", id.detaches);
        put(d, "AmpStatus", Rt1320::statusName(amp.status));
        put(d, "AmpAttempts", amp.attempts);
        put(d, "AmpReinits", amp.reinits);
        put(d, "AmpRewritten", amp.rewritten, 8);
        put(d, "AmpVerifies", amp.verifies);
        put(d, "AmpWithdrawn", amp.withdrawn, 8);
        put(d, "AmpResyncWritten", amp.resyncWritten, 64);
        put(d, "AmpFunctionStatusBefore", amp.functionStatusBefore, 8);
        const auto &playback = rt_->halPlayback->report();
        Sof::Pcm2Request expected;
        unsigned ceilingStep = 0;
        const bool expectedGain = Sof::buildPcm2Ceiling(report.level, expected, ceilingStep) &&
                                  playback.cap == expected.words[1];
        put(d, "DSPCeilingVerified", playback.capVerified && expectedGain && !report.faultLatched, 8);
        put(d, "DSPCeilingReadL", playback.capRead[0]);
        put(d, "DSPCeilingReadR", playback.capRead[1]);
        put(d, "FU21VolumeReadL", playback.fu21Volume[0], 16);
        put(d, "FU21VolumeReadR", playback.fu21Volume[1], 16);
        put(d, "HostGainVerified", rt_->halPlayback->outputActive() && !report.faultLatched, 8);
        put(d, "HostGainReadL", playback.hostGain[0]);
        put(d, "HostGainReadR", playback.hostGain[1]);
        // The fault readout, in every build: the release build has no log,
        // and a latched output otherwise shows only that it is latched. LastFault
        // is the reason the latch was set with; with no latch it is the last
        // level reset's reason ("none" when there was none), which a quarantine
        // or the driver's stop also writes. FaultUptimeS is the uptime in seconds
        // when the latch was set, 0 with no latch. The keys under it are the
        // faulted stream's report as its stop left it and exist only once a fault
        // was recorded. StopRetries counts since the driver's start
        // (PlaybackReport::stopRetries) and rises without a fault.
        const auto &fault = sof_->outputFaultReadout;
        put(d, "LastFault", reasonName(fault.recorded ? fault.reason : report.lastReset));
        put(d, "FaultUptimeS", fault.uptimeUs / 1000000);
        put(d, "StopRetries", playback.stopRetries);
        if (fault.recorded) {
            put(d, "PDE23After", fault.pdeAfter, 8);
            put(d, "FU21MuteAfterL", fault.muteAfter[0], 8);
            put(d, "FU21MuteAfterR", fault.muteAfter[1], 8);
            put(d, "AmpQuiet", fault.ampQuiet, 8);
            sapuKeys(d, fault.sapu, "");
            put(d, "FIFOErrors", fault.fifo);
            put(d, "DescriptorErrors", fault.descriptor);
        }
        setProperty("BigSurfAudioCeiling", d);
        d->release();
    }
}

void BigSurfAudioDriver::resetSofCalibration(StopReason reason) {
    if (!sof_ || !rt_->halPlayback || reason == StopReason::None) return;
    auto &report = sof_->calibrationReport;
    const bool changed = sof_->outputControls.level() != 0;
    if (!changed && report.lastReset == reason) return;
    if (changed) ++report.resets;
    ++report.resetEvents;
    report.lastReset = reason;
    sof_->outputControls.setCalibrationLevel(0);
    publishSofCalibration();
    if (engineCall_) thread_call_enter(static_cast<thread_call_t>(engineCall_));
}

IOReturn BigSurfAudioDriver::sofCalibration(bool raise, unsigned value, int expectedLevel) {
    if (!sof_ || !rt_->halPlayback || !audioDevice_ || stopping_ || sof_->stopRequested)
        return kIOReturnNotReady;
    auto &sof = *sof_;
    auto &playback = *rt_->halPlayback;
    auto &report = sof.calibrationReport;
    const auto finish = [&](CeilingResult result, IOReturn status) {
        report.lastCeiling = result;
        if (raise && result != CeilingResult::Raised) ++report.raiseRefusals;
        publishSofCalibration();
        return status;
    };
    if (sof.probing) return kIOReturnBusy;
    if (sof.outputFault || playback.faulted() || !sof.session.ipcUsable)
        return finish(CeilingResult::FaultPending, kIOReturnNotPermitted);
    if (!rt_->link.attached() || !rt_->codec.ready() || !rt_->codec.amplifierReady())
        return finish(CeilingResult::Detached, kIOReturnOffline);
    const unsigned current = sof.outputControls.level();
    if (expectedLevel >= 0) {
        const unsigned request = Sof::ceilingRaiseRequest(unsigned(expectedLevel), value);
        switch (Sof::ceilingRaiseMatch(current, request)) {
        case Sof::CeilingRaiseMatch::AlreadyApplied:
            return finish(CeilingResult::Unchanged, kIOReturnSuccess);
        case Sof::CeilingRaiseMatch::Stale:
            return kIOReturnNotPermitted;
        case Sof::CeilingRaiseMatch::Apply:
            break;
        }
    }
    if (raise && playback.outputActive()) return kIOReturnBusy;
    unsigned candidate = value;
    if (raise) {
        if (expectedLevel < 0) {
            if (!value || value > Level::kMaxRaise) return finish(CeilingResult::TooLarge, kIOReturnBadArgument);
            if (current == Level::kZeroDb) return finish(CeilingResult::AtMaximum, kIOReturnNotPermitted);
            candidate = Level::raisedLevel(current, value, Level::kZeroDb);
        }
        const auto now = rt_->delay.nowUs();
        if (!sof.calibrationWindow.ready(now)) return finish(CeilingResult::TooSoon, kIOReturnNotPermitted);
        sof.calibrationWindow.consume(now);
    } else {
        if (value > current) return finish(CeilingResult::NotLower, kIOReturnNotPermitted);
        if (value == current) return finish(CeilingResult::Unchanged, kIOReturnSuccess);
    }
    const unsigned limit = Sof::fu21Ceiling(candidate);
    const unsigned volume = sof.outputControls.volume() > limit ? limit : sof.outputControls.volume();
    sof.probing = true;
    KernelMmio dsp;
    dsp.base = reinterpret_cast<volatile uint8_t *>(sof.map->getVirtualAddress());
    Sof::IpcTransport ipc(dsp, rt_->delay, sof.session);
    bool ok, clean = true;
    if (playback.running()) {
        ok = playback.calibrate(ipc, candidate, volume);
    } else {
        // Reuse the ordinary zero-ring start and stop to verify each target
        // in a graph with the amp physically muted throughout.
        constexpr uint32_t offset = Sof::kBdlBytes + Sof::kPcm4BufferBytes;
        const auto &arena = sof.halArena;
        const DmaRegion bdl{arena.device + offset, arena.cpu + offset, Sof::kBdlBytes};
        const DmaRegion ring{bdl.device + Sof::kBdlBytes, bdl.cpu + Sof::kBdlBytes, Sof::kPcm4BufferBytes};
        ok = playback.startPlayback(bdl, ring, sof.speakerTopology, ipc, nullptr, rt_->stopper, candidate, volume, true);
        clean = playback.stopPlayback(ipc);
    }
    finishSofHalOperation();
    if (!ok || !clean || playback.faulted() || sof.stopRequested || stopping_) {
        sof.outputFault = true;
        resetSofCalibration(StopReason::Control);
        stopSofOutput();
        return finish(CeilingResult::Failed, kIOReturnIOError);
    }
    sof.outputControls.setCalibrationLevel(candidate);
    if (raise) ++report.raises;
    else ++report.lowers;
#if BIGSURF_AUDIO_DIAGNOSTICS
    sof.cueAttempted = false;
    sof.cuePassed = false;
#endif
    if (engineCall_) thread_call_enter(static_cast<thread_call_t>(engineCall_));
    return finish(raise ? CeilingResult::Raised : CeilingResult::Lowered, kIOReturnSuccess);
}

void BigSurfAudioDriver::finishSofHalOperation() {
    sof_->probing = false;
    // A SoundWire wait can admit the deferred stop while this operation
    // owns the session. Requeue either direction whose fault is still live.
    auto *mic = sof_->halMic;
    auto *out = rt_->halPlayback;
    if ((mic && mic->running() && mic->faulted()) || (out && out->running() && out->faulted()))
        rt_->stopper.scheduleStop();
}

void BigSurfAudioDriver::publishSofOutputState(const char *status) {
#if BIGSURF_AUDIO_DIAGNOSTICS
    auto &sof = *sof_;
    const auto &playback = *rt_->halPlayback;
    const auto &r = playback.report();
    const auto meter = playback.outputMeterReading();
    if (OSDictionary *d = OSDictionary::withCapacity(48)) {
        put(d, "Status", status);
        put(d, "Running", playback.running(), 8);
        const bool interlocked = sof.outputFault || sof.stopRequested || playback.faulted();
        put(d, "Mute", !playback.outputActive(), 8);
        put(d, "RequestedMute", sof.outputControls.requestedMute(), 8);
        put(d, "OutputInterlocked", interlocked, 8);
        put(d, "HostGainVerified", r.hostGainVerified, 8);
        put(d, "HostGainL", r.hostGain[0]);
        put(d, "HostGainR", r.hostGain[1]);
        put(d, "OutputActive", playback.outputActive(), 8);
        put(d, "CuePassed", sof.cuePassed, 8);
        put(d, "Volume", sof.outputControls.volume());
        put(d, "FU21Ceiling", sof.outputControls.ceiling());
        put(d, "DSPCeiling", r.cap);
        put(d, "CeilingVerified", r.capVerified, 8);
        put(d, "FU21VolumeL", r.fu21Volume[0], 16);
        put(d, "FU21VolumeR", r.fu21Volume[1], 16);
        put(d, "PPU21Prepared", r.posturePrepared, 8);
        put(d, "PPU21Active", r.postureActive, 8);
        put(d, "AmpPrime", r.primeStatus);
        put(d, "Periods", r.periods);
        put(d, "Wraps", r.wraps);
        put(d, "PositionBytes", r.position);
        put(d, "PCMFramesWritten", meter.frames, 64);
        put(d, "PCMNonzeroFrames", meter.nonzero, 64);
        put(d, "PCMActiveNonzeroFrames", meter.activeNonzero, 64);
        put(d, "PCMPeakL", meter.peak[0]);
        put(d, "PCMPeakR", meter.peak[1]);
        put(d, "PCMActivePeakL", meter.activePeak[0]);
        put(d, "PCMActivePeakR", meter.activePeak[1]);
        put(d, "PDE23Active", r.pdeDuring, 8);
        put(d, "FU21MuteActiveL", r.muteActive[0], 8);
        put(d, "FU21MuteActiveR", r.muteActive[1], 8);
        put(d, "FIFOErrors", r.fifo);
        put(d, "DescriptorErrors", r.descriptor);
        put(d, "DmaReleased", r.dmaReleased, 8);
        put(d, "GraphReleased", r.graphReleased, 8);
        put(d, "HostStopped", r.hostStopped, 8);
        put(d, "LinkStopped", r.linkStopped, 8);
        put(d, "BusReleased", r.busReleased, 8);
        put(d, "AmpQuiet", r.ampQuiet, 8);
        put(d, "PDE23After", r.pdeAfter, 8);
        put(d, "FU21MuteAfterL", r.muteAfter[0], 8);
        put(d, "FU21MuteAfterR", r.muteAfter[1], 8);
        // The stream's SAPU 29 readings (PlaybackReport::sapu) and the amplifier's
        // report as it stands now: the PS0 phase's block and the readouts after it
        // and while playing are all written after the driver's start, and the
        // SoundWire report's Amplifier entry is published only there.
        sapuKeys(d, r.sapu, "");
        put(d, "SAPU29Polls", r.sapuPolls);
        put(d, "SAPU29ModeSeen", r.sapuModeSeen, 8);
        put(d, "SAPU29StatusSeen", r.sapuStatusSeen, 8);
        put(d, "Amplifier", ampKeys(rt_->codec));
        setProperty("BigSurfAudioSOFOutput", d);
        d->release();
    }
#else
    // The release build publishes an error label only. It keeps the status of the
    // first publish that runs with the fault latch (outputFault) set, which is the
    // stop that handled the fault: "fault-stopped", or "quarantined" when that
    // stop was not clean. After a fault the level reset (resetSofCalibration) has
    // the engine replace its volume control, coreaudiod writes the rescaled volume
    // through sofControl, and that publish's "control" would replace the stop's
    // label.
    auto &sof = *sof_;
    if (sof.outputErrorKept || !(sof.outputFault || rt_->halPlayback->faulted())) return;
    setProperty("BigSurfAudioOutputError", status);
    sof.outputErrorKept = sof.outputFault;
#endif
}

void BigSurfAudioDriver::publishSofInputState(const char *status, bool error) {
    if (error) setProperty("BigSurfAudioInputError", status);
#if BIGSURF_AUDIO_DIAGNOSTICS
    auto &mic = *sof_->halMic;
    if (OSDictionary *d = OSDictionary::withCapacity(21)) {
        const auto &r = mic.report();
        put(d, "Status", status);
        put(d, "Running", mic.running(), 8);
        put(d, "Periods", r.periods);
        put(d, "Wraps", r.wraps);
        put(d, "FIFOErrors", mic.counters().fifoErrors);
        put(d, "DescriptorErrors", mic.counters().descErrors);
        put(d, "Fault", unsigned(r.fault), 8);
        put(d, "IpcFailedStep", unsigned(r.ipcFailedStep), 8);
        put(d, "IpcStatus", Sof::statusName(r.ipcStatus));
        put(d, "GraphReleased", r.graphReleased, 8);
        put(d, "DmaReleased", r.dmaReleased, 8);
        put(d, "MicMuted", r.micMuted, 8);
        put(d, "MicPs3", r.micPs3, 8);
        put(d, "MeasuredFrames", r.levels.frames);
        put(d, "SampleRate", Sof::kPcm4Rate);
        put(d, "RMSL", r.levels.rms[0]);
        put(d, "RMSR", r.levels.rms[1]);
        put(d, "PeakL", r.levels.peak[0]);
        put(d, "PeakR", r.levels.peak[1]);
        put(d, "VaryingL", r.levels.varying[0]);
        put(d, "VaryingR", r.levels.varying[1]);
        setProperty("BigSurfAudioSOFInput", d);
        d->release();
    }
#endif
}

#if BIGSURF_AUDIO_DIAGNOSTICS
void BigSurfAudioDriver::probeSofMic(const DmaRegion &region, OSDictionary *report) {
    if (!sof_ || sof_->library != Sof::DrcLibraryState::Loaded) return;
    auto &rt = *rt_;
    auto &sof = *sof_;
    const auto endpoints = Sof::selectMicDma(rt.mmio, rt.hda, bar0_->getLength());
    if (!endpoints.valid()) {
        put(report, "SOFMicStatus", "no-dma-endpoints");
        return;
    }
    sof.probing = true;
    KernelMmio dsp;
    dsp.base = reinterpret_cast<volatile uint8_t *>(sof.map->getVirtualAddress());
    Sof::IpcTransport ipc(dsp, rt.delay, sof.session);
    Sof::Pcm4Resources resources;
    resources.hostStreamTag = endpoints.hostTag();
    resources.linkStreamTag = endpoints.linkTag();
    Sof::MicStream mic(rt.link, rt.codec, rt.hda.acpi.links[0], rt.mmio, rt.delay, rt.hda, endpoints);
    const DmaRegion bdl{region.device, region.cpu, Sof::kBdlBytes};
    const DmaRegion samples{region.device + Sof::kBdlBytes, region.cpu + Sof::kBdlBytes, Sof::kPcm4BufferBytes};
    using Step = Sof::Pcm4Step;
    bool createLink = false, createHost = false, crossing = false, runHost = false, runLink = false;
    Step firstIpcFailure = Step::Count;
    uint32_t firstIpcReply = 0;
    auto send = [&](Step step) {
        Sof::Pcm4Request request;
        if (!Sof::buildPcm4Request(sof.topology, resources, step, request)) return false;
        const auto r = ipc.send(request.primary, request.extension, request.payload, request.payloadBytes, nullptr, 0);
        if (r.status == Sof::IpcStatus::Ok) return true;
        if (firstIpcFailure == Step::Count) {
            firstIpcFailure = step;
            firstIpcReply = r.primary;
        }
        return false;
    };

    uint64_t capturedBytes = 0, durationUs = 0;
    uint32_t position = 0, lpib = 0;
    const char *status = [&]() -> const char * {
        auto physical = mic.prepare(bdl, samples);
        if (physical != Sof::MicStreamStatus::Ready) return Sof::statusName(physical);
        for (unsigned i = 0; i < unsigned(Step::PauseHost); ++i) {
            if (sof.stopRequested || stopping_ || mic.faulted()) return "interrupted";
            const auto step = Step(i);
            if (!send(step)) return "graph-setup";
            createLink |= step == Step::CreateLink;
            createHost |= step == Step::CreateHost;
            crossing |= step == Step::BindBridgeTdfb;
        }
        physical = mic.startHost();
        if (physical != Sof::MicStreamStatus::Ready) return Sof::statusName(physical);
        if (!send(Step::PauseHost) || !send(Step::RunHost)) return "host-pipeline";
        runHost = true;
        physical = mic.startLink();
        if (physical != Sof::MicStreamStatus::Ready) return Sof::statusName(physical);
        if (!send(Step::PauseLink) || !send(Step::RunLink)) return "link-pipeline";
        runLink = true;

        // Command-gate sleep leaves the IRQ and detach paths live. No raw
        // samples leave the driver or are examined until DMA is stopped.
        constexpr uint32_t waitUs = 20000;
        constexpr uint64_t captureUs = 2000000;
        const uint64_t begin = rt.delay.nowUs();
        position = mic.position();
        while ((durationUs = rt.delay.nowUs() - begin) < captureUs) {
            if (sof.stopRequested || stopping_ || mic.faulted()) return "interrupted";
            Completion timeout;
            rt.exec.wait(timeout, waitUs);
            const uint32_t next = mic.position();
            if (next >= Sof::kPcm4BufferBytes || position >= Sof::kPcm4BufferBytes) return "invalid-position";
            capturedBytes += (next + Sof::kPcm4BufferBytes - position) % Sof::kPcm4BufferBytes;
            position = next;
        }
        lpib = mic.lpib();
        return capturedBytes ? "captured" : "no-host-progress";
    }();

    mic.stopHost();
    bool graphReleased = true;
    if (runHost && sof.session.ipcUsable) graphReleased &= send(Step::PauseHost);
    if (runLink && sof.session.ipcUsable) graphReleased &= send(Step::PauseLink);
    mic.stopLink();
    if (!mic.report().hostStopped) {
        // Keep SoundWire interrupts available for best-effort mic teardown.
        rt.mmio.write32(Hda::INTCTL, rt.mmio.read32(Hda::INTCTL) & ~(1u << endpoints.host));
    }
    if (sof.session.ipcUsable) {
        if (createLink && createHost) graphReleased &= send(Step::ResetBoth);
        if (crossing) graphReleased &= send(Step::UnbindBridgeTdfb);
        if (createLink) graphReleased &= send(Step::DeleteLink);
        if (createHost) graphReleased &= send(Step::DeleteHost);
    } else {
        graphReleased = false;
    }
    const bool released = mic.release();
    const auto &physical = mic.report();
    sof.pcmDmaSafe = physical.hostStopped && physical.linkStopped && physical.dmaReleased;
    if (!released || !graphReleased) sof.stopRequested = true;
    if (!sof.pcmDmaSafe || !released) {
        rt.mmio.write32(Hda::INTCTL, 0);
        pci_->setBusMasterEnable(false);
    }
    Sof::MicLevels levels;
    constexpr unsigned frameBytes = Sof::kPcm4Channels * sizeof(int32_t);
    if (physical.hostStopped) {
        const auto valid = capturedBytes < samples.size ? uint32_t(capturedBytes) : samples.size;
        levels = Sof::measureMic(samples.cpu, valid / frameBytes);
    }
    if (OSDictionary *d = OSDictionary::withCapacity(28)) {
        put(d, "Status", status);
        put(d, "HostTag", endpoints.hostTag(), 8);
        put(d, "LinkTag", endpoints.linkTag(), 8);
        put(d, "Pcmsycm", physical.mapping, 16);
        put(d, "PcmsycmAfter", physical.mappingAfter, 16);
        put(d, "PDE23", physical.pde23, 8);
        put(d, "FU21MuteL", physical.fu21[0], 8);
        put(d, "FU21MuteR", physical.fu21[1], 8);
        put(d, "PDE11After", physical.pde11, 8);
        put(d, "MicMutedAfter", physical.micMuted, 8);
        put(d, "Frames", capturedBytes / frameBytes, 64);
        put(d, "DurationUs", durationUs, 64);
        put(d, "Position", position);
        put(d, "LPIB", lpib);
        put(d, "Periods", mic.counters().completes);
        put(d, "FIFOErrors", mic.counters().fifoErrors);
        put(d, "DescriptorErrors", mic.counters().descErrors);
        put(d, "GraphReleased", graphReleased, 8);
        put(d, "PhysicalReleased", released, 8);
        put(d, "DmaReleased", sof.pcmDmaSafe, 8);
        put(d, "IpcFailedStep", unsigned(firstIpcFailure), 8);
        put(d, "IpcFailedReply", firstIpcReply);
        put(d, "MeasuredFrames", levels.frames);
        put(d, "RMSL", levels.rms[0]);
        put(d, "RMSR", levels.rms[1]);
        put(d, "PeakL", levels.peak[0]);
        put(d, "PeakR", levels.peak[1]);
        put(d, "VaryingL", levels.varying[0]);
        put(d, "VaryingR", levels.varying[1]);
        put(report, "SOFMic", d);
    }
    sof.probing = false;
}

void BigSurfAudioDriver::startSofPlayback(OSDictionary *report) {
    if (!sof_ || !gate_ || !sof_->pcmDmaSafe || sof_->stopRequested || !sof_->session.ipcUsable) return;
    DmaRegion region;
    if (!allocateDmaRegion(Sof::kBdlBytes + Sof::kPcm4BufferBytes, region)) {
        put(report, "SOFPlaybackStatus", "dma-allocation");
        freeDma();
        return;
    }
    OSIncrementAtomic(&commandsRunning_);
    gate_->runAction(&BigSurfAudioDriver::gated, reinterpret_cast<void *>(24), &region, report);
    if (sof_ && sof_->pcmDmaSafe) freeDma();
    OSDecrementAtomic(&commandsRunning_);
}

IOReturn BigSurfAudioDriver::probeSofCue() {
    if (!sof_ || !rt_ || !rt_->initialized || stopping_) return kIOReturnNotReady;
    auto &sof = *sof_;
    auto &rt = *rt_;
    const bool sharedArena = sof.halMic != nullptr;
    if (sof.probing || (sharedArena && sof.halMic->running()) ||
        (rt.halPlayback && rt.halPlayback->running())) return kIOReturnBusy;
    if (sof.cueAttempted || sof.stopRequested || !sof.session.ipcUsable || sof.library != Sof::DrcLibraryState::Loaded)
        return kIOReturnNotReady;
    const auto input = Sof::selectMicDma(rt.mmio, rt.hda, bar0_->getLength());
    const auto output = Sof::selectPlaybackDma(rt.mmio, rt.hda, bar0_->getLength());
    if (!input.valid() || !output.valid()) return kIOReturnNoResources;
    constexpr uint32_t streamBytes = Sof::kBdlBytes + Sof::kPcm4BufferBytes;
    DmaRegion region = sof.halArena;
    if (!sharedArena && !allocateDmaRegion(2 * streamBytes, region)) {
        freeDma();
        return kIOReturnNoMemory;
    }
    const DmaRegion inputBdl{region.device, region.cpu, Sof::kBdlBytes};
    const DmaRegion inputRing{region.device + Sof::kBdlBytes, region.cpu + Sof::kBdlBytes, Sof::kPcm4BufferBytes};
    const uint32_t cueOffset = (rt.halPlayback ? 2 : 1) * streamBytes;
    const DmaRegion outputBdl{region.device + cueOffset, region.cpu + cueOffset, Sof::kBdlBytes};
    const DmaRegion outputRing{outputBdl.device + Sof::kBdlBytes, outputBdl.cpu + Sof::kBdlBytes, Sof::kPcm4BufferBytes};
    auto *mic = new Sof::MicStream(rt.link, rt.codec, rt.hda.acpi.links[0], rt.mmio, rt.delay, rt.hda, input);
    auto *playback = new Sof::PlaybackStream(rt.link, rt.codec, rt.hda.acpi.links[0], rt.mmio, rt.delay, rt.hda, output);
    if (!mic || !playback) {
        delete mic;
        delete playback;
        if (!sharedArena) freeDma();
        return kIOReturnNoMemory;
    }
    sof.cueAttempted = true;
    sof.probing = true;
    KernelMmio dsp;
    dsp.base = reinterpret_cast<volatile uint8_t *>(sof.map->getVirtualAddress());
    Sof::IpcTransport ipc(dsp, rt.delay, sof.session);
    SofCueCapture capture(*mic, inputRing, rt.delay);
    const bool primed = playback->primeMuted(Level::kFu21Floor, sof.stopRequested, stopping_);
    const auto start = primed ? mic->startCapture(sof.topology, ipc, inputBdl, inputRing, nullptr, capture)
                              : Sof::MicStreamStatus::Interrupted;
    if (start == Sof::MicStreamStatus::Ready) {
        capture.began();
        const uint64_t begin = rt.delay.nowUs();
        while (capture.healthy() && !stopping_ && !sof.stopRequested && rt.delay.nowUs() - begin < 150000) {
            Completion timeout;
            rt.exec.wait(timeout, 20000);
        }
    }
    Sof::PlaybackReport played = playback->report();
    // The cue plays at Sof::kCueLevel, not at the output controls' level.
    if (capture.healthy() && !sof.stopRequested && !stopping_)
        played = playback->probeCue(outputBdl, outputRing, sof.speakerTopology, ipc, rt.exec,
                                    sof.stopRequested, stopping_, capture);
    const bool micReleased = mic->stopCapture(ipc);
    const auto captured = mic->report();
    const bool acousticResult = !strcmp(played.status, "tone-detected") ||
                                !strcmp(played.status, "tone-not-detected");
    const bool hardCueFault = !acousticResult || playback->faulted() || captured.fault != Sof::MicFault::None;
    delete playback;
    delete mic;
    sof.pcmDmaSafe = captured.hostStopped && captured.linkStopped && captured.dmaReleased &&
                     played.hostStopped && played.linkStopped && played.dmaReleased;
    const bool released = micReleased && played.graphReleased && played.busReleased && sof.pcmDmaSafe;
    if (!released) {
        rt.mmio.write32(Hda::INTCTL, 0);
        pci_->setBusMasterEnable(false);
    }
    const bool preserveHal = sharedArena && released && played.ampQuiet && !sof.stopRequested && !stopping_;
    if (!sharedArena && sof.pcmDmaSafe) freeDma();
    sof.probing = false;
    if (!preserveHal) stopSof();
    const bool pass = released && played.ampQuiet && played.toneDetected && (preserveHal || sofPoweredDown_) &&
                      !strcmp(played.status, "tone-detected");
    if (preserveHal && rt.halPlayback) {
        sof.cuePassed = pass;
        if (hardCueFault) {
            sof.outputFault = true;
            resetSofCalibration(StopReason::Control);
            // No stopSofOutput follows: the cue ran and stopped on its own stream,
            // and `played` is that stream's report.
            sof.recordOutputFault(played, rt.delay.nowUs());
            publishSofCalibration();
        }
        publishSofOutputState(hardCueFault ? "cue-hardware-failed" : pass ? "cue-passed-muted" : "cue-failed-muted");
    }
    if (OSDictionary *d = OSDictionary::withCapacity(28)) {
        put(d, "Result", pass ? "played" : "failed");
        put(d, "Playback", played.status);
        put(d, "Capture", Sof::statusName(start));
        put(d, "CaptureFault", unsigned(captured.fault), 8);
        put(d, "CaptureReleased", micReleased, 8);
        put(d, "Periods", played.periods);
        put(d, "HostBytes", played.bytes, 64);
        put(d, "DurationUs", played.durationUs, 64);
        put(d, "PDE23During", played.pdeDuring, 8);
        put(d, "PDE23After", played.pdeAfter, 8);
        put(d, "FU21MuteAfterL", played.muteAfter[0], 8);
        put(d, "FU21MuteAfterR", played.muteAfter[1], 8);
        put(d, "FU21VolumeL", played.fu21Volume[0], 16);
        put(d, "FU21VolumeR", played.fu21Volume[1], 16);
        put(d, "PPU21Prepared", played.posturePrepared, 8);
        put(d, "PPU21Active", played.postureActive, 8);
        put(d, "AmpPrime", played.primeStatus);
        put(d, "CeilingVerified", played.capVerified, 8);
        put(d, "CeilingLeft", played.capRead[0]);
        put(d, "CeilingRight", played.capRead[1]);
        put(d, "BaselineFrames", played.baseline.frames);
        put(d, "Baseline1kL", played.baseline.amplitude[0]);
        put(d, "Baseline1kR", played.baseline.amplitude[1]);
        put(d, "ToneFrames", played.tone.frames);
        put(d, "Tone1kL", played.tone.amplitude[0]);
        put(d, "Tone1kR", played.tone.amplitude[1]);
        put(d, "ToneRmsL", played.tone.rms[0]);
        put(d, "ToneRmsR", played.tone.rms[1]);
        put(d, "MutedBins", cueBinKeys(played.mutedBins, Sof::kCueBaselineWindows));
        put(d, "ToneBins", cueBinKeys(played.toneBins, Sof::kCueToneWindows));
        put(d, "SapuMode", played.sapu.mode, 8);
        put(d, "SapuStatus", played.sapu.status, 8);
        put(d, "Released", released, 8);
        put(d, "PoweredDown", sofPoweredDown_, 8);
        put(d, "HALPreserved", preserveHal, 8);
        put(d, "HardwareFault", hardCueFault, 8);
        setProperty("BigSurfAudioTone", d);
        d->release();
    }
    return pass ? kIOReturnSuccess : kIOReturnIOError;
}

void BigSurfAudioDriver::probeSofPlayback(const DmaRegion &region, OSDictionary *report) {
    if (!sof_ || sof_->library != Sof::DrcLibraryState::Loaded) return;
    auto &rt = *rt_;
    auto &sof = *sof_;
    const auto endpoints = Sof::selectPlaybackDma(rt.mmio, rt.hda, bar0_->getLength());
    if (!endpoints.valid()) {
        put(report, "SOFPlaybackStatus", "no-dma-endpoints");
        return;
    }
    sof.probing = true;
    KernelMmio dsp;
    dsp.base = reinterpret_cast<volatile uint8_t *>(sof.map->getVirtualAddress());
    Sof::IpcTransport ipc(dsp, rt.delay, sof.session);
    Sof::PlaybackStream stream(rt.link, rt.codec, rt.hda.acpi.links[0], rt.mmio, rt.delay, rt.hda, endpoints);
    const DmaRegion bdl{region.device, region.cpu, Sof::kBdlBytes};
    const DmaRegion samples{region.device + Sof::kBdlBytes, region.cpu + Sof::kBdlBytes, Sof::kPcm4BufferBytes};
    const auto &r = stream.probeMuted(bdl, samples, sof.speakerTopology, ipc, rt.exec, sof.stopRequested, stopping_);
    sof.pcmDmaSafe = r.hostStopped && r.linkStopped && r.dmaReleased;
    if (!sof.pcmDmaSafe || !r.busReleased) {
        rt.mmio.write32(Hda::INTCTL, 0);
        pci_->setBusMasterEnable(false);
    }
    if (OSDictionary *d = OSDictionary::withCapacity(37)) {
        put(d, "Status", r.status);
        put(d, "HostTag", endpoints.hostTag(), 8);
        put(d, "LinkTag", endpoints.linkTag(), 8);
        put(d, "Pcmsycm", r.mapping, 16);
        put(d, "PcmsycmAfter", r.mappingAfter, 16);
        put(d, "Losidv", r.losidv, 16);
        put(d, "LosidvAfter", r.losidvAfter, 16);
        put(d, "PDE23Before", r.pdeBefore, 8);
        put(d, "PDE23After", r.pdeAfter, 8);
        put(d, "FU21MuteBeforeL", r.muteBefore[0], 8);
        put(d, "FU21MuteBeforeR", r.muteBefore[1], 8);
        put(d, "FU21MuteAfterL", r.muteAfter[0], 8);
        put(d, "FU21MuteAfterR", r.muteAfter[1], 8);
        put(d, "FU21VolumeL", r.fu21Volume[0], 16);
        put(d, "FU21VolumeR", r.fu21Volume[1], 16);
        put(d, "PPU21Prepared", r.posturePrepared, 8);
        put(d, "PPU21Active", r.postureActive, 8);
        put(d, "AmpQuiet", r.ampQuiet, 8);
        put(d, "CeilingQ31", r.cap);
        put(d, "CeilingReadQ31L", r.capRead[0]);
        put(d, "CeilingReadQ31R", r.capRead[1]);
        put(d, "CeilingReadReply", r.capReadReply);
        put(d, "CeilingReadExtension", r.capReadExtension);
        put(d, "CeilingVerified", r.capVerified, 8);
        put(d, "HostBytes", r.bytes, 64);
        put(d, "DurationUs", r.durationUs, 64);
        put(d, "Position", r.position);
        put(d, "LPIB", r.lpib);
        put(d, "Periods", r.periods);
        put(d, "FIFOErrors", r.fifo);
        put(d, "DescriptorErrors", r.descriptor);
        put(d, "GraphReleased", r.graphReleased, 8);
        put(d, "BusReleased", r.busReleased, 8);
        put(d, "DmaReleased", sof.pcmDmaSafe, 8);
        put(d, "HostStopped", r.hostStopped, 8);
        put(d, "LinkStopped", r.linkStopped, 8);
        put(d, "DmaResult", unsigned(r.dma), 8);
        put(d, "Transfer", xferName(r.transfer));
        put(d, "IpcFailedStep", unsigned(r.ipcFailedStep), 8);
        put(d, "IpcFailedReply", r.ipcFailedReply);
        put(d, "IpcFailure", Sof::statusName(r.ipcFailure));
        put(report, "SOFPlayback", d);
    }
    sof.probing = false;
}

#endif

void BigSurfAudioDriver::startCapture(OSDictionary *report, uint32_t steps) {
    const bool speaker = steps & kStepSpeaker, device = steps & kStepDevice;
    rt_->makeCapture();
    if (!rt_->capture) { put(report, "Capture", "no-memory"); return; }
    if (speaker) {
        rt_->makeSpeaker();
        if (!rt_->speaker) { put(report, "Speaker", "no-memory"); return; }
        // Audio A6: the watchdog off the work loop exists with the speaker (stages 6
        // to 8) and checks only while a speaker stream runs.
        hangCall_ = thread_call_allocate(&BigSurfAudioDriver::hangWorkCall, this);
        if (!hangCall_) { put(report, "Speaker", "no-memory"); return; }
        rt_->hangTimer.call = static_cast<thread_call_t>(hangCall_);
        rt_->speaker->setHangTimer(&rt_->hangTimer);
    }
    if (steps & kStepPower) {
        rt_->makePower();
        if (!rt_->power) { put(report, "Power", "no-memory"); return; }
        rt_->power->setPci(pmCap_, bar0Address_);
    }
    if (!allocateDma()) {
        put(report, "Capture", "dma-allocation-failed");
        freeDma();
        return;
    }
    if (speaker) {
        // Audio A6: in the power plane first, so a shutdown or restart reaches systemWillShutdown.
        PMinit();
        pci_->joinPMtree(this);
        powerTree_ = true;
        publishCeiling();
    }
    if (device) {
        publishDevice(report);
        return;
    }
    if (speaker) {
        // Audio A6b: nothing plays at start. The amplifier stays as A5 left it (both
        // FU21 mutes on, PDE23 PS3; SoundWire.Amplifier has the readings) and the
        // tone waits for the command (setProperties).
        rt_->makeTone();
        if (!rt_->tone) { put(report, "Speaker", "no-memory"); return; }
        gate_->runAction(&BigSurfAudioDriver::gated, reinterpret_cast<void *>(5), report);
        gate_->runAction(&BigSurfAudioDriver::gated, reinterpret_cast<void *>(9), report);
        put(report, "AudioDevice", "none: Audio A6 publishes no device");
        return;
    }
    gate_->runAction(&BigSurfAudioDriver::gated, reinterpret_cast<void *>(4));
    gate_->runAction(&BigSurfAudioDriver::gated, reinterpret_cast<void *>(5), report);
    const CaptureReport &c = rt_->capture->report();
    const SdwStreamReport &s = rt_->capture->sdw().report();
    klogf("BigSurfAudio: A4 %s step %s %s prepare %s bus %u Hz %ux%u frame %#x PDE11 %u/%u polls %u irqs %u periods %u "
          "wraps %u rate %u mHz rms %u %u %u %u bits %#x stalls %u parity %u clash %u stop %s %s %s\n",
          statusName(c.status), c.failedStep, xferName(c.failedResult), xferName(s.result), s.currDrFreq, s.row, s.col,
          s.frameCtrl, c.pde11Actual, c.pde11AfterStop, c.pde11Polls, c.streamInterrupts, c.periods, c.wraps,
          c.frameRateMilliHz, c.rms[0], c.rms[1], c.rms[2], c.rms[3], c.bitsSeen, c.stalls, c.parity, c.clash,
          reasonName(c.stopReason), c.stopStep, xferName(c.stopResult));
#if BIGSURF_AUDIO_IOAUDIO
    if (c.status != CaptureStatus::Stopped || c.stopReason != StopReason::Request) {
        put(report, "AudioDevice", "not-published: the self-test did not run to its stop");
        return;
    }
    BigSurfAudioEngine::Options o;
    audioDevice_ = BigSurfAudioEngine::publish(this, o);
    put(report, "AudioDevice", audioDevice_ ? "published" : "publish-failed");
#else
    put(report, "AudioDevice", "none: this build does not link IOAudioFamily (ESP build)");
#endif
}

// Audio A7/A8 (AuxKC build only; probe declines the stages in the ESP build): no
// self-test and no tone. The output engine is published when the amplifier table
// read back with its hash; the capture engine always; both with their controls.
// A8 registers the power driver: PM calls the IOAudioDevice child's state change
// (IOAudioFamily stops the engines) before ours on the way down.
void BigSurfAudioDriver::publishDevice(OSDictionary *report) {
    rt_->capture->enableControls();
#if BIGSURF_AUDIO_IOAUDIO
    BigSurfAudioEngine::Options o;
    o.device = true;
    o.output = rt_->speaker && rt_->codec.amplifierReady();
    o.managePower = rt_->power != nullptr;
    o.outputCeiling = syncedCeiling_ = rt_->speaker ? rt_->speaker->ceiling() : 0;
    o.outputInitial = rt_->speaker ? rt_->speaker->volumeStep() : 0;
    o.inputInitial = Cap::kFu113InitialStep;
    if (rt_->power) {
        static IOPMPowerState states[2] = {
            {1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
            {1, kIOPMPowerOn, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0},
        };
        powerDriver_ = registerPowerDriver(this, states, 2) == kIOReturnSuccess;
        put(report, "PowerDriver", powerDriver_ ? "registered" : "register-failed");
    }
    audioDevice_ = BigSurfAudioEngine::publish(this, o);
    put(report, "AudioDevice", audioDevice_ ? "published" : "publish-failed");
    put(report, "OutputEngine", o.output ? "published" : "not-published: the amplifier is not ready");
    klogf("BigSurfAudio: A7 device %s output %s FU21 ceiling %u initial %u input %u power %d\n",
          audioDevice_ ? "published" : "publish-failed", o.output ? "published" : "none", o.outputCeiling,
          o.outputInitial, o.inputInitial, powerDriver_);
#else
    put(report, "AudioDevice", "none: this build does not link IOAudioFamily (ESP build)");
#endif
    publishLive("published");
}

void BigSurfAudioDriver::startEnumeration(const ControllerReport &r, IOACPIPlatformDevice *sndw, OSDictionary *report,
                                          uint32_t steps) {
    rt_ = new Runtime(reinterpret_cast<volatile uint8_t *>(bar0_->getVirtualAddress()), r);
    if (!rt_) return;
    rt_->pci.pci = pci_;
    steps_ = steps;
    addPeripherals(sndw, rt_->link);
    if (steps & kStepAmplifier) {
        loadInitTables(sndw, rt_->tables, kFunctionSmartAmp);
        rt_->useTables();
        if (registerDumpArgument()) rt_->codec.enableRegisterDump();
    }
    if (steps & kStepCapture) {
        loadInitTables(sndw, rt_->micTables, kFunctionSmartMic);
        rt_->useMicTables();
    }
    if (!startInterrupts(report)) {
        put(report, "SoundWire", "interrupt-setup-failed");
        stopInterrupts();
        delete rt_;
        rt_ = nullptr;
        return;
    }
    pci_->setBusMasterEnable(true);   // pci_set_master after the IRQ is registered (hda.c:896); MSI needs it
    gate_->runAction(&BigSurfAudioDriver::gated);
    if (BIGSURF_AUDIO_DIAGNOSTICS) gate_->runAction(&BigSurfAudioDriver::gated, reinterpret_cast<void *>(2), report);
    else if (!rt_->initialized) put(report, "Error", "SoundWire initialization failed");
    const Rt1320::Identity &id = rt_->codec.identity();
    const SlaveId last = rt_->link.lastDeviceId();
    klogf("BigSurfAudio: A3 %s initialized %d class %u dev_id %#x version %u function-status %#x PDE23 %u "
          "attach %llu us nak %u ignored %u timeouts %u parity %u clash %u\n",
          statusName(rt_->status), rt_->initialized, last.classId, id.devId, id.version, id.functionStatus,
          id.pde23Actual, (unsigned long long)rt_->link.attachUs(), rt_->link.counters().nak,
          rt_->link.counters().ignored, rt_->link.counters().timeouts, rt_->link.counters().parity,
          rt_->link.counters().controlClash + rt_->link.counters().dataClash);
    if (BIGSURF_AUDIO_DIAGNOSTICS && (steps & kStepAmplifier)) {
        const Rt1320::AmpReport &a = rt_->codec.amp();
        klogf("BigSurfAudio: A5 %s class %u written %llu/%llu kr0 %#x polls %u PDE23 %u/%u/%u mute %u/%u "
              "function-status %#x->%#x readback %llu mismatches %llu hash %#llx table %#llx failed %#x %s\n",
              Rt1320::statusName(a.status), a.classId, (unsigned long long)a.written, (unsigned long long)a.entries,
              a.kr0, a.kr0Polls, a.pde23Before, a.pde23AtMcu, a.pde23After, a.fu21Mute[0], a.fu21Mute[1],
              a.functionStatusBefore, a.functionStatusAfter, (unsigned long long)a.readbackCount,
              (unsigned long long)a.readbackMismatches, (unsigned long long)a.readbackHash,
              (unsigned long long)a.tableHash, a.failedAddress, xferName(a.failedResult));
        klogf("BigSurfAudio: A5 readback compared %llu excluded %llu mismatches %llu excluded-mismatches %llu "
              "compared-hash %#llx ready %d\n",
              (unsigned long long)a.readbackCount, (unsigned long long)a.readbackExcluded,
              (unsigned long long)a.readbackMismatches, (unsigned long long)a.readbackExcludedList.count,
              (unsigned long long)a.comparedHash, rt_->codec.amplifierReady());
        logMismatches("mismatch", a.readbackList);
        logMismatches("excluded-mismatch", a.readbackExcludedList);
        logAnalog("after-init", a.analogAfterInit);
    }
#if BIGSURF_AUDIO_DIAGNOSTICS
    if (steps & kStepCapture) {
        const Rt1320::MicInitReport &m = rt_->codec.mic();
        klogf("BigSurfAudio: A4 SmartMic %s class %u written %llu/%llu function-status %#x failed %#x %s\n",
              Rt1320::statusName(m.status), m.classId, (unsigned long long)m.written, (unsigned long long)m.entries,
              m.functionStatus, m.failedAddress, xferName(m.failedResult));
        if (rt_->initialized) {
            if (steps & kStepSofMic) startSofMic(report);
            else if (!(steps & (kStepSofCue | kStepSofHal))) startCapture(report, steps);
        }
    }
    if ((steps & kStepSofPlayback) && rt_->initialized) startSofPlayback(report);
#endif
}

void BigSurfAudioDriver::stopInterrupts() {
    // Audio A6: the watchdog's check first (it uses the stop thread call and the
    // speaker). The streams were stopped before this, so it is disarmed; the call
    // queues itself, so a running one is waited for and what it queued cancelled.
    if (hangCall_) {
        if (rt_) rt_->hangTimer.call = nullptr;
        if (rt_ && rt_->speaker) rt_->speaker->hang().disarm();
        thread_call_cancel(static_cast<thread_call_t>(hangCall_));
        while (hangRunning_) IOSleep(1);
        thread_call_cancel(static_cast<thread_call_t>(hangCall_));
        thread_call_free(static_cast<thread_call_t>(hangCall_));
        hangCall_ = nullptr;
    }
    if (watchdog_) {
        watchdog_->cancelTimeout();
        workLoop_->removeEventSource(watchdog_);
        OSSafeReleaseNULL(watchdog_);
    }
    if (interrupt_) {
        interrupt_->disable();
        workLoop_->removeEventSource(interrupt_);
        OSSafeReleaseNULL(interrupt_);
    }
    // thread_call_cancel_wait is not in the public KPI: cancel a pending call,
    // then wait for a running one (its transfers end within 500 ms each).
    if (statusCall_) {
        thread_call_cancel(static_cast<thread_call_t>(statusCall_));
        while (statusRunning_) IOSleep(1);
        thread_call_free(static_cast<thread_call_t>(statusCall_));
        statusCall_ = nullptr;
    }
    if (stopCall_) {
        thread_call_cancel(static_cast<thread_call_t>(stopCall_));
        while (stopRunning_) IOSleep(1);
        thread_call_free(static_cast<thread_call_t>(stopCall_));
        stopCall_ = nullptr;
    }
    if (engineCall_) {
        stopping_ = true;
        thread_call_cancel(static_cast<thread_call_t>(engineCall_));
        while (engineRunning_) IOSleep(1);
        thread_call_free(static_cast<thread_call_t>(engineCall_));
        engineCall_ = nullptr;
        if (rt_) rt_->engines.call = nullptr;
    }
    if (gate_) {
        workLoop_->removeEventSource(gate_);
        OSSafeReleaseNULL(gate_);
    }
    OSSafeReleaseNULL(workLoop_);
}

IOReturn BigSurfAudioDriver::captureEngineStart(WrapHook *hook) {
    return gate_ ? gate_->runAction(&BigSurfAudioDriver::gated, reinterpret_cast<void *>(6), hook) : kIOReturnNotReady;
}
IOReturn BigSurfAudioDriver::captureEngineStop() {
    return gate_ ? gate_->runAction(&BigSurfAudioDriver::gated, reinterpret_cast<void *>(7)) : kIOReturnNotReady;
}
UInt32 BigSurfAudioDriver::captureFrame() { return rt_ && rt_->capture ? rt_->capture->currentFrame() : 0; }
void *BigSurfAudioDriver::captureBuffer() {
    return dma_ ? static_cast<uint8_t *>(dma_->getBytesNoCopy()) + Cap::kBdlBytes : nullptr;
}
IOReturn BigSurfAudioDriver::speakerEngineStart(WrapHook *hook) {
    return gate_ ? gate_->runAction(&BigSurfAudioDriver::gated, reinterpret_cast<void *>(11), hook) : kIOReturnNotReady;
}
IOReturn BigSurfAudioDriver::speakerEngineStop() {
    return gate_ ? gate_->runAction(&BigSurfAudioDriver::gated, reinterpret_cast<void *>(12)) : kIOReturnNotReady;
}
UInt32 BigSurfAudioDriver::speakerFrame() { return rt_ && rt_->speaker ? rt_->speaker->currentFrame() : 0; }
void BigSurfAudioDriver::speakerWrite(const SInt32 *samples, UInt32 firstFrame, UInt32 frames) {
    if (rt_ && rt_->speaker) rt_->speaker->writeOutput(samples, firstFrame, frames);
}
void BigSurfAudioDriver::speakerErase(UInt32 firstFrame, UInt32 frames) {
    if (rt_ && rt_->speaker) rt_->speaker->eraseOutput(firstFrame, frames);
}
// A control write is refused cleanly while detached (Detached): nothing is
// written or stored, and IOAudioControl keeps its value.
IOReturn BigSurfAudioDriver::control(UInt32 id, SInt32 value) {
    if (!gate_ || value < 0) return kIOReturnBadArgument;
    OSIncrementAtomic(&commandsRunning_);
    const auto result = gate_->runAction(&BigSurfAudioDriver::gated, reinterpret_cast<void *>(13),
                                        reinterpret_cast<void *>(uintptr_t(id)), reinterpret_cast<void *>(uintptr_t(value)));
    OSDecrementAtomic(&commandsRunning_);
    return result;
}

// Audio A8, as the repo's power drivers (BigSurfGPIO, VoodooI2C): an awake flag
// makes a repeated state a no-op; the interrupt source is quiet while down.
// Audio A8 and A8b, the power-down's order: the streams' stop paths while the
// interrupt still serves their transfers (FU21 mute and PDE23 PS3 first), then
// the interrupt source off, then the bus and the controller. An interrupt that
// was already on its way finds the link's handlers switched off (busDown).
void BigSurfAudioDriver::powerDownSteps(unsigned why) {
    gate_->runAction(&BigSurfAudioDriver::gated, reinterpret_cast<void *>(14), reinterpret_cast<void *>(uintptr_t(why)));
    if (interrupt_) interrupt_->disable();
    gate_->runAction(&BigSurfAudioDriver::gated, reinterpret_cast<void *>(19));
}

IOReturn BigSurfAudioDriver::setPowerState(unsigned long state, IOService *) {
    if (!powerDriver_ || !gate_ || !rt_ || !rt_->power) return kIOPMAckImplied;
    if (state == 0 && awake_) {
        powerDownSteps(unsigned(StopReason::PowerDown));
        awake_ = false;
    } else if (state == 1 && !awake_) {
        if (interrupt_) interrupt_->enable();
        gate_->runAction(&BigSurfAudioDriver::gated, reinterpret_cast<void *>(15));
        awake_ = true;
    }
    return kIOPMAckImplied;
}

#if BIGSURF_AUDIO_DIAGNOSTICS
// Audio A6b: the tone of one command. The keys and the log line are those the
// boot-time tone had; they are published when the command returns.
IOReturn BigSurfAudioDriver::toneCommand() {
    if (gate_ && (steps_ & kStepSofCue))
        return gate_->runAction(&BigSurfAudioDriver::gated, reinterpret_cast<void *>(25));
    if (!gate_ || !rt_ || !rt_->tone) return kIOReturnUnsupported;   // only stage 6 has the tone
    ToneResult res = ToneResult::NotRun;
    const IOReturn r = gate_->runAction(&BigSurfAudioDriver::gated, reinterpret_cast<void *>(8), &res);
    if (r != kIOReturnSuccess) return r;
    if (OSDictionary *d = OSDictionary::withCapacity(8)) {
        const ToneReport &t = rt_->tone->report();
        put(d, "Result", toneResultName(res));
        put(d, "Commands", t.commands);
        put(d, "Played", t.played);
        put(d, "Refused", t.refused);
        gate_->runAction(&BigSurfAudioDriver::gated, reinterpret_cast<void *>(5), d);
        gate_->runAction(&BigSurfAudioDriver::gated, reinterpret_cast<void *>(9), d);
        setProperty("BigSurfAudioTone", d);
        d->release();
    }
    publishCeiling();   // a tone that ended on a fault took the ceiling back to level 0
    if (res == ToneResult::Played || res == ToneResult::Fault || res == ToneResult::SpeakerFailed) {
        const SpeakerReport &k = rt_->speaker->report();
        const CaptureReport &c = rt_->capture->report();
        klogf("BigSurfAudio: A6 %s step %s %s volume %#x read %#x/%#x kr0 %#x/%u mute %u/%u PDE23 %u/%u polls %u "
              "irqs %u periods %u frames %llu tone %llu gap %u us underruns %u irq-lost %u parity %u clash %u "
              "level %u %u %u %u pre %u %u %u %u stop %s %s %s mute %u/%u capture %s %s\n",
              statusName(k.status), k.failedStep, xferName(k.failedResult), k.volumeValue, k.volumeRead[0],
              k.volumeRead[1], k.kr0, k.kr0Polls, k.muteBefore[0], k.muteBefore[1], k.pde23Actual, k.pde23AfterStop,
              k.pde23Polls, k.streamInterrupts, k.periods, (unsigned long long)k.frames,
              (unsigned long long)k.toneFramesWritten, k.maxIrqGapUs, k.underruns, k.irqLost, k.parity, k.clash,
              c.tone[0], c.tone[1], c.tone[2], c.tone[3], c.preTone[0], c.preTone[1], c.preTone[2], c.preTone[3],
              reasonName(k.stopReason), k.stopStep, xferName(k.stopResult), k.muteAfterStop[0], k.muteAfterStop[1],
              statusName(c.status), reasonName(c.stopReason));
    } else {
        klogf("BigSurfAudio: A6 tone command %s\n", toneResultName(res));
    }
    logPs0Block();
    switch (res) {
    case ToneResult::Played: return kIOReturnSuccess;
    case ToneResult::Busy: return kIOReturnBusy;
    case ToneResult::NoPeripheral: return kIOReturnOffline;
    case ToneResult::AmpNotReady: return kIOReturnNotReady;
    case ToneResult::FaultLatched: return kIOReturnNotPermitted;
    default: return kIOReturnIOError;
    }
}

// Audio A6c: when the command that just ended ran the PS0 phase, its
// block and the analog readout after it.
void BigSurfAudioDriver::logPs0Block() {
    const Rt1320::AmpReport &a = rt_->codec.amp();
    if (rt_->speaker->report().ps0.runs == rt_->ps0RunsLogged || !a.ps0.entries) return;
    rt_->ps0RunsLogged = rt_->speaker->report().ps0.runs;
    klogf("BigSurfAudio: A5 ps0-block written %llu/%llu analog %llu compared %llu mismatches %llu excluded %llu "
          "excluded-mismatches %llu %s %#x\n",
          (unsigned long long)a.ps0.written, (unsigned long long)a.ps0.entries,
          (unsigned long long)a.ps0.analogWritten, (unsigned long long)a.ps0.readCount,
          (unsigned long long)a.ps0.mismatches, (unsigned long long)a.ps0.excluded,
          (unsigned long long)a.ps0.excludedList.count, xferName(a.ps0.result), a.ps0.failedAddress);
    logMismatches("ps0-mismatch", a.ps0.mismatchList);
    logMismatches("ps0-excluded-mismatch", a.ps0.excludedList);
    logAnalog("after-ps0", a.analogAfterPs0);
}

// Audio A6: the muted PS0 phase alone, one command (Ps0OnlyResult,
// Speaker.hpp). No stream starts and nothing is unmuted; the keys are published
// when the command returns.
IOReturn BigSurfAudioDriver::ps0Command() {
    if (!gate_ || !rt_ || !rt_->tone) return kIOReturnUnsupported;   // stage 6, as the tone
    Ps0OnlyResult res = Ps0OnlyResult::NotRun;
    OSDictionary *d = OSDictionary::withCapacity(48);
    const IOReturn r = gate_->runAction(&BigSurfAudioDriver::gated, reinterpret_cast<void *>(21), &res, d);
    if (d) {
        if (r == kIOReturnSuccess) setProperty("BigSurfAudioPS0", d);
        d->release();
    }
    if (r != kIOReturnSuccess) return r;
    publishCeiling();   // a command that ended on a fault latched it and took the ceiling back to level 0
    const SpeakerReport &k = rt_->speaker->report();
    klogf("BigSurfAudio: A6 ps0-only %s phase %s volume %#x read %#x/%#x kr0 %#x mute %u/%u at-ps0 %u/%u PDE23 %u/%u "
          "polls %u/%u mismatches %llu after-ps3 PDE23 %u mute %u/%u step %s %s %#x stop %s %s %s latched %d %llu us\n",
          ps0OnlyResultName(res), ps0StatusName(k.ps0.status), k.volumeValue, k.volumeRead[0], k.volumeRead[1],
          k.ps0.kr0, k.ps0.muteBefore[0], k.ps0.muteBefore[1], k.ps0.muteAfter[0], k.ps0.muteAfter[1],
          k.ps0.pde23During, k.ps0.pde23After, k.ps0.ps0Polls, k.ps0.ps3Polls, (unsigned long long)k.ps0.mismatches,
          k.ps0Only.pde23After, k.ps0Only.muteAfter[0], k.ps0Only.muteAfter[1], k.failedStep,
          xferName(k.failedResult), k.failedAddress, reasonName(k.stopReason), k.stopStep, xferName(k.stopResult),
          k.faultLatched, (unsigned long long)k.ps0.durationUs);
    const bool ran = res == Ps0OnlyResult::Ok || res == Ps0OnlyResult::Failed;
    if (ran) logPs0Block();
    switch (res) {
    case Ps0OnlyResult::Ok: return kIOReturnSuccess;   // a readback difference is in the keys, not a failure
    case Ps0OnlyResult::NotNeeded: return kIOReturnUnsupported;
    case Ps0OnlyResult::Busy: return kIOReturnBusy;
    case Ps0OnlyResult::NoPeripheral: return kIOReturnOffline;
    case Ps0OnlyResult::AmpNotReady: return kIOReturnNotReady;
    case Ps0OnlyResult::FaultLatched: return kIOReturnNotPermitted;
    default: return kIOReturnIOError;
    }
}

// Audio A7a: one ceiling request. A raise is at most Level::kMaxRaise levels
// (3 dB), 10 s after the last one, and never while a fault is pending; the kext
// enforces all three whatever the caller sends.
IOReturn BigSurfAudioDriver::ceilingCommand(bool raise, unsigned value) {
    if (!gate_ || !rt_ || (!rt_->speaker && !rt_->halPlayback)) return kIOReturnUnsupported;
    CeilingResult res = CeilingResult::None;
    const IOReturn r = gate_->runAction(&BigSurfAudioDriver::gated, reinterpret_cast<void *>(uintptr_t(raise ? 16 : 17)),
                                        reinterpret_cast<void *>(uintptr_t(value)), &res);
    if (r != kIOReturnSuccess || rt_->halPlayback) return r;
    const SpeakerReport &k = rt_->speaker->report();
    syncOutputControl();
    publishCeiling();
    if (steps_ & kStepDevice) gate_->runAction(&BigSurfAudioDriver::gated, reinterpret_cast<void *>(18));
    klogf("BigSurfAudio: A7a ceiling %s %u -> %s level %u sample %d cdB FU21 ceiling %#x volume %#x raises %u "
          "refused %u resets %u last-reset %s\n",
          raise ? "raise" : "lower", value, ceilingResultName(res), k.level, Level::sampleCentiDb(k.level),
          k.ceilingStep, k.volumeStep, k.raises, k.raiseRefusals, k.resets, reasonName(k.lastReset));
    switch (res) {
    case CeilingResult::Raised:
    case CeilingResult::Lowered:
    case CeilingResult::Unchanged: return kIOReturnSuccess;
    case CeilingResult::Failed: return kIOReturnIOError;
    case CeilingResult::Detached: return kIOReturnOffline;
    default: return kIOReturnNotPermitted;
    }
}

// The fault latch's clear: the next start may power the amplifier again (after
// the verification a fault left pending).
IOReturn BigSurfAudioDriver::faultClearCommand() {
    if (!gate_ || !rt_ || !rt_->speaker) return kIOReturnUnsupported;
    bool was = false;
    const IOReturn r = gate_->runAction(&BigSurfAudioDriver::gated, reinterpret_cast<void *>(20), &was);
    if (r != kIOReturnSuccess) return r;
    const SpeakerReport &k = rt_->speaker->report();
    publishCeiling();
    if (steps_ & kStepDevice) gate_->runAction(&BigSurfAudioDriver::gated, reinterpret_cast<void *>(18));
    klogf("BigSurfAudio: fault latch clear: %s (reason %s, latches %u, clears %u, verify pending %d)\n",
          was ? "cleared" : "was not set", reasonName(k.latchReason), k.latches, k.latchClears, k.verifyPending);
    return kIOReturnSuccess;
}

// The driver's commands, from an administrator (root or the admin group), one
// key alone in its dictionary, as PlatformButtons::setProperties; what
// admits one is admitCommand (Speaker.hpp):
//   BigSurfAudioTone = true          Audio A6b: one tone test (stage 6); returns when it ended
//   BigSurfAudioCeilingRaise = 1..4  Audio A7a: raise the output ceiling by that many 0.75 dB levels
//   BigSurfAudioCeilingLower = L Audio A7a: lower the output ceiling to level L
//   BigSurfAudioFaultClear = true    clear the fault latch a fault stop set
//   BigSurfAudioPS0 = true           Audio A6: the muted PS0 phase alone (stage 6): PDE23 PS0 and back to PS3, no sound
IOReturn BigSurfAudioDriver::setProperties(OSObject *properties) {
    auto dict = OSDynamicCast(OSDictionary, properties);
    const char *key = nullptr;
    Command command = Command::Tone;
    if (dict)
        for (unsigned i = 0; i < sizeof(kCommandKeys) / sizeof(kCommandKeys[0]) && !key; ++i)
            if (dict->getObject(kCommandKeys[i])) { key = kCommandKeys[i]; command = static_cast<Command>(i); }
    if (!key) return IOService::setProperties(properties);
    auto number = OSDynamicCast(OSNumber, dict->getObject(key));
    switch (admitCommand(command,
                         IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator) == kIOReturnSuccess,
                         dict->getCount(), dict->getObject(key) == kOSBooleanTrue, number != nullptr,
                         number ? number->unsigned64BitValue() : 0)) {
    case Admission::NotPrivileged: return kIOReturnNotPrivileged;
    case Admission::BadArgument: return kIOReturnBadArgument;
    case Admission::Run: break;
    }
    // stop() waits for a command that is running before it frees what the command uses.
    OSIncrementAtomic(&commandsRunning_);
    const IOReturn r = stopping_ ? kIOReturnOffline
                       : command == Command::Tone ? toneCommand()
                       : command == Command::FaultClear ? faultClearCommand()
                       : command == Command::Ps0 ? ps0Command()
                       : ceilingCommand(command == Command::CeilingRaise, number->unsigned32BitValue());
    OSDecrementAtomic(&commandsRunning_);
    return r;
}

#else
IOReturn BigSurfAudioDriver::setProperties(OSObject *properties) {
    const auto dict = OSDynamicCast(OSDictionary, properties);
    if (!dict) return IOService::setProperties(properties);
    const auto raise = dict->getObject("BigSurfAudioCeilingRaise");
    const auto lower = dict->getObject("BigSurfAudioCeilingLower");
    const auto target = dict->getObject("BigSurfAudioCeilingRaiseTo");
    if (!raise && !lower && !target) return IOService::setProperties(properties);
    if (IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator) != kIOReturnSuccess)
        return kIOReturnNotPrivileged;
    const auto number = OSDynamicCast(OSNumber, target ? target : raise ? raise : lower);
    if (dict->getCount() != 1 || !number) return kIOReturnBadArgument;
    const uint64_t value = number->unsigned64BitValue();
    if ((target && !Sof::validCeilingRequest(value)) ||
        (raise && value != Sof::kLegacyProductionTarget) || (lower && value > Level::kZeroDb))
        return kIOReturnBadArgument;
    // Preserve the old production command as an idempotent 0-to-4 request.
    const auto argument = raise ? Sof::ceilingRaiseRequest(0, Sof::kLegacyProductionTarget) : value;
    if (!gate_) return kIOReturnNotReady;
    OSIncrementAtomic(&commandsRunning_);
    const auto result = stopping_ ? kIOReturnOffline :
        gate_->runAction(&BigSurfAudioDriver::gated, reinterpret_cast<void *>(uintptr_t(lower ? 17 : 33)),
                         reinterpret_cast<void *>(uintptr_t(argument)));
    OSDecrementAtomic(&commandsRunning_);
    return result;
}
#endif

bool BigSurfAudioDriver::start(IOService *provider) {
    if (!IOService::start(provider)) return false;
    pci_ = OSDynamicCast(IOPCIDevice, provider);
    if (!pci_ || !pci_->open(this)) return false;
    OSDictionary *report = OSDictionary::withCapacity(10);
    if (!report) { pci_->close(this); return false; }
    const StageEntry *stage = stageFor(stageArgument());
    if (!stage) { report->release(); pci_->close(this); return false; }   // probe declined it already
    logSetOwner(this);   // no failure return below: stop() takes it back
    if (BIGSURF_AUDIO_DIAGNOSTICS) {
        put(report, "Stage", stage->name);
        put(report, "Steps", stage->steps);
        put(report, "VendorID", pci_->extendedConfigRead16(kIOPCIConfigVendorID), 16);
        put(report, "DeviceID", pci_->extendedConfigRead16(kIOPCIConfigDeviceID), 16);
        put(report, "SubsystemVendorID", pci_->extendedConfigRead16(kIOPCIConfigSubSystemVendorID), 16);
        put(report, "SubsystemID", pci_->extendedConfigRead16(kIOPCIConfigSubSystemID), 16);
        const uint32_t classRevision = pci_->extendedConfigRead32(kIOPCIConfigRevisionID);
        put(report, "ClassCode", classRevision >> 8);
        put(report, "RevisionID", classRevision & 0xff, 8);
        put(report, "ClassIsAudioDsp", (classRevision >> 8) == kPciClassAudioDsp, 8);
    }
    // pcim_enable_device (sound/soc/sof/sof-pci-dev.c:215): the PCI core brings the
    // function to D0 first (pciPowerUp), then memory decode is enabled; bus
    // mastering waits for streams (hda.c:896). A function that does not reach D0
    // is not mapped: nothing below touches a register.
    UInt8 pmCap = 0;
    pci_->findPCICapability(kIOPCIPowerManagementCapability, &pmCap);
    IODeviceMemory *bar0Memory = pci_->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0);
    const uint64_t bar0Address = bar0Memory ? bar0Memory->getPhysicalAddress() : 0;
    KernelPci powerPci;
    powerPci.pci = pci_;
    KernelDelay powerDelay;
    const PciPowerReport power = pciPowerUp(powerPci, powerDelay, pmCap, bar0Address);
    pmCap_ = pmCap;
    bar0Address_ = bar0Address;
    if (BIGSURF_AUDIO_DIAGNOSTICS) {
        put(report, "PCIPower", pciPowerName(power.result));
        put(report, "PMCSRAtStart", power.pmcsrBefore, 16);
        put(report, "PMCSR", power.pmcsrAfter, 16);
        put(report, "BAR0Restored", power.barRestored, 8);
    }

    const bool powered = power.result != PciPower::Absent && power.result != PciPower::Refused;
    if (powered) {
        pci_->setMemoryEnable(true);
        bar0_ = pci_->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0);   // hda.c:530
    }
    IORegistryEntry *hdas = nullptr;
    if (OSString *path = OSDynamicCast(OSString, pci_->getProperty("acpi-path")))
        hdas = IORegistryEntry::fromPath(path->getCStringNoCopy());
    IOACPIPlatformDevice *sndw = hdas ? findController(hdas) : nullptr;
    if (BIGSURF_AUDIO_DIAGNOSTICS) {
        put(report, "BAR0Length", bar0_ ? bar0_->getLength() : 0, 64);
        // BAR4 is the DSP BAR; DSP-less mode never maps it (hda.c:828-835). Its size is reported for A1.
        IODeviceMemory *bar4 = pci_->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress4);
        put(report, "BAR4Length", bar4 ? bar4->getLength() : 0, 64);
        put(report, "SNDW", sndw ? "found" : "missing");
    }

    if (!BIGSURF_AUDIO_DIAGNOSTICS && (!bar0_ || !sndw))
        put(report, "Error", !powered ? pciPowerName(power.result) : !bar0_ ? "BAR0 unavailable" : "SoundWire ACPI unavailable");
    if (bar0_ && sndw) {
        KernelMmio mmio;
        mmio.base = reinterpret_cast<volatile uint8_t *>(bar0_->getVirtualAddress());
        KernelPci pci;
        pci.pci = pci_;
        KernelDelay delay;
        Evaluator ev{sndw};
        const ControllerReport r = discoverController(mmio, pci, delay, bar0_->getLength(), ev.evaluate("_DSD"),
                                                      ev.scope());
        if (BIGSURF_AUDIO_DIAGNOSTICS) {
            put(report, "Controller", controllerKeys(r));
            put(report, "ACPI", acpiKeys(r));
            put(report, "Peripherals", peripheralKeys(sndw));
        } else if (r.status != HdaStatus::Ok) put(report, "Error", statusName(r.status));
        klogf("BigSurfAudio: A2 %s GCAP %#x OSS %u ISS %u ML %u SoundWire sublinks %u ACPI %s mask %#x\n",
              statusName(r.status), r.gcap, r.outputStreams, r.inputStreams, r.multiLinkCount, r.soundWireSublinks,
              BigSurfAudio::statusName(r.acpiStatus), r.acpi.linkMask);
        if ((stage->steps & kStepSofBoot) && r.status == HdaStatus::Ok) {
            const bool routed = (stage->steps & (kStepSofMic | kStepSofPlayback | kStepSofCue | kStepSofHal)) != 0;
            startSof(r, report, stage->steps);
            if (routed && sof_) {
                if (r.acpi.linkMask & 1) startEnumeration(r, sndw, report, stage->steps);
                else if (!BIGSURF_AUDIO_DIAGNOSTICS) put(report, "Error", "SoundWire link 0 unavailable");
                const bool hal = stage->steps & kStepSofHal;
                const bool cue = stage->steps & kStepSofCue;
                bool ready = rt_ && rt_->initialized;
                if (ready && hal) {
                    PMinit();
                    pci_->joinPMtree(this);
                    powerTree_ = true;
                    ready = publishSofDevice(report);
                }
                if (ready && cue) put(report, "SOFCue", "armed");
                if (!ready || !(hal || cue)) {
                    if (gate_) gate_->runAction(&BigSurfAudioDriver::gated, reinterpret_cast<void *>(22));
                    else stopSof();
                    if (BIGSURF_AUDIO_DIAGNOSTICS) put(report, "SOFPoweredDownAfter", sofPoweredDown_, 8);
                }
            }
        }
        // Audio A3 needs a discovered SoundWire link whose link 0 ACPI decoded.
        else if ((stage->steps & kStepEnumeration) && r.status == HdaStatus::Ok && (r.acpi.linkMask & 1))
            startEnumeration(r, sndw, report, stage->steps);
    }
    OSSafeReleaseNULL(hdas);
    setProperty("BigSurfAudio", report);
    report->release();
    if (sof_) {
        // The shutdown callback is delivered through the power plane.
        if (!powerTree_) {
            PMinit();
            pci_->joinPMtree(this);
            powerTree_ = true;
        }
        setProperty("BigSurfAudioSOFOnline", true);
        if (!(steps_ & (kStepSofCue | kStepSofHal))) watchdog_->setTimeoutMS(100);
    }
    registerService();
    return true;
}

// A8: the whole power-down (hda_dsp_shutdown -> snd_sof_suspend, hda-dsp.c:1144-1149);
// before A8 both streams' stop paths.
void BigSurfAudioDriver::systemWillShutdown(IOOptionBits specifier) {
    if (steps_ & kStepSofHal) {
        stopping_ = true;
        if (watchdog_) watchdog_->cancelTimeout();
        while (commandsRunning_ || stopRunning_) IOSleep(1);
    }
    if (gate_) gate_->runAction(&BigSurfAudioDriver::gated, reinterpret_cast<void *>(22),
                                reinterpret_cast<void *>(uintptr_t(StopReason::Shutdown)));
    if (gate_ && rt_ && rt_->power && awake_) {
        powerDownSteps(unsigned(StopReason::Shutdown));
        awake_ = false;
    } else if (gate_ && rt_ && (rt_->speaker || rt_->capture)) {
        gate_->runAction(&BigSurfAudioDriver::gated, reinterpret_cast<void *>(10),
                         reinterpret_cast<void *>(uintptr_t(StopReason::Shutdown)));
    }
    IOService::systemWillShutdown(specifier);
}

void BigSurfAudioDriver::stop(IOService *provider) {
    // No new command (setProperties) and no output-engine stop from the fault
    // thread call from here; a tone command that is running ends by the speaker's
    // stop path below.
    stopping_ = true;
    if ((steps_ & kStepSofHal) && stopCall_) {
        thread_call_cancel(static_cast<thread_call_t>(stopCall_));
        while (stopRunning_) IOSleep(1);
    }
#if BIGSURF_AUDIO_IOAUDIO
    if (audioDevice_) {   // its engines stop the streams (performAudioEngineStop) as they go
        if (rt_ && rt_->capture) rt_->capture->setWrapHook(nullptr);
        if (rt_ && rt_->speaker) rt_->speaker->setEngine(nullptr, nullptr);
        BigSurfAudioEngine::unpublish(audioDevice_);
        audioDevice_ = nullptr;
    }
#endif
    if (gate_ && rt_ && rt_->speaker)
        gate_->runAction(&BigSurfAudioDriver::gated, reinterpret_cast<void *>(10),
                         reinterpret_cast<void *>(uintptr_t(StopReason::DriverStop)));
    if (gate_ && rt_ && rt_->capture) gate_->runAction(&BigSurfAudioDriver::gated, reinterpret_cast<void *>(7));
    while (commandsRunning_) IOSleep(1);
    if (gate_) gate_->runAction(&BigSurfAudioDriver::gated, reinterpret_cast<void *>(22));
    if (powerTree_) {
        PMstop();
        powerTree_ = false;
        powerDriver_ = false;
    }
    // The link stays powered on a driver stop; Audio A8's power-down runs from
    // setPowerState and systemWillShutdown.
    stopInterrupts();
    delete rt_;
    rt_ = nullptr;
    freeDma();
    OSSafeReleaseNULL(bar0_);
    if (pci_) pci_->close(this);
    pci_ = nullptr;
    logSetOwner(nullptr);
    IOService::stop(provider);
}
