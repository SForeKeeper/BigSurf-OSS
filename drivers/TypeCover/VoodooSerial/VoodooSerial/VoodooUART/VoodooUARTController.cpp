//
//  VoodooUARTController.cpp
//  BigSurface
//
//  Created by Xavier on 2021/9/23.
//  Copyright © 2021 Xia Shangning. All rights reserved.
//

#include "VoodooUARTController.hpp"
#include <IOKit/IOConditionLock.h>
#include "VoodooUARTConstants.h"
#include <IOKit/IOInterruptController.h>
#include <IOKit/IOInterrupts.h>

#define CONFIGURED(a) a?"YES":"NO"

#define UART_LONG_IDLE_TIMEOUT  50
#define UART_IDLE_TIMEOUT       10
#define UART_ACTIVE_TIMEOUT     5

#define super IOService
OSDefineMetaClassAndStructors(VoodooUARTController, IOService);

static_assert(sizeof(IOInterruptSource) == 0x10, "IOInterruptSource layout (kernel 25G241 dSYM)");
static_assert(sizeof(IOInterruptVector) == 0x40, "IOInterruptVector layout (kernel 25G241 dSYM)");
static_assert(sizeof(IOInterruptController) == 0xa0, "IOInterruptController layout (kernel 25G241 dSYM)");
static_assert(sizeof(IOSharedInterruptController) == 0xc8, "IOSharedInterruptController layout (kernel 25G241 dSYM)");

namespace {
class PortGuard {
    IOSimpleLock *lock;
    IOInterruptState state;
public:
    explicit PortGuard(IOSimpleLock *lock) : lock(lock), state(IOSimpleLockLockDisableInterrupt(lock)) {}
    ~PortGuard() { IOSimpleLockUnlockEnableInterrupt(lock, state); }
};

template<class T> T readAt(const void *base, size_t offset) {
    T value;
    memcpy(&value, static_cast<const uint8_t *>(base) + offset, sizeof(T));
    return value;
}

bool readRegistryInt32(const IORegistryEntry *entry, const char *key, int32_t &out) {
    OSObject *raw = entry->copyProperty(key);
    OSNumber *num = OSDynamicCast(OSNumber, raw);
    const bool ok = num != nullptr;
    if (ok) out = static_cast<int32_t>(num->unsigned32BitValue());
    OSSafeReleaseNULL(raw);
    return ok;
}

struct IOAPICMMIOWindow {
    volatile uint32_t *base;
    void select(uint32_t reg) { base[0] = reg; }
    uint32_t readWindow() const { return base[4]; }
};

uint64_t uptimeNs() {
    UInt64 ns;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}
// DW_apb_uart TFL/RFL (FIFO levels, present with FIFO_STAT) and LPSS LTR
// (intel-lpss.c LPSS_PRIV_ACTIVELTR/IDLELTR), read only for a stall snapshot.
const int dwUARTTFL = 0x20 << REG_SHIFT, dwUARTRFL = 0x21 << REG_SHIFT;
const int lpssActiveLTR = 0x10, lpssIdleLTR = 0x14;
}

// The transmit queue's view of the DesignWare FIFO (USR TFNF/TFE, THR).
struct VoodooUARTController::TransmitPort {
    VoodooUARTController *uart;
    UInt32 configuredIer() const { return uart->ier; }
    UInt32 interruptId() { return uart->readRegister(DW_UART_IIR); }
    void writeInterruptEnable(UInt32 mask) { uart->writeRegister(mask, DW_UART_IER); }
    void flushInterruptEnable() { uart->readRegister(DW_UART_IER); }
    void writeFifoControl(UInt8 value) { uart->writeRegister(value, DW_UART_FCR); }
    bool fifoHasRoom() { return uart->readRegister(DW_UART_USR) & UART_USR_TX_FIFO_NOT_FULL; }
    bool fifoEmpty() { return uart->readRegister(DW_UART_USR) & UART_USR_TX_FIFO_EMPTY; }
    void write(UInt8 byte) { uart->writeRegister(byte, DW_UART_TX); ++uart->transmitted_bytes; }
    // The interrupt watch's view (InterruptWatch::tick): FIFO levels, no side effects.
    UInt32 receiveLevel() { return uart->readRegister(dwUARTRFL); }
    UInt32 transmitLevel() { return uart->readRegister(dwUARTTFL); }
};

bool VoodooUARTController::init(OSDictionary* properties) {
    if (!super::init(properties))
        return false;
    memset(&bus, 0, sizeof(VoodooUARTBus));
    memset(&device, 0, sizeof(VoodooUARTPhysicalDevice));
    device.state = UART_IDLE;
    lifecycle_lock = IOLockAlloc();
    port_lock = IOSimpleLockAlloc();
    return lifecycle_lock && port_lock;
}

void VoodooUARTController::free() {
    if (port_lock) IOSimpleLockFree(port_lock);
    if (lifecycle_lock) IOLockFree(lifecycle_lock);
    super::free();
}

IOReturn VoodooUARTController::mapMemory() {
    if (device.pci_device->getDeviceMemoryCount() == 0) {
        return kIOReturnDeviceError;
    } else {
        device.mmap = device.pci_device->mapDeviceMemoryWithIndex(0);
        registers = device.mmap ? device.mmap->getVirtualAddress() : 0;
        if (!registers || device.mmap->getLength() < 0x1000) {
            registers = 0;
            OSSafeReleaseNULL(device.mmap);
            return kIOReturnDeviceError;
        }
        return kIOReturnSuccess;
    }
}

IOReturn VoodooUARTController::unmapMemory() {
    registers = 0;
    OSSafeReleaseNULL(device.mmap);
    return kIOReturnSuccess;
}

IOReturn VoodooUARTController::initDevice() {
    IOPCIDevice *pci_device = device.pci_device;
    pci_device->enablePCIPowerManagement(kPCIPMCSPowerStateD0);

    /* Apply Forcing D0 patch from VoodooI2C*/
    pci_device->configWrite16(0x80 + 0x4, pci_device->configRead16(0x80 + 0x4) & ~kPCIPMCSPowerStateD3);
    if (pci_state_saved) {
        // D3hot->D0 may reset config space (BARs, command) when the device has
        // No_Soft_Reset clear; IOPCIFamily did not see our D3 write, so restore
        // its saved copy after the PCI-spec 10 ms recovery time.
        IOSleep(10);
        IOReturn restored = pci_device->restoreDeviceState();
        pci_state_saved = false;
        setProperty("TypeCoverUARTPCIRestoreStatus", static_cast<UInt32>(restored), 32);
    }

    pci_device->setBusMasterEnable(true);
    pci_device->setMemoryEnable(true);
    
    if (mapMemory() != kIOReturnSuccess) {
        LOG("Could not map memory");
        return kIOReturnError;
    }
    
    return kIOReturnSuccess;
}

void VoodooUARTController::configDevice() {
    writeRegister(0, LPSS_PRIV + LPSS_PRIV_RESETS); // reset device
    writeRegister(LPSS_PRIV_RESETS_FUNC | LPSS_PRIV_RESETS_IDMA, LPSS_PRIV + LPSS_PRIV_RESETS); // deassert reset
    
    // Remap addr
    UInt64 addr = device.mmap->getPhysicalAddress();
    writeRegister(addr & 0xffffffff, LPSS_PRIV + LPSS_PRIV_REMAP_ADDR);
    writeRegister((addr >> 32) & 0xffffffff, LPSS_PRIV + LPSS_PRIV_REMAP_ADDR + 4);
    
    configurePort();
}

// The LPSS private window is already restored on a standby exit. Only
// cold configuration asserts UART reset and programs the BAR remap.
void VoodooUARTController::configurePort(bool restoredClock) {
    if (restoredClock) {
        // Enable the restored divider's parent first, then its update gate.
        UInt32 clock = readRegister(LPSS_PRIV + LPSS_UART_CLK) | UART_ENABLE_CLK;
        writeRegister(clock, LPSS_PRIV + LPSS_UART_CLK);
        writeRegister(clock | UART_UPDATE_CLK, LPSS_PRIV + LPSS_UART_CLK);
    } else startUARTClock();
    fcr = 0;
    mcr = UART_MCR_OUT2;
    ier = 0;
    
    // Clear FIFO disable all interrupts, they will be renabled in prepareCommunication.
    writeRegister(UART_FCR_ENABLE_FIFO, DW_UART_FCR);
    writeRegister(UART_FCR_ENABLE_FIFO | UART_FCR_CLEAR_RX_FIFO | UART_FCR_CLEAR_TX_FIFO, DW_UART_FCR);
    writeRegister(0, DW_UART_FCR);
    
    // Clear interrupt registers.
    writeRegister(mcr, DW_UART_MCR);
    readRegister(DW_UART_LSR);
    readRegister(DW_UART_RX);
    readRegister(DW_UART_IIR);
    readRegister(DW_UART_MSR);
    // Disable all interrupts
    writeRegister(0, DW_UART_IER);
    // Clear busy status
    readRegister(DW_UART_USR);
}

void VoodooUARTController::startUARTClock() {
    if (device.device_id == 0xa825)
        writeRegister(BigSurfUART::lunarClock, LPSS_PRIV + LPSS_UART_CLK);
    else if (device.device_id == 0x34a8)
        writeRegister(UART_UPDATE_CLK | CALC_CLK(8, 15) | UART_ENABLE_CLK, LPSS_PRIV + LPSS_UART_CLK);
    else if (device.device_id == 0x9d27)
        writeRegister(UART_UPDATE_CLK | CALC_CLK(2, 5) | UART_ENABLE_CLK, LPSS_PRIV + LPSS_UART_CLK);
    else
        LOG("Unknown UART type");
}

void VoodooUARTController::stopUARTClock() {
    // intel_lpss_register_clock_divider gates the update and enable bits
    // around the fractional divider, whose numerator and denominator survive.
    UInt32 clock = readRegister(LPSS_PRIV + LPSS_UART_CLK) & ~UART_UPDATE_CLK;
    writeRegister(clock, LPSS_PRIV + LPSS_UART_CLK);
    writeRegister(clock & ~UART_ENABLE_CLK, LPSS_PRIV + LPSS_UART_CLK);
}

IOService* VoodooUARTController::probe(IOService* provider, SInt32* score) {
    if (!super::probe(provider, score))
        return nullptr;
    
    device.pci_device = OSDynamicCast(IOPCIDevice, provider);
    if (!device.pci_device)
        return nullptr;
    
    device.name = device.pci_device->getName();
    device.device_id = device.pci_device->configRead16(0x02);
    LOG("device id: %x", device.device_id);

    return this;
}

bool VoodooUARTController::start(IOService* provider) {
    setProperty("TypeCoverFeatureDiagnosticsVersion", 2, 32);
    UInt32 reg;
//    int abp_width;
    if (!super::start(provider))
        return false;

    setProperty("UARTReceiveErrors", receive_errors, 64);
    setProperty("UARTReceiveDrops", receive_drops, 64);
    
    device.pci_device->retain();
    work_loop = IOWorkLoop::workLoop();
    if (!work_loop) {
        LOG("Could not get work loop");
        goto exit;
    }
    command_gate = IOCommandGate::commandGate(this);
    if (!command_gate || (work_loop->addEventSource(command_gate) != kIOReturnSuccess)) {
        LOG("Could not open command gate");
        goto exit;
    }
    transmit_action = OSMemberFunctionCast(IOCommandGate::Action, this, &VoodooUARTController::transmitDataGated);
    
    if (!device.pci_device->open(this)) {
        LOG("Could not open provider");
        goto exit;
    }
    
    if (initDevice() != kIOReturnSuccess) {
        LOG("Initialise device failed!");
        goto exit;
    }
    configDevice();
    
    fifo_size = DW_UART_CPR_FIFO_SIZE(readRegister(DW_UART_CPR));
    if (fifo_size <= 0 || fifo_size > 4096) {
        LOG("Invalid UART FIFO capability");
        goto exit;
    }
    bus.rx_buffer = new UInt8[64];
    if (!bus.rx_buffer) goto exit;
    bus.tx_buffer = nullptr;
    bus.tx_buffer_len = 0;
    reg = readRegister(DW_UART_UCV);
    LOG("Designware UART version %c.%c%c", (reg >> 24) & 0xff, (reg >> 16) & 0xff, (reg >> 8) & 0xff);
//    reg = readRegister(DW_UART_CPR);
//    abp_width = reg&UART_CPR_ABP_DATA_WIDTH ? (reg&UART_CPR_ABP_DATA_WIDTH)*16 : 8;
//    LOG("UART capabilities:");
//    LOG("    ABP_DATA_WIDTH      : %d", abp_width);
//    LOG("    AFCE_MODE           : %s", CONFIGURED(reg&UART_CPR_AFCE_MODE));
//    LOG("    THRE_MODE           : %s", CONFIGURED(reg&UART_CPR_THRE_MODE));
//    LOG("    SIR_MODE            : %s", CONFIGURED(reg&UART_CPR_SIR_MODE));
//    LOG("    SIR_LP_MODE         : %s", CONFIGURED(reg&UART_CPR_SIR_LP_MODE));
//    LOG("    ADDITIONAL_FEATURES : %s", CONFIGURED(reg&UART_CPR_ADDITIONAL_FEATURES));
//    LOG("    FIFO_ACCESS         : %s", CONFIGURED(reg&UART_CPR_FIFO_ACCESS));
//    LOG("    FIFO_STAT           : %s", CONFIGURED(reg&UART_CPR_FIFO_STAT));
//    LOG("    SHADOW              : %s", CONFIGURED(reg&UART_CPR_SHADOW));
//    LOG("    ENCODED_PARMS       : %s", CONFIGURED(reg&UART_CPR_ENCODED_PARMS));
//    LOG("    DMA_EXTRA           : %s", CONFIGURED(reg&UART_CPR_DMA_EXTRA));
//    LOG("    FIFO_SIZE           : %d", fifo_size);
    
    if (device.device_id == 0xa825) {
        pci_interrupt = IOFilterInterruptEventSource::filterInterruptEventSource(this,
            OSMemberFunctionCast(IOInterruptEventSource::Action, this, &VoodooUARTController::serviceInterrupt),
            OSMemberFunctionCast(IOFilterInterruptEventSource::Filter, this, &VoodooUARTController::filterInterrupt),
            device.pci_device, 0);
        // Add pci_interrupt ahead of interrupt_simulator so IOWorkLoop drains a
        // delivered hardware interrupt before the 100 ms watch timer checks for loss (#1026).
        if (!pci_interrupt || work_loop->addEventSource(pci_interrupt) != kIOReturnSuccess) {
            LOG("Could not establish PCI UART interrupt");
            goto exit;
        }
        // UA00 and TRP0 share this level pin. Leave our vector enabled while
        // registered, including when the UART is disconnected or in D3.
        pci_interrupt->enable();
        int interrupt_type = -1;
        if (device.pci_device->getInterruptType(0, &interrupt_type) == kIOReturnSuccess)
            setProperty("UARTInterruptType", static_cast<UInt64>(interrupt_type), 32);
    }

    interrupt_simulator = IOTimerEventSource::timerEventSource(this, OSMemberFunctionCast(IOTimerEventSource::Action, this, &VoodooUARTController::simulateInterrupt));
    if (!interrupt_simulator) {
        LOG("Could not create timer event!");
        goto exit;
    }
    if (work_loop->addEventSource(interrupt_simulator) != kIOReturnSuccess) goto exit;

    PMinit();
    device.pci_device->joinPMtree(this);
    registerPowerDriver(this, myIOPMPowerStates, kIOPMNumberPowerStates);
    
    if (device.device_id == 0xa825) {
        // Hold D0 ourselves: the registration clamp is one-shot, and until the
        // hub joins (or whenever it leaves) no child desire would keep the UART
        // from being idled to D3 outside system sleep.
        changePowerStateTo(1);
        setProperty("BigSurfAwakeOnly", true);
        setProperty("BigSurfACPIResourceSource", "\\_SB.PC00.UA00");
    }
    registerService();
    return true;
exit:
    releaseResources();
    return false;
}

void VoodooUARTController::stop(IOService *provider) {
    IOLockLock(lifecycle_lock);
    request_lifetime.close();
    IOLockUnlock(lifecycle_lock);
    // The gate serializes IRQ callbacks and ring access. It remains alive until
    // every public request (including a sleeping transmitter) has returned.
    command_gate->runAction(OSMemberFunctionCast(IOCommandGate::Action, this,
        &VoodooUARTController::shutdownGated));
    PMstop();
    IOLockLock(lifecycle_lock);
    while (!request_lifetime.drained()) IOLockSleep(lifecycle_lock, &request_lifetime, THREAD_UNINT);
    IOLockUnlock(lifecycle_lock);
    releaseResources();
    super::stop(provider);
}

IOCommandGate* VoodooUARTController::beginRequest() {
    IOLockLock(lifecycle_lock);
    IOCommandGate* gate = command_gate;
    if (gate && request_lifetime.enter()) gate->retain();
    else gate = nullptr;
    IOLockUnlock(lifecycle_lock);
    return gate;
}

void VoodooUARTController::endRequest(IOCommandGate* gate) {
    gate->release();
    IOLockLock(lifecycle_lock);
    request_lifetime.leave();
    if (request_lifetime.drained()) IOLockWakeup(lifecycle_lock, &request_lifetime, false);
    IOLockUnlock(lifecycle_lock);
}

IOReturn VoodooUARTController::shutdownGated() {
    stopping = true;
    target = nullptr;
    handler = nullptr;
    if (standby.held) standbyGated(nullptr);
    if (!standby.held && device.state != UART_SLEEP) stopCommunication();
    setProperty("BigSurfStandbyTeardownReady", !standby.held);
    return kIOReturnSuccess;
}

inline UInt32 VoodooUARTController::readRegister(unsigned offset) {
    return registers ? *reinterpret_cast<const volatile UInt32 *>(registers + offset) : 0;
}

inline void VoodooUARTController::writeRegister(UInt32 value, unsigned offset) {
    if (registers) *reinterpret_cast<volatile UInt32 *>(registers + offset) = value;
}

void VoodooUARTController::releaseResources() {
    if (pci_interrupt) {
        pci_interrupt->disable();
        work_loop->removeEventSource(pci_interrupt);
        OSSafeReleaseNULL(pci_interrupt);
    }
    if (interrupt_simulator) {
        interrupt_simulator->cancelTimeout();
        interrupt_simulator->disable();
        work_loop->removeEventSource(interrupt_simulator);
        OSSafeReleaseNULL(interrupt_simulator);
    }
    if (bus.rx_buffer) {
        delete[] bus.rx_buffer;
        bus.rx_buffer = nullptr;
    }
    unmapMemory();
    if (device.pci_device->isOpen(this))
        device.pci_device->close(this);
    if (command_gate) {
        work_loop->removeEventSource(command_gate);
        OSSafeReleaseNULL(command_gate);
    }
    OSSafeReleaseNULL(work_loop);
    
    OSSafeReleaseNULL(device.pci_device);
}

// A sleeping standby caller borrows the UART gate with the same stop/drain
// lifetime as a transmit request. SAM closes admission before UA00 loses D0.
IOReturn VoodooUARTController::callPlatformFunction(const OSSymbol *name, bool wait,
        void *edge, void *b, void *c, void *d) {
    if (!name || !name->isEqualTo(bsp::StandbyPeerFunction))
        return super::callPlatformFunction(name, wait, edge, b, c, d);
    auto gate = beginRequest();
    if (!gate) return !edge && getProperty("BigSurfStandbyTeardownReady") == kOSBooleanTrue ?
        kIOReturnSuccess : kIOReturnNotReady;
    auto result = gate->runAction(OSMemberFunctionCast(IOCommandGate::Action, this,
        &VoodooUARTController::standbyGated), edge, b);
    endRequest(gate);
    return result;
}

IOReturn VoodooUARTController::standbyGated(void *edge, OSObject *client) {
    if (edge && (stopping || (target && target != client))) return kIOReturnNotReady;
    auto address = device.mmap ? device.mmap->getPhysicalAddress() : 0;
    auto bar = reinterpret_cast<volatile UInt32 *>(registers);
    auto write = [&](UInt32 value, unsigned offset) { bar[offset / 4] = value; };
    auto delay = [](unsigned ms) { IOSleep(ms); };
    if (edge) {
        if (!address && device.state != UART_SLEEP) return kIOReturnNotReady;
        bool ok = standby.enter(*device.pci_device, address, true,
            [&](unsigned offset) { return bar[offset / 4]; }, write, delay, [&]() {
                // SAM has closed request admission but retains its serdev
                // connection. Feed remaining bytes while holding the gate.
                bool drained = BigSurfUART::drainForStandby(
                    [&] { return transmit.pending(); }, [&] { transmitAndReceiveData(); },
                    [&] { return readRegister(DW_UART_LSR) & UART_LSR_TX_EMPTY; }, [] { IOSleep(1); });
                if (!drained || waitUntilNotBusy() != kIOReturnSuccess) return false;
                if (ready) stopCommunication();
                stopUARTClock();
                device.state = UART_SLEEP;
                return true;
            });
        setProperty("BigSurfStandbyEntryPMCSR", standby.pciState.pmcsr, 16);
        return ok ? kIOReturnSuccess : kIOReturnDeviceError;
    }
    if (!standby.held) return kIOReturnSuccess;
    standbyLeaving = true;
    bool hadImage = standby.saved;
    if (!standby.leave(*device.pci_device, address, write, delay)) return kIOReturnDeviceError;
    if (hadImage) {
        configurePort(true);
        device.state = UART_IDLE;
        setProperty("TypeCoverUARTPowerStage", "configure-complete");
    }
    unsigned long desired = pmOn && !localOff;
    if (!stopping) applyPortPower(&desired);
    if (!stopping && desired && (device.state == UART_SLEEP ||
        (target && !ready && prepareCommunication() != kIOReturnSuccess))) {
        // PCI is restored. A later native PM-on can retry port configuration.
        standby.held = true;
        return kIOReturnNotReady;
    }
    standbyLeaving = false;
    if (standby.pciState.pmcsrOffset)
        setProperty("BigSurfStandbyExitPMCSR", device.pci_device->configRead16(standby.pciState.pmcsrOffset), 16);
    // A native PM-on can complete this restore after platform retries expire.
    // Wake both a live hub's recovery worker and a replacement waiting on SSH.
    if (auto value = copyProperty("BigSurfStandbySAMOwner")) {
        if (auto fence = OSDynamicCast(IOConditionLock, value)) {
            fence->lock();
            fence->unlockWith(1);
        }
        value->release();
    }
    if (auto hub = OSDynamicCast(IOService, target))
        hub->message(StandbyTransportReady, this);
    return kIOReturnSuccess;
}

// Called on the sleeping SAM lifecycle thread for recovery or local control.
// Only native PM changes pmOn, including while the interval holds the UART.
IOReturn VoodooUARTController::requestLinkPower(bool on) {
    auto gate = beginRequest();
    if (!gate) return kIOReturnNotReady;
    IOReturn result = gate->runAction([](OSObject *owner, void *arg, void *, void *, void *) -> IOReturn {
        auto self = static_cast<VoodooUARTController *>(owner);
        unsigned long state = arg != nullptr;
        if (self->stopping || self->standby.held || (state && !self->pmOn)) return kIOReturnNotReady;
        self->localOff = !state;
        self->applyPortPower(&state);
        return state && self->device.state == UART_SLEEP ? kIOReturnNotReady : kIOReturnSuccess;
    }, reinterpret_cast<void *>(uintptr_t(on)));
    endRequest(gate);
    return result;
}

IOReturn VoodooUARTController::setPowerState(unsigned long whichState, IOService* whatDevice) {
    if (whatDevice != this)
        return kIOPMAckImplied;

    // ensure that we are not in the middle of a data transmission or interrupt
    IOCommandGate* gate = beginRequest();
    if (!gate) return kIOPMAckImplied;
    IOReturn result = gate->runAction(OSMemberFunctionCast(IOCommandGate::Action, this, &VoodooUARTController::setPowerStateGated), &whichState);
    endRequest(gate);
    return result;
}

IOReturn VoodooUARTController::setPowerStateGated(unsigned long *whichState) {
    pmOn = *whichState != kIOPMPowerOff;
    if (stopping) return kIOPMAckImplied;
    if (standby.held) {
        if (standbyLeaving && pmOn) standbyGated(nullptr);
        return kIOPMAckImplied;
    }
    unsigned long desired = pmOn && !localOff;
    return applyPortPower(&desired);
}

IOReturn VoodooUARTController::applyPortPower(unsigned long *whichState) {
    auto stage = [&](const char *value) {
        setProperty("TypeCoverUARTPowerStage", value);
        IOLog("BigSurf TypeCover UART power: %s\n", value);
    };
    if (*whichState == kIOPMPowerOff) {
        if (device.state != UART_SLEEP) {
            DBG_LOG("Prepare to sleep");
            device.state = UART_SLEEP;
            stage("communication-stop-begin");
            stopCommunication();
            stage("communication-stop-complete");
            stage("clock-stop-begin");
            stopUARTClock();
            stage("clock-stop-complete");
            stage("unmap-begin");
            unmapMemory();
            stage("unmap-complete");
            stage("pci-d3-begin");
            IOReturn saved = device.pci_device->saveDeviceState();
            pci_state_saved = saved == kIOReturnSuccess;
            setProperty("TypeCoverUARTPCISaveStatus", static_cast<UInt32>(saved), 32);
            device.pci_device->enablePCIPowerManagement(kPCIPMCSPowerStateD3);
            device.pci_device->configWrite16(0x80 + 0x4, device.pci_device->configRead16(0x80 + 0x4) | kPCIPMCSPowerStateD3);
            stage("pci-d3-complete");
            DBG_LOG("Going to sleep");
        }
    } else {
        if (device.state == UART_SLEEP) {
            stage("pci-d0-map-begin");
            if (initDevice() != kIOReturnSuccess) {
                LOG("Initialise device failed!");
                stage("pci-d0-map-failed");
                return kIOPMAckImplied; // Retain UART_SLEEP; never touch unmapped registers.
            }
            stage("pci-d0-map-complete");
            stage("configure-begin");
            configDevice();
            device.state = UART_IDLE;
            if (target)
                prepareCommunication();
            stage("configure-complete");
            DBG_LOG("Woke up");
        }
    }
    return kIOPMAckImplied;
}

IOReturn VoodooUARTController::requestConnect(OSObject *owner, MessageHandler _handler, UInt32 baud_rate, UInt8 data_bits, UInt8 stop_bits, UInt8 parity, bool flow_control) {
    VoodooUARTBus configuration = {};
    configuration.baud_rate = baud_rate;
    configuration.data_bits = data_bits;
    configuration.stop_bits = stop_bits;
    configuration.parity = parity;
    configuration.flow_control = flow_control;
    IOCommandGate* gate = beginRequest();
    if (!gate) return kIOReturnNotReady;
    IOReturn result = gate->runAction(OSMemberFunctionCast(IOCommandGate::Action, this,
        &VoodooUARTController::connectGated), owner, &_handler, &configuration);
    endRequest(gate);
    return result;
}

IOReturn VoodooUARTController::connectGated(OSObject *owner, MessageHandler *callback,
                                           VoodooUARTBus *configuration) {
    if (stopping || device.state == UART_SLEEP) return kIOReturnNotReady;
    if (device.device_id == 0xa825 &&
        !BigSurfUART::lunarConfiguration(configuration->baud_rate, configuration->data_bits,
            configuration->stop_bits, configuration->parity, configuration->flow_control))
        return kIOReturnUnsupported;
    if (target) return kIOReturnNoResources;
    if (!owner || !*callback) return kIOReturnBadArgument;
    bus.baud_rate = configuration->baud_rate;
    bus.data_bits = configuration->data_bits;
    bus.stop_bits = configuration->stop_bits;
    bus.parity = configuration->parity;
    bus.flow_control = configuration->flow_control;
    target = owner;
    handler = *callback;
    IOReturn result = prepareCommunication();
    snapshotRegisters(diagnostic_snapshots ? "reconnect" : "boot-connect");
    if (result != kIOReturnSuccess) {
        stopCommunication();
        target = nullptr;
        handler = nullptr;
    }
    return result;
}

void VoodooUARTController::requestDisconnect(OSObject *owner) {
    IOCommandGate* gate = beginRequest();
    if (!gate) return;
    gate->runAction(OSMemberFunctionCast(IOCommandGate::Action, this,
        &VoodooUARTController::disconnectGated), owner);
    endRequest(gate);
}

// Reads the shared-pin multiplexor (IOSharedInterruptController, kernel 25G241
// dSYM) and parent IO-APIC controller (AppleAPIC.kext 1.7, 25G241) for UA00's
// registered source 0. Runs on the workloop gate only during diagnostic
// snapshots, never on the interrupt or FIFO path (#1026).
void VoodooUARTController::captureInterruptLine(BigSurfUART::SharedPinState &out) {
    if (!pci_interrupt || !device.pci_device) return;
    IOInterruptSource *nub_sources = device.pci_device->_interruptSources;
    if (!nub_sources) return;
    IOInterruptController *leaf = nub_sources[0].interruptController;
    OSData *leaf_data = nub_sources[0].vectorData;
    if (!leaf || !leaf_data || leaf_data->getLength() < sizeof(IOInterruptVectorNumber)) return;

    IOInterruptController *apic = leaf;
    OSData *apic_data = leaf_data;
    if (IOSharedInterruptController *shared = OSDynamicCast(IOSharedInterruptController, leaf)) {
        // Offsets verified in kernel 25G241 dSYM (IOInterruptController +0x88/+0x90,
        // IOSharedInterruptController +0xa0..+0xb8, size 0xc8).
        IOSimpleLock *shared_lock = readAt<IOSimpleLock *>(shared, 0x90);
        IOInterruptVector *shared_vectors = readAt<IOInterruptVector *>(shared, 0x88);
        IOService *shared_provider = readAt<IOService *>(shared, 0xa0);
        if (shared->getMetaClass()->getClassSize() == sizeof(IOSharedInterruptController) &&
            shared_provider == shared && shared_lock && shared_vectors) {
            PortGuard guard(shared_lock);
            BigSurfUART::SharedControllerProbe probe {};
            probe.class_size = shared->getMetaClass()->getClassSize();
            probe.self_ptr = reinterpret_cast<uintptr_t>(shared);
            probe.provider_ptr = reinterpret_cast<uintptr_t>(shared_provider);
            probe.vectors_ptr = reinterpret_cast<uintptr_t>(shared_vectors);
            probe.lock_ptr = reinterpret_cast<uintptr_t>(shared_lock);
            probe.num_vectors = readAt<int32_t>(shared, 0xa8);
            probe.vectors_registered = readAt<int32_t>(shared, 0xac);
            probe.vectors_enabled = readAt<int32_t>(shared, 0xb0);
            if (BigSurfUART::validSharedControllerProbe(probe)) {
                out.shared_present = true;
                out.shared_vectors_registered = probe.vectors_registered;
                out.shared_vectors_enabled = probe.vectors_enabled;
                out.shared_controller_disabled = readAt<int32_t>(shared, 0xb4);
                out.shared_source_level = readAt<uint8_t>(shared, 0xb8) != 0;
                const IOInterruptVectorNumber self_slot =
                    *reinterpret_cast<const IOInterruptVectorNumber *>(leaf_data->getBytesNoCopy());
                for (int32_t i = 0; i < probe.num_vectors; ++i) {
                    const IOInterruptVector &v = shared_vectors[i];
                    if (!v.interruptRegistered) continue;
                    if (v.nub == device.pci_device || i == self_slot) {
                        out.shared_self_disabled_soft = v.interruptDisabledSoft != 0;
                        out.shared_self_active = v.interruptActive != 0;
                    } else {
                        ++out.shared_peer_count;
                        if (v.interruptDisabledSoft) ++out.shared_peer_disabled_soft;
                        if (v.interruptActive) ++out.shared_peer_active;
                    }
                }
            }
        }
        IOInterruptSource *parent_sources = shared->_interruptSources;
        if (!parent_sources) return;
        apic = parent_sources[0].interruptController;
        apic_data = parent_sources[0].vectorData;
    }

    if (!apic || !apic_data || apic_data->getLength() < sizeof(IOInterruptVectorNumber)) return;
    const uint8_t *spec = static_cast<const uint8_t *>(apic_data->getBytesNoCopy());
    memcpy(&out.ioapic_pin, spec, sizeof(int32_t));
    if (apic_data->getLength() >= 8) memcpy(&out.ioapic_specifier_flags, spec + 4, sizeof(uint32_t));
    if (!apic->metaCast("AppleAPICInterruptController")) return;

    // Offsets verified in AppleAPIC.kext 1.7 (5625BF8C-71D7-3F05-976A-55EBB4078135,
    // 25G241): +0x88 vectors, +0xb0 IOMemoryMap*, +0xb8 fAPICBase, +0xc0 fAPICLock,
    // +0xc8 fVectorBase, +0xd0 fVectorTable, +0xd8 fMappedVectorTable, +0xe0
    // fVectorCount, +0xf0 ~vectors canary, classSize 0xf8.
    BigSurfUART::AppleAPICProbe probe {};
    probe.class_size = apic->getMetaClass()->getClassSize();
    probe.pin = out.ioapic_pin;
    if (probe.class_size != 0xf8) return;
    if (!readRegistryInt32(apic, "Base Vector Number", probe.prop_base_vector) ||
        !readRegistryInt32(apic, "Vector Count", probe.prop_vector_count))
        return;

    IOInterruptVector *apic_vectors = readAt<IOInterruptVector *>(apic, 0x88);
    IOMemoryMap *apic_mmap = readAt<IOMemoryMap *>(apic, 0xb0);
    const IOVirtualAddress apic_base = readAt<IOVirtualAddress>(apic, 0xb8);
    IOSimpleLock *apic_lock = readAt<IOSimpleLock *>(apic, 0xc0);
    const uint64_t *logical_table = readAt<const uint64_t *>(apic, 0xd0);
    const uint64_t *mapped_table = readAt<const uint64_t *>(apic, 0xd8);
    probe.vectors_ptr = reinterpret_cast<uintptr_t>(apic_vectors);
    probe.vectors_guard = readAt<uintptr_t>(apic, 0xf0);
    probe.mmap_ptr = reinterpret_cast<uintptr_t>(apic_mmap);
    probe.apic_base = static_cast<uintptr_t>(apic_base);
    probe.apic_lock = reinterpret_cast<uintptr_t>(apic_lock);
    probe.logical_table = reinterpret_cast<uintptr_t>(logical_table);
    probe.mapped_table = reinterpret_cast<uintptr_t>(mapped_table);
    probe.field_base_vector = readAt<int32_t>(apic, 0xc8);
    probe.field_vector_count = readAt<int32_t>(apic, 0xe0);
    if (!BigSurfUART::validAppleAPICHeader(probe)) return;

    probe.mmap_vaddr = static_cast<uintptr_t>(apic_mmap->getVirtualAddress());
    probe.mmap_length = apic_mmap->getLength();
    if (!BigSurfUART::validAppleAPICMap(probe)) return;

    const IOInterruptVector &vec = apic_vectors[out.ioapic_pin];
    out.apic_valid = true;
    out.apic_base_vector = probe.field_base_vector;
    out.apic_vector_count = probe.field_vector_count;
    out.apic_vector_active = vec.interruptActive != 0;
    out.apic_vector_disabled_soft = vec.interruptDisabledSoft != 0;
    out.apic_vector_disabled_hard = vec.interruptDisabledHard != 0;
    out.apic_vector_registered = vec.interruptRegistered != 0;
    {
        // Hold AppleAPICInterruptController's spinlock with local CPU interrupts
        // disabled, matching writeVectorEntry/enableVector/disableVectorHard/
        // handleInterrupt so IOREGSEL (+0x00) and IOWIN (+0x10) stay atomic.
        PortGuard guard(apic_lock);
        out.apic_logical_entry = logical_table[out.ioapic_pin];
        out.apic_mapped_entry = mapped_table[out.ioapic_pin];
        IOAPICMMIOWindow window {reinterpret_cast<volatile uint32_t *>(apic_base)};
        out.ioapic = BigSurfUART::readIOAPICRedirection(window, static_cast<uint32_t>(out.ioapic_pin));
    }
}

OSDictionary *VoodooUARTController::captureRegisterSnapshot(BigSurfUART::SharedPinState *pin_out) {
    // Diagnostics for connect/disconnect, stalls, and lost-interrupt transitions.
    // Reads only status/control registers here (never RX/IIR, since reading IIR
    // acknowledges THRE); UCV is a fixed version, all-ones means no decode.
    OSDictionary *d = OSDictionary::withCapacity(64);
    if (!d) return nullptr;
    auto put = [&](const char *k, UInt64 v) { if (OSNumber *n = OSNumber::withNumber(v, 64)) { d->setObject(k, n); n->release(); } };
    put("Sequence", ++diagnostic_snapshots);
    put("Mapped", device.mmap != nullptr);
    put("Ready", ready);
    put("State", device.state);
    UInt64 claims, claim_ns;
    UInt32 last_iir, pending_iir, hardware_ier = 0;
    {
        PortGuard guard(port_lock);
        claims = interrupt_claims;
        claim_ns = last_claim_ns;
        last_iir = last_claim_iir;
        pending_iir = shared_interrupt.pendingIir();
        if (device.mmap && device.state != UART_SLEEP) hardware_ier = readRegister(DW_UART_IER);
    }
    put("InterruptClaims", claims); put("LastClaimNs", claim_ns);
    put("LastClaimIIR", last_iir); put("PendingIIR", pending_iir);
    if (device.mmap && device.state != UART_SLEEP) {
        put("UCV", readRegister(DW_UART_UCV)); put("CPR", readRegister(DW_UART_CPR));
        const UInt32 lsr = readRegister(DW_UART_LSR); // LSR read clears its error bits: count them
        if (lsr & UART_LSR_BRK_ERROR_BITS) ++receive_errors;
        if (lsr & UART_LSR_OVERRUN_ERR) ++overruns;
        put("LSR", lsr); put("MSR", readRegister(DW_UART_MSR));
        put("USR", readRegister(DW_UART_USR)); put("MCR", readRegister(DW_UART_MCR));
        put("LCR", readRegister(DW_UART_LCR)); put("IER", hardware_ier);
        put("Clock", readRegister(LPSS_PRIV + LPSS_UART_CLK)); put("Resets", readRegister(LPSS_PRIV + LPSS_PRIV_RESETS));
        put("TFL", readRegister(dwUARTTFL)); put("RFL", readRegister(dwUARTRFL));
        put("ActiveLTR", readRegister(LPSS_PRIV + lpssActiveLTR)); put("IdleLTR", readRegister(LPSS_PRIV + lpssIdleLTR));
    }
    put("IERShadow", ier); put("MCRShadow", mcr);
    put("TransmitQueued", transmit.size()); put("TransmitBacklogNs", transmit.age(uptimeNs()));
    put("ReceiveRing", receive_ring.size()); put("TransmitRequests", transmit_requests);
    put("PMCSR", device.pci_device ? device.pci_device->configRead16(0x84) : 0xffff);
    put("Command", device.pci_device ? device.pci_device->configRead16(0x04) : 0xffff);
    put("BAR0", device.pci_device ? device.pci_device->configRead32(0x10) : 0xffffffff);
    put("ReceivedBytes", received_bytes); put("TransmittedBytes", transmitted_bytes);
    put("Interrupts", serviced_interrupts);

    BigSurfUART::SharedPinState pin {};
    pin.pending_iir = pending_iir;
    pin.uart_ier = hardware_ier;
    captureInterruptLine(pin);
    put("SharedPresent", pin.shared_present);
    if (pin.shared_present) {
        put("SharedVectorsRegistered", static_cast<UInt64>(pin.shared_vectors_registered));
        put("SharedVectorsEnabled", static_cast<UInt64>(pin.shared_vectors_enabled));
        put("SharedControllerDisabled", static_cast<UInt64>(pin.shared_controller_disabled));
        put("SharedSourceLevel", pin.shared_source_level);
        put("SharedSelfDisabledSoft", pin.shared_self_disabled_soft);
        put("SharedSelfActive", pin.shared_self_active);
        put("SharedPeerCount", pin.shared_peer_count);
        put("SharedPeerDisabledSoft", pin.shared_peer_disabled_soft);
        put("SharedPeerActive", pin.shared_peer_active);
    }
    if (pin.ioapic_pin >= 0) {
        put("IOAPICPin", static_cast<UInt64>(pin.ioapic_pin));
        put("IOAPICSpecifierFlags", pin.ioapic_specifier_flags);
    }
    put("APICValid", pin.apic_valid);
    if (pin.apic_valid) {
        put("APICBaseVector", static_cast<UInt64>(pin.apic_base_vector));
        put("APICVectorCount", static_cast<UInt64>(pin.apic_vector_count));
        put("APICVectorActive", pin.apic_vector_active);
        put("APICVectorDisabledSoft", pin.apic_vector_disabled_soft);
        put("APICVectorDisabledHard", pin.apic_vector_disabled_hard);
        put("APICVectorRegistered", pin.apic_vector_registered);
        put("APICLogicalEntry", pin.apic_logical_entry);
        put("APICMappedEntry", pin.apic_mapped_entry);
        put("IOAPICRedirEntry", pin.ioapic.entry());
        put("IOAPICRedirLow", pin.ioapic.low);
        put("IOAPICRedirHigh", pin.ioapic.high);
        put("IOAPICMasked", pin.ioapic.masked());
        put("IOAPICTriggerLevel", pin.ioapic.levelTriggered());
        put("IOAPICRemoteIRR", pin.ioapic.remoteIRR());
        put("IOAPICActiveLow", pin.ioapic.activeLow());
        put("IOAPICDeliveryStatus", pin.ioapic.deliveryPending());
        put("IOAPICDeliveryMode", pin.ioapic.deliveryMode());
        put("IOAPICVector", pin.ioapic.vector());
        put("IOAPICRemapped", pin.ioapic.remapped());
        put("IOAPICDestination", pin.ioapic.destination());
        put("IOAPICRemapIndex", pin.ioapic.remapIndex());
    }
    if (pin_out) *pin_out = pin;
    return d;
}

void VoodooUARTController::publishDiagnosticSnapshot(const char *tag, OSDictionary *snapshot) {
    if (!snapshot) return;
    char key[64];
    snprintf(key, sizeof(key), "TypeCoverUARTDiag-%s", tag);
    setProperty(key, snapshot);
    snapshot->release();
}

void VoodooUARTController::snapshotRegisters(const char *tag) {
    publishDiagnosticSnapshot(tag, captureRegisterSnapshot());
}

IOReturn VoodooUARTController::disconnectGated(OSObject *owner) {
    if (target == owner) {
        target = nullptr;
        handler = nullptr;
        if (ready && device.state != UART_SLEEP) {
            snapshotRegisters("disconnect");
            stopCommunication();
        }
    }
    return kIOReturnSuccess;
}

IOReturn VoodooUARTController::prepareCommunication() {
    if (ready)
        return kIOReturnStillOpen;
    
    UInt16 divisor = 1;
    UInt32 lcr = 0;
    if (bus.data_bits >= UART_DATABITS_9) {
        LOG("unsupported data bits 9!");
        return kIOReturnUnsupported;
    }
    if (bus.stop_bits == UART_STOPBITS_1_5 && bus.data_bits != UART_DATABITS_5) {
        LOG("unsupported stop bits 1.5 when data bits is not 5!");
        return kIOReturnUnsupported;
    }
    if (bus.stop_bits == UART_STOPBITS_NONE) {
        LOG("unsupported stop bits 0!");
        return kIOReturnUnsupported;
    }
    lcr |= bus.data_bits;
    if (bus.stop_bits == UART_STOPBITS_1_5 || bus.stop_bits == UART_STOPBITS_2)
        lcr |= UART_LCR_STOP;
    if (bus.parity != UART_PARITY_NONE) {
        lcr |= UART_LCR_PARITY;
        if (bus.parity == UART_PARITY_EVEN)
            lcr |= UART_LCR_EPAR;
        else if (bus.parity != UART_PARITY_ODD) {
            LOG("unsupported parity type %d!", bus.parity);
            return kIOReturnUnsupported;
        }
    }
    
    if (waitUntilNotBusy() != kIOReturnSuccess)
        return kIOReturnBusy;
    writeRegister(UART_LCR_DLAB, DW_UART_LCR);
    writeRegister((divisor>>8) & 0xFF, DW_UART_DLH);
    writeRegister(divisor & 0xFF, DW_UART_DLL);
    writeRegister(lcr, DW_UART_LCR);
    
    // Enable the FIFO with Linux's triggers (UARTTransport.hpp fifoControl).
    // The old hex fields (0x10<<6, 0x11<<4) wrote RX 1 char, TX 2 chars.
    fcr = UART_FCR_ENABLE_FIFO | UART_FCR_R_TRIG_HALF | UART_FCR_T_TRIG_EMPTY;
    static_assert((UART_FCR_ENABLE_FIFO | UART_FCR_R_TRIG_HALF | UART_FCR_T_TRIG_EMPTY) == BigSurfUART::fifoControl,
                  "FCR: enable, RX trigger 1/2 (bits 7:6 = 10), TX trigger empty (bits 5:4 = 00)");
    static_assert(UART_FCR_R_TRIG_TWO_LESS == 0xc0 && UART_FCR_T_TRIG_HALF == 0x30, "FCR trigger fields are two bits");
    writeRegister(fcr, DW_UART_FCR);
    
    if (bus.flow_control) {
        mcr |= UART_MCR_RTS | UART_MCR_AFC;
        writeRegister(mcr, DW_UART_MCR);
        for (int tries=0; tries < 100; tries++) {   // 10ms in total
            if (readRegister(DW_UART_MSR) & UART_MSR_CTS) {
                DBG_LOG("Received Clear To Send signal!");
                ready = true;
                break;
            }
            IODelay(100);
        }
        if (!ready) {
            LOG("Warning! Timeout waiting for UART to be ready!");
            return kIOReturnAborted;
        }
    } else
        ready = true;
    
    UInt64 initial_claims = 0;
    {
        PortGuard guard(port_lock);
        if (pci_interrupt) shared_interrupt.start();
        initial_claims = interrupt_claims;
        UInt32 mask = UART_IER_ENABLE_RX_AVAIL_INT | UART_IER_ENABLE_ERR_INT;
        if (bus.flow_control) mask |= UART_IER_ENABLE_MODEM_STA_INT;
        ier |= mask;
        writeRegister(ier, DW_UART_IER);
    }
    
    // Surface Pro 6 quirk, wait for UART to sync
    if (device.device_id == 0x9d27)
        IOSleep(50);
    
    if (pci_interrupt) {
        // #1020: watch for a pin interrupt that stops arriving.
        interrupt_watch.reset(serviced_interrupts, initial_claims);
        interrupt_simulator->enable();
        interrupt_simulator->setTimeoutMS(BigSurfUART::InterruptWatch::watchPeriodMs);
    } else {
        interrupt_simulator->enable();
        interrupt_simulator->setTimeoutMS(UART_IDLE);
    }
    
    return kIOReturnSuccess;
}

void VoodooUARTController::stopCommunication() {
    {
        PortGuard guard(port_lock);
        shared_interrupt.stop();
        ier = 0;
        writeRegister(0, DW_UART_IER);
        if (pci_interrupt) readRegister(DW_UART_IER);
    }
    transmit.clear();
    bus.tx_buffer = nullptr;
    bus.tx_buffer_len = 0;
    command_gate->commandWakeup(&transmit); // a writer waiting for room returns aborted
    receive_ring.clear();
    interrupt_simulator->cancelTimeout();
    interrupt_simulator->disable();
    
    // Clear the interrupt registers.
    readRegister(DW_UART_LSR);
    readRegister(DW_UART_RX);
    readRegister(DW_UART_IIR);
    readRegister(DW_UART_MSR);
    
    writeRegister(fcr | UART_FCR_CLEAR_RX_FIFO | UART_FCR_CLEAR_TX_FIFO, DW_UART_FCR);
    writeRegister(0, DW_UART_FCR);
    
    writeRegister(0, DW_UART_MCR);
    
    fcr = 0;
    mcr = UART_MCR_OUT2; // Register cleared above; the next connect starts from the configDevice value.
    
    // prepareCommunication programs the divisor when the port next opens.
    
    ready = false;
}

IOReturn VoodooUARTController::waitUntilNotBusy() {
    int timeout = UART_TIMEOUT, firstDelay = 100;

    while (readRegister(DW_UART_USR) & UART_USR_BUSY) {
        if (timeout <= 0) {
            LOG("Warning: Timeout waiting for UART not to be busy");
            return kIOReturnBusy;
        }
        timeout--;
        if (firstDelay-- >= 0)
            IODelay(100);   // 0.1 ms
        else
            IOSleep(5);     // 5ms
    }
    return kIOReturnSuccess;
}

IOReturn VoodooUARTController::transmitData(UInt8 *buffer, UInt16 length) {
    IOCommandGate* gate = beginRequest();
    if (!gate) return kIOReturnNotReady;
    IOReturn result = gate->runAction(transmit_action, buffer, &length);
    endRequest(gate);
    return result;
}

IOReturn VoodooUARTController::transmitDataGated(UInt8* buffer, UInt16* length) {
    if (stopping || !ready) return kIOReturnNotReady;
    if (!buffer || !*length || *length > BigSurfUART::transmitCapacity) return kIOReturnBadArgument;
    // A writer already waiting for room goes first: frames keep their order.
    if (transmitter_busy) return kIOReturnBusy;
    ++transmit_requests;
    if (!(readRegister(DW_UART_MSR) & UART_MSR_CTS)) ++transmit_cts_low;
    if (transmit.space() < *length) {
        // Linux ssh_ptl_tx_packet: wait for the port to take the frame, at most
        // SSH_PTL_TX_TIMEOUT. The bytes already queued stay queued.
        AbsoluteTime interval, deadline;
        nanoseconds_to_absolutetime(BigSurfUART::transmitRoomTimeoutNs, &interval);
        clock_absolutetime_interval_to_deadline(interval, &deadline);
        transmitter_busy = true;
        IOReturn sleep = THREAD_AWAKENED;
        while (ready && !stopping && transmit.space() < *length && sleep == THREAD_AWAKENED)
            sleep = command_gate->commandSleep(&transmit, deadline, THREAD_INTERRUPTIBLE);
        transmitter_busy = false;
        if (stopping || !ready) return kIOReturnAborted;
        if (transmit.space() < *length) {
            if (sleep != THREAD_TIMED_OUT) return kIOReturnAborted;
            ++transmit_timeouts;
            if (!(readRegister(DW_UART_MSR) & UART_MSR_CTS)) ++transmit_timeouts_cts_low;
            last_transmit_timeout_ns = uptimeNs();
            snapshotRegisters("transmit-timeout");
            return kIOReturnTimeout;
        }
    }
    const uint64_t now = uptimeNs();
    transmit.queue(buffer, *length, now);
    // Prime TX synchronously: a level interrupt is not guaranteed before the first byte.
    const UInt64 received_before = received_bytes;
    transmitAndReceiveData();
    received_on_transmit += received_bytes - received_before;
    // Bytes held for 100 ms (CTS, a lost THRE, the clock): record the controller once.
    if (transmit.lateBacklog(now)) snapshotRegisters("transmit-stall");
    if (!pci_interrupt) interrupt_simulator->setTimeoutUS(1);
    return kIOReturnSuccess;
}

bool VoodooUARTController::serializeProperties(OSSerialize *s) const {
    // The receive path only increments these; reading them here costs it nothing.
    VoodooUARTController *self = const_cast<VoodooUARTController *>(this);
    const char *keys[] = {"UARTServicedInterrupts", "UARTReceivedBytes", "UARTTransmittedBytes",
                          "UARTReceiveErrors", "UARTReceiveDrops", "UARTRxTimeoutInterrupts",
                          "UARTStuckRxTimeouts", "UARTBusyDetects", "UARTOverruns", "UARTReceivedOnTransmit",
                          "UARTDrainMaxBytes", "UARTTransmitCTSLow", "UARTTransmitTimeouts",
                          "UARTTransmitTimeoutsCTSLow", "UARTLastTransmitTimeoutNs", "UARTTransmitRequests",
                          "UARTTransmitInterruptFills", "UARTTransmitQueueHigh", "UARTTransmitQueued",
                          "UARTTransmitBacklogMaxUs", "UARTTransmitBacklogLate", "UARTTransmitBacklogLastLateNs",
                          "UARTLostInterrupts", "UARTLastLostInterruptNs", "UARTInterruptPolling",
                          "UARTLastLostIOAPICEntry", "UARTLastLostIIR"};
    const UInt64 values[] = {serviced_interrupts, received_bytes, transmitted_bytes, receive_errors, receive_drops,
                             rx_timeout_interrupts, stuck_rx_timeouts, busy_detects, overruns, received_on_transmit,
                             drain_max, transmit_cts_low, transmit_timeouts, transmit_timeouts_cts_low,
                             last_transmit_timeout_ns, transmit_requests, transmit_interrupt_fills, transmit.high,
                             transmit.size(), transmit.backlog.max_ns / 1000, transmit.backlog.late,
                             transmit.backlog.last_late_ns, interrupt_watch.lost, interrupt_watch.last_lost_ns,
                             interrupt_watch.polling(), last_lost_ioapic_entry, last_lost_iir};
    for (unsigned i = 0; i < sizeof(values) / sizeof(values[0]); ++i) self->setProperty(keys[i], values[i], 64);
    return super::serializeProperties(s);
}

bool VoodooUARTController::filterInterrupt(IOFilterInterruptEventSource* source) {
    bool captured;
    {
        PortGuard guard(port_lock);
        TransmitPort port {this};
        captured = shared_interrupt.capture(port);
        if (captured) {
            ++interrupt_claims;
            last_claim_iir = shared_interrupt.pendingIir();
            last_claim_ns = uptimeNs();
        }
    }
    // signalInterrupt schedules only the gated action. Returning false keeps
    // XNU from disabling the shared vector on behalf of the UART.
    if (captured) source->signalInterrupt();
    return false;
}

void VoodooUARTController::serviceInterrupt(IOInterruptEventSource*, int) {
    transmitAndReceiveData(true);
}

void VoodooUARTController::transmitAndReceiveData(bool interrupt_only, UInt32 *observed_iir) {
    if (!ready || !device.mmap) return;
    const size_t queued_before = transmit.size();
    TransmitPort port {this};
    UInt32 old_ier, next_ier, iir;
    bool captured;
    {
        PortGuard guard(port_lock);
        captured = shared_interrupt.pending();
        if (interrupt_only && !captured) return;
        old_ier = ier;
        iir = shared_interrupt.begin(port);
    }
    if (observed_iir) *observed_iir = iir;
    next_ier = old_ier;
    if (transmit.pending()) next_ier |= UART_IER_ENABLE_TX_EMPTY_INT | UART_IER_ENABLE_THRE_INT_MODE;
    const UInt64 transmitted_before = transmitted_bytes;
    serviceFifos(iir, next_ier);
    if (captured) {
        ++serviced_interrupts;
        if (transmitted_bytes != transmitted_before) ++transmit_interrupt_fills;
    }
    {
        PortGuard guard(port_lock);
        ier = next_ier;
        shared_interrupt.complete(port, old_ier, ier);
    }
    if (transmitter_busy && transmit.size() != queued_before) command_gate->commandWakeup(&transmit);
    // Preserve BigSurface's existing <=64-byte callback contract. Callback bytes
    // are borrowed until return; the SAM consumer copies them into its own queue.
    while (ready && handler && receive_ring.size()) {
        UInt16 length = static_cast<UInt16>(receive_ring.read(bus.rx_buffer, 64));
        handler(target, this, bus.rx_buffer, length);
    }
    if (published_receive_errors != receive_errors) {
        published_receive_errors = receive_errors;
        setProperty("UARTReceiveErrors", receive_errors, 64);
    }
    if (published_receive_drops != receive_drops) {
        published_receive_drops = receive_drops;
        setProperty("UARTReceiveDrops", receive_drops, 64);
    }
}

void VoodooUARTController::serviceFifos(UInt32 iir, UInt32 &next_ier) {
    TransmitPort port {this};
    bool entry_lsr_checked = false;
    // 8250_dw.c dw8250_handle_irq: clear a busy detect through USR, and do a
    // dummy RX read for an RX timeout without data, which else never clears.
    if (BigSurfUART::busyDetect(iir)) {
        readRegister(DW_UART_USR);
        ++busy_detects;
    } else if ((iir & UART_IIR_INT_MASK) == UART_IIR_CHAR_TIMEOUT_INT) {
        ++rx_timeout_interrupts;
        UInt32 lsr = readRegister(DW_UART_LSR);
        entry_lsr_checked = true;
        if (lsr & UART_LSR_BRK_ERROR_BITS) ++receive_errors;
        if (lsr & UART_LSR_OVERRUN_ERR) ++overruns;
        BigSurfUART::clearStuckRxFifoError(port, iir, lsr, static_cast<uint8_t>(fcr));
        if (BigSurfUART::rxTimeoutWithoutData(iir, lsr)) {
            readRegister(DW_UART_RX);
            ++stuck_rx_timeouts;
        }
    }
    // Bounded hardware work. Level IRQ reasserts if data remains after the budget.
    unsigned int drained = 0;
    for (; drained < 2048; ++drained) {
        UInt32 lsr = readRegister(DW_UART_LSR);
        if (lsr & UART_LSR_BRK_ERROR_BITS) ++receive_errors;
        if (lsr & UART_LSR_OVERRUN_ERR) ++overruns;
        if (!entry_lsr_checked) {
            entry_lsr_checked = true;
            BigSurfUART::clearStuckRxFifoError(port, iir, lsr, static_cast<uint8_t>(fcr));
        }
        if (!(lsr & UART_LSR_DATA_READY)) {
            break;
        }
        if (!receive_ring.push(static_cast<UInt8>(readRegister(DW_UART_RX))))
            ++receive_drops;
        ++received_bytes;
    }
    if (drained > drain_max) drain_max = drained;
    if (receive_ring.size() || transmit.pending()) {
        device.state = UART_ACTIVE;
        clock_get_uptime(&last_activate_time);
    }
    // 8250_port.c serial8250_tx_chars: move queued bytes into the FIFO; the
    // THRE interrupt stays on until the queue and the FIFO are empty.
    if (transmit.fill(port, transmit.pending() ? uptimeNs() : 0))
        next_ier &= ~(UART_IER_ENABLE_TX_EMPTY_INT | UART_IER_ENABLE_THRE_INT_MODE);
    readRegister(DW_UART_MSR);
    readRegister(DW_UART_USR); // acknowledge DW busy-detect status
}

void VoodooUARTController::simulateInterrupt(IOTimerEventSource* timer) {
    if (device.state == UART_SLEEP || !ready)
        return;
    OSDictionary *lost_diag = nullptr;
    BigSurfUART::SharedPinState lost_pin {};
    if (pci_interrupt) {
        // #1020/#1026: with a pin interrupt this timer is the interrupt watch.
        // Snapshot the untouched UART, IOSharedInterruptController, and IO-APIC
        // pin-16 state at the 0->1 polling transition before recovery touches
        // IER or the FIFOs, then attach the single IIR read from SharedInterrupt::begin.
        TransmitPort port {this};
        bool claim_pending;
        UInt64 claims;
        {
            PortGuard guard(port_lock);
            claim_pending = shared_interrupt.pending();
            claims = interrupt_claims;
        }
        const bool was_polling = interrupt_watch.polling();
        if (!interrupt_watch.tick(port, transmit.pending(), serviced_interrupts, uptimeNs(),
                                  claim_pending, claims)) {
            interrupt_simulator->setTimeoutMS(BigSurfUART::InterruptWatch::watchPeriodMs);
            return;
        }
        if (!was_polling) lost_diag = captureRegisterSnapshot(&lost_pin);
    }
    
    UInt32 observed_iir = 1;
    transmitAndReceiveData(false, lost_diag ? &observed_iir : nullptr);
    if (lost_diag) {
        lost_pin.uart_iir = observed_iir;
        last_lost_iir = observed_iir;
        if (lost_pin.apic_valid) last_lost_ioapic_entry = lost_pin.ioapic.entry();
        if (OSNumber *n = OSNumber::withNumber(observed_iir, 64)) {
            lost_diag->setObject("IIR", n);
            n->release();
        }
        const UInt64 site = static_cast<UInt64>(BigSurfUART::classifyPinLoss(lost_pin));
        if (OSNumber *n = OSNumber::withNumber(site, 64)) {
            lost_diag->setObject("LossSite", n);
            n->release();
        }
        publishDiagnosticSnapshot("interrupt-lost", lost_diag);
    }
    
    if (device.state == UART_LONG_IDLE) {
        interrupt_simulator->setTimeoutMS(UART_LONG_IDLE_TIMEOUT);
        return;
    }
    AbsoluteTime    cur_time;
    UInt64 nsecs;
    clock_get_uptime(&cur_time);
    SUB_ABSOLUTETIME(&cur_time, &last_activate_time);
    absolutetime_to_nanoseconds(cur_time, &nsecs);
    if (device.state == UART_ACTIVE) {
        if (nsecs < 100000000) // < 100ms
            interrupt_simulator->setTimeoutMS(UART_ACTIVE_TIMEOUT);
        else
            device.state=UART_IDLE;
    }
    if (device.state == UART_IDLE) {
        if (nsecs < 1000000000) // < 1s
            interrupt_simulator->setTimeoutMS(UART_IDLE_TIMEOUT);
        else {
            device.state=UART_LONG_IDLE;
            interrupt_simulator->setTimeoutMS(UART_LONG_IDLE_TIMEOUT);
        }
    }
}
