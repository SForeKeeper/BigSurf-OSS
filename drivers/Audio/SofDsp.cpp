// SPDX-License-Identifier: BSD-3-Clause
#include "SofDsp.hpp"

namespace BigSurfAudio {
namespace Sof {
namespace {
// Linux LNL ACE 2.0, mtl.h, lnl.h and hda.h. These are BAR4 offsets unless
// stated otherwise. Only the host-managed primary core is touched.
constexpr uint32_t Subsystem = 0x1000, SubsystemSpa = 1u << 16, SubsystemCpa = 1u << 24;
constexpr uint32_t PowerControl = 0x1d18, PowerStatus = 0x1d1c, ShimPower = 1;
constexpr uint32_t Core = 0x178d04, CoreSpa = 1, CoreCpa = 1u << 8, CoreOwner = 3u << 24, HostOwner = 2u << 24;
constexpr uint32_t InterruptPointer = 0x1108, PointerMask = 0x1fffff, IrqStatus = 0x20, HostIpc = 1;
constexpr uint32_t HostIpcEnable = 0x1140;
constexpr uint32_t RxPrimary = 0x73200, RxAck = 0x73204, TxPrimary = 0x73210, TxAck = 0x73214;
constexpr uint32_t IpcControl = 0x73228, RxExtension = 0x73300, BusyDone = 1u << 31, IpcMask = 3;
constexpr uint32_t TxExtension = 0x73380, Uplink = 0x181000, Downlink = 0x188000;
constexpr uint32_t ReplyBit = 1u << 29, TargetAndType = 0x5f000000;
constexpr uint32_t LargeGet = 0x43000000, FirstBlock = 1u << 29, ConfigSize = 0xfffff;
constexpr uint32_t CommandUs = 500000;
constexpr uint32_t RomControl = 0x01000000, Purge = 0x4000;
constexpr uint32_t RomStatus = 0x160200, RomError = 0x160204, RomStateMask = 0xffffff;
constexpr uint32_t InitDone = 1, FirmwareEntered = 5;
// IPC4 global notification type 27, notification subtype FW_READY 8, from firmware.
constexpr uint32_t ReadyMask = 0x7fff0000, Ready = 0x1b080000;
constexpr uint32_t PpControl = 0x4, PpEnable = 1u << 30, PpInterrupt = 1u << 31;  // BAR0 PP capability
constexpr uint32_t ResetUs = 50000, RomAckUs = 500000, RomInitUs = 300000, RomEnteredUs = 3000000;
constexpr uint32_t ReadyUs = 2000000, PollUs = 500;

uint32_t le32(const uint8_t *p) {
    return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}

void update(Mmio &io, uint32_t reg, uint32_t mask, uint32_t value) {
    const uint32_t old = io.read32(reg), next = (old & ~mask) | value;
    if (next != old) io.write32(reg, next);
}

bool poll(Mmio &io, Delay &delay, uint32_t reg, uint32_t mask, uint32_t wanted, uint32_t timeout, uint32_t *last = nullptr) {
    const uint64_t start = delay.nowUs();
    do {
        const uint32_t value = io.read32(reg);
        if (last) *last = value;
        if (value != UINT32_MAX && (value & mask) == wanted) return true;
        if (delay.nowUs() - start >= timeout) return false;
        delay.sleep(PollUs, PollUs + 1);
    } while (true);
}

bool powerDown(Mmio &dsp, Delay &delay) {
    const uint32_t core = dsp.read32(Core);
    if (core != UINT32_MAX && (core & (CoreSpa | CoreCpa))) {
        update(dsp, Core, CoreSpa, 0);
        delay.sleep(1000, 1010);
        if (!poll(dsp, delay, Core, CoreCpa, 0, ResetUs)) return false;
    }
    update(dsp, Subsystem, SubsystemSpa, 0);
    delay.sleep(1000, 1010);
    return poll(dsp, delay, Subsystem, SubsystemCpa, 0, ResetUs);
}

bool notification(Mmio &dsp, Delay &delay, uint32_t route, BootReport &r) {
    const uint64_t start = delay.nowUs();
    do {
        // mtl_dsp_check_ipc_irq and mtl_ipc_irq_thread. Poll the same pending
        // status with HDA global IRQ delivery suppressed in this boot-only stage.
        const uint32_t irq = dsp.read32(route + IrqStatus);
        if (irq != UINT32_MAX && (irq & HostIpc)) {
            const uint32_t primary = dsp.read32(RxPrimary);
            if (primary != UINT32_MAX && (primary & BusyDone)) {
                r.notification = primary & ~BusyDone;
                r.extension = dsp.read32(RxExtension);
                dsp.write32(RxPrimary, primary);                  // W1C BUSY, mtl_ipc_host_done
                dsp.write32(RxAck, dsp.read32(RxAck) & ~BusyDone);  // forced acknowledgement
                if ((r.notification & ReadyMask) == Ready) return true;
            }
        }
        if (delay.nowUs() - start >= ReadyUs) return false;
        delay.sleep(PollUs, PollUs + 1);
    } while (true);
}
}  // namespace

Firmware parseFirmware(const uint8_t *image, size_t size) {
    // sof_ext_manifest4_hdr and ACE's SOF_MAN4_FW_HDR_OFFSET. The signed bytes
    // start after the external manifest. ROM, not the host, authenticates them.
    constexpr size_t manifestBytes = 16, headerOffset = 0x2000, headerBytes = 52;
    if (!image || size < manifestBytes || le32(image) != 0x31454124) return {};
    const size_t offset = le32(image + 4);
    if (offset < manifestBytes || offset > size || size - offset <= headerOffset + headerBytes ||
        size - offset > UINT32_MAX || (size - offset) % (2 * HdaS::BDL_ALIGN)) return {};
    const uint8_t *header = image + offset + headerOffset;
    const uint32_t length = le32(header + 4);
    if (le32(header) != 0x314d4124 || length < headerBytes || length >= size - offset - headerOffset) return {};
    Firmware f;
    f.payload = image + offset;
    f.bytes = uint32_t(size - offset);
    for (unsigned i = 0; i < 4; ++i) {
        const uint8_t *v = header + 28 + 2 * i;
        f.version[i] = uint16_t(v[0] | uint16_t(v[1]) << 8);
    }
    return f;
}

const char *statusName(Status s) {
    switch (s) {
    case Status::Ready: return "ready";
    case Status::NoImage: return "no-image";
    case Status::BadImage: return "bad-image";
    case Status::Layout: return "layout";
    case Status::ColdPowerDown: return "cold-power-down";
    case Status::SubsystemPower: return "subsystem-power";
    case Status::ShimPower: return "shim-power";
    case Status::LoaderPrepare: return "loader-prepare";
    case Status::CorePower: return "core-power";
    case Status::RomAck: return "rom-ack";
    case Status::InterruptRoute: return "interrupt-route";
    case Status::RomInit: return "rom-init";
    case Status::LoaderStart: return "loader-start";
    case Status::RomEntered: return "rom-entered";
    case Status::FirmwareReady: return "firmware-ready";
    case Status::Cleanup: return "cleanup";
    }
    return "unknown";
}

bool parseFirmwareConfigVersion(const uint8_t *data, size_t bytes, uint16_t (&version)[4]) {
    // FW_CONFIG is a sequence of IPC4 type/size/value tuples. Type zero is
    // the live firmware's version, as reported by sof_ipc4_query_fw_configuration.
    if (!data) return false;
    for (size_t offset = 0; bytes - offset >= 8;) {
        const uint32_t type = le32(data + offset), length = le32(data + offset + 4);
        offset += 8;
        if (length > bytes - offset) return false;
        if (type == 0 && length == 8) {
            for (size_t i = 0; i < 4; ++i)
                version[i] = uint16_t(uint32_t(data[offset + i * 2]) | uint32_t(data[offset + i * 2 + 1]) << 8);
            return true;
        }
        offset += length;
    }
    return false;
}

const char *statusName(IpcStatus s) {
    switch (s) {
    case IpcStatus::Ok: return "ok";
    case IpcStatus::Offline: return "offline";
    case IpcStatus::Invalid: return "invalid";
    case IpcStatus::Timeout: return "timeout";
    case IpcStatus::UnexpectedReply: return "unexpected-reply";
    case IpcStatus::FirmwareError: return "firmware-error";
    case IpcStatus::Overflow: return "overflow";
    }
    return "unknown";
}

void IpcTransport::acknowledge(uint32_t primary) {
    dsp_.write32(RxPrimary, primary | BusyDone);
    dsp_.write32(RxAck, dsp_.read32(RxAck) & ~BusyDone);
}

void IpcTransport::notification(uint32_t header, uint32_t extension) {
    ++session_.notifications;
    session_.lastNotification = header;
    session_.lastExtension = extension;
}

void IpcTransport::serviceIdle() {
    if (!session_.active || !session_.ipcUsable) return;
    const uint32_t done = dsp_.read32(TxAck);
    if (done != UINT32_MAX && (done & BusyDone)) dsp_.write32(TxAck, done);
    const uint32_t incoming = dsp_.read32(RxPrimary);
    if (incoming == UINT32_MAX || !(incoming & BusyDone)) return;
    if (incoming & ReplyBit) session_.ipcUsable = false;
    else notification(incoming & ~BusyDone, dsp_.read32(RxExtension));
    acknowledge(incoming);
}

IpcReply IpcTransport::send(uint32_t primary, uint32_t extension, const uint8_t *request,
                           size_t requestBytes, uint8_t *response, size_t responseCapacity) {
    if (!session_.active || !session_.ipcUsable) return {};
    const bool largeGet = (primary & TargetAndType) == LargeGet;
    if ((primary & (BusyDone | ReplyBit)) || (requestBytes && !request) ||
        (responseCapacity && (!response || !largeGet)) ||
        requestBytes > kMailboxBytes || responseCapacity > kMailboxBytes)
        return {IpcStatus::Invalid};

    const uint64_t start = delay_.nowUs();
    bool submitted = false, accepted = false;
    do {
        // The summary register selects Linux's interrupt thread. Here the host
        // masks HDA IRQ delivery, so poll the handshake registers themselves.
        const uint32_t done = dsp_.read32(TxAck);
        if (done != UINT32_MAX && (done & BusyDone)) {
            accepted |= submitted;
            dsp_.write32(TxAck, done);
        }
        const uint32_t incoming = dsp_.read32(RxPrimary);
        if (incoming != UINT32_MAX && (incoming & BusyDone)) {
            const uint32_t header = incoming & ~BusyDone;
            const uint32_t ext = dsp_.read32(RxExtension);
            if (header & ReplyBit) {
                IpcReply reply{IpcStatus::Ok, header, ext, 0};
                if (!submitted || ((header ^ primary) & TargetAndType)) {
                    session_.ipcUsable = false;
                    reply.status = IpcStatus::UnexpectedReply;
                } else if (reply.firmwareStatus()) {
                    reply.status = IpcStatus::FirmwareError;
                } else if (largeGet) {
                    reply.bytes = responseCapacity;
                    if ((ext & FirstBlock) && (ext & ConfigSize) < reply.bytes)
                        reply.bytes = ext & ConfigSize;
                    for (size_t offset = 0; offset < reply.bytes; offset += 4) {
                        const uint32_t word = dsp_.read32(Uplink + uint32_t(offset));
                        for (size_t i = 0; i < 4 && offset + i < reply.bytes; ++i)
                            response[offset + i] = uint8_t(word >> (8 * i));
                    }
                }
                acknowledge(incoming);
                return reply;
            }
            notification(header, ext);
            acknowledge(incoming);
        }
        if (!submitted && !(dsp_.read32(TxPrimary) & BusyDone)) {
            for (size_t offset = 0; offset < requestBytes; offset += 4) {
                uint32_t word = 0;
                for (size_t i = 0; i < 4 && offset + i < requestBytes; ++i)
                    word |= uint32_t(request[offset + i]) << (8 * i);
                dsp_.write32(Downlink + uint32_t(offset), word);
            }
            dsp_.write32(TxExtension, extension);
            dsp_.write32(TxPrimary, primary | BusyDone);
            submitted = true;
        }
        if (delay_.nowUs() - start >= CommandUs) break;
        delay_.sleep(PollUs, PollUs + 1);
    } while (true);
    session_.timeout = {uint32_t(delay_.nowUs() - start), dsp_.read32(session_.route + IrqStatus),
                        dsp_.read32(IpcControl), dsp_.read32(TxPrimary), dsp_.read32(TxAck),
                        dsp_.read32(RxPrimary), dsp_.read32(RxAck), submitted, accepted};
    session_.ipcUsable = false;
    return {IpcStatus::Timeout};
}

IpcReply IpcTransport::getBaseConfig(uint8_t parameter, uint8_t *response, size_t capacity) {
    if (!response || !capacity || capacity > ConfigSize) return {IpcStatus::Invalid};
    const uint32_t parameterField = uint32_t(parameter) << 20;
    size_t total = capacity, offset = 0;
    IpcReply reply;
    do {
        const size_t available = total - offset;
        const size_t chunk = available < kMailboxBytes ? available : kMailboxBytes;
        const uint32_t block = offset ? uint32_t(offset) : FirstBlock | uint32_t(capacity);
        reply = send(LargeGet, parameterField | block, nullptr, 0, response + offset, chunk);
        if (reply.status != IpcStatus::Ok) return reply;
        if (!offset && (reply.extension & FirstBlock)) {
            total = reply.extension & ConfigSize;
            if (total > capacity) return {IpcStatus::Overflow, reply.primary, reply.extension, total};
        }
        if (!reply.bytes && offset < total)
            return {IpcStatus::UnexpectedReply, reply.primary, reply.extension};
        offset += reply.bytes;
    } while (offset < total);
    reply.bytes = offset;
    return reply;
}

bool shutdown(Mmio &hda, Mmio &dsp, Delay &delay, Session &s, bool loaderQuiesced) {
    if (!s.active) return true;
    update(dsp, IpcControl, IpcMask, 0);
    update(dsp, HostIpcEnable, HostIpc, 0);
    update(dsp, s.route, HostIpc, 0);
    const bool down = powerDown(dsp, delay);
    if (down && loaderQuiesced) {
        update(hda, s.pp, s.ppMask, s.savedPp);
        update(hda, Hda::INTCTL, Hda::INT_GLOBAL_EN, s.savedInterrupt);
    }
    s.active = false;
    s.ipcUsable = false;
    return down;
}

BootReport boot(Mmio &hda, Mmio &dsp, Delay &delay, const ControllerReport &c,
                uint64_t hdaBytes, uint64_t dspBytes, const Firmware &f, const DmaRegion &bdl,
                const DmaRegion &data, Session *session) {
    BootReport r;
    if (!f.payload) { r.status = Status::BadImage; return r; }
    const unsigned index = c.inputStreams;
    if (!c.outputStreams || index >= 30 || !c.capPP || !c.capSPIB || dspBytes < kBarBytes ||
        hdaBytes < uint64_t(c.capPP) + PpControl + 4 ||
        hdaBytes < uint64_t(c.capSPIB) + HdaS::SPIB_BASE + HdaS::SPIB_INTERVAL * index + 4 ||
        hdaBytes < HdaS::SD_BASE + HdaS::SD_INTERVAL * (index + 1) ||
        !data.cpu || data.size < f.bytes || !bdl.cpu || bdl.size < 2 * HdaS::BDL_ENTRY_BYTES) return r;
    const uint32_t subsys = dsp.read32(Subsystem);
    if (subsys == UINT32_MAX) return r;
    if ((subsys & (SubsystemSpa | SubsystemCpa)) && !powerDown(dsp, delay)) {
        r.status = Status::ColdPowerDown;
        r.poweredDown = false;
        return r;
    }

    HdaHostStream stream(hda, delay, c, index, 1);  // hda-stream.c: first playback tag is one
    const uint32_t pp = c.capPP + PpControl;
    const uint32_t ppMask = PpEnable | PpInterrupt | (1u << index);
    const uint32_t savedPp = hda.read32(pp) & ppMask;
    const uint32_t savedInterrupt = hda.read32(Hda::INTCTL) & Hda::INT_GLOBAL_EN;
    update(hda, Hda::INTCTL, Hda::INT_GLOBAL_EN, 0);
    update(hda, pp, ppMask, PpEnable | (1u << index));

    uint32_t route = 0;
    bool coreTouched = false, routeTouched = false;
    const auto run = [&]() -> Status {
        update(dsp, Subsystem, SubsystemSpa, SubsystemSpa);
        delay.sleep(1000, 1010);
        if (!poll(dsp, delay, Subsystem, SubsystemCpa, SubsystemCpa, ResetUs)) return Status::SubsystemPower;
        update(dsp, PowerControl, ShimPower, ShimPower);
        delay.sleep(1000, 1010);
        if (!poll(dsp, delay, PowerStatus, ShimPower, ShimPower, ResetUs)) return Status::ShimPower;

        for (uint32_t i = 0; i < f.bytes; ++i) data.cpu[i] = f.payload[i];
        r.stream = stream.codeLoaderParams(bdl, data, f.bytes);
        if (r.stream != StreamResult::Ok) return Status::LoaderPrepare;
        dsp.write32(TxPrimary, BusyDone | RomControl | Purge);  // (tag - 1) << 9 is zero
        coreTouched = true;
        update(dsp, Core, CoreOwner, HostOwner);
        update(dsp, Core, CoreSpa, CoreSpa);
        delay.sleep(1000, 1010);
        if (!poll(dsp, delay, Core, CoreCpa, CoreCpa, ResetUs)) return Status::CorePower;
        if (!poll(dsp, delay, TxAck, BusyDone, BusyDone, RomAckUs)) return Status::RomAck;
        dsp.write32(TxAck, BusyDone);

        route = dsp.read32(InterruptPointer) & PointerMask;
        if (!route || (route & 3) || uint64_t(route) + IrqStatus + 4 > dspBytes) return Status::InterruptRoute;
        routeTouched = true;
        update(dsp, route, HostIpc, HostIpc);  // no SoundWire interrupt consumer in this stage
        if (!poll(dsp, delay, route, HostIpc, HostIpc, ResetUs)) return Status::InterruptRoute;
        update(dsp, HostIpcEnable, HostIpc, HostIpc);
        if (!poll(dsp, delay, HostIpcEnable, HostIpc, HostIpc, ResetUs)) return Status::InterruptRoute;
        update(dsp, IpcControl, IpcMask, IpcMask);
        if (!poll(dsp, delay, RomStatus, RomStateMask, InitDone, RomInitUs, &r.lastRom)) return Status::RomInit;
        r.stream = stream.start();
        if (r.stream != StreamResult::Ok) return Status::LoaderStart;
        r.romEntered = poll(dsp, delay, RomStatus, RomStateMask, FirmwareEntered, RomEnteredUs, &r.lastRom);
        return r.romEntered ? Status::Ready : Status::RomEntered;
    };
    r.status = run();
    if (coreTouched && !r.romEntered) r.romError = dsp.read32(RomError);
    if (stream.opened()) {
        const StreamResult stopped = stream.stop();
        r.dmaStopped = stopped == StreamResult::Ok;
        const StreamResult released = r.dmaStopped ? stream.hwFree() : stopped;
        r.streamReleased = released == StreamResult::Ok;
        if (!r.streamReleased && r.stream == StreamResult::Ok) r.stream = released;
    }
    if (r.status == Status::Ready && r.streamReleased) {
        r.firmwareReady = notification(dsp, delay, route, r);
        if (!r.firmwareReady) r.status = Status::FirmwareReady;
    }
    if (session && r.status == Status::Ready && r.streamReleased) {
        *session = {route, pp, ppMask, savedPp, savedInterrupt, true, true};
        r.poweredDown = false;
        return r;
    }
    if (routeTouched) {
        update(dsp, IpcControl, IpcMask, 0);
        update(dsp, HostIpcEnable, HostIpc, 0);
        update(dsp, route, HostIpc, 0);
    }
    r.poweredDown = powerDown(dsp, delay);
    if (r.dmaStopped) {
        update(hda, pp, ppMask, savedPp);
        update(hda, Hda::INTCTL, Hda::INT_GLOBAL_EN, savedInterrupt);
    }
    if (r.status == Status::Ready && (!r.streamReleased || !r.poweredDown)) r.status = Status::Cleanup;
    return r;
}
}  // namespace Sof
}  // namespace BigSurfAudio
