// SPDX-License-Identifier: BSD-3-Clause
// Silent, cold Lunar Lake SOF IPC4 base firmware boot. No audio routes.
#pragma once
#include "HdaStream.hpp"

namespace BigSurfAudio {
const uint8_t *sofFirmware(size_t &size);

namespace Sof {
constexpr uint32_t kBarBytes = 0x200000;
constexpr uint32_t kBdlBytes = 4096;

struct Firmware {
    const uint8_t *payload = nullptr;
    uint32_t bytes = 0;
    uint16_t version[4] = {};
};
Firmware parseFirmware(const uint8_t *image, size_t size);
bool parseFirmwareConfigVersion(const uint8_t *data, size_t bytes, uint16_t (&version)[4]);

enum class Status : uint8_t {
    Ready, NoImage, BadImage, Layout, ColdPowerDown, SubsystemPower, ShimPower, LoaderPrepare,
    CorePower, RomAck, InterruptRoute, RomInit, LoaderStart, RomEntered, FirmwareReady, Cleanup
};
const char *statusName(Status status);

struct BootReport {
    Status status = Status::Layout;
    StreamResult stream = StreamResult::Ok;
    bool romEntered = false, firmwareReady = false;
    bool dmaStopped = true, streamReleased = true, poweredDown = true;
    uint32_t lastRom = 0, romError = 0, notification = 0, extension = 0;
};

enum class IpcStatus : uint8_t { Ok, Offline, Invalid, Timeout, UnexpectedReply, FirmwareError, Overflow };
const char *statusName(IpcStatus status);

struct IpcReply {
    IpcStatus status = IpcStatus::Offline;
    uint32_t primary = 0, extension = 0;
    size_t bytes = 0;
    uint32_t firmwareStatus() const { return primary & 0xffffff; }
};

struct IpcTimeout {
    uint32_t elapsedUs = 0, irq = 0, control = 0, tx = 0, done = 0, rx = 0, rxAck = 0;
    bool submitted = false, accepted = false;
};

struct Session {
    uint32_t route = 0, pp = 0, ppMask = 0, savedPp = 0, savedInterrupt = 0;
    bool active = false, ipcUsable = false;
    uint32_t notifications = 0, lastNotification = 0, lastExtension = 0;
    IpcTimeout timeout{};
};

// The caller serializes operations for one controller. A timeout invalidates
// the session's IPC channel until power-down, since a late reply has no ID.
class IpcTransport {
    Mmio &dsp_;
    Delay &delay_;
    Session &session_;
    void acknowledge(uint32_t primary);
    void notification(uint32_t header, uint32_t extension);
public:
    static constexpr size_t kMailboxBytes = 4096;
    IpcTransport(Mmio &dsp, Delay &delay, Session &session) : dsp_(dsp), delay_(delay), session_(session) {}
    IpcReply send(uint32_t primary, uint32_t extension, const uint8_t *request, size_t requestBytes,
                  uint8_t *response, size_t responseCapacity);
    IpcReply getBaseConfig(uint8_t parameter, uint8_t *response, size_t capacity);
    void serviceIdle();
};

bool shutdown(Mmio &hda, Mmio &dsp, Delay &delay, Session &session, bool loaderQuiesced = true);

// A persistent session keeps a successful DSP online after releasing the
// loader. The caller remains responsible for powering down on stop.
BootReport boot(Mmio &hda, Mmio &dsp, Delay &delay, const ControllerReport &controller,
                uint64_t hdaBytes, uint64_t dspBytes, const Firmware &firmware,
                const DmaRegion &bdl, const DmaRegion &data, Session *session = nullptr);
}  // namespace Sof
}  // namespace BigSurfAudio
