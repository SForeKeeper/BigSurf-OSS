// SPDX-License-Identifier: GPL-2.0-or-later
// Exact x86_64 25G241 ABI facade; see NativeABI.md. Opaque entries preserve
// native symbol addresses only and are PRIVATE, not callable prototypes.
// Independent emitted-vtable relocation validation is mandatory before use.
#pragma once
#include <IOKit/IOService.h>
class AppleConvergedIPCControl : public IOService {
    OSDeclareAbstractStructors(AppleConvergedIPCControl)
private:
    unsigned char nativeTail[0x248]; // verified sizeof native 0x2d0 - IOService 0x88
public:
    void free() override;
    void systemWillShutdown(IOOptionBits) override;
    IOReturn configureReport(IOReportChannelList*, IOReportConfigureAction, void*, void*) override;
    IOReturn updateReport(IOReportChannelList*, IOReportUpdateAction, void*, void*) override;
    bool start(IOService*) override;
    void stop(IOService*) override;
    void close(IOService*, IOOptionBits) override;
    IOWorkLoop* getWorkLoop() const override;
    IOReturn setPowerState(unsigned long, IOService*) override;
    IOReturn powerStateWillChangeTo(IOPMPowerFlags,unsigned long,IOService*) override;
    IOReturn powerStateDidChangeTo(IOPMPowerFlags,unsigned long,IOService*) override;
private:
    virtual void nativeSlot_850() __asm__("__ZNK24AppleConvergedIPCControl15getACIPCControlEv"); // opaque, preserve address only
    virtual void nativeSlot_858() __asm__("__ZNK24AppleConvergedIPCControl9getMapperEv"); // opaque, preserve address only
    virtual void nativeSlot_860() __asm__("__ZNK24AppleConvergedIPCControl19getMemoryPolicyInfoEv"); // opaque, preserve address only
    virtual void nativeSlot_868() __asm__("__ZNK24AppleConvergedIPCControl13IOMMUMapRangeEPyS0_"); // opaque, preserve address only
    virtual void nativeSlot_870() __asm__("__ZN24AppleConvergedIPCControl13errorFunctionE14acipcErrorTypePvS1_"); // opaque, preserve address only
    virtual void nativeSlot_878() __asm__("__ZN24AppleConvergedIPCControl13bounceImageInEP18IOMemoryDescriptorP12IODMACommandy"); // opaque, preserve address only
    virtual void nativeSlot_880() __asm__("__ZN24AppleConvergedIPCControl19prepareImageCommandEP18IOMemoryDescriptor28AppleConvergedIPCIODirectionPP12IODMACommand"); // opaque, preserve address only
    virtual void nativeSlot_888() __asm__("__ZN24AppleConvergedIPCControl18finishImageCommandEPP12IODMACommand"); // opaque, preserve address only
    virtual void nativeSlot_890() __asm__("__ZN24AppleConvergedIPCControl18prepareDMATransferEP18IOMemoryDescriptorPP12IODMACommand"); // opaque, preserve address only
    virtual void nativeSlot_898() __asm__("__ZN24AppleConvergedIPCControl16clearDMATransferEPP12IODMACommand"); // opaque, preserve address only
    virtual void nativeSlot_8a0() __asm__("__ZN24AppleConvergedIPCControl29getDMATransferPhysicalAddressEP12IODMACommandPy"); // opaque, preserve address only
    virtual void nativeSlot_8a8() __asm__("__ZN24AppleConvergedIPCControl16enableUnlockPortEv"); // opaque, preserve address only
    virtual void nativeSlot_8b0() __asm__("__ZN24AppleConvergedIPCControl15disableLockPortEv"); // opaque, preserve address only
    virtual void nativeSlot_8b8() __asm__("__ZN24AppleConvergedIPCControl13portDeepSleepEb"); // opaque, preserve address only
    virtual void nativeSlot_8c0() __asm__("__ZN24AppleConvergedIPCControl24deviceWakeDeadTimeSampleEv"); // opaque, preserve address only
    virtual void nativeSlot_8c8() __asm__("__ZN24AppleConvergedIPCControl22deviceWakeDeadTimeWaitEv"); // opaque, preserve address only
    virtual void nativeSlot_8d0() __asm__("__ZN24AppleConvergedIPCControl14queueLogBufferEP18IOMemoryDescriptorP17IOACIPCCompletionb"); // opaque, preserve address only
    virtual void nativeSlot_8d8() __asm__("__ZN24AppleConvergedIPCControl9stateDumpEv"); // opaque, preserve address only
    virtual void nativeSlot_8e0() __asm__("__ZNK24AppleConvergedIPCControl11getReporterEv"); // opaque, preserve address only
    virtual void nativeSlot_8e8() __asm__("__ZN24AppleConvergedIPCControl12setBootStageE14acipcBootStage"); // opaque, preserve address only
    virtual void nativeSlot_8f0() __asm__("__ZN24AppleConvergedIPCControl13setFatalErrorEb"); // opaque, preserve address only
    virtual void nativeSlot_8f8() __asm__("__ZN24AppleConvergedIPCControl10loggerKnobEjjPvS0_"); // opaque, preserve address only
    virtual void nativeSlot_900() __asm__("__ZN24AppleConvergedIPCControl18forceDoorbellFlushEv"); // opaque, preserve address only
    virtual void nativeSlot_908() __asm__("__ZN24AppleConvergedIPCControl11triggerTrapEP17IOACIPCCompletion"); // opaque, preserve address only
    virtual void nativeSlot_910() __asm__("__ZN24AppleConvergedIPCControl19triggerTrapBlockingEv"); // opaque, preserve address only
    virtual void nativeSlot_918() __asm__("__ZN24AppleConvergedIPCControl25collectSnapshotOrCoredumpEP18IOMemoryDescriptorjP17IOACIPCCompletionb"); // opaque, preserve address only
    virtual void nativeSlot_920() __asm__("__ZN24AppleConvergedIPCControl22prepareForMMIOCoredumpEv"); // opaque, preserve address only
    virtual void nativeSlot_928() __asm__("__ZN24AppleConvergedIPCControl21isMMIOCoreDumpAllowedEv"); // opaque, preserve address only
    virtual void nativeSlot_930() __asm__("__ZN24AppleConvergedIPCControl21waitIfLinkUnavailableEv"); // opaque, preserve address only
    virtual void nativeSlot_938() __asm__("__ZN24AppleConvergedIPCControl13getMSIAddressEv"); // opaque, preserve address only
    virtual void nativeSlot_940() __asm__("__ZN24AppleConvergedIPCControl10getMSIDataEv"); // opaque, preserve address only
    virtual void nativeSlot_948() __asm__("__ZN24AppleConvergedIPCControl12getACIPCChipEv"); // opaque, preserve address only
    virtual void nativeSlot_950() __asm__("__ZN24AppleConvergedIPCControl18setPowerStateGatedEmP9IOService"); // opaque, preserve address only
    virtual void nativeSlot_958() __asm__("__ZN24AppleConvergedIPCControl26powerStateDidChangeToGatedEmmP9IOService"); // opaque, preserve address only
    virtual void nativeSlot_960() __asm__("__ZN24AppleConvergedIPCControl18createSetupControlEv"); // opaque, preserve address only
    virtual void nativeSlot_968() __asm__("__ZN24AppleConvergedIPCControl15createSetupPortEv"); // opaque, preserve address only
    virtual void nativeSlot_970() __asm__("__ZN24AppleConvergedIPCControl15terminateDeviceEv"); // opaque, preserve address only
    virtual IOReturn createDeviceFunction(bool,unsigned) = 0; // native slot0x978
    virtual void nativeSlot_980() __asm__("__ZN24AppleConvergedIPCControl19linkStateUpFunctionEPyS0_PjS1_"); // opaque, preserve address only
    virtual void nativeSlot_988() __asm__("__ZN24AppleConvergedIPCControl16sleepAckFunctionEv"); // opaque, preserve address only
    virtual void nativeSlot_990() __asm__("__ZN24AppleConvergedIPCControl18quiesceAckFunctionEb"); // opaque, preserve address only
    virtual void nativeSlot_998() __asm__("__ZN24AppleConvergedIPCControl18deviceWakeFunctionEb"); // opaque, preserve address only
    virtual void nativeSlot_9a0() __asm__("__ZN24AppleConvergedIPCControl16timesyncFunctionEyji"); // opaque, preserve address only
    virtual void nativeSlot_9a8() __asm__("__ZN24AppleConvergedIPCControl13timerFunctionEPFvPvS0_EyS0_S0_"); // opaque, preserve address only
    virtual void nativeSlot_9b0() __asm__("__ZN24AppleConvergedIPCControl21timesyncTimerFunctionEPFvPvS0_EyS0_S0_"); // opaque, preserve address only
    virtual void nativeSlot_9b8() __asm__("__ZN24AppleConvergedIPCControl24portManualEnableFunctionEb"); // opaque, preserve address only
    virtual void nativeSlot_9c0() __asm__("__ZN24AppleConvergedIPCControl18portChangeFunctionEbi"); // opaque, preserve address only
    virtual void nativeSlot_9c8() __asm__("__ZN24AppleConvergedIPCControl23portQuiesceWaitFunctionEbPv"); // opaque, preserve address only
    virtual void nativeSlot_9d0() __asm__("__ZN24AppleConvergedIPCControl13asyncFunctionEPFvPvS0_ES0_S0_"); // opaque, preserve address only
    virtual void nativeSlot_9d8() __asm__("__ZN24AppleConvergedIPCControl26isDeviceAccessibleFunctionEv"); // opaque, preserve address only
    virtual void nativeSlot_9e0() __asm__("__ZN24AppleConvergedIPCControl25didEFIResetDeviceFunctionEv"); // opaque, preserve address only
    virtual void nativeSlot_9e8() __asm__("__ZN24AppleConvergedIPCControl27clearEFIResetDeviceFunctionEv"); // opaque, preserve address only
    virtual void nativeSlot_9f0() __asm__("__ZN24AppleConvergedIPCControl15timerCompletionEP18IOTimerEventSource"); // opaque, preserve address only
    virtual void nativeSlot_9f8() __asm__("__ZN24AppleConvergedIPCControl23timesyncTimerCompletionEP18IOTimerEventSource"); // opaque, preserve address only
    virtual void nativeSlot_a00() __asm__("__ZN24AppleConvergedIPCControl20asyncThreadCallGatedEv"); // opaque, preserve address only
    virtual void nativeSlot_a08() __asm__("__ZN24AppleConvergedIPCControl15serviceNotifierEPvP9IOServiceP10IONotifier"); // opaque, preserve address only
    virtual void nativeSlot_a10() __asm__("__ZN24AppleConvergedIPCControl17enqueueAsyncEventEP9IOServicePv"); // opaque, preserve address only
    virtual void nativeSlot_a18() __asm__("__ZN24AppleConvergedIPCControl17asyncEventHandlerEP22IOInterruptEventSourcei"); // opaque, preserve address only
    virtual void nativeSlot_a20() __asm__("__ZN24AppleConvergedIPCControl17processAsyncEventEP9IOServicePv"); // opaque, preserve address only
    virtual void nativeSlot_a28() __asm__("__ZN24AppleConvergedIPCControl10pciMessageEPvjP9IOServiceS0_m"); // opaque, preserve address only
    virtual void nativeSlot_a30() __asm__("__ZN24AppleConvergedIPCControl15providerMessageEPvjP9IOServiceS0_m"); // opaque, preserve address only
    virtual void nativeSlot_a38() __asm__("__ZN24AppleConvergedIPCControl31handleTLPCompletionTimeoutGatedEv"); // opaque, preserve address only
    virtual void nativeSlot_a40() __asm__("__ZN24AppleConvergedIPCControl11flrRequiredEv"); // opaque, preserve address only
    virtual void nativeSlot_a48() __asm__("__ZN24AppleConvergedIPCControl27handleQuiesceUnQuiesceGatedEb"); // opaque, preserve address only
    virtual void nativeSlot_a50() __asm__("__ZN24AppleConvergedIPCControl26waitIfLinkUnavailableGatedEv"); // opaque, preserve address only
    virtual void nativeSlot_a58() __asm__("__ZN24AppleConvergedIPCControl19handleTimeSyncGatedEPy"); // opaque, preserve address only
    virtual void nativeSlot_a60() __asm__("__ZN24AppleConvergedIPCControl16sleepWakeHandlerEPvjP9IOServiceS0_m"); // opaque, preserve address only
    virtual void nativeSlot_a68() __asm__("__ZN24AppleConvergedIPCControl9handleAEREP16IOPCIEventSourceP10IOPCIEvent"); // opaque, preserve address only
    virtual void nativeSlot_a70() __asm__("__ZN24AppleConvergedIPCControl21enableUnlockPortGatedEv"); // opaque, preserve address only
    virtual void nativeSlot_a78() __asm__("__ZN24AppleConvergedIPCControl20disableLockPortGatedEv"); // opaque, preserve address only
    virtual void nativeSlot_a80() __asm__("__ZN24AppleConvergedIPCControl16handlePCIMessageEj"); // opaque, preserve address only
    virtual void nativeSlot_a88() __asm__("__ZN24AppleConvergedIPCControl25pciMessageThreadCallGatedEPv"); // opaque, preserve address only
    virtual void nativeSlot_a90() __asm__("__ZN24AppleConvergedIPCControl20setupProviderServiceEv"); // opaque, preserve address only
    virtual void nativeSlot_a98() __asm__("__ZN24AppleConvergedIPCControl22releaseProviderServiceEv"); // opaque, preserve address only
    virtual void nativeSlot_aa0() __asm__("__ZN24AppleConvergedIPCControl32informProviderPciDriverIsUpGatedEv"); // opaque, preserve address only
    virtual void nativeSlot_aa8() __asm__("__ZN24AppleConvergedIPCControl21detectBackplaneErrorsEb"); // opaque, preserve address only
    virtual void nativeSlot_ab0() __asm__("__ZN24AppleConvergedIPCControl20configureReportGatedEP19IOReportChannelListjPvS2_"); // opaque, preserve address only
    virtual void nativeSlot_ab8() __asm__("__ZN24AppleConvergedIPCControl17updateReportGatedEP19IOReportChannelListjPvS2_"); // opaque, preserve address only
};
static_assert(sizeof(IOService)==0x88,"exact Tahoe IOService prefix");
static_assert(sizeof(AppleConvergedIPCControl)==0x2d0,"exact native control layout");
