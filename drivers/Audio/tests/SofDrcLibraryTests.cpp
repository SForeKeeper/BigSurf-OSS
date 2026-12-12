// SPDX-License-Identifier: BSD-3-Clause
#include "../SofDrcLibrary.hpp"
#include "HdaModel.hpp"
#include <cassert>
#include <cstring>
#include <fstream>

using namespace BigSurfAudio;
using namespace BigSurfAudio::Sof;

namespace {
constexpr uint32_t kStreamIndex = 11, kStream = HdaS::SD_BASE + kStreamIndex * HdaS::SD_INTERVAL;
constexpr uint32_t kSpib = 0x700 + HdaS::SPIB_BASE + kStreamIndex * HdaS::SPIB_INTERVAL;
constexpr uint32_t kPp = 0x804, kPriorPp = 0xc0000010;
constexpr uint32_t kPrepare = 0x19000000, kLoad = 0x18010000;
constexpr size_t kManifestBytes = 108;
constexpr size_t kModuleOffset = kManifestBytes + 0x2000 + 52;

void put32(uint8_t *p, uint32_t v) {
    for (unsigned i = 0; i < 4; ++i) p[i] = uint8_t(v >> (i * 8));
}

std::vector<uint8_t> signedShape() {
    std::vector<uint8_t> image(kManifestBytes + kDrcLibraryPayloadBytes, 0);
    put32(image.data(), 0x31454124);
    put32(image.data() + 4, kManifestBytes);
    uint8_t *header = image.data() + kManifestBytes + 0x2000;
    put32(header, 0x314d4124);
    put32(header + 4, 52);
    put32(header + 28, 0x000e0002);
    put32(header + 32, 0x00010001);
    put32(header + 36, 1);
    uint8_t *module = image.data() + kModuleOffset;
    const uint8_t guid[] = {0xda, 0xe4, 0x6e, 0xb3, 0x6f, 0x00, 0xf9, 0x47,
                            0xa0, 0x6d, 0xfe, 0xcb, 0xe2, 0xd8, 0xb6, 0xce};
    put32(module, 0x454d4124);
    put32(module + 4, 0x00435244);
    std::memcpy(module + 12, guid, sizeof(guid));
    return image;
}

struct Host : HdaModel::Controller {
    bool rejectRun = false, stuckRun = false, rejectReset = false;
    unsigned fifoReads = 0, fifoReadyAfter = 3;

    uint16_t read16(uint32_t o) override {
        if (o == kStream + 0x10)
            return ++fifoReads >= fifoReadyAfter ? 0x80 : 0;
        return HdaModel::Controller::read16(o);
    }

    void write32(uint32_t o, uint32_t v) override {
        if (o == kStream + HdaS::SD_CTL) {
            if (rejectRun) v &= ~HdaS::CTL_DMA_START;
            if (stuckRun && (regs[o] & HdaS::CTL_DMA_START)) v |= HdaS::CTL_DMA_START;
            if (rejectReset) v &= ~HdaS::CTL_CRST;
        }
        HdaModel::Controller::write32(o, v);
    }
};

struct Fixture : LibraryTransport {
    const DrcLibrary &library;
    explicit Fixture(const DrcLibrary &input) : library(input) {
        hda.inputStreams = kStreamIndex;
        hda.outputStreams = 4;
        hda.capPP = 0x800;
        hda.capSPIB = 0x700;
        host.regs[kPp] = kPriorPp;
    }

    Host host;
    ControllerReport hda;
    DrcLibraryState state = DrcLibraryState::Empty;
    LibraryReply prepare = LibraryReply::Ok, load = LibraryReply::Ok;
    bool failStop = false, failFree = false;
    std::vector<uint32_t> ipc;
    uint8_t bdl[4096] = {};
    uint8_t dma[kDrcLibraryPayloadBytes] = {};

    LibraryReply request(uint32_t primary) override {
        ipc.push_back(primary);
        const auto ctl = host.regs[kStream];
        assert(host.regs[kPp] & (1u << kStreamIndex));
        assert(host.regs[kSpib] == library.bytes);
        assert(host.regs[kStream + HdaS::SD_CBL] == library.bytes);
        assert(!std::memcmp(dma, library.payload, library.bytes));
        assert(bdl[12] == 0 && bdl[28] == 0); // both BDLEs suppress IOC
        if (primary == kPrepare) {
            assert(!(ctl & HdaS::CTL_DMA_START));
            return prepare;
        }
        assert(primary == kLoad && (ctl & HdaS::CTL_DMA_START));
        host.stuckRun = failStop;
        host.rejectReset = failFree;
        return load;
    }

    LibraryReport run() {
        return loadDrcLibrary(host, host, hda, 0x1000, library, {0x100000, bdl, sizeof(bdl)},
                              {0x200000, dma, sizeof(dma)}, *this, state);
    }

    void released(const LibraryReport &r) {
        assert(r.dmaStopped && r.streamReleased && r.cleanup == StreamResult::Ok);
        assert(host.regs[kPp] == kPriorPp && host.regs[kSpib] == 0);
        assert(host.regs[kStream] == 0 && host.regs[kStream + HdaS::SD_BDLPL] == 0);
        assert(host.regs[kStream + HdaS::SD_BDLPU] == 0);
    }
};
} // namespace

int main(int argc, char **argv) {
    auto bytes = signedShape();
    if (argc == 2) {
        std::ifstream file(argv[1], std::ios::binary | std::ios::ate);
        assert(file && file.tellg() == std::streamoff(bytes.size()));
        file.seekg(0);
        assert(file.read(reinterpret_cast<char *>(bytes.data()), bytes.size()));
    }
    const auto library = parseDrcLibrary(bytes.data(), bytes.size());
    assert(library.payload == bytes.data() + kManifestBytes && library.bytes == kDrcLibraryPayloadBytes);
    assert(!parseDrcLibrary(bytes.data(), bytes.size() - 1).payload);
    bytes[kModuleOffset + 12] ^= 1;
    assert(!parseDrcLibrary(bytes.data(), bytes.size()).payload);
    bytes[kModuleOffset + 12] ^= 1;

    {
        Fixture f(library);
        const auto r = f.run();
        assert(r.status == LibraryStatus::Loaded && !r.reused && r.fifoReady);
        assert(f.ipc == (std::vector<uint32_t>{kPrepare, kLoad}));
        assert(f.state == DrcLibraryState::Loaded && f.host.fifoReads == 3);
        f.released(r);
        const auto operations = f.host.operations;
        assert(f.run().reused && f.host.operations == operations && f.ipc.size() == 2);
    }
    {
        Fixture f(library);
        f.prepare = LibraryReply::Unsupported;
        const auto r = f.run();
        assert(r.status == LibraryStatus::Loaded && !r.fifoReady && !f.host.fifoReads);
        assert(f.ipc == (std::vector<uint32_t>{kPrepare, kLoad}));
        f.released(r);
    }
    {
        Fixture f(library);
        f.host.fifoReadyAfter = 100000;
        const auto r = f.run();
        assert(r.status == LibraryStatus::Loaded && !r.fifoReady && f.host.clock >= 3000000);
        assert(f.ipc.size() == 2);
        f.released(r);
    }
    {
        Fixture f(library);
        f.prepare = LibraryReply::Rejected;
        const auto r = f.run();
        assert(r.status == LibraryStatus::PrepareIpc && f.state == DrcLibraryState::Empty && f.ipc.size() == 1);
        f.released(r);
    }
    {
        Fixture f(library);
        f.prepare = LibraryReply::Indeterminate;
        const auto r = f.run();
        assert(r.status == LibraryStatus::PrepareIpc && f.state == DrcLibraryState::NeedsReset && f.ipc.size() == 1);
        f.released(r);
        const auto operations = f.host.operations;
        assert(f.run().status == LibraryStatus::NeedsReset && f.host.operations == operations);
    }
    {
        Fixture f(library);
        f.load = LibraryReply::Rejected;
        const auto r = f.run();
        assert(r.status == LibraryStatus::LoadIpc && f.state == DrcLibraryState::NeedsReset && f.ipc.size() == 2);
        f.released(r);
    }
    {
        Fixture f(library);
        f.host.rejectRun = true;
        const auto r = f.run();
        assert(r.status == LibraryStatus::DmaStart && f.state == DrcLibraryState::NeedsReset && f.ipc.size() == 1);
        f.released(r);
    }
    {
        Fixture f(library);
        f.failStop = true;
        const auto r = f.run();
        assert(r.status == LibraryStatus::DmaCleanup && f.state == DrcLibraryState::NeedsReset);
        assert(!r.dmaStopped && !r.streamReleased && f.host.regs[kSpib] == library.bytes);
        assert(f.host.regs[kStream + HdaS::SD_BDLPL] != 0);
        assert(f.host.regs[kPp] & (1u << kStreamIndex));
    }
    {
        Fixture f(library);
        f.failFree = true;
        const auto r = f.run();
        assert(r.status == LibraryStatus::DmaCleanup && f.state == DrcLibraryState::NeedsReset);
        assert(r.dmaStopped && !r.streamReleased && f.host.regs[kSpib] == library.bytes);
    }
    {
        Fixture f(library);
        f.host.regs[kStream] = HdaS::CTL_DMA_START;
        const auto r = f.run();
        assert(r.status == LibraryStatus::Layout && f.ipc.empty() && f.host.writes(kPp) == 0);
    }
}
