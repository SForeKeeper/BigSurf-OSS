// SPDX-License-Identifier: MIT
#pragma once
#include "DisplayCore.hpp"
#include "../GPU/GpuBufferTypes.hpp"
namespace BigSurfGpu {class Controller;}

namespace BigSurfDisplay {
// Real display transport over the shared GPU controller's retained UC BAR0
// mapping. Setup and release are sleepable and outside every workloop gate.
// Register methods require the owning display state machine's serialization;
// they never acquire the controller's lifecycle lock, so an IOFB-gated plane
// operation does not invert that lock order. No userspace MMIO is published.
// No destructor cleanup: a power/plane/firmware failure can require retention.
class DisplayIo final : public Registers,public Delay {
public:
    explicit DisplayIo(BigSurfGpu::Controller &controller):controller_(controller) {}
    DisplayIo(const DisplayIo &)=delete;
    DisplayIo &operator=(const DisplayIo &)=delete;
    Status open();
    // Only after every display hardware lease and use has retired/restored.
    Status close();
    bool isOpen() const {return access_.io && access_.generation;}
    Status read32(uint32_t,uint32_t &) override;
    Status write32(uint32_t,uint32_t) override;
    void sleepUs(uint32_t) override;
    uint64_t nowUs() override;
    // Only aligned display-core/DMC, A/B C10 and PPS0/1 control/status/delay
    // offsets are accessible. GGTT,
    // render/media GT, BAR2 and arbitrary device configuration are not exposed.
    static bool permits(uint32_t offset);
    // #36 H1 diagnostics: a passive ring of the last successful accesses
    // (writes carry traceWrite in offset). It never adds an MMIO access;
    // the probe publishes it after a refusal. trace() copies oldest first.
    struct TraceEntry {uint32_t offset=0,value=0;};
    static constexpr unsigned traceSize=128;
    static constexpr uint32_t traceWrite=0x80000000U;
    unsigned trace(TraceEntry *out,unsigned capacity) const;
    // Keep the ring as it is at a refusal: later accesses (cleanup, which
    // re-runs the guards) are not recorded. One-way; still no MMIO.
    void freezeTrace() {traceFrozen_=true;}
private:
    BigSurfGpu::Controller &controller_;
    BigSurfGpu::DisplayRegisterAccess access_{};
    TraceEntry trace_[traceSize]{};
    uint64_t traced_=0;
    bool traceFrozen_=false;
    void record(uint32_t offset,uint32_t value) {if(!traceFrozen_)trace_[traced_++%traceSize]={offset,value};}
};
}
