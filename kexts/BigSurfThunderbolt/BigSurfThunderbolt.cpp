// Driver of Lunar Lake's Thunderbolt/USB4 NHI (8086:a833, a834) under macOS. With bigsurf-tb-fwcm=1,
// TDM0 requests firmware CM through the platform _OSC before starting NHI work (FirmwareCm.hpp).
// When the boot firmware built no tunnel, the driver sends the controller's firmware connection manager the
// "connect topology" command (ConnectTopology.hpp), the firmware's own way of building the DisplayPort and PCIe
// tunnels of what is attached. It is no connection manager (#69): it enumerates nothing and builds no path.
//
// The driver's connect-topology operation runs once at start, from a thread call, and again for each write of 1 to
// debug.bigsurftb (root; tools/surface.py tunnel --connect, after a display was plugged in with macOS running).
// Both go through the driver's command gate. -bstb-off disables the automatic connect-topology operation.
//
// Without a tunnel the operation leaves the NHI in D0 with ForcePower set, which holds the Type-C subsystem up.
// For a standby interval of BigSurfPower (#1041) the driver gives that up when no device needs the router and takes it
// back when the interval ends (#1057; ConnectTopology.hpp standbyRelease and standbyRestore have the rules and
// the comparison with Linux). BigSurfPower reports each edge of an interval through callPlatformFunction
// (kexts/BigSurfPower/StandbyPeer.hpp); the edge is recorded there and applied from a thread call under the
// command gate. -bstb-off turns this off as well.
//
// The NHI's two PCIe root ports (bus 0, device 7: functions 0 and 1 for the first NHI, 2 and 3 for the second,
// as TcssSsdt's TG0N and TG1N pair them) belong to IOPCIFamily. The native CM can request a scan of a
// mapped root port when its downstream publication lags a stable link change.
//
// The IOM's D3cold request is read, and withdrawn, through the ACPI device above the NHI's (\_SB.PC00: the field
// TD3C and the method TCON of TcssSsdt); a platform without them reads -1 and the step is left out.
//
// Readout: `ioreg -rc BigSurfThunderbolt -l`. state is "tunnel present" (the firmware's tunnel was there, nothing
// sent), "connected" (a root port link came up; step 1: after connect topology, step 2: after the firmware
// connection manager mode command and a second connect topology), "tunnel absent" (the commands completed, no
// link: nothing attached is in Thunderbolt mode), "controller absent", "firmware not ready", "mailbox timeout"
// (the firmware answered neither command) or "connect timeout" (it took the mode command and still left connect
// topology unanswered).
//
// With each operation the driver reads the platform state, including any mode change made by _OSC:
//   pci-command, pmcsr     the NHI's command register and PMCSR (0x84, TcssSsdt's PMST).
//   acpi-u4cm ...          the platform's connection manager choice: \U4CM (bits 2:0 the mode the firmware
//                          booted the host routers in, 0 firmware and 1 software connection manager; bits 6:4
//                          its setup choice; bit 7 switching allowed: TDM0.STCM, \_SB.U4FN), \U4SE, \CMSK and
//                          the firmware's own waits \ITFP and \ITCT, all NVS fields read from memory at the
//                          address the tables give (AmlField.hpp; acpi-tables is how many tables were read);
//                          \_SB.OSU4 and OSCM (what U4FN and DOCM last applied) and the NHI's SCME, evaluated
//                          on \_SB's and the NHI's ACPI devices.
//   cmos-f3, cmos-f4       extended CMOS 0xF3 and 0xF4 (ports 0x72/0x73, the DSDT's CMIO), the only state the
//                          ASL of this path keeps over a boot. _PTS writes 0xF3 = 1 (WRCM) and nothing in the
//                          ASL writes it back; \_SB.DOCM (run by the platform _OSC and by _WAK(4)) writes
//                          0xF4 = 1 when the OS did not claim native USB4 and 0 when it did (WVCM).
//                          cmos-extended-used counts the bytes of 0x80 to 0xFF that do not read 0xFF: 0 says
//                          the bank is not decoded, so a 0xFF in either byte is no reading.
//   iom-port-status        the IOM's Type-C port status words before the commands, iom-port-status-after after
//                          them (Linux drivers/usb/typec/mux/intel_pmc_mux.c: Lunar Lake IOM + 0x150, 8 bytes a
//                          port; bit 31 connected, bits 9:6 the activity: 3 USB, 4 safe mode, 5 DP, 6 DP MFD,
//                          7 TBT, 0xc USB alternate mode, 0xd TBT and USB). They say whether the Type-C port
//                          with the display is in Thunderbolt mode at all. The IOM's base is the NVS field
//                          \IOMB.
//   root-port-link-status  the two root ports' Link Status, read again at every read of debug.bigsurftb: the
//                          firmware connection manager builds the tunnel of a cable plugged in later by itself.
//   iom-port-status-now,   the Type-C subsystem as it is at a read of debug.bigsurftb (#1057): the IOM's port
//   pmcsr-now,             status words, the NHI's PMCSR and VS_CAP_22 (force power bit 1, D3cold enable bit 0),
//   vs-cap-22-now,         and the PMCSR of the Type-C xHCI (function 0 of the NHI's device, TcssSsdt's TXHC;
//   txhc-pmcsr-now         "absent" when that function is not an xHCI). A read sends no command, forces no
//                          power and changes no power state: the words are memory reads and the rest are
//                          configuration reads, which a function in D3hot answers. A function in D3cold reads
//                          all ones. The IOM's connected and activity fields do not report USB bus speed.
//   standby-held, d3hot,   whether a firmware resume or PCI restore is still owed. standby-enter-d3hot records
//   pmcsr-after            a completed D3 write, including immediate D3cold. standby-entry-pmcsr retains its readback.
//                          pmcsr-after is the latest PCI readback. TXHC (00:0d.0), XHCI
//                          (00:14.0), TRP0/TRP1 and PC00.TCOF are never written.
//   standby-releases,      completed D3 entries, decisions to keep D0 and completed returns. standby-kept-reason
//   standby-kept,          records the consumer, uncertainty or failed operation. standby-ports holds the local pair.
//   standby-restores
//   standby-prepare-*      zero on Lunar Lake, whose runtime suspend has no ICM reset handshake.
//   standby-exit-*         the last return: vs-cap-22 as the interval left it (the release wrote ForcePower
//                          clear and D3cold enable set; another value says the controller lost its state),
//                          txhc-pmcsr read before power-up, ready after firmware and native root recovery,
//                          ready-ms of the firmware-ready wait, vs-cap-9, ltr as written, iom-d3cold and
//                          iom-exit, d0 (PCI power restored), and present (configuration accessible in D0).
//
// The firmware CM trial restores the saved 0xF4 byte after DOCM. Other CMOS writes require an explicit request.
// A write of 2 to debug.bigsurftb writes 0xF3 = 0 and a write of 0xF400 | v writes 0xF4 = v (ConnectTopology.hpp
// request(); tools/surface.py tunnel --clear-cmos-f3, --set-cmos-f4, --restore-cmos-f4 VALUE); cmos-f3-previous
// and cmos-f4-previous then hold the byte as it was before the write.
#include <IOKit/IOCommandGate.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/acpi/IOACPIPlatformDevice.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <architecture/i386/pio.h>
#include <kern/thread_call.h>
#include <kern/clock.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSCollectionIterator.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>
#include <sys/sysctl.h>
#include "../BigSurfPower/StandbyPeer.hpp"
#include "NativeNhi.hpp"
#include "AmlField.hpp"
#include "ConnectTopology.hpp"
#include "FirmwareCmAcpi.hpp"

namespace {
constexpr unsigned LinkStatus = 0x12;  // PCI Express capability: Link Status

struct Io {
    IOPCIDevice *nhi;
    IOPCIDevice *port[2];
    IOByteCount express[2];
    IOACPIPlatformDevice *platform;  // \_SB.PC00
    uint32_t operations;
    uint32_t read(uint8_t offset) {
        ++operations;
        return nhi->configRead32(offset);
    }
    void write(uint8_t offset, uint32_t value) {
        ++operations;
        nhi->configWrite32(offset, value);
    }
    uint16_t linkStatus(unsigned i) {return port[i]->configRead16(express[i] + LinkStatus);}
    bool linkActive() {
        ++operations;
        return bstb::linkUp(linkStatus(0)) || bstb::linkUp(linkStatus(1));
    }
    int field(const char *name) {
        UInt32 value = 0;
        return platform && platform->evaluateInteger(name, &value) == kIOReturnSuccess ? int(value & 1) : -1;
    }
    int iomD3cold() {
        ++operations;
        return field("TD3C");
    }
    bool exitIomD3cold() {
        ++operations;
        return platform->evaluateObject("TCON") == kIOReturnSuccess;
    }
    void sleepMs(unsigned ms) {IOSleep(ms);}
};
const char *bit(int value) {return value < 0 ? "unread" : value ? "set" : "clear";}

constexpr unsigned PciCommand = 0x04, Pmcsr = bstb::NhiPciState::Pmcsr;
constexpr unsigned PciClass = 0x08;        // class code in bits 31:8
constexpr uint32_t XhciClass = 0x0c0330;   // serial bus, USB, xHCI
constexpr unsigned PmControlStatus = 0x4;  // PMCSR within the power management capability
constexpr unsigned IomPortStatus = 0x150, IomPortStride = 8, IomPorts = 4;
constexpr unsigned CmosIndex = 0x72, CmosData = 0x73;

// Where each value comes from. AppleACPIPlatform evaluates one name segment on the ACPI device whose scope
// declares the object, and nothing by path (run 1121l: every "\U4CM"-style path through PC00 read back unread;
// TD3C on PC00 reads). The root scope has no ACPI device, so its NVS fields are found in the tables
// (AmlField.hpp) and read from memory, as BigSurfXe reads the OpRegion.
enum class From : uint8_t { Nvs, SystemBus, Controller };
struct AcpiName {
    const char *key, *name;
    From from;
};
const AcpiName acpiNames[] = {
    {"acpi-u4cm", "U4CM", From::Nvs}, {"acpi-u4se", "U4SE", From::Nvs}, {"acpi-cmsk", "CMSK", From::Nvs},
    {"acpi-itfp", "ITFP", From::Nvs}, {"acpi-itct", "ITCT", From::Nvs},
    {"acpi-osu4", "OSU4", From::SystemBus}, {"acpi-oscm", "OSCM", From::SystemBus},  // \_SB
    {"acpi-scme", "SCME", From::Controller},                                         // the NHI's own device
};
constexpr unsigned AcpiNames = sizeof(acpiNames) / sizeof(acpiNames[0]);
constexpr unsigned MaxTables = 64;

struct Located {
    uint64_t address;
    uint32_t bytes;  // 0: not found in the tables
};

struct Readout {
    uint64_t acpi[AcpiNames];
    uint32_t iomPort[2][IomPorts];  // before, after
    uint16_t command, pmcsr;
    uint8_t cmos[2], cmosUsed;
    bool acpiRead[AcpiNames], iomRead[2];
};

// One name segment on the device whose scope declares it.
bool acpiInteger(IOACPIPlatformDevice *device, const char *name, uint64_t &value) {
    UInt32 word = 0;
    if (!device || device->evaluateInteger(name, &word) != kIOReturnSuccess) return false;
    value = word;
    return true;
}

// Firmware memory by physical address: ACPI NVS (cached) and the IOM's registers (uncached).
bool readPhysical(uint64_t address, void *out, uint32_t bytes, IOOptionBits cache, unsigned stride = 4) {
    IOMemoryDescriptor *memory =
        IOMemoryDescriptor::withPhysicalAddress(static_cast<IOPhysicalAddress>(address), bytes, kIODirectionIn);
    IOMemoryMap *map = memory ? memory->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapReadOnly | cache) : nullptr;
    const bool read = map && map->getLength() >= bytes && map->getVirtualAddress();
    if (read) {
        const volatile uint8_t *from = reinterpret_cast<const volatile uint8_t *>(map->getVirtualAddress());
        if (cache) {  // registers: whole 32-bit reads, as Linux's readl
            for (uint32_t i = 0; i + 4 <= bytes; i += stride)
                static_cast<uint32_t *>(out)[i / stride] = *reinterpret_cast<const volatile uint32_t *>(from + i);
        } else {
            for (uint32_t i = 0; i < bytes; ++i) static_cast<uint8_t *>(out)[i] = from[i];
        }
    }
    OSSafeReleaseNULL(map);
    OSSafeReleaseNULL(memory);
    return read;
}

bool nvsInteger(const Located &where, uint64_t &value) {
    uint8_t raw[8] = {};
    if (!where.bytes || where.bytes > sizeof(raw) || !readPhysical(where.address, raw, where.bytes, 0)) return false;
    value = 0;
    for (uint32_t i = 0; i < where.bytes; ++i) value |= uint64_t(raw[i]) << (8 * i);
    return true;
}

// The IOM's base is the NVS field \IOMB (TcssSsdt's IOMR region is declared at it).
bool iomPortStatus(const Located &iomBase, uint32_t *words, unsigned first = 0, unsigned count = IomPorts) {
    uint64_t base = 0;
    return nvsInteger(iomBase, base) && base &&
           readPhysical(base + IomPortStatus + first * IomPortStride, words,
                        (count - 1) * IomPortStride + sizeof(uint32_t), kIOMapInhibitCache, IomPortStride);
}

// Uncached 32-bit MMIO access to IOM_TYPEC_SW_CONFIGURATION_1 (IOMB + 0x40), used only under gate_ from PepdIomDpOff
// so TCON's TD3C write and PEPD._DSM's DPOF write cannot race (#1052).
bool readIomSwConfig1(const Located &iomBase, uint32_t &out) {
    uint64_t base = 0;
    return nvsInteger(iomBase, base) && base &&
           readPhysical(base + bstb::IomSwConfig1, &out, sizeof(out), kIOMapInhibitCache);
}

bool writeIomSwConfig1(const Located &iomBase, uint32_t value) {
    uint64_t base = 0;
    if (!nvsInteger(iomBase, base) || !base) return false;
    IOMemoryDescriptor *memory = IOMemoryDescriptor::withPhysicalAddress(
        static_cast<IOPhysicalAddress>(base + bstb::IomSwConfig1), sizeof(uint32_t), kIODirectionInOut);
    IOMemoryMap *map = memory ? memory->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    const bool ok = map && map->getLength() >= sizeof(uint32_t) && map->getVirtualAddress();
    if (ok) *reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress()) = value;
    OSSafeReleaseNULL(map);
    OSSafeReleaseNULL(memory);
    return ok;
}

bool acpiDeviceSta(IOACPIPlatformDevice *device, uint64_t &sta) {
    if (!device) return false;
    if (device->validateObject("_STA") != kIOReturnSuccess) {
        sta = 0x0fU;
        return true;
    }
    return acpiInteger(device, "_STA", sta);
}

uint8_t cmosByte(uint8_t index) {
    outb(CmosIndex, index);
    return inb(CmosData);
}

// How many bytes of the extended bank (0x80 to 0xFF) do not read 0xFF: 0 says ports 0x72/0x73 are not decoded
// (or the bank is erased), anything else that a 0xFF in cmos-f3 or cmos-f4 is the byte's value.
uint8_t cmosExtendedUsed() {
    uint8_t used = 0;
    for (unsigned index = 0x80; index <= 0xff; ++index) used += cmosByte(uint8_t(index)) != 0xff;
    return used;
}

// DSDT WRCM: the index, the byte, and the index again for the read back.
uint8_t cmosWrite(uint8_t index, uint8_t value) {
    outb(CmosIndex, index);
    outb(CmosData, value);
    return cmosByte(index);
}

void removeNotifier(IONotifier *&notifier) {
    if (notifier) {
        notifier->remove();
        notifier = nullptr;
    }
}
}  // namespace

class BigSurfThunderbolt : public IOService {
    OSDeclareDefaultStructors(BigSurfThunderbolt)
public:
    bool start(IOService *provider) override;
    bool didTerminate(IOService *provider, IOOptionBits options, bool *defer) override;
    void stop(IOService *provider) override;
    void free() override;
    using IOService::callPlatformFunction;
    IOReturn callPlatformFunction(const OSSymbol *functionName, bool waitForFunction, void *param1, void *param2,
                                  void *param3, void *param4) override;
    IOReturn setPowerState(unsigned long whichState, IOService *whatDevice) override;
    IOReturn request(const char *trigger, uint8_t cmosIndex = 0, uint8_t cmosValue = 0);
    uint32_t lastResult() const {return uint32_t(last_.result);}
    void refreshLive() {if (gate_) gate_->runAction(gatedLive);}
private:
    bool findRootPorts(IOPCIDevice *nhi);
    void findTypeCXhci(IOPCIDevice *nhi);
    void findPlatform(IOPCIDevice *nhi);
    void locateFirmware();
    bstb::native::Nhi native_ {};
    void startNative();
    bool nativeConsumersIdle(unsigned mask);
    bool sampleNativePorts(unsigned expected, bool &idle);
    bool prepareNative();
    bool nativeD0();
    void recoverNative();
    void nativeProgress();
    void discoverNative();
    auto nativeChannel(unsigned epoch);
    void pollNativeStandby();
    bool armStandbyRoot();
    void confirmNativeRoot();
    void finishNativeRootWake();
    void captureNativeBoundary(bool before);
    void publishTunnels();
    void seedPciPublication();
    void queuePciPublication();
    static void pciPublication(thread_call_param_t target, thread_call_param_t);
    static IOReturn samplePciPublication(OSObject *, void *, void *, void *, void *);
    void publishTopology();
    void publishEvents();
    void watchNativeDisconnects();
    static IOReturn nativeBusCheck(void *, void *, UInt32, IOService *, void *, vm_size_t);
    static bool nativeDisconnect(void *, void *, IOService *, IONotifier *);
    static void nativeReplay(thread_call_param_t, thread_call_param_t);
    void publishNative();
    static void nativeIRQ(OSObject *, IOInterruptEventSource *, int);
    static void nativeTimer(OSObject *, IOTimerEventSource *);
    bool restoreNhiD0();
    bool stepPepdDpOff(bool enter);
    bstb::ReleaseReport releaseStandby(uint32_t edge);
    bool restoreStandby();
    bool resumeStandby();
    static bool rootPublished(void *target, void *, IOService *, IONotifier *);
    static IOReturn powerChanged(void *target, void *, UInt32 message, IOService *, void *argument, vm_size_t size);
    static IOReturn gated(OSObject *owner, void *trigger, void *, void *, void *);
    static IOReturn gatedLive(OSObject *owner, void *, void *, void *, void *);
    static IOReturn gatedWake(OSObject *owner, void *, void *, void *, void *);
    static IOReturn gatedSystemPower(OSObject *owner, void *awakeArg, void *, void *, void *);
    static IOReturn gatedStandby(OSObject *owner, void *, void *, void *, void *);
    static IOReturn gatedPepdLps0(OSObject *owner, void *, void *, void *, void *);
    static IOReturn gatedTerminate(OSObject *owner, void *options, void *, void *, void *);
    static void retryTermination(OSObject *owner, IOTimerEventSource *);
    bool finishStandbyForTermination();
    bool confirmSystemD0();
    static void atStart(thread_call_param_t self, thread_call_param_t);
    static void atWake(thread_call_param_t self, thread_call_param_t);
    static void atSystemPower(thread_call_param_t self, thread_call_param_t awakeArg);
    static void atStandbyEdge(thread_call_param_t self, thread_call_param_t);
    void applyStandby(bool peerWorker = false);
    void publishStandby();
    void publish(const char *trigger);
    void publishLive();
    void publishPorts(const char *key, const uint32_t *words, unsigned count = IomPorts);
    void readout();
    Io io_ {};
    IOPCIDevice *typeCXhci_ = nullptr;  // TXHC, AppleUSBXHCIPCI's: read-only PCI sibling
    IOByteCount typeCXhciPm_ = 0;       // its power management capability
    bstb::Report last_ {};
    Readout readout_ {};
    IOACPIPlatformDevice *systemBus_ = nullptr, *controller_ = nullptr;  // \_SB and the NHI's own ACPI device
    IOACPIPlatformDevice *tdm_[2] {};                                    // \_SB.PC00.TDM0 and TDM1 for PEPD DPOF
    bool acpiTxhcPresent_ = false;
    Located nvs_[AcpiNames] {}, iomBase_ {};
    uint32_t tables_ = 0;
    IOWorkLoop *workLoop_ = nullptr;
    IOCommandGate *gate_ = nullptr;
    IOTimerEventSource *terminationRetry_ = nullptr;
    bool terminating_ = false;  // work-loop gate, including the timer callback
    IOOptionBits terminationOptions_ = 0;
    IONotifier *rootMatch_ = nullptr, *powerNotifier_ = nullptr;
    thread_call_t startCall_ = nullptr, wakeCall_ = nullptr, pmCall_ = nullptr;
    bool pmStarted_ = false;
    volatile SInt32 pmInFlight_ = 0;
    bool systemSleepActive_ = false;  // atomic: set while system sleep holds TDM0 suspended
    bstb::SystemSleepState systemSleep_ {};
    bstb::ReleaseReport systemRelease_ {};
    bstb::RestoreReport systemRestore_ {};
    uint32_t commands_ = 0, requests_ = 0;
    bstb::NhiPciState pci_ {};
    // The standby release. edgeLock_ guards standbyCall_ against stop() while callPlatformFunction schedules it,
    // and lives from start() to free() because a caller that holds a reference may still call after stop().
    // standbyEdge_ is atomic: odd on entry, even on exit. The rest is serialized by gate_.
    IOLock *edgeLock_ = nullptr;
    thread_call_t standbyCall_ = nullptr;
    uint32_t standbyEdge_ = 0;
    uint32_t standbySyncCalls_ = 0;
    bool automatic_ = false;    // no -bstb-off: the driver acts at start and at standby edges
    bstb::PepdIomDpOff pepdDpOff_ {};
    bstb::StandbyState standby_ {};
    bstb::ReleaseReport release_ {};
    bstb::RestoreReport restore_ {};
    uint32_t standbyPorts_[2] {};  // the local pair, in ascending USB4 port order
    bool standbyPortsRead_ = false;
    uint16_t exitTypeCXhciPmcsr_ = 0xffff;
};

OSDefineMetaClassAndStructors(BigSurfThunderbolt, IOService)

namespace {
BigSurfThunderbolt *instance;

int sysctlConnect(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    BigSurfThunderbolt *self = instance;
    int value = self ? int(self->lastResult()) : 0;
    if (self && !req->newptr) self->refreshLive();  // a read: the live readings as they are now
    const int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error || !req->newptr) return error;
    const bstb::Request r = bstb::request(value);
    if (r.kind == bstb::Request::Invalid) return EINVAL;
    if (!self) return ENXIO;
    const IOReturn result = r.kind == bstb::Request::Connect ? self->request("request") : self->request(nullptr, r.index, r.value);
    return result == kIOReturnSuccess ? 0 : EIO;
}
SYSCTL_PROC(_debug, OID_AUTO, bigsurftb, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0, sysctlConnect, "I",
            "BigSurfThunderbolt: read the last result; write 1 to send connect topology when no tunnel exists, "
            "2 to write extended CMOS 0xF3 = 0, 0xF400 | v to write 0xF4 = v");
}  // namespace

bool BigSurfThunderbolt::findRootPorts(IOPCIDevice *nhi) {
    IORegistryEntry *bus = nhi->getParentEntry(gIOServicePlane);
    OSIterator *children = bus ? bus->getChildIterator(gIOServicePlane) : nullptr;
    if (!children) return false;
    const unsigned first = bstb::firstRouterPort(nhi->getFunctionNumber());
    while (OSObject *child = children->getNextObject()) {
        IOPCIDevice *device = OSDynamicCast(IOPCIDevice, child);
        if (!device || device->getBusNumber() != nhi->getBusNumber() || device->getDeviceNumber() != 7) continue;
        const UInt8 function = device->getFunctionNumber();
        if (function != first && function != first + 1) continue;
        IOByteCount offset = 0;
        if (!device->extendedFindPCICapability(kIOPCIPCIExpressCapability, &offset) || !offset) continue;
        const unsigned i = function - first;
        if (io_.port[i]) continue;
        device->retain();
        io_.port[i] = device;
        io_.express[i] = offset;
    }
    children->release();
    return io_.port[0] && io_.port[1];
}

// The Type-C xHCI is function 0 of the NHI's device (00:0d.0 beside the NHI 00:0d.2 on Lunar Lake). It belongs to
// AppleUSBXHCIPCI. The CM reads its PCI identity, port inventory and PMCSR.
void BigSurfThunderbolt::findTypeCXhci(IOPCIDevice *nhi) {
    IORegistryEntry *bus = nhi->getParentEntry(gIOServicePlane);
    OSIterator *children = bus ? bus->getChildIterator(gIOServicePlane) : nullptr;
    while (OSObject *child = children ? children->getNextObject() : nullptr) {
        IOPCIDevice *device = OSDynamicCast(IOPCIDevice, child);
        if (!device || device->getBusNumber() != nhi->getBusNumber() ||
            device->getDeviceNumber() != nhi->getDeviceNumber() || device->getFunctionNumber() != 0)
            continue;
        IOByteCount offset = 0;
        if (device->configRead32(PciClass) >> 8 != XhciClass ||
            !device->extendedFindPCICapability(kIOPCIPowerManagementCapability, &offset) || !offset)
            continue;
        device->retain();
        typeCXhci_ = device;
        typeCXhciPm_ = offset;
        break;
    }
    OSSafeReleaseNULL(children);
}

// The NHI's "acpi-path" is "IOACPIPlane:/_SB/PC00/TDM0@d0002": its own ACPI device, PC00 without the last
// component, \_SB without the last two.
void BigSurfThunderbolt::findPlatform(IOPCIDevice *nhi) {
    const OSString *path = OSDynamicCast(OSString, nhi->getProperty("acpi-path"));
    char text[128];
    if (!path || path->getLength() >= sizeof(text)) return;
    strlcpy(text, path->getCStringNoCopy(), sizeof(text));
    IOACPIPlatformDevice **levels[3] = {&controller_, &io_.platform, &systemBus_};
    for (unsigned level = 0; level < 3; ++level) {
        IORegistryEntry *entry = IORegistryEntry::fromPath(text);
        *levels[level] = OSDynamicCast(IOACPIPlatformDevice, entry);
        if (!*levels[level]) OSSafeReleaseNULL(entry);
        size_t cut = 0;
        for (size_t i = 0; text[i]; ++i)
            if (text[i] == '/') cut = i;
        if (!cut) break;
        text[cut] = 0;
    }
    OSIterator *children = io_.platform ? io_.platform->getChildIterator(gIOACPIPlane) : nullptr;
    while (OSObject *child = children ? children->getNextObject() : nullptr) {
        auto *acpi = OSDynamicCast(IOACPIPlatformDevice, child);
        const char *name = acpi ? acpi->getName() : nullptr;
        if (!name) continue;
        if (!strcmp(name, "TXHC")) acpiTxhcPresent_ = true;
        else if (!strcmp(name, "TDM0") && !tdm_[0]) { acpi->retain(); tdm_[0] = acpi; }
        else if (!strcmp(name, "TDM1") && !tdm_[1]) { acpi->retain(); tdm_[1] = acpi; }
    }
    OSSafeReleaseNULL(children);
}

// Where the firmware's NVS variables are, from the DSDT and SSDTs AppleACPIPlatformExpert holds: its "ACPI
// Tables" dictionary (every key that starts with DSDT or SSDT), else the lookup by signature and instance.
void BigSurfThunderbolt::locateFirmware() {
    bstb::aml::Table tables[MaxTables];
    unsigned count = 0;
    const auto add = [&](const OSData *data) {
        if (data && data->getLength() && count < MaxTables)
            tables[count++] = {static_cast<const uint8_t *>(data->getBytesNoCopy()), data->getLength()};
    };
    IOPlatformExpert *expert = IOService::getPlatform();
    OSObject *held = expert ? expert->copyProperty("ACPI Tables") : nullptr;
    OSDictionary *dictionary = OSDynamicCast(OSDictionary, held);
    OSCollectionIterator *keys = dictionary ? OSCollectionIterator::withCollection(dictionary) : nullptr;
    while (OSObject *next = keys ? keys->getNextObject() : nullptr) {
        const OSSymbol *key = OSDynamicCast(OSSymbol, next);
        if (key && (!strncmp(key->getCStringNoCopy(), "DSDT", 4) || !strncmp(key->getCStringNoCopy(), "SSDT", 4)))
            add(OSDynamicCast(OSData, dictionary->getObject(key)));
    }
    if (!count && io_.platform) {  // the lookup's OSData stays the platform expert's
        add(io_.platform->getACPITableData("DSDT", 0));
        for (UInt32 i = 0; i < MaxTables - 1; ++i) add(io_.platform->getACPITableData("SSDT", i));
    }
    tables_ = count;
    for (unsigned i = 0; i < AcpiNames; ++i) {
        if (acpiNames[i].from != From::Nvs) continue;
        if (!bstb::aml::locate(tables, count, acpiNames[i].name, nvs_[i].address, nvs_[i].bytes)) nvs_[i].bytes = 0;
    }
    if (!bstb::aml::locate(tables, count, "IOMB", iomBase_.address, iomBase_.bytes)) iomBase_.bytes = 0;
    OSSafeReleaseNULL(keys);
    OSSafeReleaseNULL(held);
}

// IOKit matching thread, before callbacks or requests can arrive. The optional ACPI handshake
// may sleep in the firmware mailbox wait and must finish before the initial connect check.
bool BigSurfThunderbolt::start(IOService *provider) {
    IOPCIDevice *nhi = OSDynamicCast(IOPCIDevice, provider);
    if (!nhi || !IOService::start(provider)) return false;
    io_.nhi = nhi;
    if (!findRootPorts(nhi)) {
        IOLog("BigSurfThunderbolt: the NHI's root ports (bus %u device 7) are not both present\n", nhi->getBusNumber());
        stop(provider);
        return false;
    }
    // Firmware opt-in takes precedence if both arguments are set. Both NHIs
    // suppress their legacy commands during a platform-wide native handover.
    native_.requested = bstb::native::bootArg("bigsurf-tb-swcm") && !bstb::native::bootArg("bigsurf-tb-fwcm");
    findTypeCXhci(nhi);
    findPlatform(nhi);
    locateFirmware();
    workLoop_ = IOWorkLoop::workLoop();
    gate_ = workLoop_ ? IOCommandGate::commandGate(this) : nullptr;
    if (!gate_ || workLoop_->addEventSource(gate_) != kIOReturnSuccess) {
        stop(provider);
        return false;
    }
    terminationRetry_ = IOTimerEventSource::timerEventSource(this, retryTermination);
    if (!terminationRetry_ || workLoop_->addEventSource(terminationRetry_) != kIOReturnSuccess) {
        OSSafeReleaseNULL(terminationRetry_);
        stop(provider);
        return false;
    }
    bstb::fwcm::start(*this, systemBus_, controller_, io_, [this](const char *name) {
        uint64_t value = 0;
        for (unsigned i = 0; i < AcpiNames; ++i)
            if (!strcmp(acpiNames[i].name, name)) return nvsInteger(nvs_[i], value) ? value : 0ULL;
        return 0ULL;
    }, cmosExtendedUsed, cmosByte, cmosWrite);
    wakeCall_ = thread_call_allocate(atWake, this);
    pmCall_ = thread_call_allocate(atSystemPower, this);
    edgeLock_ = IOLockAlloc();
    char flag[4] {};
    const bool automatic = automatic_ = !PE_parse_boot_argn("-bstb-off", flag, sizeof(flag));
    // IODMACommand::prepare may sleep for mapper resources. Reserve the pool
    // on the matching thread before any callback can enter the work-loop gate.
    if (automatic && native_.requested && nhi->getFunctionNumber() == 2)
        native_.mapPool(nhi);
    if (automatic && edgeLock_) standbyCall_ = thread_call_allocate(atStandbyEdge, this);
    setProperty("automatic", automatic);
    readout();
    pci_.pmcsr = readout_.pmcsr;
    publish("none");
    if (OSDictionary *match = IOService::serviceMatching("IOPMrootDomain")) {
        rootMatch_ = IOService::addMatchingNotification(gIOFirstPublishNotification, match, rootPublished, this, nullptr);
        match->release();
    }
    instance = this;
    sysctl_register_oid(&sysctl__debug_bigsurftb);
    if (automatic) {
        startCall_ = thread_call_allocate(atStart, this);
        if (startCall_ && native_.requested && nhi->getFunctionNumber() == 2) watchNativeDisconnects();
        if (startCall_) thread_call_enter(startCall_);
    }
    static IOPMPowerState powerStates[2] = {
        {1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
        {1, kIOPMPowerOn, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0},
    };
    PMinit();
    if (registerPowerDriver(this, powerStates, 2) == kIOReturnSuccess) {
        provider->joinPMtree(this);
        makeUsable();
        pmStarted_ = true;
    } else {
        PMstop();
    }
    registerService();
    return true;
}

// IOKit termination thread, while the PCI provider is still attached. The NHI is
// integrated. Keep the gate and provider for pending I/O across transient bus failures.
bool BigSurfThunderbolt::didTerminate(IOService *provider, IOOptionBits options, bool *defer) {
    if (gate_ && gate_->runAction(gatedTerminate, reinterpret_cast<void *>(uintptr_t(options))) != kIOReturnSuccess) {
        *defer = true;
        return true;
    }
    return IOService::didTerminate(provider, options, defer);
}

// IOKit teardown thread. didTerminate has discharged standby before stop can
// run. The startup error paths call stop before scheduling any hardware work.
void BigSurfThunderbolt::stop(IOService *provider) {
    if (instance == this) {
        sysctl_unregister_oid(&sysctl__debug_bigsurftb);
        instance = nullptr;
    }
    removeNotifier(rootMatch_);
    removeNotifier(powerNotifier_);
    for (auto *&notifier : native_.disconnect) removeNotifier(notifier);
    if (native_.replayCall) {
        thread_call_cancel_wait(native_.replayCall);
        thread_call_free(native_.replayCall);
        native_.replayCall = nullptr;
    }
    if (startCall_) {
        thread_call_cancel_wait(startCall_);
        thread_call_free(startCall_);
        startCall_ = nullptr;
    }
    if (native_.pciCall) {
        thread_call_cancel_wait(native_.pciCall);
        thread_call_free(native_.pciCall);
        native_.pciCall = nullptr;
    }
    if (wakeCall_) {
        thread_call_cancel_wait(wakeCall_);
        thread_call_free(wakeCall_);
        wakeCall_ = nullptr;
    }
    if (pmStarted_) {
        PMstop();
        pmStarted_ = false;
    }
    if (pmCall_) {
        thread_call_cancel_wait(pmCall_);
        while (pmInFlight_ != 0) IOSleep(10);
        thread_call_free(pmCall_);
        pmCall_ = nullptr;
    }
    thread_call_t standbyCall = nullptr;
    if (edgeLock_) {  // after this an edge from BigSurfPower finds no call to schedule or run synchronously
        IOLockLock(edgeLock_);
        standbyCall = standbyCall_;
        standbyCall_ = nullptr;
        while (standbySyncCalls_) IOLockSleep(edgeLock_, &standbySyncCalls_, THREAD_UNINT);
        IOLockUnlock(edgeLock_);
    }
    if (standbyCall) {
        thread_call_cancel_wait(standbyCall);
        thread_call_free(standbyCall);
    }
    if (native_.requested && gate_) gate_->runAction([](OSObject *owner, void *, void *, void *, void *) {
        auto *self = static_cast<BigSurfThunderbolt *>(owner);
        self->native_.dispose(self, self->io_.nhi, self->workLoop_);
        if (self->native_.fabric) IOFree(self->native_.fabric, sizeof(bstb::native::BootFabric));
        if (self->native_.candidate) IOFree(self->native_.candidate, sizeof(bstb::native::BootFabric));
        self->native_.candidate = self->native_.fabric = nullptr;
        return kIOReturnSuccess;
    });
    if (terminationRetry_) {
        terminationRetry_->cancelTimeout();
        workLoop_->removeEventSource(terminationRetry_);
        OSSafeReleaseNULL(terminationRetry_);
    }
    if (gate_) {
        if (workLoop_) workLoop_->removeEventSource(gate_);
        gate_->release();
        gate_ = nullptr;
    }
    OSSafeReleaseNULL(workLoop_);
    OSSafeReleaseNULL(io_.port[0]);
    OSSafeReleaseNULL(io_.port[1]);
    OSSafeReleaseNULL(typeCXhci_);
    OSSafeReleaseNULL(tdm_[0]);
    OSSafeReleaseNULL(tdm_[1]);
    OSSafeReleaseNULL(io_.platform);
    OSSafeReleaseNULL(systemBus_);
    OSSafeReleaseNULL(controller_);
    io_.nhi = nullptr;
    IOService::stop(provider);
}

void BigSurfThunderbolt::free() {
    if (edgeLock_) {
        IOLockFree(edgeLock_);
        edgeLock_ = nullptr;
    }
    IOService::free();
}

// BigSurfPower's standby thread (StandbyPeer.hpp):
//   - StandbyPeerFunction: param1 non-null when the interval begins, null when it ends. Executes under gate_ when
//     waitForFunction is true and returns kIOReturnSuccess for completed transitions and deliberate keeps
//     (tunnel, Thunderbolt/USB4 device, unread ports or pre-start), kIOReturnUnsupported under -bstb-off, and kIOReturnIOError when
//     PCI D3 entry or D0/firmware restore fails (#1052, #1057).
//   - StandbyPepdLps0Function: invoked by DisplayPepd at Intel LPS0 entry/exit (DsmPairs[4]), executing PepdIomDpOff
//     under gate_ so IOM + 0x40 DPOF and TCON's TD3C write are serialized under one lock (#1052).
IOReturn BigSurfThunderbolt::callPlatformFunction(const OSSymbol *functionName, bool waitForFunction, void *param1,
                                                  void *param2, void *param3, void *param4) {
    const bool isPeer = functionName && functionName->isEqualTo(bsp::StandbyPeerFunction);
    const bool isPepd = !isPeer && functionName && functionName->isEqualTo(bsp::StandbyPepdLps0Function);
    if (!isPeer && !isPepd)
        return IOService::callPlatformFunction(functionName, waitForFunction, param1, param2, param3, param4);
    if (!automatic_) return kIOReturnUnsupported;
    if (!edgeLock_) return kIOReturnNotReady;
    IOLockLock(edgeLock_);
    if (isPeer) {
        const uint32_t edge = __atomic_load_n(&standbyEdge_, __ATOMIC_RELAXED);
        if (bool(edge & 1) != (param1 != nullptr))
            __atomic_store_n(&standbyEdge_, edge + 1, __ATOMIC_RELEASE);
    }
    const bool ready = standbyCall_ != nullptr;
    const bool sync = ready && (waitForFunction || isPepd) && gate_ != nullptr;
    if (sync) ++standbySyncCalls_;
    else if (ready && isPeer) thread_call_enter(standbyCall_);
    IOLockUnlock(edgeLock_);
    if (!sync) return ready ? kIOReturnSuccess : kIOReturnNotReady;
    const IOReturn rc = gate_->runAction(isPepd ? gatedPepdLps0 : gatedStandby, param1, this);
    IOLockLock(edgeLock_);
    --standbySyncCalls_;
    if (!standbySyncCalls_) IOLockWakeup(edgeLock_, &standbySyncCalls_, false);
    IOLockUnlock(edgeLock_);
    return rc;
}

// Caller holds gate_. Restores the NHI from driver-managed PCI D3hot to D0 under IOPCIDevice arbitration before
// configuration reads, LC mailbox commands or driver teardown (#1041).
bool BigSurfThunderbolt::restoreNhiD0() {
    if (native_.requested && pci_.restoreDue) {
        if (native_.replayPending || !native_.replayCall) return false;
        if (pci_.prepareNativeReplay(*io_.nhi, IOSleep)) {
            native_.replayPending = true;
            thread_call_enter(native_.replayCall);
        }
        return false;
    }
    return io_.nhi && pci_.restore(*io_.nhi, IOSleep);
}

// Caller holds gate_. Executes DSDT PEPD._DSM Intel function 5/6's \_SB.PC00.DPOF step via PepdIomDpOff (#1052).
bool BigSurfThunderbolt::stepPepdDpOff(bool enter) {
    struct DpIo {
        BigSurfThunderbolt &self;
        bool txhcPresent() const { return self.acpiTxhcPresent_ || self.typeCXhci_ != nullptr; }
        bool tdmPresent(unsigned idx) const { return idx < 2 && self.tdm_[idx] != nullptr; }
        bool tdmSta(unsigned idx, uint64_t &sta) const { return idx < 2 && acpiDeviceSta(self.tdm_[idx], sta); }
        bool tdmScme(unsigned idx, uint64_t &scme) const {
            return idx < 2 && acpiInteger(self.tdm_[idx], "SCME", scme);
        }
        bool readSwConfig1(uint32_t &out) const { return readIomSwConfig1(self.iomBase_, out); }
        bool writeSwConfig1(uint32_t v) const { return writeIomSwConfig1(self.iomBase_, v); }
    } dpIo {*this};
    return enter ? pepdDpOff_.enter(dpIo) : pepdDpOff_.leave(dpIo);
}

// IOKit matching notification thread; may arrive synchronously inside start() or later before stop() removes rootMatch_.
bool BigSurfThunderbolt::rootPublished(void *target, void *, IOService *, IONotifier *) {
    BigSurfThunderbolt *self = static_cast<BigSurfThunderbolt *>(target);
    if (!self->powerNotifier_ && getPMRootDomain())
        self->powerNotifier_ = registerPrioritySleepWakeInterest(powerChanged, self, nullptr);
    return true;
}

// IOPMrootDomain priority sleep/wake thread; never blocks on gate_ (connectTopology() sleeps under gate_). Schedules
// wakeCall_ when system wake or aborted sleep may have restored an NHI released for a standby interval from D3hot
// back to D0.
IOReturn BigSurfThunderbolt::powerChanged(void *target, void *, UInt32 message, IOService *, void *argument,
                                          vm_size_t size) {
    BigSurfThunderbolt *self = static_cast<BigSurfThunderbolt *>(target);
    if (message != kIOMessageSystemWillNotSleep) {
        if (message != kIOMessageSystemCapabilityChange || !argument ||
            size < sizeof(IOPMSystemCapabilityChangeParameters))
            return kIOReturnSuccess;
        const auto *p = static_cast<const IOPMSystemCapabilityChangeParameters *>(argument);
        if (!(p->changeFlags & kIOPMSystemCapabilityDidChange) ||
            (p->fromCapabilities & kIOPMSystemCapabilityCPU) ||
            !(p->toCapabilities & kIOPMSystemCapabilityCPU))
            return kIOReturnSuccess;
    }
    if (self->wakeCall_) thread_call_enter(self->wakeCall_);
    return kIOReturnSuccess;
}

// Kernel thread_call worker; may sleep on gate_. Stopped before gate_ teardown by thread_call_cancel_wait().
void BigSurfThunderbolt::atStart(thread_call_param_t self, thread_call_param_t) {
    static_cast<BigSurfThunderbolt *>(self)->request("start");
}

// Kernel thread_call worker; may sleep on gate_. Stopped before gate_ teardown by thread_call_cancel_wait().
void BigSurfThunderbolt::atWake(thread_call_param_t self, thread_call_param_t) {
    BigSurfThunderbolt *driver = static_cast<BigSurfThunderbolt *>(self);
    if (driver->gate_) driver->gate_->runAction(gatedWake);
}

// Kernel thread_call worker, scheduled by callPlatformFunction at an edge of a standby interval; may sleep on
// gate_. Stopped before gate_ teardown by thread_call_cancel_wait(). One run can stand for several edges: it
// applies the state after the newest.
void BigSurfThunderbolt::atStandbyEdge(thread_call_param_t self, thread_call_param_t) {
    BigSurfThunderbolt *driver = static_cast<BigSurfThunderbolt *>(self);
    if (driver->gate_) driver->gate_->runAction(gatedStandby);
}

// Runs from startCall_ or sysctlConnect; serializes through gate_ and may sleep.
IOReturn BigSurfThunderbolt::request(const char *trigger, uint8_t cmosIndex, uint8_t cmosValue) {
    if (!gate_) return kIOReturnNotReady;
    return gate_->runAction(gated, const_cast<char *>(trigger), reinterpret_cast<void *>(uintptr_t(cmosIndex)),
                            reinterpret_cast<void *>(uintptr_t(cmosValue)));
}

// Serialized by gate_; may sleep while polling firmware readiness, LC mailbox completion and root port link up.
IOReturn BigSurfThunderbolt::gated(OSObject *owner, void *trigger, void *cmosIndex, void *cmosValue, void *) {
    BigSurfThunderbolt *self = static_cast<BigSurfThunderbolt *>(owner);
    if (self->terminating_) {
        if (trigger && !strcmp(static_cast<const char *>(trigger), "start") &&
            self->native_.reconcile)
            self->finishNativeRootWake();
        return kIOReturnOffline;
    }
    if (!trigger) {  // a requested CMOS write: bstb::request() lets 0xF3 = 0 and 0xF4 = v through, nothing else
        const uint8_t index = uint8_t(uintptr_t(cmosIndex)), value = uint8_t(uintptr_t(cmosValue));
        const bool sleepMark = index == bstb::CmosSleepMark;
        const uint8_t before = cmosByte(index), after = cmosWrite(index, value);
        self->readout_.cmos[sleepMark ? 0 : 1] = after;
        self->setProperty(sleepMark ? "cmos-f3" : "cmos-f4", after, 8);
        self->setProperty(sleepMark ? "cmos-f3-previous" : "cmos-f4-previous", before, 8);
        IOLog("BigSurfThunderbolt: extended CMOS 0x%02X %u -> %u on request\n", index, before, after);
        return after == value ? kIOReturnSuccess : kIOReturnIOError;
    }
    if (self->native_.requested) {
        if (strcmp(static_cast<const char *>(trigger), "start")) return kIOReturnUnsupported;
        self->startNative();
        return kIOReturnSuccess;
    }
    if (self->standby_.held) {
        self->resumeStandby();
        if (self->standby_.held) {
            self->publishStandby();
            return kIOReturnNotReady;
        }
    } else if (self->pci_.restoreDue && !self->restoreNhiD0()) return kIOReturnNotReady;
    self->io_.operations = 0;
    self->readout();
    self->last_ = bstb::connectTopology(self->io_);
    self->readout_.iomRead[1] = iomPortStatus(self->iomBase_, self->readout_.iomPort[1]);
    self->pci_.pmcsr = self->io_.nhi->configRead16(Pmcsr);
    ++self->requests_;
    self->commands_ += self->last_.commands;
    self->publish(static_cast<const char *>(trigger));
    const bstb::Report &r = self->last_;
    IOLog("BigSurfThunderbolt: trigger=%s state=%s step=%u commands=%u link %d -> %d iom-d3cold=%d iom-exit=%d "
          "ready-ms=%u connect=%d/%u mode=%d/%u connect=%d/%u "
          "d3hot=%d pmcsr=0x%04x->0x%04x link-ms=%u vs-cap-22=0x%08x vs-cap-9=0x%08x "
          "vs-cap-18=0x%08x operations=%u\n",
          static_cast<const char *>(trigger), bstb::name(r.result), r.step, r.commands, r.linkBefore, r.linkAfter,
          r.iomD3cold, r.iomExit, r.readyMs, r.connectDone[0], r.connectMs[0], r.modeDone, r.modeMs,
          r.connectDone[1], r.connectMs[1], self->pci_.restoreDue,
          self->readout_.pmcsr, self->pci_.pmcsr, r.linkMs, r.vsCap22, r.vsCap9, r.vsCap18, self->io_.operations);
    // The operation ran inside a standby interval (a request, or a start later than the interval's edge): the
    // release is due again.
    self->applyStandby();
    return kIOReturnSuccess;
}

// Serialized by gate_; may sleep in the return's firmware-ready wait (1050 ms at most).
IOReturn BigSurfThunderbolt::gatedStandby(OSObject *owner, void *activeArg, void *sync, void *, void *) {
    auto *self = static_cast<BigSurfThunderbolt *>(owner);
    if (self->terminating_) return kIOReturnOffline;
    if (!self->automatic_) return kIOReturnUnsupported;
    auto &n = self->native_;
    // The NHI timer owns retry scheduling. A peer waking from commandSleep
    // can observe the same pending recovery without starting another ring.
    self->applyStandby(!self->workLoop_->onThread());
    if (sync && !self->workLoop_->onThread() && (n.standbyConfig || n.reconcile || n.replayPending)) {
        // Only the external power peer waits. commandSleep drops the gate so
        // the PCI worker, ring sources and four 100 ms deadlines can finish.
        uint64_t deadline;
        clock_interval_to_deadline(bstb::ReadyRetries * bstb::ReadyStepMs + 4 * bstb::native::TimeoutMs + 100,
                                   kMillisecondScale, &deadline);
        while (!self->terminating_ && (n.standbyConfig || n.replayPending || n.reconcile)) {
            if (self->gate_->commandSleep(&n.reconcile, deadline, THREAD_UNINT) != THREAD_AWAKENED) break;
        }
    }
    if (!self->requests_ && !self->native_.owned) return kIOReturnSuccess;
    if (n.standbyConfig || n.reconcile || n.replayPending) return kIOReturnNotReady;
    if (activeArg != nullptr) return self->standby_.failedEntry ? kIOReturnIOError : kIOReturnSuccess;
    return (self->standby_.held || self->pci_.restoreDue) ? kIOReturnIOError : kIOReturnSuccess;
}

// Serialized by gate_; runs PEPD._DSM Intel fn 5/6's \_SB.PC00.DPOF step under the same gate as TCON (#1052).
IOReturn BigSurfThunderbolt::gatedPepdLps0(OSObject *owner, void *enterArg, void *, void *, void *) {
    auto *self = static_cast<BigSurfThunderbolt *>(owner);
    if (self->terminating_) return kIOReturnOffline;
    if (!self->automatic_) return kIOReturnUnsupported;
    const bool ok = self->stepPepdDpOff(enterArg != nullptr);
    self->publishStandby();
    self->publishLive();
    IOLog("BigSurfThunderbolt: pepd lps0 %s: ok=%d dpof-set=%d dpof-cleared=%d dpof-held=%d\n",
          enterArg ? "enter" : "exit", ok, self->pepdDpOff_.lastSet, self->pepdDpOff_.lastCleared, self->pepdDpOff_.held);
    return ok ? kIOReturnSuccess : kIOReturnIOError;
}

// The gate serializes both CM owners. Only a peer worker can wait for
// USB4 config replies. IRQ and topology continuations queue that worker.
void BigSurfThunderbolt::applyStandby(bool peerWorker) {
    if (terminating_ || !automatic_ || (!requests_ && !native_.owned) || !io_.nhi) return;
    const uint32_t edge = __atomic_load_n(&standbyEdge_, __ATOMIC_ACQUIRE);
    auto &n = native_;
    if (n.owned) {
        if (n.standbyConfig || n.reconcile || n.replayPending) return;
        if (standby_.needsRelease(edge)) {
            // Outstanding work re-enters here on completion. Reconsider a
            // deliberate keep when a new inventory replaces its topology.
            if (!n.rootConfirmed || bstb::native::nativeStandbyBusy(n)) return;
            if (standby_.edge == edge && (release_.enteredD3 || n.standbyEpoch == n.inventoryEpoch)) return;
            if (!peerWorker) {
                if (edgeLock_) {
                    IOLockLock(edgeLock_);
                    if (standbyCall_) thread_call_enter(standbyCall_);
                    IOLockUnlock(edgeLock_);
                }
                return;
            }
        }
    }
    standby_.apply(edge, [this, edge] { return releaseStandby(edge); }, [this] { return restoreStandby(); });
    publishStandby();
    publishLive();
}

// Caller holds gate_. Keep the release decision and entry PMCSR across the wake-side PCI replay.
bstb::ReleaseReport BigSurfThunderbolt::releaseStandby(uint32_t edge) {
    standbyPortsRead_ = false;
    io_.operations = 0;
    const auto readPorts = [this]() -> const uint32_t * {
        const unsigned first = bstb::firstRouterPort(io_.nhi->getFunctionNumber());
        standbyPortsRead_ = iomPortStatus(iomBase_, standbyPorts_, first, 2);
        return standbyPortsRead_ ? standbyPorts_ : nullptr;
    };
    auto enterPci = [&](auto prepare) { return pci_.enter(*io_.nhi, IOSleep, prepare); };
    auto &n = native_;
    if (n.owned) {
        n.standbyEpoch = n.inventoryEpoch;
        const auto priorAcks = n.ctl.plugs.completions, priorEvents = n.ctl.plugs.count;
        release_ = bstb::native::releaseNativeStandby(n, io_, readPorts,
            [&] { return armStandbyRoot(); },
            [&] { return !terminating_ && edge == __atomic_load_n(&standbyEdge_, __ATOMIC_ACQUIRE); },
            enterPci);
        if (n.reconcile) {
            n.state = "restart after standby veto";
            n.timer->setTimeoutMS(1);
        }
        if (priorAcks != n.ctl.plugs.completions || priorEvents != n.ctl.plugs.count) publishEvents();
        gate_->commandWakeup(&n.reconcile);
    } else {
        release_ = bstb::standbyRelease(io_, readPorts, enterPci);
    }
    if (!release_.forceCleared) pci_.pmcsr = io_.nhi->configRead16(Pmcsr);
    IOLog("BigSurfThunderbolt: standby release: kept=%s released=%d vs-cap-22=0x%08x "
          "ports-read=%d pmcsr=0x%04x operations=%u\n",
          bstb::name(release_.kept), release_.enteredD3, release_.vsCap22, standbyPortsRead_, pci_.pmcsr, io_.operations);
    return release_;
}

bool BigSurfThunderbolt::resumeStandby() {
    return standby_.resume([this] { return restoreStandby(); });
}

// Caller holds gate_. Both a display-standby exit and a bridge wake owe icl_nhi_resume after
// the PCI transition. Presence alone cannot discharge the hold: firmware may still be starting.
bool BigSurfThunderbolt::restoreStandby() {
    // Read first: what the interval left of the Type-C xHCI's power state, before the NHI's return can
    // change the subsystem.
    exitTypeCXhciPmcsr_ = typeCXhci_ ? typeCXhci_->configRead16(typeCXhciPm_ + PmControlStatus) : 0xffff;
    io_.operations = 0;
    if (native_.reconcile) return false;
    restore_ = bstb::standbyRestore(io_, pepdDpOff_, [this] { return restoreNhiD0(); });
    pci_.pmcsr = io_.nhi->configRead16(Pmcsr);
    IOLog("BigSurfThunderbolt: standby return: present=%d ready=%d/%u vs-cap-22=0x%08x vs-cap-9=0x%08x "
          "ltr=0x%08x iom-d3cold=%d iom-exit=%d txhc-pmcsr=0x%04x d3hot=%d pmcsr=0x%04x operations=%u\n",
          restore_.present, restore_.ready, restore_.readyMs, restore_.vsCap22, restore_.vsCap9,
          restore_.ltr, restore_.iomD3cold, restore_.iomExit, exitTypeCXhciPmcsr_, pci_.restoreDue, pci_.pmcsr,
          io_.operations);
    if (!restore_.ready || !native_.owned) return restore_.ready;
    native_.reconcile = true;
    if (!native_.run(io_.nhi)) native_.timer->setTimeoutMS(1000);
    publishNative();
    return false; // the resumed root worker disarms wake before discharging the hold
}

// The bridge may return PMCSR to D0 during a system wake or a cancelled sleep. D0 only makes
// the NHI accessible. Finish the firmware resume before reevaluating the current display interval.
IOReturn BigSurfThunderbolt::gatedWake(OSObject *owner, void *, void *, void *, void *) {
    auto *self = static_cast<BigSurfThunderbolt *>(owner);
    if (self->terminating_ || !self->io_.nhi) return kIOReturnSuccess;
    if (!self->standby_.held) return kIOReturnSuccess;
    const bool ready = self->resumeStandby();
    if (ready) self->applyStandby();
    self->publishStandby();
    self->publishLive();
    return ready ? kIOReturnSuccess : kIOReturnNotReady;
}

// IOKit power-management thread. Never blocks on gate_: dispatches system sleep/wake to pmCall_
// and acknowledges asynchronously (matching Linux icl_nhi_suspend_noirq / icl_nhi_resume for S0ix).
IOReturn BigSurfThunderbolt::setPowerState(unsigned long whichState, IOService *) {
    if (!pmStarted_ || !automatic_ || !pmCall_ || !gate_ || whichState > 1) return kIOPMAckImplied;
    if (whichState == 1 && !__atomic_load_n(&systemSleepActive_, __ATOMIC_ACQUIRE)) return kIOPMAckImplied;
    OSIncrementAtomic(&pmInFlight_);
    thread_call_enter1(pmCall_, reinterpret_cast<thread_call_param_t>(static_cast<uintptr_t>(whichState != 0)));
    return 10 * 1000 * 1000;  // 10 s async ack budget; firmwareReady waits at most 1.05 s
}

// Kernel thread_call worker; serialized by gate_, may sleep in firmwareReady.
void BigSurfThunderbolt::atSystemPower(thread_call_param_t self, thread_call_param_t awakeArg) {
    auto *driver = static_cast<BigSurfThunderbolt *>(self);
    if (driver->gate_) driver->gate_->runAction(gatedSystemPower, awakeArg);
    driver->acknowledgeSetPowerState();
    OSDecrementAtomic(&driver->pmInFlight_);
}

// Caller holds gate_. Confirms TDM0 is in PCI D0 after IOPCIDevice::setPowerState(2) and any TCON exit.
bool BigSurfThunderbolt::confirmSystemD0() {
    if (!io_.nhi || !io_.nhi->lockForArbitration()) return false;
    uint16_t pmcsr = io_.nhi->configRead16(Pmcsr);
    if (pmcsr != 0xffff && (pmcsr & 3) != 0) {
        io_.nhi->configWrite16(Pmcsr, uint16_t(pmcsr & ~(bsp::StandbyPciPmcsrPmeStatus | 3)));
        IOSleep(bsp::StandbyPciD3hotDelayMs);
        pmcsr = io_.nhi->configRead16(Pmcsr);
    }
    io_.nhi->unlockForArbitration();
    pci_.pmcsr = pmcsr;
    return pmcsr != 0xffff && (pmcsr & 3) == 0;
}

// Serialized by gate_. On system sleep, restores any driver-managed standby D3hot first so
// IOPCIDevice saves from D0, then clears ForcePower and sets D3coldEnable when idle (#1052).
// On system wake, runs standbyRestore (TCON if needed, ForcePower, firmwareReady, LTR).
IOReturn BigSurfThunderbolt::gatedSystemPower(OSObject *owner, void *awakeArg, void *, void *, void *) {
    auto *self = static_cast<BigSurfThunderbolt *>(owner);
    if (self->terminating_ || !self->io_.nhi) return kIOReturnSuccess;
    const bool awake = awakeArg != nullptr;
    if (!awake) {
        if (self->standby_.held || self->pci_.restoreDue) (void)self->resumeStandby();
        const auto readPorts = [self]() -> const uint32_t * {
            const unsigned first = bstb::firstRouterPort(self->io_.nhi->getFunctionNumber());
            self->standbyPortsRead_ = iomPortStatus(self->iomBase_, self->standbyPorts_, first, 2);
            return self->standbyPortsRead_ ? self->standbyPorts_ : nullptr;
        };
        self->systemSleep_.suspend([&] {
            if (self->native_.owned) {
                bstb::ReleaseReport kept {};
                kept.kept = bstb::Kept::Tunnel;
                self->systemRelease_ = kept;
                return kept;
            }
            self->systemRelease_ = bstb::systemSleepSuspend(self->io_, readPorts);
            return self->systemRelease_;
        });
        __atomic_store_n(&self->systemSleepActive_, true, __ATOMIC_RELEASE);
        IOLog("BigSurfThunderbolt: system sleep: kept=%s force-cleared=%d vs-cap-22=0x%08x\n",
              bstb::name(self->systemRelease_.kept), self->systemRelease_.forceCleared, self->systemRelease_.vsCap22);
    } else {
        const bool ok = self->systemSleep_.resume([&] {
            self->systemRestore_ = bstb::standbyRestore(self->io_, self->pepdDpOff_,
                                                        [self] { return self->confirmSystemD0(); });
            return self->systemRestore_.ready;
        });
        __atomic_store_n(&self->systemSleepActive_, false, __ATOMIC_RELEASE);
        IOLog("BigSurfThunderbolt: system wake: ok=%d ready=%d/%u vs-cap-22=0x%08x ltr=0x%08x iom-d3cold=%d\n",
              ok, self->systemRestore_.ready, self->systemRestore_.readyMs, self->systemRestore_.vsCap22,
              self->systemRestore_.ltr, self->systemRestore_.iomD3cold);
    }
    self->publishStandby();
    self->publishLive();
    return kIOReturnSuccess;
}

// Work-loop gate held. Teardown owns both sides of the LPS0 exit after the
// peer callbacks have been fenced. A failed step remains owed on the next pass.
bool BigSurfThunderbolt::finishStandbyForTermination() {
    if (native_.replayPending || native_.standbyConfig || native_.scanning) return false;
    const bool powerReady = bstb::finishTermination(standby_, pepdDpOff_, pci_,
        [this] { return stepPepdDpOff(false); }, [this] { return restoreStandby(); }, [this] { return restoreNhiD0(); });
    if (!native_.requested) return powerReady;
    const bool gone = io_.nhi->isInactive() && io_.nhi->configRead16(0) == 0xffff;
    if (!gone && native_.reconcile) return false;
    if (!powerReady && (!gone || pepdDpOff_.held || native_.replayPending)) return false;
    if (!native_.stopForRemoval(io_.nhi)) {
        // An inaccessible function can require TCON/D0 before its DMA can
        // be fenced. The next termination callback observes the recovered PCI.
        if ((io_.nhi->configRead16(Pmcsr) & 3) != 0)
            (void)bstb::standbyRestore(io_, pepdDpOff_, [this] { return nativeD0(); });
        return false;
    }
    if (gone) native_.powerChanged = false;
    return !native_.powerChanged || native_.releasePreparation(this, io_.nhi, workLoop_);
}

IOReturn BigSurfThunderbolt::gatedTerminate(OSObject *owner, void *options, void *, void *, void *) {
    auto *self = static_cast<BigSurfThunderbolt *>(owner);
    self->terminating_ = true;
    self->gate_->commandWakeup(&self->native_.reconcile);
    if (self->finishStandbyForTermination()) return kIOReturnSuccess;
    self->terminationOptions_ = IOOptionBits(uintptr_t(options));
    self->terminationRetry_->setTimeoutMS(1000);
    return kIOReturnNotReady;
}

// IOWorkLoop timer, under the same gate as peer and PCI operations. XNU's
// didTerminate contract schedules stop when the deferred I/O has completed.
void BigSurfThunderbolt::retryTermination(OSObject *owner, IOTimerEventSource *timer) {
    auto *self = static_cast<BigSurfThunderbolt *>(owner);
    if (!self->finishStandbyForTermination()) {
        timer->setTimeoutMS(1000);
        return;
    }
    bool defer = false;
    self->IOService::didTerminate(self->getProvider(), self->terminationOptions_, &defer);
}

void BigSurfThunderbolt::readout() {
    Readout &o = readout_;
    o = Readout {};
    o.command = io_.nhi->configRead16(PciCommand);
    o.pmcsr = io_.nhi->configRead16(Pmcsr);
    for (unsigned i = 0; i < AcpiNames; ++i) {
        const AcpiName &name = acpiNames[i];
        o.acpiRead[i] = name.from == From::Nvs ? nvsInteger(nvs_[i], o.acpi[i])
                      : acpiInteger(name.from == From::SystemBus ? systemBus_ : controller_, name.name, o.acpi[i]);
    }
    o.cmos[0] = cmosByte(bstb::CmosSleepMark);
    o.cmos[1] = cmosByte(bstb::CmosOsRecord);
    o.cmosUsed = cmosExtendedUsed();
    o.iomRead[0] = iomPortStatus(iomBase_, o.iomPort[0]);
}

// Serialized by gate_, from a read of debug.bigsurftb; waits for an operation that holds the gate.
IOReturn BigSurfThunderbolt::gatedLive(OSObject *owner, void *, void *, void *, void *) {
    auto *self = static_cast<BigSurfThunderbolt *>(owner);
    self->publishLive();
    if (self->native_.requested) self->publishNative();
    return kIOReturnSuccess;
}

// Caller holds gate_, or is start() before the service is registered. The live readings (the file header lists
// them). Reads only: this is what shows a Type-C
// subsystem in a state a later operation of the driver would change, so nothing here may force power, send a
// mailbox command or move the NHI out of D3hot.
void BigSurfThunderbolt::publishLive() {
    if (OSArray *links = OSArray::withCapacity(2)) {
        for (unsigned i = 0; i < 2; ++i) {
            if (OSNumber *n = OSNumber::withNumber(io_.linkStatus(i), 16)) {
                links->setObject(n);
                n->release();
            }
        }
        setProperty("root-port-link-status", links);
        links->release();
    }
    uint32_t ports[IomPorts];
    publishPorts("iom-port-status-now", iomPortStatus(iomBase_, ports) ? ports : nullptr);
    setProperty("pmcsr-now", io_.nhi->configRead16(Pmcsr), 16);
    setProperty("vs-cap-22-now", io_.nhi->configRead32(bstb::VsCap22), 64);
    setProperty("iom-dpof-now", bit(io_.field("DPOF")));
    if (typeCXhci_) setProperty("txhc-pmcsr-now", typeCXhci_->configRead16(typeCXhciPm_ + PmControlStatus), 16);
    else setProperty("txhc-pmcsr-now", "absent");
}

// Caller holds gate_, or is start() before the service is registered. The standby release's state and the
// reports of its last release and last return (the file header lists the keys).
void BigSurfThunderbolt::publishStandby() {
    setProperty("standby-held", standby_.held);
    setProperty("standby-enter-d3hot", release_.enteredD3);
    setProperty("standby-dpof-set", pepdDpOff_.lastSet);
    setProperty("standby-dpof-held", pepdDpOff_.held);
    setProperty("d3hot", pci_.restoreDue);
    setProperty("pmcsr-after", pci_.pmcsr, 16);
    setProperty("standby-releases", standby_.releases, 32);
    setProperty("standby-kept", standby_.kept, 32);
    setProperty("standby-restores", standby_.restores, 32);
    setProperty("standby-kept-reason", bstb::name(release_.kept));
    setProperty("standby-entry-pmcsr", release_.forceCleared ? pci_.entryPmcsr : pci_.pmcsr, 16);
    publishPorts("standby-ports", standbyPortsRead_ ? standbyPorts_ : nullptr, 2);
    setProperty("standby-prepare-sent", false);
    setProperty("standby-prepare-done", false);
    setProperty("standby-prepare-ms", static_cast<unsigned long long>(0), 32);
    setProperty("standby-exit-d0", restore_.d0);
    setProperty("standby-exit-present", restore_.present);
    setProperty("standby-exit-dpof-cleared", pepdDpOff_.lastCleared);
    setProperty("standby-exit-vs-cap-22", restore_.vsCap22, 64);
    setProperty("standby-exit-txhc-pmcsr", exitTypeCXhciPmcsr_, 16);
    setProperty("standby-exit-ready", restore_.ready && (!native_.owned || (!standby_.held && !native_.reconcile)));
    setProperty("standby-exit-ready-ms", restore_.readyMs, 32);
    setProperty("standby-exit-vs-cap-9", restore_.vsCap9, 64);
    setProperty("standby-exit-ltr", restore_.ltr, 64);
    setProperty("standby-exit-iom-d3cold", bit(restore_.iomD3cold));
    setProperty("standby-exit-iom-exit", restore_.iomExit);
    setProperty("system-suspended", systemSleep_.suspended);
    setProperty("system-suspends", systemSleep_.suspends, 32);
    setProperty("system-kept", systemSleep_.kept, 32);
    setProperty("system-kept-reason", bstb::name(systemRelease_.kept));
    setProperty("system-resumes", systemSleep_.resumes, 32);
    setProperty("system-exit-ready", systemRestore_.ready);
    setProperty("system-exit-ready-ms", systemRestore_.readyMs, 32);
}

// Consecutive status words under `key`, "unread" for null. 64-bit numbers: ioreg prints a 32-bit one with bit 31 set
// signed.
void BigSurfThunderbolt::publishPorts(const char *key, const uint32_t *words, unsigned count) {
    OSArray *ports = words ? OSArray::withCapacity(count) : nullptr;
    for (unsigned i = 0; ports && i < count; ++i) {
        if (OSNumber *n = OSNumber::withNumber(words[i], 64)) {
            ports->setObject(n);
            n->release();
        }
    }
    if (ports) setProperty(key, ports);
    else setProperty(key, "unread");
    OSSafeReleaseNULL(ports);
}

void BigSurfThunderbolt::publish(const char *trigger) {
    const bstb::Report &r = last_;
    setProperty("state", bstb::name(r.result));
    setProperty("trigger", trigger);
    setProperty("step", r.step, 8);
    setProperty("sent", r.commands, 8);
    setProperty("link-before", r.linkBefore);
    setProperty("link-after", r.linkAfter);
    setProperty("iom-d3cold-at-start", bit(r.iomD3cold));
    setProperty("iom-exit", r.iomExit);
    setProperty("iom-d3cold", bit(io_.field("TD3C")));
    setProperty("iom-d3cold-ack", bit(io_.field("TACK")));
    setProperty("connect-1-done", r.connectDone[0]);
    setProperty("connect-1-ms", r.connectMs[0], 32);
    setProperty("mode-done", r.modeDone);
    setProperty("mode-ms", r.modeMs, 32);
    setProperty("connect-2-done", r.connectDone[1]);
    setProperty("connect-2-ms", r.connectMs[1], 32);
    setProperty("vs-cap-22", r.vsCap22, 64);  // 64-bit numbers: ioreg prints a 32-bit one with bit 31 set signed
    setProperty("vs-cap-9", r.vsCap9, 64);
    setProperty("vs-cap-18", r.vsCap18, 64);
    setProperty("ready-ms", r.readyMs, 32);
    setProperty("pci-command", readout_.command, 16);
    setProperty("pmcsr", readout_.pmcsr, 16);
    setProperty("cmos-f3", readout_.cmos[0], 8);
    setProperty("cmos-f4", readout_.cmos[1], 8);
    setProperty("cmos-extended-used", readout_.cmosUsed, 8);
    setProperty("acpi-tables", tables_, 32);
    for (unsigned i = 0; i < AcpiNames; ++i) {
        if (readout_.acpiRead[i]) setProperty(acpiNames[i].key, readout_.acpi[i], 64);
        else setProperty(acpiNames[i].key, "unread");
    }
    static const char *const iomKeys[2] = {"iom-port-status", "iom-port-status-after"};
    for (unsigned when = 0; when < 2; ++when)
        publishPorts(iomKeys[when], readout_.iomRead[when] ? readout_.iomPort[when] : nullptr);
    setProperty("link-ms", r.linkMs, 32);
    setProperty("operations", io_.operations, 32);
    setProperty("requests", requests_, 32);
    setProperty("commands", commands_, 32);
    publishStandby();
    publishLive();
}

#include "NativeService.inc"
