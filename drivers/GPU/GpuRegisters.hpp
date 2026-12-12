// SPDX-License-Identifier: MIT
#pragma once
#include "GpuMemory.hpp"
#include "GpuBufferTypes.hpp"

namespace BigSurfGpu {
class RegisterIo {
public:
    virtual Result read32(uint32_t offset, uint32_t &) = 0;
    virtual Result read64(uint32_t offset, uint64_t &) = 0;
    virtual Result write32(uint32_t offset, uint32_t) = 0;
    virtual Result write64(uint32_t offset, uint64_t) = 0;
    virtual uint64_t nowUs() = 0;
    virtual void delayUs(unsigned) = 0;
protected:
    ~RegisterIo() = default;
};
enum class Gt : unsigned { Primary = 0, Media = 1 };

// Qualified PCI identity, exclusive ownership, and external serialization are
// prerequisites. All register offsets here are BAR0-relative. The transport
// must map BAR0 UC, not WC. No GT reset, clock cap or firmware loading occurs.
class LnlRegisters final {
public:
    explicit LnlRegisters(RegisterIo &io) : io_(io) {}
    LnlRegisters(const LnlRegisters &) = delete;
    LnlRegisters &operator=(const LnlRegisters &) = delete;
    Result qualify();
    Result acquire(Gt);
    Result release(Gt);
    Result read32(uint32_t barOffset, uint32_t &);
    // Find a common uncached PAT entry (0x3c) among indices 0-3 of both GTs.
    // If none exists and index 3 reads 0 on a GT, program it to 0x3c, as Linux
    // xe2_pat_table[3] = XE2_PAT(0,0,0,3,3,0) (xe_pat.c:159): a multicast
    // write under the steering semaphore on the primary GT (program_pat_mcr),
    // a plain write on media (program_pat). Both are read back; a mismatch
    // refuses (Conflict). Any other firmware value is never overwritten.
    // Primary PAT reads use hardware-semaphore-protected MCR 0/0 in both modes.
    // program=false (#36 K5 probe): no PAT write. The steering semaphore and
    // the group0/instance0 selector are still taken and released around the
    // reads (protocol writes, no state change), so the primary value belongs
    // to a defined instance. The decision is reported, and a Reuse or Program
    // decision's index becomes usable for PTEs although nothing is programmed
    // (only for a probe mapping with no consumer). Refuse returns Ok with no
    // usable index, so the probe's read-only checks can still run.
    Result prepareScanoutPat(uint8_t &index, bool program = true);
    uint32_t patWrites() const { return patWrites_; }
    PatDecision patDecision() const { return patDecision_; }
    Result writeGgtt(uint64_t gpuAddress, uint64_t pte);
    Result readGgtt(uint64_t gpuAddress, uint64_t &pte);
    Result mediaWriteBarrier();
    Result flushGgttWrites();
    bool idle() const { return !refs_[0] && !refs_[1] && !faulted_; }
    bool faulted() const { return faulted_; }
private:
    RegisterIo &io_;
    uint32_t refs_[2]{};
    bool qualified_ = false;
    bool faulted_ = false;
    uint8_t patMask_ = 0;
    uint32_t patWrites_ = 0;
    PatDecision patDecision_ = PatDecision::None;
    Result rawRead(uint32_t, uint32_t &);
    Result waitAck(Gt, bool);
    Result fault() { faulted_ = true; return Result::Fault; }
    bool bothAwake() const { return qualified_ && refs_[0] && refs_[1] && !faulted_; }
};

// For CPU-drawn scanout and DPT ONLY. No method exposes these mappings to GuC,
// command submission or render engines. The pin/unpin reference implementation
// in xe_fb_pin.c omits GGTT_INVALIDATE and removes display nodes with false.
// An active display lease may be released only after plane retirement has been
// confirmed by the display driver (a Stage 3 responsibility).
class DisplayGgttIo final : public GgttIo {
public:
    explicit DisplayGgttIo(LnlRegisters &registers) : registers_(registers) {}
    Result readPte(uint64_t a, uint64_t &p) override { return registers_.readGgtt(a,p); }
    Result writePte(uint64_t a, uint64_t p) override { return registers_.writeGgtt(a,p); }
    Result mediaWriteBarrier() override { return registers_.mediaWriteBarrier(); }
    Result completeUpdate() override { return registers_.flushGgttWrites(); }
private:
    LnlRegisters &registers_;
};
}
