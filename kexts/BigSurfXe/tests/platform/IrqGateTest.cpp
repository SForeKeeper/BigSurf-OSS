// SPDX-License-Identifier: MIT
// Host suite platform/irq-gate (X13R2). Models the plain-MSI delivery path from IOPCIFamily-726.100.6 and
// xnu-12377.121.6 and drives the glue's dispatch rule (glue/xnu/platform/bsxe_irq_gate.hpp) the way irq_action in
// bsxe_pci.cpp does:
//   - IOPCIMessagedInterruptController: registerInterrupt starts hard and soft disabled; enableInterrupt clears
//     both (enableVector replays one interrupt that arrived while hard disabled: interruptRegistered == 3);
//     disableInterrupt sets only the soft flag; handleInterrupt calls the handler when registered and not hard
//     disabled (IOPCIMessagedInterruptController.cpp:97-133, :192-230, :808-875, :912-929);
//   - IOInterruptEventSource: normalInterruptOccurred counts, checkForWork runs the action once per counted
//     interrupt without testing `enabled` (IOInterruptEventSource.cpp:252-269, :317-445, :448-474).
// Case 1 is the mutation control: the pre-X13R2 action (no gate) still calls xe's handler after the watchdog's
// disable-all, which is the hazard. Prints the suite JSON ({"PASS", "FAIL"}).
#include <stdio.h>

#include "bsxe_irq_gate.hpp"

namespace {

unsigned checks = 0, failures = 0;
#define CHECK(c)                                                                                  \
    do {                                                                                          \
        ++checks;                                                                                 \
        if (!(c)) { fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c); ++failures; }     \
    } while (0)

// One MSI vector of IOPCIMessagedInterruptController plus its IOInterruptEventSource and the glue's BSXEIrq.
struct Vector {
    // controller (IOInterruptVector)
    int registered = 0;  // 0, 1, or 3 (an interrupt arrived while hard disabled)
    bool disabledSoft = false, disabledHard = false;
    // event source
    unsigned producer = 0, consumer = 0;
    // glue
    bool retired = false;
    unsigned handlerCalls = 0, suppressed = 0, delivered = 0;
};

struct Registry {
    bool quarantined = false;
};

// IOInterruptEventSource::normalInterruptOccurred (the vector's handler for an MSI source)
void sourceInterrupt(Vector &v) { ++v.producer; }

// IOPCIMessagedInterruptController::handleInterrupt, single-vector branch
void deviceMessage(Vector &v) {
    if (!v.registered) return;
    if (v.disabledHard) v.registered = 3;
    else sourceInterrupt(v);
}

void registerInterrupt(Vector &v) {
    v.registered = 1;
    v.disabledHard = v.disabledSoft = true;
}

void enableInterrupt(Vector &v) {  // IOInterruptEventSource::enable -> controller enableInterrupt
    if (!v.disabledSoft) return;
    v.disabledSoft = false;
    if (v.disabledHard) {
        v.disabledHard = false;
        if (v.registered == 3) {  // enableVector replays the latched interrupt
            v.registered = 1;
            sourceInterrupt(v);
        }
    }
}

void disableInterrupt(Vector &v) { v.disabledSoft = true; }  // soft only; no MSI-X table to mask

// IOWorkLoop -> IOInterruptEventSource::checkForWork -> irq_action, with or without the X13R2 gate.
void runWorkLoop(Vector &v, const Registry &r, bool gate) {
    while (v.consumer != v.producer) {
        ++v.consumer;
        ++v.delivered;
        if (gate && bsxe::irqDispatch(r.quarantined, v.retired) != bsxe::IrqDispatch::Run) {
            ++v.suppressed;
            continue;
        }
        ++v.handlerCalls;
    }
}

// bsxe_irq_disable_all: quarantine flag, then disable() on every live source
void disableAll(Registry &r, Vector &v) {
    r.quarantined = true;
    disableInterrupt(v);
}

Vector armed() {
    Vector v;
    registerInterrupt(v);  // irq_add_source (addEventSource -> registerInterruptHandler)
    enableInterrupt(v);    // irq_register_enable
    return v;
}

}  // namespace

int main() {
    using bsxe::IrqDispatch;
    using bsxe::irqDispatch;

    // 0. The rule itself.
    CHECK(irqDispatch(false, false) == IrqDispatch::Run);
    CHECK(irqDispatch(true, false) == IrqDispatch::Quarantined);
    CHECK(irqDispatch(false, true) == IrqDispatch::Retired);
    CHECK(irqDispatch(true, true) == IrqDispatch::Quarantined);
    static_assert(irqDispatch(true, false) == IrqDispatch::Quarantined, "constexpr rule");

    // 1. Mutation control (the hazard): without the gate, an MSI after the watchdog's disable-all still runs
    //    xe's handler, because disable() is soft only and checkForWork ignores `enabled`.
    {
        Registry r;
        Vector v = armed();
        deviceMessage(v);
        runWorkLoop(v, r, false);
        CHECK(v.handlerCalls == 1);
        disableAll(r, v);
        deviceMessage(v);
        deviceMessage(v);
        runWorkLoop(v, r, false);
        CHECK(v.handlerCalls == 3);  // the controller and the source let both through
    }

    // 2. With the gate: nothing reaches the handler after the quarantine, deliveries are still counted.
    {
        Registry r;
        Vector v = armed();
        deviceMessage(v);
        runWorkLoop(v, r, true);
        CHECK(v.handlerCalls == 1 && v.suppressed == 0);
        disableAll(r, v);
        deviceMessage(v);
        deviceMessage(v);
        runWorkLoop(v, r, true);
        CHECK(v.handlerCalls == 1);
        CHECK(v.suppressed == 2 && v.delivered == 3);
        // the quarantine is terminal: a later enable attempt (refused by the glue anyway) changes nothing
        enableInterrupt(v);
        deviceMessage(v);
        runWorkLoop(v, r, true);
        CHECK(v.handlerCalls == 1 && v.suppressed == 3);
    }

    // 3. An interrupt counted before the quarantine but run after it is suppressed too (the work loop had not run).
    {
        Registry r;
        Vector v = armed();
        deviceMessage(v);
        disableAll(r, v);
        runWorkLoop(v, r, true);
        CHECK(v.handlerCalls == 0 && v.suppressed == 1);
    }

    // 4. Teardown (free_irq): once retired, a message that races the removal does not call the handler, while the
    //    vector's handler argument is still valid; other vectors are unaffected.
    {
        Registry r;
        Vector a = armed(), b = armed();
        a.retired = true;      // nmx_xnu_pci_irq_teardown / irq_orphan_all, before disable()
        disableInterrupt(a);
        deviceMessage(a);
        deviceMessage(b);
        runWorkLoop(a, r, true);
        runWorkLoop(b, r, true);
        CHECK(a.handlerCalls == 0 && a.suppressed == 1);
        CHECK(b.handlerCalls == 1 && b.suppressed == 0);
    }

    // 5. Normal arming: a message latched while hard disabled (between addEventSource and enable) is replayed by
    //    enableVector and reaches the handler; the gate does not drop it.
    {
        Registry r;
        Vector v;
        registerInterrupt(v);
        deviceMessage(v);
        CHECK(v.registered == 3 && v.producer == 0);
        enableInterrupt(v);
        runWorkLoop(v, r, true);
        CHECK(v.handlerCalls == 1 && v.suppressed == 0);
    }

    printf("{\"suite\":\"irq-gate\",\"PASS\":%u,\"FAIL\":%u,\"cases\":6}\n", checks - failures, failures);
    return failures ? 1 : 0;
}
