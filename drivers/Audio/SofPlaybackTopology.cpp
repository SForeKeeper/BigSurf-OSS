// SPDX-License-Identifier: BSD-3-Clause
#include "SofPlaybackTopology.hpp"
#include "OutputStage.hpp"

namespace BigSurfAudio {
namespace Sof {
namespace {
// ALSA SOF4 byte-control header offsets in the pinned one-amp topology.
constexpr size_t HighPassOffset = 0x14a6, FirOffset = 0x17aa, DrcOffset = 0x1a8e;
constexpr uint32_t HighPassBytes = 88, FirBytes = 56, DrcBytes = 108;
constexpr uint32_t Host = 5, Alh = 0x10005, HostGate = 7, LinkGain = 0x10007, Ceiling = 0x20007;
constexpr uint32_t MixIn = 3, MixOut = 4, HighPass = 18, Fir = 19, Drc = 0x1000;
constexpr uint32_t HostFormat = 0x12002, LinkFormat = 0x1802;
constexpr uint32_t FrameBytes = kPcm2Rate / 1000 * kPcm2Channels * 4;
// Signed firmware module 7 is LL GAIN (40 instances). The Linux LL task
// allocation includes the pipe, instance, rounded LL task, eight list
// links, one task-list item and eight audio queues.
constexpr uint32_t GainPages = (448 + 12 + 128 + 8 * 12 + 12 + 8 * (128 + FrameBytes) + 4095) / 4096;
static_assert(GainPages == 2, "The extra GAIN instance needs two pipeline pages");

uint32_t little32(const uint8_t *p) {
    return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}

const uint8_t *control(const uint8_t *header, uint32_t bytes) {
    const uint8_t *payload = header + 32;
    return little32(header) == 0x34464f53 && little32(header + 4) == 0 &&
           little32(header + 8) == bytes && little32(header + 12) == 0x0301a000 &&
           little32(payload) == bytes ? payload : nullptr;
}

void wordsPayload(Pcm2Request &r, unsigned count) {
    r.payload = reinterpret_cast<const uint8_t *>(r.words);
    r.payloadBytes = count * sizeof(uint32_t);
}

void format(uint32_t *words, uint32_t config) {
    words[0] = kPcm2Rate;
    words[1] = 32;
    words[2] = 0xffffff10;
    words[3] = 1;
    words[4] = 0;
    words[5] = config;
}

void init(Pcm2Request &r, uint32_t module, uint8_t pipeline, uint32_t count, uint32_t cycles = 0) {
    r.primary = 0x40000000 | module;
    r.extension = uint32_t(pipeline) << 16 | count;
    wordsPayload(r, count);
    r.words[0] = cycles;
    r.words[1] = r.words[2] = FrameBytes;
    format(r.words + 4, HostFormat);
}

void gateway(Pcm2Request &r, uint32_t module, uint8_t pipeline, uint32_t count,
             uint32_t node, uint32_t outputFormat) {
    init(r, module, pipeline, count, 7442);
    r.words[3] = 1;
    format(r.words + 10, outputFormat);
    r.words[17] = node;
    r.words[18] = 4 * FrameBytes;
    r.words[19] = count - 20;
}

void config(Pcm2Request &r, uint32_t module, uint8_t parameter, const uint8_t *payload, uint32_t bytes) {
    r.primary = 0x44000000 | module;
    r.extension = 0x30000000 | uint32_t(parameter) << 20 | bytes;
    r.payload = payload;
    r.payloadBytes = bytes;
}

void gain(uint32_t *words, uint32_t q31) {
    words[0] = 0xffffffff; // All channels.
    words[1] = q31;
    words[2] = 2;
    words[4] = 200000;
}

void setGain(Pcm2Request &r, uint32_t module, uint32_t q31) {
    gain(r.words, q31);
    wordsPayload(r, 6);
    config(r, module, 0, r.payload, r.payloadBytes);
}

void bind(Pcm2Request &r, uint32_t source, uint32_t sink) {
    r.primary = 0x45000000 | source;
    r.extension = sink;
}
} // namespace

Pcm2Topology parsePcm2Topology(const uint8_t *data, size_t size) {
    if (!data || size != kPcm2TopologyBytes || little32(data) != 0x41536f43) return {};
    const auto *highPass = control(data + HighPassOffset, HighPassBytes);
    if (!highPass) return {};
    for (size_t i = 0; i < sizeof(Hp::kWords) / sizeof(Hp::kWords[0]); ++i)
        if (little32(highPass + 60 + 4 * i) != Hp::kWords[i]) return {};
    return {highPass, control(data + FirOffset, FirBytes), control(data + DrcOffset, DrcBytes)};
}

uint32_t pcm2HostVolumeGain(unsigned step, unsigned ceilingStep) {
    if (!step) return 0;
    if (step >= ceilingStep) return 0x7fffffff;
    const unsigned attenuation = ceilingStep - step;
    // The existing SOF gain table spans 40 steps (30 dB) in Q2.30.
    uint64_t gain = uint32_t(Level::kSampleGain[Level::kSampleTop - attenuation % Level::kSampleTop]);
    for (unsigned steps = attenuation; steps >= Level::kSampleTop; steps -= Level::kSampleTop)
        gain = (gain * Level::kSampleGain[0]) >> 30;
    return (uint32_t(2 * gain) - 1) & ~0xffu;
}

bool buildPcm2Ceiling(unsigned level, Pcm2Request &r, unsigned &fu21Step) {
    r = {};
    if (level > Level::kZeroDb) return false;
    fu21Step = Sof::fu21Ceiling(level);
    const auto q30 = uint32_t(Level::kSampleGain[Level::sampleLevel(level)]);
    const uint32_t q31 = 2 * q30 - 1;
    // The SOF GAIN ABI allows an internal Q1.23 implementation. Align the
    // attenuated target down so conversion and readback cannot round it up.
    setGain(r, Ceiling, q31 == 0x7fffffff ? q31 : q31 & ~0xffu);
    return true;
}

void buildPcm2CeilingRead(Pcm2Request &r) {
    r = {};
    r.primary = 0x43000000 | Ceiling;
    r.extension = 0x20000000 | kPcm2CeilingReadBytes; // first block, parameter IPC4_VOLUME
}

bool checkPcm2CeilingRead(const uint8_t *data, size_t bytes, uint32_t expected, uint32_t (&gains)[2]) {
    if (!data || bytes != kPcm2CeilingReadBytes) return false;
    if (little32(data) != 0 || little32(data + 24) != 1) return false;
    gains[0] = little32(data + 4);
    gains[1] = little32(data + 28);
    return gains[0] == expected && gains[1] == expected;
}

bool buildPcm2Request(const Pcm2Topology &t, const Pcm2Resources &resources, Pcm2Step step, Pcm2Request &r,
                      uint32_t hostGain) {
    r = {};
    const auto host = resources.hostPipeline, link = resources.linkPipeline;
    const auto hostTag = resources.hostStreamTag, linkTag = resources.linkStreamTag;
    if (!t.valid() || host == link || !hostTag || hostTag > 15 || !linkTag || linkTag > 15)
        return false;

    switch (step) {
    case Pcm2Step::CreateHost:
    case Pcm2Step::CreateLink: {
        const bool isHost = step == Pcm2Step::CreateHost;
        // The archived link uses 12 pages. The added LL peak-volume module
        // uses two more under Linux's sof_ipc4_update_resource_usage formula.
        r.primary = 0x11000000 | uint32_t(isHost ? host : link) << 16 | (isHost ? 7 : 12 + GainPages);
        r.extension = 0x20000000;
        wordsPayload(r, 7);
        r.words[0] = 0x01000007;
        r.words[3] = 0x00030003;
        break;
    }
    case Pcm2Step::InitHost: gateway(r, Host, host, 21, hostTag - 1, HostFormat); break;
    case Pcm2Step::InitHostGate:
        init(r, HostGate, host, 16, 6266);
        gain(r.words + 10, 0);
        break;
    case Pcm2Step::CloseHostGate: setGain(r, HostGate, 0); break;
    case Pcm2Step::InitMixIn: init(r, MixIn, host, 10, 2344); break;
    case Pcm2Step::InitMixOut: init(r, MixOut, link, 10); break;
    case Pcm2Step::InitLinkGain:
        init(r, LinkGain, link, 16, 6266);
        gain(r.words + 10, 0x7fffffff);
        break;
    case Pcm2Step::SetLinkGain: setGain(r, LinkGain, 0x7fffffff); break;
    case Pcm2Step::InitHighPass: init(r, HighPass, link, 10); break;
    case Pcm2Step::SetHighPass: config(r, HighPass, 0, t.highPass, HighPassBytes); break;
    case Pcm2Step::InitFir: init(r, Fir, link, 10); break;
    case Pcm2Step::SetFir: config(r, Fir, 0, t.fir, FirBytes); break;
    case Pcm2Step::InitDrc: init(r, Drc, link, 10); break;
    case Pcm2Step::EnableDrc:
        wordsPayload(r, 7);
        r.words[0] = 0x00010000;
        r.words[6] = 1;
        config(r, Drc, 200, r.payload, r.payloadBytes);
        break;
    case Pcm2Step::SetDrc: config(r, Drc, 0, t.drc, DrcBytes); break;
    case Pcm2Step::InitCeiling:
        init(r, Ceiling, link, 16, 6266);
        gain(r.words + 10, 0);
        break;
    case Pcm2Step::CloseCeiling: setGain(r, Ceiling, 0); break;
    case Pcm2Step::InitAlh:
        gateway(r, Alh, link, 63, 0x1000 | kPcm2AlhIndex, LinkFormat);
        r.words[21] = 1;
        r.words[22] = uint32_t(kPcm2Link) << 8 | kPcm2Pdi;
        r.words[23] = kPcm2ChannelMask;
        r.words[24] = 0x1000;
        r.words[25] = 148;
        r.words[26] = 0x101;
        r.words[27] = linkTag - 1;
        r.words[28] = linkTag;
        r.words[29] = 1;
        r.words[30] = r.words[22];
        r.words[31] = r.words[23];
        break;
    case Pcm2Step::BindHostGate: bind(r, Host, HostGate); break;
    case Pcm2Step::BindGateMixIn: bind(r, HostGate, MixIn); break;
    case Pcm2Step::BindMixInMixOut: bind(r, MixIn, MixOut); break;
    case Pcm2Step::BindMixOutGain: bind(r, MixOut, LinkGain); break;
    case Pcm2Step::BindGainHighPass: bind(r, LinkGain, HighPass); break;
    case Pcm2Step::BindHighPassFir: bind(r, HighPass, Fir); break;
    case Pcm2Step::BindFirDrc: bind(r, Fir, Drc); break;
    case Pcm2Step::BindDrcCeiling: bind(r, Drc, Ceiling); break;
    case Pcm2Step::BindCeilingAlh: bind(r, Ceiling, Alh); break;
    case Pcm2Step::OpenHostGate: setGain(r, HostGate, hostGain); break;
    case Pcm2Step::PauseLink: r.primary = 0x13000003 | uint32_t(link) << 16; break;
    case Pcm2Step::RunLink: r.primary = 0x13000004 | uint32_t(link) << 16; break;
    case Pcm2Step::PauseHost: r.primary = 0x13000003 | uint32_t(host) << 16; break;
    case Pcm2Step::RunHost: r.primary = 0x13000004 | uint32_t(host) << 16; break;
    case Pcm2Step::ResetBoth:
        r.primary = 0x13000002;
        r.extension = 1;
        wordsPayload(r, 3);
        r.words[0] = 2;
        r.words[1] = link;
        r.words[2] = host;
        break;
    case Pcm2Step::UnbindMix: r.primary = 0x46000000 | MixIn; r.extension = MixOut; break;
    case Pcm2Step::DeleteHost: r.primary = 0x12000000 | uint32_t(host) << 16; break;
    case Pcm2Step::DeleteLink: r.primary = 0x12000000 | uint32_t(link) << 16; break;
    case Pcm2Step::ReadHostGate:
        r.primary = 0x43000000 | HostGate;
        r.extension = 0x20000000 | kPcm2CeilingReadBytes;
        break;
    case Pcm2Step::Count:
    default: return false;
    }
    return true;
}
} // namespace Sof
} // namespace BigSurfAudio
