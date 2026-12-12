//
//  VoodooUARTController.hpp
//  BigSurface
//
//  Created by Xavier on 2021/9/23.
//  Copyright © 2021 Xia Shangning. All rights reserved.
//
/* Implements an Intel LPSS Designware UART Controller
 * type 16550A (8250)
 *
 * This is the base class from which all implementations of a physical
 * Intel LPSS Designware UART Controller should inherit from.
 * The members of this class are responsible for low-level interfacing with the physical hardware.
 * The code is based on Linux 8250_dw.c
 */

#ifndef VoodooUARTController_hpp
#define VoodooUARTController_hpp

#include <IOKit/IOCommandGate.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOFilterInterruptEventSource.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMessage.h>
#include <IOKit/pci/IOPCIDevice.h>

#include "../ACPIParser/VoodooACPIResourcesParser.hpp"
#include "../helpers.hpp"
#include "UARTTransport.hpp"
#include "../../../../LPSS/StandbyContext.hpp"

enum UART_State {
    UART_SLEEP=0,
    UART_LONG_IDLE,
    UART_IDLE,
    UART_ACTIVE
};

struct VoodooUARTPhysicalDevice {
    UART_State state;
    const char* name;
    UInt16 device_id;
    IOPCIDevice* pci_device;
    IOMemoryMap* mmap;
};

struct VoodooUARTBus {
    bool command_error;
    UInt32 baud_rate;
    UInt8 data_bits;
    UInt8 stop_bits;
    UInt8 parity;
    bool flow_control;
    UInt8 *tx_buffer;
    UInt16 tx_buffer_len;
    UInt8 *rx_buffer;
};

/* Implements an Intel LPSS Designware 16550A compatible UART Controller
 *
 * This is the base class from which all implementations of a physical
 * Intel LPSS Designware UART Controller should inherit from. The members of this class
 * are responsible for low-level interfacing with the physical hardware. For the driver implementing
 * the properiety Designware UART controller interface, see <VoodooUARTControllerDriver>.
 */
class EXPORT VoodooUARTController : public IOService {
  OSDeclareDefaultStructors(VoodooUARTController);

 public:
    typedef void (*MessageHandler)(OSObject *owner, VoodooUARTController *sender, UInt8 *buffer, UInt16 length);
    
    bool init(OSDictionary* properties) override;
    
    IOService* probe(IOService* provider, SInt32* score) override;
    
    bool start(IOService* provider) override;

    void stop(IOService* provider) override;
    
    void free() override;

    // Publishes the live byte and interrupt counters when the registry is read.
    bool serializeProperties(OSSerialize *s) const override;
    
    IOReturn callPlatformFunction(const OSSymbol *, bool, void *, void *, void *, void *) override;
    IOReturn setPowerState(unsigned long whichState, IOService* whatDevice) override;
    
    IOReturn requestConnect(OSObject *owner, MessageHandler _handler, UInt32 baud_rate, UInt8 data_bits, UInt8 stop_bits, UInt8 parity, bool flow_control);

    // SAM recovery may retry an owed D0 mapping under the UART gate. Native
    // power desire stays owned by the UART power callback.
    static constexpr UInt32 StandbyTransportReady = iokit_vendor_specific_msg(0x5345);
    IOReturn requestLinkPower(bool on);
    void requestDisconnect(OSObject *owner);

    IOReturn transmitData(UInt8 *buffer, UInt16 length);

 protected:
    VoodooUARTPhysicalDevice device;
    
    IOReturn mapMemory();

    IOReturn unmapMemory();
    
    IOReturn initDevice();
    
    void configDevice();
    void configurePort(bool restoredClock = false);
    BigSurfLPSS::StandbyContext standby {};
    bool pmOn {true}, localOff {}, standbyLeaving {};
    IOReturn applyPortPower(unsigned long *whichState);
    IOReturn standbyGated(void *edge, OSObject *client = nullptr);

 private:
    IOSimpleLock* port_lock {nullptr};
    IOVirtualAddress registers {0};
    BigSurfUART::SharedInterrupt shared_interrupt; // port lock only
    UInt64 interrupt_claims {0}, last_claim_ns {0}; // port lock only
    UInt32 last_claim_iir {1};
    IOLock* lifecycle_lock {nullptr};
    bool stopping {false}; // workloop gate only
    BigSurfUART::RequestLifetime request_lifetime; // lifecycle_lock only
    IOCommandGate* beginRequest();
    void endRequest(IOCommandGate* gate);
    IOReturn shutdownGated();
    OSObject*               target {nullptr};
    MessageHandler          handler {nullptr};
    IOWorkLoop*             work_loop {nullptr};
    IOCommandGate*          command_gate {nullptr};
    IOCommandGate::Action   transmit_action {nullptr};
    IOTimerEventSource*     interrupt_simulator {nullptr};
    IOInterruptEventSource* pci_interrupt {nullptr};
    BigSurfUART::ByteRing<8192> receive_ring;
    BigSurfUART::TransmitQueue<BigSurfUART::transmitCapacity> transmit; // gate only
    struct TransmitPort;
    UInt64 published_receive_errors {0}, published_receive_drops {0};
    UInt64 receive_errors {0};
    UInt64 receive_drops {0};
    UInt64 received_bytes {0}, transmitted_bytes {0}, serviced_interrupts {0};
    UInt64 rx_timeout_interrupts {0}, stuck_rx_timeouts {0}, busy_detects {0};
    // Stall readouts: LSR overruns, RX bytes the transmit priming drained
    // instead of the interrupt, and the most bytes one pass took from the FIFO.
    UInt64 overruns {0}, received_on_transmit {0}, drain_max {0};
    // #863: transmits that started while the EC held CTS deasserted (AFC
    // holds our TX), transmits refused after waiting 1 s for room in the
    // transmit queue and how many of those had CTS low, the uptime of the last
    // refusal, transmit requests, and interrupt passes that moved TX bytes.
    UInt64 transmit_cts_low {0}, transmit_timeouts {0}, transmit_timeouts_cts_low {0}, last_transmit_timeout_ns {0};
    UInt64 transmit_requests {0}, transmit_interrupt_fills {0};
    // #1020: the watch timer that takes over when the pin interrupt stops arriving.
    BigSurfUART::InterruptWatch interrupt_watch; // workloop only
    UInt64 last_lost_ioapic_entry {0};
    UInt32 last_lost_iir {1};
    unsigned diagnostic_snapshots {0};
    void captureInterruptLine(BigSurfUART::SharedPinState &out); // gated; read-only controller/IO-APIC state
    OSDictionary *captureRegisterSnapshot(BigSurfUART::SharedPinState *pin_out = nullptr); // gated; caller releases
    void publishDiagnosticSnapshot(const char *tag, OSDictionary *snapshot); // gated
    void snapshotRegisters(const char *tag); // gated; read-only status registers
    AbsoluteTime            last_activate_time {0};
    bool ready {false};
    // PCI config saved before our own D3 write; restored after D0 (Linux
    // pci_save_state/pci_restore_state around LPSS D3).
    bool pci_state_saved {false};
    
    int fifo_size {0};
    UInt32 fcr {0};
    UInt32 mcr {0};
    UInt32 ier {0};
    
    VoodooUARTBus bus;
    bool transmitter_busy {false}; // a writer waits for queue room
    
    inline UInt32 readRegister(unsigned offset);

    inline void writeRegister(UInt32 value, unsigned offset);
    
    void startUARTClock();
    
    void stopUARTClock();

    void releaseResources();
    
    IOReturn setPowerStateGated(unsigned long *whichState);
    
    IOReturn transmitDataGated(UInt8* buffer, UInt16* length);
    
    /* Set permitted Interrupt type by IER*/
    IOReturn prepareCommunication();
    
    void stopCommunication();
    
    IOReturn waitUntilNotBusy();
    
    void transmitAndReceiveData(bool interrupt_only = false, UInt32 *observed_iir = nullptr);
    bool filterInterrupt(IOFilterInterruptEventSource* source);
    void serviceFifos(UInt32 iir, UInt32 &next_ier); // workloop gate only
    
    void simulateInterrupt(IOTimerEventSource* timer);
    void serviceInterrupt(IOInterruptEventSource* source, int count);
    IOReturn disconnectGated(OSObject* owner);
    IOReturn connectGated(OSObject* owner, MessageHandler* callback, VoodooUARTBus* configuration);
};

#endif /* VoodooUARTController_hpp */
