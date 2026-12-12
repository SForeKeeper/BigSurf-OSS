// SPDX-License-Identifier: BSD-3-Clause
#include "../SofPlaybackTopology.hpp"
#include "../OutputStage.hpp"
#include <cassert>
#include <fstream>
#include <sstream>
#include <vector>

using namespace BigSurfAudio::Sof;

namespace {
void put32(uint8_t *p, uint32_t word) {
    for (unsigned i = 0; i < 4; ++i) p[i] = uint8_t(word >> (8 * i));
}

void syntheticControl(uint8_t *topology, size_t header, uint32_t size) {
    put32(topology + header, 0x34464f53);
    put32(topology + header + 8, size);
    put32(topology + header + 12, 0x0301a000);
    put32(topology + header + 32, size);
}

void compareCapture(const char *file, const Pcm2Topology &image) {
    std::ifstream trace(file);
    assert(trace);
    for (unsigned i = 0; i < unsigned(Pcm2Step::Count); ++i) {
        const auto step = Pcm2Step(i);
        if (step == Pcm2Step::InitCeiling || step == Pcm2Step::CloseCeiling ||
            step == Pcm2Step::BindCeilingAlh || step == Pcm2Step::OpenHostGate ||
            step == Pcm2Step::ReadHostGate) continue;
        Pcm2Request r;
        assert(buildPcm2Request(image, {}, step, r));
        std::string line;
        assert(std::getline(trace, line));
        std::istringstream captured(line);
        uint32_t primary = 0, extension = 0;
        assert(captured >> std::hex >> primary >> extension);
        // Those are the only deliberate differences to stock PCM2.
        if (step == Pcm2Step::CreateLink) {
            assert(primary == 0x1101000c);
            primary += 2;
        } else if (step == Pcm2Step::BindDrcCeiling) {
            assert(extension == 0x10005);
            extension = 0x20007;
        }
        assert(r.primary == primary && r.extension == extension);
        std::vector<uint8_t> expected;
        for (uint32_t word; captured >> std::hex >> word;) {
            const size_t n = expected.size();
            expected.resize(n + 4);
            put32(expected.data() + n, word);
        }
        assert(expected.size() == r.payloadBytes);
        if (step == Pcm2Step::InitHostGate) {
            assert(expected[44] == 0xff && expected[47] == 0x7f);
            put32(expected.data() + 44, 0);
        } else if (step == Pcm2Step::CloseHostGate) {
            assert(expected[4] == 0xff && expected[7] == 0x7f);
            put32(expected.data() + 4, 0);
        }
        for (size_t j = 0; j < expected.size(); ++j) assert(r.payload[j] == expected[j]);
    }
    std::string extra;
    assert(!std::getline(trace, extra));
}
} // namespace

int main(int argc, char **argv) {
    std::vector<uint8_t> blob(kPcm2TopologyBytes);
    if (argc >= 2) {
        std::ifstream file(argv[1], std::ios::binary | std::ios::ate);
        assert(file && file.tellg() == kPcm2TopologyBytes);
        file.seekg(0);
        assert(file.read(reinterpret_cast<char *>(blob.data()), blob.size()));
    } else {
        put32(blob.data(), 0x41536f43);
        syntheticControl(blob.data(), 0x14a6, 88);
        syntheticControl(blob.data(), 0x17aa, 56);
        syntheticControl(blob.data(), 0x1a8e, 108);
        for (size_t i = 0; i < 7; ++i) put32(blob.data() + 0x14a6 + 32 + 60 + 4 * i, BigSurfAudio::Hp::kWords[i]);
    }
    const auto image = parsePcm2Topology(blob.data(), blob.size());
    assert(image.valid());
    assert(!parsePcm2Topology(blob.data(), blob.size() - 1).valid());
    assert(!parsePcm2Topology(nullptr, blob.size()).valid());
    blob[0x14a6 + 32 + 60] ^= 1;
    assert(!parsePcm2Topology(blob.data(), blob.size()).valid());
    blob[0x14a6 + 32 + 60] ^= 1;

    Pcm2Request r;
    Pcm2Resources resources{6, 9, 2, 13};
    assert(buildPcm2Request(image, resources, Pcm2Step::InitHost, r));
    assert(r.extension == 0x60015 && r.words[17] == 1);
    assert(buildPcm2Request(image, resources, Pcm2Step::InitAlh, r));
    assert(r.extension == 0x9003f && r.words[17] == 0x1007 && r.words[27] == 12 && r.words[28] == 13);
    assert(buildPcm2Request(image, resources, Pcm2Step::InitCeiling, r));
    assert(r.primary == 0x40020007 && r.extension == 0x90010 && r.words[11] == 0);
    assert(buildPcm2Request(image, resources, Pcm2Step::CloseCeiling, r));
    assert(r.primary == 0x44020007 && r.extension == 0x30000018 && r.words[1] == 0);
    assert(buildPcm2Request(image, resources, Pcm2Step::BindCeilingAlh, r));
    assert(r.primary == 0x45020007 && r.extension == 0x10005);
    assert(!buildPcm2Request(image, {6, 6, 2, 13}, Pcm2Step::CreateHost, r));
    assert(buildPcm2Request(image, {6, 9, 2, 2}, Pcm2Step::InitAlh, r));
    assert(r.words[27] == 1 && r.words[28] == 2);

    unsigned fu = 0;
    assert(buildPcm2Ceiling(0, r, fu));
    assert(r.primary == 0x44020007 && r.words[1] == (67909395u & ~0xffu) && fu == 0x2f);
    const uint32_t target = r.words[1];
    buildPcm2CeilingRead(r);
    assert(r.primary == 0x43020007 && r.extension == 0x20000030 && !r.payloadBytes);
    uint8_t payload[kPcm2CeilingReadBytes] = {};
    put32(payload + 4, target);
    put32(payload + 24, 1);
    put32(payload + 28, target);
    uint32_t values[2] = {};
    assert(checkPcm2CeilingRead(payload, sizeof(payload), target, values));
    put32(payload + 28, target + 1);
    assert(!checkPcm2CeilingRead(payload, sizeof(payload), target, values));
    assert(buildPcm2Ceiling(40, r, fu));
    assert(r.words[1] == 0x7fffffff && fu == 0x2f);
    assert(buildPcm2Ceiling(74, r, fu));
    assert(r.words[1] == 0x7fffffff && fu == 0x51);
    assert(buildPcm2Ceiling(80, r, fu));
    assert(r.words[1] == 0x7fffffff && fu == 0x57);
    assert(!buildPcm2Ceiling(81, r, fu));
    assert(!buildPcm2Ceiling(~0u, r, fu));
    assert(pcm2HostVolumeGain(0, 87) == 0);
    assert(pcm2HostVolumeGain(87, 87) == 0x7fffffff);
    assert(pcm2HostVolumeGain(55, 87) == 0x08138500); // -24 dB
    assert(pcm2HostVolumeGain(7, 87) == 0x0020c400);  // -60 dB
    if (argc >= 3) compareCapture(argv[2], image);
}
