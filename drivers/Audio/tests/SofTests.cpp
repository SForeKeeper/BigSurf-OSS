// SPDX-License-Identifier: BSD-3-Clause
#include "Check.hpp"
#include "HdaModel.hpp"
#include "../SofDsp.hpp"
#include "../Stages.hpp"
#include <algorithm>
#include <fstream>
#include <iterator>

using namespace BigSurfAudio;

namespace {
constexpr uint32_t kIndex = 11, kStream = HdaS::SD_BASE + kIndex * HdaS::SD_INTERVAL;
constexpr uint32_t kPp = 0x804, kSpib = 0x700 + 8 + kIndex * 8, kLoaderBit = 1u << kIndex;
constexpr uint32_t kPayload = 0x3000, kExtBytes = 0x10;
constexpr uint32_t kDspReset = 0x1000, kCore = 0x178d04, kRom = 0x160200, kTx = 0x73210, kTxAck = 0x73214;
constexpr uint32_t kRx = 0x73200, kRxAck = 0x73204, kRoute = 0x11400, kBit31 = 1u << 31;
void store(uint8_t *p, uint32_t v) {
    for (unsigned i = 0; i < 4; ++i) p[i] = uint8_t(v >> (i * 8));
}

std::vector<uint8_t> signedShape() {
    std::vector<uint8_t> image(kExtBytes + kPayload, 0);
    store(image.data(), 0x31454124);
    store(image.data() + 4, kExtBytes);
    uint8_t *header = image.data() + kExtBytes + 0x2000;
    store(header, 0x314d4124);
    store(header + 4, 52);
    store(header + 28, 0x000e0002);
    store(header + 32, 0x00010001);
    return image;
}

struct Host final : HdaModel::Controller {
    bool rejectStart = false, stuckRun = false;
    std::vector<std::pair<bool, uint32_t>> order;

    void write32(uint32_t o, uint32_t v) override {
        order.emplace_back(false, o);
        if (o == kStream) {
            if (rejectStart) v &= ~HdaS::CTL_DMA_START;
            if (stuckRun && (regs[o] & HdaS::CTL_DMA_START)) v |= HdaS::CTL_DMA_START;
        }
        HdaModel::Controller::write32(o, v);
    }
};

struct Dsp final : HdaModel::Controller {
    Host &host;
    bool ack = true, enter = true, ready = true, powered = true;
    Dsp(Host &h) : host(h) {
        regs[0x1108] = kRoute;
        regs[0x73300] = 0x1234;
    }

    void write32(uint32_t o, uint32_t v) override {
        host.order.emplace_back(true, o);
        if (o == kDspReset) {
            v &= ~(1u << 24);
            if (powered && (v & (1u << 16))) v |= 1u << 24;
        } else if (o == 0x1d18) {
            regs[0x1d1c] = v & 1;
        } else if (o == kCore) {
            v &= ~0x100;
            if (v & 1) {
                v |= 0x100;
                regs[kTxAck] = ack ? kBit31 : 0;
                regs[kRom] = 0x55000001;
            }
        } else if (o == kTxAck || o == kRx) {
            if (v & kBit31) v = regs[o] & ~kBit31;   // W1C
        }
        HdaModel::Controller::write32(o, v);
    }

    uint32_t read32(uint32_t o) override {
        if (o == kRom && enter && (host.regs[kStream] & HdaS::CTL_DMA_START)) {
            regs[kRom] = 0x50000005;
            if (ready) {
                regs[kRoute + 0x20] = 1;
                regs[kRx] = kBit31 | 0x1b080000;
            }
        }
        return HdaModel::Controller::read32(o);
    }
};

struct Rig {
    Host hda;
    Dsp dsp{hda};
    ControllerReport controller;
    std::vector<uint8_t> image = signedShape(), bdl = std::vector<uint8_t>(4096), data = std::vector<uint8_t>(kPayload);
    Rig() {
        controller.inputStreams = kIndex;
        controller.outputStreams = 9;
        controller.capPP = 0x800;
        controller.capSPIB = 0x700;
        hda.regs[Hda::INTCTL] = Hda::INT_GLOBAL_EN;
    }
    Sof::BootReport run(Sof::Session *session = nullptr) {
        return Sof::boot(hda, dsp, hda, controller, 0x80000, Sof::kBarBytes,
                         Sof::parseFirmware(image.data(), image.size()),
                         {0x100000, bdl.data(), uint32_t(bdl.size())}, {0x101000, data.data(), uint32_t(data.size())},
                         session);
    }
};
}  // namespace

TEST(sof_stage_owns_no_codec_pcm_or_device_path) {
    CHECK(stageFor(9) && stageFor(9)->steps == (kStepDiscovery | kStepSofBoot));
    CHECK(stageFor(10) && stageFor(10)->steps == (kStepDiscovery | kStepSofBoot | kStepSofIpc));
    CHECK(stageFor(6) && !(stageFor(6)->steps & kStepSofBoot));
}

TEST(sof_persistent_loader_releases_dma_and_keeps_ipc_until_shutdown) {
    Rig t;
    Sof::Session session;
    const auto r = t.run(&session);
    CHECK(r.status == Sof::Status::Ready && r.streamReleased && r.dmaStopped && !r.poweredDown);
    CHECK(session.active && session.ipcUsable && t.dsp.regs[kCore] & 0x100);
    CHECK(!(t.hda.regs[kStream] & HdaS::CTL_DMA_START));
    CHECK(Sof::shutdown(t.hda, t.dsp, t.hda, session));
    CHECK(!session.active && !session.ipcUsable && !(t.dsp.regs[kCore] & 0x100));
    CHECK(t.hda.regs[kPp] == 0 && t.hda.regs[Hda::INTCTL] == Hda::INT_GLOBAL_EN);
}

TEST(sof_shutdown_leaves_route_isolated_after_later_loader_fails_to_quiesce) {
    Rig t;
    Sof::Session session;
    CHECK(t.run(&session).status == Sof::Status::Ready);
    CHECK(Sof::shutdown(t.hda, t.dsp, t.hda, session, false));
    CHECK(!(t.dsp.regs[kCore] & 0x100));
    CHECK(t.hda.regs[kPp] == ((1u << 30) | kLoaderBit));
    CHECK(!(t.hda.regs[Hda::INTCTL] & Hda::INT_GLOBAL_EN));
}

namespace {
struct IpcDsp final : HdaModel::Controller {
    bool dropReply = false, notifyFirst = false, summaryMasked = false;
    uint32_t responseStatus = 0, replyTypeXor = 0;
    uint32_t pendingReply = 0;
    std::vector<uint32_t> commands, extensions;

    void write32(uint32_t reg, uint32_t value) override {
        if (reg == kTx) {
            commands.push_back(value);
            extensions.push_back(regs[0x73380]);
            regs[kTxAck] = kBit31;
            if (!dropReply) {
                pendingReply = ((value & 0x5f000000) | 0xa0000000 | responseStatus) ^ replyTypeXor;
                if (notifyFirst) {
                    regs[kRx] = 0x9b090001;
                    regs[0x73300] = 0x1234;
                } else reply();
            }
            value = 0; // DSP cleared the host doorbell.
        } else if (reg == kRx || reg == kTxAck) {
            CHECK(value & kBit31);
            value = regs[reg] & ~kBit31;
        } else if (reg == kRxAck && pendingReply) {
            reply();
        }
        HdaModel::Controller::write32(reg, value);
    }

    uint32_t read32(uint32_t reg) override {
        if (reg == kRoute + 0x20)
            return !summaryMasked && ((regs[kRx] | regs[kTxAck]) & kBit31) != 0;
        return HdaModel::Controller::read32(reg);
    }

    void reply() {
        regs[kRx] = pendingReply;
        pendingReply = 0;
        const bool first = (extensions.back() & 0x20000000) != 0;
        regs[0x73300] = first ? 0x20901004 : 0x10901000; // 4100 bytes, then offset 4096
        regs[0x181000] = first ? 0x11223344 : 0xa5a5fa00;
    }
};
}

TEST(sof_ipc_large_reply_reads_both_mailbox_blocks_and_acknowledges_notification) {
    IpcDsp dsp;
    dsp.notifyFirst = true;
    dsp.summaryMasked = true;
    Sof::Session session;
    session.route = kRoute;
    session.active = session.ipcUsable = true;
    Sof::IpcTransport ipc(dsp, dsp, session);
    std::vector<uint8_t> bytes(8192);
    const auto r = ipc.getBaseConfig(9, bytes.data(), bytes.size());
    CHECK(r.status == Sof::IpcStatus::Ok && r.bytes == 4100);
    CHECK(bytes[0] == 0x44 && bytes[3] == 0x11 && bytes[4097] == 0xfa && bytes[4099] == 0xa5);
    CHECK((dsp.extensions == std::vector<uint32_t>{0x20902000, 0x00901000}));
    CHECK((dsp.commands == std::vector<uint32_t>{0xc3000000, 0xc3000000}));
    CHECK(session.notifications == 2 && session.lastNotification == 0x1b090001 && session.lastExtension == 0x1234);
    CHECK(dsp.writes(kTxAck) == 2 && dsp.writes(kRx) == 4 && dsp.writes(kRxAck) == 4);
}

TEST(sof_ipc_rejects_unmatched_reply_and_bounded_timeout_without_reusing_channel) {
    for (const bool drop : {false, true}) {
        IpcDsp dsp;
        dsp.dropReply = drop;
        dsp.replyTypeXor = 0x01000000;
        Sof::Session session;
        session.route = kRoute;
        session.active = session.ipcUsable = true;
        Sof::IpcTransport ipc(dsp, dsp, session);
        const uint8_t payload[] = {0xab, 0xcd, 0xfe};
        const auto r = ipc.send(0x44001234, 0x209f0003, payload, sizeof(payload), nullptr, 0);
        CHECK(r.status == (drop ? Sof::IpcStatus::Timeout : Sof::IpcStatus::UnexpectedReply));
        CHECK(dsp.regs[0x188000] == 0x00fecdab && dsp.clock <= 500000);
        CHECK(ipc.send(0x44001234, 0, nullptr, 0, nullptr, 0).status == Sof::IpcStatus::Offline);
        CHECK(dsp.commands.size() == 1);
        if (drop)
            CHECK(session.timeout.elapsedUs == 500000 && session.timeout.submitted && session.timeout.accepted &&
                  session.timeout.tx == 0 && session.timeout.rx == 0);
    }
}

TEST(sof_ipc_idle_and_explicit_rejections_keep_notifications_separate_from_replies) {
    IpcDsp dsp;
    Sof::Session session;
    session.route = kRoute;
    session.active = session.ipcUsable = true;
    Sof::IpcTransport ipc(dsp, dsp, session);
    dsp.regs[kRx] = 0x9b0b0000;
    dsp.regs[0x73300] = 0x71;
    ipc.serviceIdle();
    CHECK(session.ipcUsable && session.notifications == 1 && session.lastExtension == 0x71);
    CHECK(dsp.writes(kRx) == 1 && dsp.writes(kRxAck) == 1);

    dsp.responseStatus = 15;
    const auto rejected = ipc.send(0x18000000, 0, nullptr, 0, nullptr, 0);
    CHECK(rejected.status == Sof::IpcStatus::FirmwareError && rejected.firmwareStatus() == 15);
    CHECK(session.ipcUsable);
    dsp.responseStatus = 0;
    CHECK(ipc.send(0x18000000, 0, nullptr, 0, nullptr, 0).status == Sof::IpcStatus::Ok);
    dsp.regs[kRx] = 0xb8000000;
    ipc.serviceIdle();
    CHECK(!session.ipcUsable && session.notifications == 1);
}

TEST(sof_config_reads_runtime_version_from_tlv_and_rejects_truncation) {
    uint8_t data[28] = {};
    store(data, 3);
    store(data + 4, 4);
    store(data + 12, 0);
    store(data + 16, 8);
    store(data + 20, 0x000e0002);
    store(data + 24, 0x00010001);
    uint16_t version[4] = {};
    CHECK(Sof::parseFirmwareConfigVersion(data, sizeof(data), version));
    CHECK(version[0] == 2 && version[1] == 14 && version[2] == 1 && version[3] == 1);
    CHECK(!Sof::parseFirmwareConfigVersion(data, sizeof(data) - 1, version));
    store(data + 4, UINT32_MAX);
    CHECK(!Sof::parseFirmwareConfigVersion(data, sizeof(data), version));
}

TEST(sof_firmware_parser_rejects_invalid_offsets_and_header) {
    auto image = signedShape();
    const auto f = Sof::parseFirmware(image.data(), image.size());
    CHECK(f.payload == image.data() + kExtBytes && f.bytes == kPayload);
    CHECK(f.version[0] == 2 && f.version[1] == 14 && f.version[2] == 1 && f.version[3] == 1);
    CHECK(!Sof::parseFirmware(image.data(), 15).payload && !Sof::parseFirmware(image.data(), image.size() - 1).payload);
    store(image.data() + kExtBytes + 0x2004, 0xffffffff);
    CHECK(!Sof::parseFirmware(image.data(), image.size()).payload);
    store(image.data() + 4, 0xffffffff);
    CHECK(!Sof::parseFirmware(image.data(), image.size()).payload);
}

TEST(sof_rom_dma_and_firmware_ready_are_distinct_and_cleanup_is_bounded) {
    Rig t;
    const auto r = t.run();
    CHECK(r.status == Sof::Status::Ready && r.romEntered && r.firmwareReady);
    CHECK(r.lastRom == 0x50000005 && r.notification == 0x1b080000 && r.extension == 0x1234);
    CHECK(r.dmaStopped && r.streamReleased && r.poweredDown);
    CHECK(t.dsp.regs[kTx] == 0x81004000 && t.dsp.writes(kTxAck) == 1 && t.dsp.writes(kRx) == 1 && t.dsp.writes(kRxAck) == 1);
    const auto writes = [&](bool dsp, uint32_t reg) {
        return std::find(t.hda.order.begin(), t.hda.order.end(), std::make_pair(dsp, reg));
    };
    CHECK(writes(true, kDspReset) < writes(true, 0x1d18) && writes(true, 0x1d18) < writes(false, kSpib));
    CHECK(writes(false, kSpib) < writes(true, kTx) && writes(true, kTx) < writes(true, kCore));
    CHECK(writes(true, kCore) < writes(true, kTxAck) && writes(true, kTxAck) < writes(true, kRoute));
    CHECK(writes(true, kRoute) < writes(true, kRx) && writes(true, kRx) < writes(true, kRxAck));
    CHECK(t.hda.regs[kStream + HdaS::SD_CBL] == kPayload && t.hda.regs[kStream + HdaS::SD_LVI] == 1);
    CHECK(t.bdl[8] == 0 && t.bdl[9] == 0x18 && t.bdl[12] == 0 && t.bdl[28] == 0);
    CHECK(t.hda.regs[kSpib] == 0 && t.hda.regs[kPp] == 0 && t.hda.regs[Hda::INTCTL] == Hda::INT_GLOBAL_EN);
    CHECK(std::equal(t.data.begin(), t.data.end(), t.image.begin() + kExtBytes));
    CHECK(!(t.dsp.regs[kDspReset] & (1u << 24)) && !(t.dsp.regs[kCore] & 0x100));
    CHECK(t.hda.operations <= 100 && t.dsp.operations <= 80 && t.hda.clock <= 10000);
}

TEST(sof_timeout_and_loader_failures_release_only_acquired_resources) {
    for (const auto failure : {Sof::Status::SubsystemPower, Sof::Status::RomAck, Sof::Status::LoaderStart,
                              Sof::Status::RomEntered, Sof::Status::FirmwareReady}) {
        Rig t;
        t.dsp.powered = failure != Sof::Status::SubsystemPower;
        t.dsp.ack = failure != Sof::Status::RomAck;
        t.hda.rejectStart = failure == Sof::Status::LoaderStart;
        t.dsp.enter = failure != Sof::Status::RomEntered;
        t.dsp.ready = failure != Sof::Status::FirmwareReady;
        const auto r = t.run();
        CHECK(r.status == failure && r.dmaStopped && r.streamReleased && r.poweredDown && !r.firmwareReady);
        CHECK(t.hda.regs[kPp] == 0 && t.hda.regs[Hda::INTCTL] == Hda::INT_GLOBAL_EN);
        CHECK(t.hda.clock < 3100000);
        if (failure == Sof::Status::FirmwareReady) CHECK(r.romEntered);
    }
}

TEST(sof_stuck_dma_does_not_recouple_or_reenable_interrupt_delivery) {
    Rig t;
    t.hda.stuckRun = true;
    const auto r = t.run();
    CHECK(r.status == Sof::Status::Cleanup && r.romEntered && !r.dmaStopped && !r.streamReleased);
    CHECK(r.poweredDown && !r.firmwareReady);
    CHECK(t.hda.regs[kPp] == ((1u << 30) | kLoaderBit) && !(t.hda.regs[Hda::INTCTL] & Hda::INT_GLOBAL_EN));
}

int main(int argc, char **argv) {
    if (argc == 2) {
        std::ifstream input(argv[1], std::ios::binary);
        const std::vector<uint8_t> actual(std::istreambuf_iterator<char>(input), {});
        const auto f = Sof::parseFirmware(actual.data(), actual.size());
        CHECK(f.bytes == 0xf8000 && f.version[0] == 2 && f.version[1] == 14 && f.version[2] == 1 && f.version[3] == 1);
    }
    return Check::run();
}
