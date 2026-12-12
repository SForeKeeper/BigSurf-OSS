// SPDX-License-Identifier: BSD-3-Clause
#include "../SofCaptureTopology.hpp"
#include <cassert>
#include <fstream>
#include <vector>

using namespace BigSurfAudio::Sof;

void put32(uint8_t *p, uint32_t v) {
    for (unsigned byte = 0; byte < 4; ++byte) p[byte] = uint8_t(v >> (8 * byte));
}

void control(uint8_t *topology, size_t offset, uint32_t size) {
    put32(topology + offset - 32, 0x34464f53); // SOF4
    put32(topology + offset - 24, size);
    put32(topology + offset - 20, 0x0301a000);
    put32(topology + offset, size);
}

int main(int argc, char **argv) {
    std::vector<uint8_t> topology(kPcm4TopologyBytes);
    if (argc == 2) {
        std::ifstream file(argv[1], std::ios::binary | std::ios::ate);
        assert(file && file.tellg() == kPcm4TopologyBytes);
        file.seekg(0);
        assert(file.read(reinterpret_cast<char *>(topology.data()), topology.size()));
    } else {
        put32(topology.data(), 0x41536f43); // ASoC topology magic
        control(topology.data(), 0x20c6, 88);
        control(topology.data(), 0x0a3e, 788);
        control(topology.data(), 0x1866, 108);
    }
    const auto image = parsePcm4Topology(topology.data(), topology.size());
    assert(image.valid());
    assert(!parsePcm4Topology(nullptr, topology.size()).valid());
    assert(!parsePcm4Topology(topology.data(), topology.size() - 1).valid());
    topology[0x1866 - 32] ^= 1;
    assert(!parsePcm4Topology(topology.data(), topology.size()).valid());
    topology[0x1866 - 32] ^= 1;

    Pcm4Request r;
    Pcm4Resources resources;
    auto step = [&](Pcm4Step s, uint32_t primary, uint32_t extension, uint32_t bytes) {
        assert(buildPcm4Request(image, resources, s, r));
        assert(r.primary == primary && r.extension == extension && r.payloadBytes == bytes);
        assert((r.payload != nullptr) == (bytes != 0));
    };
    step(Pcm4Step::CreateLink, 0x11020006, 0x20000000, 28);
    step(Pcm4Step::InitAlh, 0x40020005, 0x2003f, 252);
    assert(r.words[9] == 0x1802 && r.words[15] == 0x12002);
    assert(r.words[17] == 0x1108 && r.words[18] == 1536);
    assert(r.words[21] == 1 && r.words[22] == 3 && r.words[23] == 3);
    assert(r.words[24] == 0x1000 && r.words[25] == 148 && r.words[26] == 0x101);
    assert(r.words[27] == 0 && r.words[28] == 1 && r.words[29] == 1);
    assert(r.words[30] == 3 && r.words[31] == 3 && r.words[62] == 0);
    step(Pcm4Step::InitEqIir, 0x40010012, 0x2000a, 40);
    step(Pcm4Step::SetEqIir, 0x44010012, 0x30000058, 88);
    assert(r.payload == image.eqiir);
    step(Pcm4Step::InitBridge, 0x40030005, 0x20015, 84);
    assert(r.words[17] == 0xffffffff);
    step(Pcm4Step::CreateHost, 0x11030006, 0x20000000, 28);
    step(Pcm4Step::InitTdfb, 0x40000016, 0x3001e, 120);
    assert(r.words[10] == 0x10001 && r.words[15] == 384 && r.words[23] == 384);
    step(Pcm4Step::SetTdfbAngle, 0x44000016, 0x3c90001c, 28);
    assert(r.words[6] == 6);
    step(Pcm4Step::SetTdfbBeam, 0x44000016, 0x3c80001c, 28);
    assert(r.words[6] == 1);
    step(Pcm4Step::SetTdfb, 0x44000016, 0x30000314, 788);
    assert(r.payload == image.tdfb);
    step(Pcm4Step::InitDrc, 0x40011000, 0x3000a, 40);
    step(Pcm4Step::SetDrcEnabled, 0x44011000, 0x3c80001c, 28);
    step(Pcm4Step::SetDrc, 0x44011000, 0x3000006c, 108);
    assert(r.payload == image.drc);
    step(Pcm4Step::InitHost, 0x40040005, 0x30015, 84);
    assert(r.words[17] == 0x100 && r.words[18] == 1536);
    step(Pcm4Step::BindDrcHost, 0x45011000, 0x40005, 0);
    step(Pcm4Step::BindTdfbDrc, 0x45000016, 0x11000, 0);
    step(Pcm4Step::BindBridgeTdfb, 0x45030005, 0x16, 0);
    step(Pcm4Step::BindEqBridge, 0x45010012, 0x30005, 0);
    step(Pcm4Step::BindAlhEq, 0x45020005, 0x10012, 0);
    step(Pcm4Step::PauseHost, 0x13030003, 0, 0);
    step(Pcm4Step::RunHost, 0x13030004, 0, 0);
    step(Pcm4Step::PauseLink, 0x13020003, 0, 0);
    step(Pcm4Step::RunLink, 0x13020004, 0, 0);
    step(Pcm4Step::ResetBoth, 0x13000002, 1, 12);
    assert(r.words[0] == 2 && r.words[1] == 3 && r.words[2] == 2);
    step(Pcm4Step::UnbindBridgeTdfb, 0x46030005, 0x16, 0);
    step(Pcm4Step::DeleteLink, 0x12020000, 0, 0);
    step(Pcm4Step::DeleteHost, 0x12030000, 0, 0);

    resources = {4, 5, 9, 12};
    step(Pcm4Step::InitAlh, 0x40020005, 0x4003f, 252);
    assert(r.words[27] == 8 && r.words[28] == 9);
    step(Pcm4Step::InitHost, 0x40040005, 0x50015, 84);
    assert(r.words[17] == 0x10b);
    resources.hostPipeline = resources.linkPipeline;
    assert(!buildPcm4Request(image, resources, Pcm4Step::InitHost, r));
    resources = {};
    resources.linkStreamTag = 0;
    assert(!buildPcm4Request(image, resources, Pcm4Step::InitAlh, r));
    resources = {};
    resources.hostStreamTag = 16;
    assert(!buildPcm4Request(image, resources, Pcm4Step::InitHost, r));
    assert(!buildPcm4Request({}, {}, Pcm4Step::InitHost, r));
    assert(!buildPcm4Request(image, {}, Pcm4Step::Count, r));
}
