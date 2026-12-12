// SPDX-License-Identifier: BSD-3-Clause
// Intel-signed Lunar Lake IPC4 library required by the PCM4 capture graph.
#pragma once
#include "HdaStream.hpp"

namespace BigSurfAudio {
const uint8_t *sofDrcLibrary(size_t &size);

namespace Sof {
constexpr uint8_t kDrcLibraryId = 1;
constexpr uint32_t kDrcLibraryPayloadBytes = 57344;

struct DrcLibrary {
    const uint8_t *payload = nullptr;
    uint32_t bytes = 0;
};
DrcLibrary parseDrcLibrary(const uint8_t *image, size_t size);

// The caller adapts the live transport's synchronous, empty-mailbox request.
// Unsupported represents the firmware's explicit EOPNOTSUPP reply; a missing
// or uncorrelated reply is indeterminate.
enum class LibraryReply : uint8_t { Ok, Unsupported, Rejected, Indeterminate };
class LibraryTransport {
public:
    virtual LibraryReply request(uint32_t primary) = 0;
protected:
    ~LibraryTransport() = default;
};

enum class DrcLibraryState : uint8_t { Empty, Loaded, NeedsReset };
enum class LibraryStatus : uint8_t {
    Loaded, InvalidImage, Layout, NeedsReset, DmaPrepare, PrepareIpc, DmaStart, LoadIpc, DmaCleanup
};

struct LibraryReport {
    LibraryStatus status = LibraryStatus::Layout;
    LibraryReply prepareReply = LibraryReply::Indeterminate, loadReply = LibraryReply::Indeterminate;
    StreamResult stream = StreamResult::Ok, cleanup = StreamResult::Ok;
    bool reused = false, fifoReady = false;
    bool dmaStopped = true, streamReleased = true;
};

// Serialize this with the other HDA/DSP operations after persistent firmware
// boot. The caller owns the first playback stream as a private code loader,
// its DMA buffers and the DSP lifetime. Retain buffers if dmaStopped or
// streamReleased is false; recover the controller before borrowing them again.
// Reset state to Empty only after a fresh DSP reset/boot with DMA quiesced.
LibraryReport loadDrcLibrary(Mmio &hda, Delay &delay, const ControllerReport &controller,
                             uint64_t hdaBytes, const DrcLibrary &library,
                             const DmaRegion &bdl, const DmaRegion &data,
                             LibraryTransport &transport, DrcLibraryState &state);
} // namespace Sof
} // namespace BigSurfAudio
