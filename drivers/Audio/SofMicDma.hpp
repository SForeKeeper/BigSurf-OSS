// SPDX-License-Identifier: BSD-3-Clause
// Lunar Lake host and link capture DMA, decoupled for IPC4 PCM4.
#pragma once
#include "HdaStream.hpp"
#include "SofCaptureTopology.hpp"

namespace BigSurfAudio {
namespace Sof {
constexpr uint32_t kPcm4PeriodBytes = 8192, kPcm4BufferBytes = 262144;
constexpr uint16_t kPcm4HostStreamFormat = 0x0041;

struct MicDmaEndpoints {
    uint8_t host = 0xff, link = 0xff;
    bool playback = false; // Relative indices are tagged per direction.
    bool valid() const { return host < 15 && link < 15; }
    uint8_t hostTag() const { return uint8_t(host + 1); }
    uint8_t linkTag() const { return uint8_t(link + 1); }
};

// Each reservation applies to its own side. Equal descriptor indices are
// normal for one stream: PPCTL lets the two register sets run independently.
MicDmaEndpoints selectMicDma(Mmio &io, const ControllerReport &controller, uint64_t barBytes,
                             uint32_t reservedHost = 0, uint32_t reservedLink = 0);
MicDmaEndpoints selectPlaybackDma(Mmio &io, const ControllerReport &controller, uint64_t barBytes);

enum class MicDmaStatus : uint8_t { Ready, Layout, LinkReset, HostParams, LinkRun, HostRun };

class MicDma {
public:
    MicDma(Mmio &io, Delay &delay, const ControllerReport &controller, MicDmaEndpoints endpoints);
    MicDmaStatus prepare(const DmaRegion &bdl, const DmaRegion &data);
    MicDmaStatus startHost();
    MicDmaStatus startLink();
    bool stopHost();
    bool stopLink();
    // Call after both stop operations. A failed release keeps PPCTL claimed.
    bool release();
    bool owned() const { return owned_; }

    uint8_t hostTag() const { return endpoints_.hostTag(); }
    uint8_t linkTag() const { return endpoints_.linkTag(); }
    uint32_t hostPosition() { return host_.position(); }
    uint32_t hostLpib() { return host_.lpib(); }
    void hostInterrupt();
    const StreamCounters &counters() const { return host_.counters(); }
    StreamResult hostResult() const { return hostResult_; }

private:
    Mmio &io_;
    Delay &delay_;
    MicDmaEndpoints endpoints_;
    HdaHostStream host_;
    uint32_t pp_, linkCtl_, mask_, savedPp_ = 0;
    unsigned hostIndex_;
    bool owned_ = false, ready_ = false, hostStopped_ = true, linkStopped_ = true;
    bool linkRunning_ = false;
    StreamResult hostResult_ = StreamResult::Ok;
    bool linkControl(uint32_t mask, uint32_t bits);
};
} // namespace Sof
} // namespace BigSurfAudio
