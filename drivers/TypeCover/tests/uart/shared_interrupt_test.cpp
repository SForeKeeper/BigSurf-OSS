#include "../../VoodooSerial/VoodooSerial/VoodooUART/UARTTransport.hpp"
#include <cassert>

namespace {
struct Port {
    uint32_t ier = 0x8f;
    bool receive = false, thre = false;
    uint32_t idle_iir = 0xc1;
    unsigned reads = 0, writes = 0, flushes = 0;
    uint32_t configuredIer() const { return ier; }
    uint32_t interruptId() {
        ++reads;
        if ((ier & 1) && receive) return 0xc4;
        if ((ier & 2) && thre) {
            thre = false; // the IIR read acknowledges THRE
            return 0xc2;
        }
        return idle_iir;
    }
    void writeInterruptEnable(uint32_t value) { ++writes; ier = value; }
    void flushInterruptEnable() { assert((ier & 0x0f) == 0); ++flushes; }
};
}

int main() {
    BigSurfUART::SharedInterrupt pin;
    Port p;
    assert(!pin.capture(p) && p.reads == 0); // unconnected, including D3
    pin.start();
    assert(!pin.capture(p) && p.reads == 1 && p.writes == 0); // bridge only

    p.thre = true;
    assert(pin.capture(p) && !p.thre && p.ier == 0x80 && p.flushes == 1);
    p.receive = true; // input arrives after the destructive THRE read
    assert(!pin.capture(p) && p.reads == 2); // bridge interrupt while UART masked
    assert(pin.begin(p) == 0xc2 && p.reads == 2); // first gated client owns this cause
    pin.complete(p, 0x8f, 0x0d); // TX finished, re-arm RX and modem
    assert(p.ier == 0x0d && pin.capture(p));
    assert(pin.begin(p) == 0xc4 && p.receive); // filter never read the data FIFO
    p.receive = false;
    pin.complete(p, 0x0d, 0x0d);

    // The watchdog/transmit service can get there before any interrupt.
    assert(pin.begin(p) == 0xc1 && p.ier == 0);
    p.receive = true;
    const unsigned reads = p.reads;
    assert(!pin.capture(p) && p.reads == reads);
    pin.complete(p, 0x0d, 0x0d);
    assert(pin.capture(p) && pin.begin(p) == 0xc4);
    p.receive = false;
    pin.complete(p, 0x0d, 0x0d);

    // Two causes already pending: the saved RX identity survives the mask.
    // THRE is visible on re-arm if the FIFO service still needs it.
    p.ier = 0x0f;
    p.receive = p.thre = true;
    assert(pin.capture(p) && pin.begin(p) == 0xc4 && p.thre);
    p.receive = false;
    pin.complete(p, 0x0f, 0x0f);
    assert(pin.capture(p) && pin.begin(p) == 0xc2 && !p.thre);
    pin.complete(p, 0x0f, 0x0d);

    p.idle_iir = 0xff; // no decoded UART cause (NO_INT is set)
    assert(!pin.capture(p) && p.ier == 0x0d);
    p.idle_iir = 0xc1;
    p.receive = true;
    assert(pin.capture(p));
    pin.stop(); // stale scheduled work after disconnect has no saved cause
    assert(!pin.pending() && !pin.capture(p));
    pin.start();
    p.receive = false;
    assert(!pin.capture(p));

    // Timer-only legacy UART: a foreground pass need not mask or rewrite IER.
    BigSurfUART::SharedInterrupt timer;
    p.ier = 0x0d;
    const unsigned writes = p.writes;
    assert(timer.begin(p) == 0xc1);
    timer.complete(p, 0x0d, 0x0d);
    assert(p.writes == writes);
    timer.complete(p, 0x0d, 0x8f);
    assert(p.ier == 0x8f);
}
