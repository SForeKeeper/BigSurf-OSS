// SPDX-License-Identifier: BSD-3-Clause
#include "SofMicDma.hpp"

namespace BigSurfAudio {
namespace Sof {
namespace {
// include/sound/hda_register.h and sound/hda/core/ext/stream.c
constexpr uint32_t kPpControl = 4, kPpEnabled = 1u << 30;
constexpr uint32_t kPplcBase = 0x10, kPplcInterval = 0x10, kPplcFormat = 4;
constexpr uint32_t kLinkReset = 1, kLinkRun = 2;
constexpr uint32_t kLinkTagShift = 20, kLinkTagMask = 0xfu << kLinkTagShift;
constexpr unsigned kLinkPolls = 50;

uint32_t linkControlOffset(const ControllerReport &c, unsigned index) {
    return c.capPP + kPplcBase + kPplcInterval * (c.inputStreams + c.outputStreams + index);
}

uint32_t hostControlOffset(unsigned index) {
    return HdaS::SD_BASE + HdaS::SD_INTERVAL * index;
}

unsigned descriptor(const ControllerReport &c, bool playback, unsigned index) {
    return (playback ? c.inputStreams : 0) + index;
}

uint32_t couplingMask(const ControllerReport &c, MicDmaEndpoints e) {
    const unsigned host = descriptor(c, e.playback, e.host), link = descriptor(c, e.playback, e.link);
    return e.valid() && host < 30 && link < 30 ? kPpEnabled | (1u << host) | (1u << link) : 0;
}
} // namespace

static MicDmaEndpoints selectDma(Mmio &io, const ControllerReport &c, uint64_t barBytes,
                                 uint32_t reservedHost, uint32_t reservedLink, bool playback) {
    const unsigned base = playback ? c.inputStreams : 0;
    const unsigned count = playback ? c.outputStreams : c.inputStreams;
    const unsigned candidates = count < 15 ? count : 15;
    if (!candidates || !c.capPP || !c.capSPIB || c.inputStreams + c.outputStreams > 30 ||
        barBytes < uint64_t(linkControlOffset(c, base + candidates - 1)) + kPplcInterval ||
        barBytes < uint64_t(hostControlOffset(base + candidates)) ||
        barBytes < uint64_t(c.capSPIB) + HdaS::SPIB_BASE + HdaS::SPIB_INTERVAL * (base + candidates)) return {};
    MicDmaEndpoints result;
    result.playback = playback;
    for (unsigned i = 0; i < candidates && !result.valid(); ++i) {
        if (result.host == 0xff && !(reservedHost & (1u << i)) &&
            !(io.read32(hostControlOffset(base + i)) & (HdaS::CTL_DMA_START | HdaS::CTL_CRST)))
            result.host = uint8_t(i);
        if (result.link == 0xff && !(reservedLink & (1u << i)) &&
            !(io.read32(linkControlOffset(c, base + i)) & (kLinkRun | kLinkReset)))
            result.link = uint8_t(i);
    }
    return result;
}

MicDmaEndpoints selectMicDma(Mmio &io, const ControllerReport &c, uint64_t barBytes,
                             uint32_t reservedHost, uint32_t reservedLink) {
    return selectDma(io, c, barBytes, reservedHost, reservedLink, false);
}

MicDmaEndpoints selectPlaybackDma(Mmio &io, const ControllerReport &c, uint64_t barBytes) {
    return selectDma(io, c, barBytes, 0, 0, true);
}

MicDma::MicDma(Mmio &io, Delay &delay, const ControllerReport &c, MicDmaEndpoints endpoints)
    : io_(io), delay_(delay), endpoints_(endpoints),
      host_(io, delay, c, descriptor(c, endpoints.playback, endpoints.host), endpoints.hostTag()),
      pp_(c.capPP + kPpControl), linkCtl_(linkControlOffset(c, descriptor(c, endpoints.playback, endpoints.link))),
      mask_(couplingMask(c, endpoints)), hostIndex_(descriptor(c, endpoints.playback, endpoints.host)) {}

bool MicDma::linkControl(uint32_t mask, uint32_t bits) {
    const uint32_t old = io_.read32(linkCtl_);
    if (old == UINT32_MAX) return false;
    io_.write32(linkCtl_, (old & ~mask) | bits);
    for (unsigned i = 0; i < kLinkPolls; ++i) {
        delay_.sleep(3, 3);
        const uint32_t value = io_.read32(linkCtl_);
        if (value != UINT32_MAX && (value & mask) == bits) return true;
    }
    return false;
}

MicDmaStatus MicDma::prepare(const DmaRegion &bdl, const DmaRegion &data) {
    if (!mask_ || owned_ || !bdl.cpu || bdl.size < HdaS::BDL_ENTRY_BYTES * (kPcm4BufferBytes / kPcm4PeriodBytes) ||
        !data.cpu || data.size < kPcm4BufferBytes) return MicDmaStatus::Layout;
    const uint32_t pp = io_.read32(pp_);
    if (pp == UINT32_MAX) return MicDmaStatus::Layout;
    savedPp_ = pp & mask_;
    io_.write32(pp_, pp | mask_);
    owned_ = true;

    // Linux programs the PPC link descriptor, separate from the host's SDn.
    // Lunar Lake does not set SOF_INTEL_PROCEN_FMT_QUIRK.
    linkStopped_ = linkControl(kLinkRun, 0);
    if (!linkStopped_ || !linkControl(kLinkReset, kLinkReset) || !linkControl(kLinkReset, 0))
        return MicDmaStatus::LinkReset;
    if (!linkControl(kLinkTagMask, uint32_t(linkTag()) << kLinkTagShift)) return MicDmaStatus::LinkReset;
    io_.write16(linkCtl_ + kPplcFormat, kPcm4LinkStreamFormat);

    hostResult_ = host_.hwParams(bdl, data, kPcm4BufferBytes, kPcm4PeriodBytes, kPcm4HostStreamFormat);
    if (hostResult_ != StreamResult::Ok) {
        hostStopped_ = !host_.opened();
        return MicDmaStatus::HostParams;
    }
    ready_ = true;
    return MicDmaStatus::Ready;
}

MicDmaStatus MicDma::startHost() {
    if (!ready_ || (endpoints_.playback && !linkRunning_)) return MicDmaStatus::Layout;
    hostStopped_ = false; // stop required even if the acknowledgement times out
    hostResult_ = host_.start();
    return hostResult_ == StreamResult::Ok ? MicDmaStatus::Ready : MicDmaStatus::HostRun;
}

MicDmaStatus MicDma::startLink() {
    if (!ready_ || (!endpoints_.playback && !host_.running())) return MicDmaStatus::Layout;
    linkStopped_ = false;
    linkRunning_ = linkControl(kLinkRun, kLinkRun);
    return linkRunning_ ? MicDmaStatus::Ready : MicDmaStatus::LinkRun;
}

bool MicDma::stopHost() {
    if (!hostStopped_) {
        hostResult_ = host_.stop();
        hostStopped_ = hostResult_ == StreamResult::Ok;
    }
    return hostStopped_;
}

bool MicDma::stopLink() {
    if (!linkStopped_) linkStopped_ = linkControl(kLinkRun, 0);
    if (linkStopped_) linkRunning_ = false;
    return linkStopped_;
}

void MicDma::hostInterrupt() {
    bool period = false;
    host_.check(io_.read32(HdaS::INTSTS), period);
}

bool MicDma::release() {
    if (!owned_) return true;
    if (!hostStopped_ || !linkStopped_) return false;
    if (host_.opened()) {
        hostResult_ = host_.hwFree();
        if (hostResult_ != StreamResult::Ok) return false;
        const uint32_t sd = hostControlOffset(hostIndex_);
        io_.write32(sd + HdaS::SD_BDLPL, 0);
        io_.write32(sd + HdaS::SD_BDLPU, 0);
    }
    if (!linkControl(kLinkReset | kLinkTagMask, 0)) return false;
    const uint32_t pp = io_.read32(pp_);
    if (pp == UINT32_MAX) return false;
    io_.write32(pp_, (pp & ~mask_) | savedPp_);
    owned_ = ready_ = false;
    return true;
}
} // namespace Sof
} // namespace BigSurfAudio
