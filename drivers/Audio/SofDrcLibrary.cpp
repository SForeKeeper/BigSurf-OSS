// SPDX-License-Identifier: BSD-3-Clause
#include "SofDrcLibrary.hpp"
#include "SofCaptureTopology.hpp"
#include "SofDsp.hpp"

namespace BigSurfAudio {
namespace Sof {
namespace {
constexpr uint32_t kPrepareLibrary = 25u << 24, kLoadLibrary = 24u << 24; // ipc4/header.h
constexpr uint32_t kLibraryIdShift = 16;
constexpr uint32_t kFifoSize = 0x10, kBaseFirmwareTimeoutUs = 3000000;
constexpr uint32_t kPpControl = 4, kPpEnabled = 1u << 30;
constexpr uint32_t kDrcManifestBytes = 108, kDrcHeaderOffset = 0x2000;
constexpr uint8_t kDrcUuid[] = {0xda, 0xe4, 0x6e, 0xb3, 0x6f, 0x00, 0xf9, 0x47,
                                0xa0, 0x6d, 0xfe, 0xcb, 0xe2, 0xd8, 0xb6, 0xce};
static_assert(kPcm4DrcModule == (uint16_t(kDrcLibraryId) << 12), "DRC module in library slot one");

uint32_t little32(const uint8_t *p) {
    return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}

bool fifoReady(Mmio &hda, Delay &delay, uint32_t registerOffset) {
    const uint64_t start = delay.nowUs();
    do {
        const uint16_t size = hda.read16(registerOffset);
        if (size && size != UINT16_MAX) return true;
        if (delay.nowUs() - start >= kBaseFirmwareTimeoutUs) return false;
        delay.sleep(HdaS::POLL_INTERVAL_US, HdaS::POLL_INTERVAL_US + 1);
    } while (true);
}
} // namespace

DrcLibrary parseDrcLibrary(const uint8_t *image, size_t size) {
    const auto firmware = parseFirmware(image, size);
    if (!firmware.payload || firmware.bytes != kDrcLibraryPayloadBytes ||
        size - firmware.bytes != kDrcManifestBytes ||
        firmware.version[0] != 2 || firmware.version[1] != 14 ||
        firmware.version[2] != 1 || firmware.version[3] != 1) return {};
    const uint8_t *header = firmware.payload + kDrcHeaderOffset;
    // Linux assigns each module its manifest ordinal, then adds the library
    // slot. This signed image contains exactly one DRC module at ordinal zero.
    constexpr uint32_t kBinaryHeaderBytes = 52;
    if (little32(header + 4) != kBinaryHeaderBytes || little32(header + 36) != 1) return {};
    const uint8_t *module = header + kBinaryHeaderBytes;
    if (little32(module) != 0x454d4124 || little32(module + 4) != 0x00435244) return {}; // $AME, DRC
    for (unsigned i = 0; i < sizeof(kDrcUuid); ++i)
        if (module[12 + i] != kDrcUuid[i]) return {};
    return {firmware.payload, firmware.bytes};
}

LibraryReport loadDrcLibrary(Mmio &hda, Delay &delay, const ControllerReport &c,
                             uint64_t hdaBytes, const DrcLibrary &library,
                             const DmaRegion &bdl, const DmaRegion &data,
                             LibraryTransport &transport, DrcLibraryState &state) {
    LibraryReport r;
    if (state == DrcLibraryState::Loaded) {
        r.status = LibraryStatus::Loaded;
        r.reused = true;
        return r;
    }
    if (state == DrcLibraryState::NeedsReset) {
        r.status = LibraryStatus::NeedsReset;
        // A preceding failure may have left the stream in DMA ownership.
        r.dmaStopped = r.streamReleased = false;
        return r;
    }
    if (!library.payload || library.bytes != kDrcLibraryPayloadBytes) {
        r.status = LibraryStatus::InvalidImage;
        return r;
    }
    const unsigned index = c.inputStreams;
    if (!c.outputStreams || index >= 30 || !c.capPP || !c.capSPIB ||
        hdaBytes < uint64_t(c.capPP) + kPpControl + 4 ||
        hdaBytes < uint64_t(c.capSPIB) + HdaS::SPIB_BASE + HdaS::SPIB_INTERVAL * index + 4 ||
        hdaBytes < HdaS::SD_BASE + HdaS::SD_INTERVAL * (index + 1) ||
        !data.cpu || data.size < library.bytes || !bdl.cpu || bdl.size < 2 * HdaS::BDL_ENTRY_BYTES ||
        (data.device & (HdaS::BDL_ALIGN - 1)) || (bdl.device & (HdaS::BDL_ALIGN - 1))) return r;

    HdaHostStream stream(hda, delay, c, index, 1); // first playback tag, like the base loader
    const uint32_t ctl = stream.ctl();
    const uint32_t pp = c.capPP + kPpControl, ppMask = kPpEnabled | (1u << index);
    const uint32_t oldPp = hda.read32(pp);
    if (ctl == UINT32_MAX || (ctl & HdaS::CTL_DMA_START) || oldPp == UINT32_MAX) return r;
    hda.write32(pp, oldPp | ppMask);

    const auto run = [&]() -> LibraryStatus {
        r.stream = stream.codeLoaderParams(bdl, data, library.bytes);
        if (r.stream != StreamResult::Ok) return LibraryStatus::DmaPrepare;
        for (uint32_t i = 0; i < library.bytes; ++i) data.cpu[i] = library.payload[i];

        const uint32_t dmaId = stream.tag() - 1;
        r.prepareReply = transport.request(kPrepareLibrary | dmaId);
        if (r.prepareReply == LibraryReply::Ok) {
            const uint32_t sd = HdaS::SD_BASE + HdaS::SD_INTERVAL * index;
            r.fifoReady = fifoReady(hda, delay, sd + kFifoSize);
            // Linux records a readiness timeout but lets LOAD_LIBRARY decide.
        } else if (r.prepareReply != LibraryReply::Unsupported) {
            if (r.prepareReply == LibraryReply::Indeterminate) state = DrcLibraryState::NeedsReset;
            return LibraryStatus::PrepareIpc;
        }

        // A failed DMA start or missing load reply can leave firmware prepared
        // or partially loaded. Capture must not reuse that DSP session.
        state = DrcLibraryState::NeedsReset;
        r.stream = stream.start();
        if (r.stream != StreamResult::Ok) return LibraryStatus::DmaStart;
        r.loadReply = transport.request(kLoadLibrary | (uint32_t(kDrcLibraryId) << kLibraryIdShift) | dmaId);
        return r.loadReply == LibraryReply::Ok ? LibraryStatus::Loaded : LibraryStatus::LoadIpc;
    };
    r.status = run();
    if (stream.opened()) {
        r.cleanup = stream.stop();
        r.dmaStopped = r.cleanup == StreamResult::Ok;
        if (r.dmaStopped) r.cleanup = stream.hwFree();
        r.streamReleased = r.cleanup == StreamResult::Ok;
    }
    if (r.streamReleased) {
        // Linux's loader cleanup clears the BDL addresses and stream control.
        const uint32_t sd = HdaS::SD_BASE + HdaS::SD_INTERVAL * index;
        hda.write32(sd + HdaS::SD_BDLPL, 0);
        hda.write32(sd + HdaS::SD_BDLPU, 0);
        hda.write32(sd + HdaS::SD_CTL, 0);
        hda.write32(pp, (hda.read32(pp) & ~ppMask) | (oldPp & ppMask));
    } else {
        state = DrcLibraryState::NeedsReset;
        if (r.status == LibraryStatus::Loaded) r.status = LibraryStatus::DmaCleanup;
    }
    if (r.status == LibraryStatus::Loaded) state = DrcLibraryState::Loaded;
    return r;
}
} // namespace Sof
} // namespace BigSurfAudio
