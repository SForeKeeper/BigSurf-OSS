// SPDX-License-Identifier: MIT
// Whether a delivered MSI may still call xe's handler (X13R2). Freestanding and header-only, so the same rule is
// applied by irq_action in bsxe_pci.cpp and by the model in tests/platform/IrqGateTest.cpp.
//
// Why the glue has to decide this itself: for a plain MSI vector (GFX0 has no MSI-X table), neither layer below
// irq_action stops a delivery after IOInterruptEventSource::disable():
//   - IOPCIMessagedInterruptController::disableInterrupt only sets interruptDisabledSoft and waits for an active
//     primary handler; handleInterrupt then calls the registered handler whenever interruptRegistered is set and
//     interruptDisabledHard is clear, without looking at the soft flag; disableVectorHard masks only through an
//     MSI-X table (IOPCIFamily-726.100.6 IOPCIMessagedInterruptController.cpp:192-230, :808-875, :899-910);
//   - IOInterruptEventSource::normalInterruptOccurred counts the interrupt and signals the work loop, and
//     checkForWork runs the action for every counted interrupt; neither tests `enabled` (xnu-12377.121.6
//     iokit/Kernel/IOInterruptEventSource.cpp:252-269, :317-445, :448-474; IOWorkLoop.cpp:398-403).
// So bsxe_irq_disable_all's disable() does not keep xe's handler from running after a watchdog quarantine; only
// removing the source from its work loop (unregisterInterrupt -> disableDeviceMSI, the MSI enable bit) stops the
// device's messages, and that is the teardown path, which a quarantine never runs.
#ifndef BSXE_IRQ_GATE_HPP
#define BSXE_IRQ_GATE_HPP

namespace bsxe {

enum class IrqDispatch : unsigned char {
    Run,          // call xe's handler
    Quarantined,  // bsxe_irq_disable_all ran (watchdog): no handler runs again until reboot
    Retired,      // the vector is being torn down or was orphaned (free_irq semantics: no handler after it began)
};

// quarantined: the registry's quarantine flag; retired: the vector's teardown (or orphaning) has begun.
constexpr IrqDispatch irqDispatch(bool quarantined, bool retired) {
    return quarantined ? IrqDispatch::Quarantined : retired ? IrqDispatch::Retired : IrqDispatch::Run;
}

constexpr const char *irqDispatchName(IrqDispatch d) {
    return d == IrqDispatch::Quarantined ? "quarantine" : d == IrqDispatch::Retired ? "retired" : "run";
}

}  // namespace bsxe

#endif
