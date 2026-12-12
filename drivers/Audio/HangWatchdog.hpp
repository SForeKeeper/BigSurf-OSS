// SPDX-License-Identifier: BSD-3-Clause
// Audio A6: the watchdog off the work loop. Every other check of the speaker
// stream (the lost-interrupt check, the stop path, the tone's own end) runs on
// the driver's work loop or under its command gate. When that thread or gate
// hangs while the stream runs, none of them runs again, and the HDA DMA, which
// needs no servicing, cycles its 85 ms buffer through an unmuted amplifier for
// as long as the machine stays up. Linux has the same exposure (no watchdog in
// sound/soc/sof or rt1320-sdw.c); this driver adds a watchdog to limit replay.
//
// The heartbeat is the stream's period-interrupt handling (Speaker::periodElapsed,
// on the work loop, every 21.3 ms): it proves the gate and the work loop ran and
// that the buffer's clock and refill are served. The check runs from a thread
// call of its own every Spk::kHangCheckUs. It takes no gate and no lock and waits for
// nothing: it compares two words, and only when it fires does it touch memory
// and three registers.
//
// The bound (Spk::kHangUs, Speaker.hpp) is Spk::kIrqLostUs + Spk::kPollUs = 60 ms:
// a live gate has seen a lost stream interrupt after 50 ms (more than two
// periods), polled every 10 ms, and its stop has disarmed this watchdog by then;
// a heartbeat older than that means the gated side did not run. The check then
// comes at most Spk::kHangCheckUs = 20 ms later, so the buffer is silent within
// 80 ms (3840 frames) of the last served period. The tone refills at each
// period everything the DMA has read, so at that moment the buffer held 4096
// frames the DMA had not played yet: it has not reached a frame it already
// played, and nothing is replayed, not once. (The engine's buffer is zeroed
// behind the position by IOAudioFamily's erase head, which runs on the audio
// device's own work loop.)
//
// What a fire does, in this order:
//   1. the DMA buffer becomes zeros. The DMA still runs, so from the next frame
//      it fetches the link carries digital silence; this needs nothing from the
//      hung side. Speaker::writeOutput and the tone's refill write nothing more
//      while the fire is latched.
//   2. one check later (20 ms, far more than the stream's FIFO holds) the
//      stream's RUN bit and interrupt enables are cleared with one write of
//      SDnCTL, the first step of hda_dsp_stream_trigger STOP (hda-stream.c:
//      443-447) without its poll, and SDnCTL is read back for the report. After
//      this no later writer of the buffer can reach the amplifier.
// The order is for the amplifier. Linux always disables the SoundWire stream
// before it stops the host DMA (the BE's trigger, then the FE's), so its sources
// do not say what the Cadence PDI puts on the data port once its source has
// stopped while the port is still enabled (cadence_master.c and intel_ace2x.c
// handle no PDI underrun). With the zeros first, the last samples the PDI was
// given are zeros: it sends silence whether it then idles at zero or repeats its
// last sample. That the port really idles is read on the Surface: the
// microphones' level (the capture's RMS keys) in the window after a fire.
//
// The amplifier itself stays unmuted in PS0 until the gate lives again: the mute
// and the PS3 request are SoundWire messages, which need the gate and the
// interrupts that hang. The fire is latched (fired()); the kext queues the
// ordinary stop thread call, and when gated code runs again (that call, the work
// loop's timer or the tone's loop) the one stop path runs for StopReason::Hang:
// mute, PS3, the stream torn down, a fault with its latch.
//
// The gated side arms at the stream's start, beats, and disarms as the stop path
// begins. Races with the check are all towards silence: a check that decided to
// fire just as the stop path began zeroes a buffer and clears a RUN bit the stop
// path is about to clear itself. A fire that lands after the stop took the
// latch is dropped by the next arm (the counters keep it).
// Portable: registers through Mmio, time from the caller, the words through the
// compiler's atomic builtins.
#pragma once
#include "HdaStream.hpp"

namespace BigSurfAudio {

// Starts the independent periodic check (the kext's thread call; it stops by
// itself once the watchdog is neither armed nor waiting for its second step).
struct HangTimer {
    virtual void startChecks() = 0;
protected:
    ~HangTimer() = default;
};

struct HangReport {
    uint64_t checks = 0;          // checks that found the watchdog armed
    unsigned fires = 0;           // fires since the kext started
    uint64_t firedUs = 0;         // the last fire: the clock when the buffer was zeroed
    uint32_t fireAgeUs = 0;       // and the heartbeat's age then
    uint64_t stoppedUs = 0;       // the clock when its RUN bit was cleared (0: the stop path came first)
    uint32_t ctlAfter = 0;        // SDnCTL read back after that write
    uint32_t maxAgeUs = 0;        // the oldest heartbeat any check saw
};

class HangWatchdog {
public:
    // BOUNDUS: the heartbeat's age above which a check fires.
    HangWatchdog(Mmio &mmio, uint32_t boundUs) : mmio_(mmio), boundUs_(boundUs) {}
    // Once, before the first arm: the stream's SDnCTL offset and its DMA buffer.
    void setStream(uint32_t sdOffset, uint8_t *buffer, uint32_t bytes) {
        sd_ = sdOffset;
        buffer_ = buffer;
        bytes_ = bytes;
    }

    // --- the gated side -------------------------------------------------------
    void arm(uint64_t nowUs) {
        store(fired_, 0u);
        store(beatUs_, nowUs);
        store(state_, uint32_t(kArmed));
    }
    void beat(uint64_t nowUs) { store(beatUs_, nowUs); }
    void disarm() { store(state_, uint32_t(kIdle)); }
    // A fire the stop path has not taken yet.
    bool fired() const { return load(fired_) != 0; }
    bool takeFired() { return __atomic_exchange_n(&fired_, 0u, __ATOMIC_SEQ_CST) != 0; }

    // --- the independent side -------------------------------------------------
    // True while checks are due: armed, or zeroed and waiting to clear RUN.
    bool active() const { return load(state_) == kArmed || load(state_) == kZeroed; }
    // One check at NOWUS. True when it fired (the buffer was zeroed): the caller
    // queues the gated stop.
    bool check(uint64_t nowUs) {
        const uint32_t state = load(state_);
        if (state == kZeroed) {
            // The second step: RUN and the stream's interrupt enables off.
            uint32_t expected = kZeroed;
            if (!__atomic_compare_exchange_n(&state_, &expected, uint32_t(kStopped), false, __ATOMIC_SEQ_CST,
                                             __ATOMIC_SEQ_CST))
                return false;   // the stop path came first
            const uint32_t ctl = mmio_.read32(sd_ + HdaS::SD_CTL);
            mmio_.write32(sd_ + HdaS::SD_CTL, ctl & ~(HdaS::CTL_DMA_START | uint32_t(HdaS::INT_MASK)));
            store(ctlAfter_, mmio_.read32(sd_ + HdaS::SD_CTL));
            store(stoppedUs_, nowUs);
            return false;
        }
        if (state != kArmed) return false;
        __atomic_add_fetch(&checks_, 1, __ATOMIC_RELAXED);
        const uint64_t beat = load(beatUs_);
        const uint64_t age = nowUs > beat ? nowUs - beat : 0;
        if (age > load(maxAgeUs_)) store(maxAgeUs_, uint32_t(age > 0xffffffffu ? 0xffffffffu : age));
        if (age <= boundUs_) return false;
        uint32_t expected = kArmed;
        if (!__atomic_compare_exchange_n(&state_, &expected, uint32_t(kZeroed), false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
            return false;       // disarmed meanwhile: the stop path has the stream
        store(fired_, 1u);      // before the zeros: no write follows them into the buffer
        for (uint32_t i = 0; buffer_ && i < bytes_; ++i) buffer_[i] = 0;
        store(firedUs_, nowUs);
        store(fireAgeUs_, uint32_t(age > 0xffffffffu ? 0xffffffffu : age));
        store(stoppedUs_, uint64_t(0));
        __atomic_add_fetch(&fires_, 1, __ATOMIC_RELAXED);
        return true;
    }

    HangReport report() const {
        HangReport r;
        r.checks = load(checks_);
        r.fires = load(fires_);
        r.firedUs = load(firedUs_);
        r.fireAgeUs = load(fireAgeUs_);
        r.stoppedUs = load(stoppedUs_);
        r.ctlAfter = load(ctlAfter_);
        r.maxAgeUs = load(maxAgeUs_);
        return r;
    }

private:
    enum : uint32_t { kIdle, kArmed, kZeroed, kStopped };
    template <typename T> static T load(const T &v) { return __atomic_load_n(&v, __ATOMIC_SEQ_CST); }
    template <typename T> static void store(T &v, T value) { __atomic_store_n(&v, value, __ATOMIC_SEQ_CST); }
    Mmio &mmio_;
    const uint32_t boundUs_;
    uint32_t sd_ = 0;
    uint8_t *buffer_ = nullptr;
    uint32_t bytes_ = 0;
    uint32_t state_ = kIdle, fired_ = 0;
    uint64_t beatUs_ = 0;
    uint64_t checks_ = 0, firedUs_ = 0, stoppedUs_ = 0;
    uint32_t fires_ = 0, fireAgeUs_ = 0, ctlAfter_ = 0, maxAgeUs_ = 0;
};

}  // namespace BigSurfAudio
