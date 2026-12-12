// SPDX-License-Identifier: BSD-3-Clause
#include "SofCaptureTopology.hpp"

namespace BigSurfAudio {
namespace Sof {
namespace {
// SOF4 control headers and byte slices in the pinned 12,422-byte topology.
// Linux ipc4-control sends the payload without the 32-byte ALSA SOF ABI header.
constexpr uint32_t kEqiirOffset = 0x20c6, kEqiirBytes = 88;
constexpr uint32_t kTdfbOffset = 0x0a3e, kTdfbBytes = 788;
constexpr uint32_t kDrcOffset = 0x1866, kDrcBytes = 108;
constexpr uint32_t kSof4 = 0x34464f53, kControlAbi = 0x0301a000;

constexpr uint16_t kCopier = 5, kEqIir = 18, kTdfb = 22;
// Linux allocated distinct instances of copier on the two pipelines. This
// fixed graph owns these names for the lifetime of an exclusive DSP session.
constexpr uint32_t module(uint16_t id, uint8_t instance) {
    return uint32_t(instance) << 16 | id;
}
constexpr uint32_t kAlh = module(kCopier, 2), kEq = module(kEqIir, 1);
constexpr uint32_t kBridge = module(kCopier, 3), kHost = module(kCopier, 4);
constexpr uint32_t kBeamformer = module(kTdfb, 0), kDrc = module(kPcm4DrcModule, 1);
constexpr uint32_t kBytesPerMillisecond = kPcm4Rate / 1000 * kPcm4Channels * 4;
constexpr uint32_t kDmaBytes = 4 * kBytesPerMillisecond;
constexpr uint32_t kHostFormat = 0x12002, kLinkFormat = 0x1802;
constexpr uint32_t kCopierCycles = 7442;
constexpr uint32_t kHostInputNode = 0x100, kAlhInputNode = 0x1100;
constexpr uint32_t kDmaConfigTlv = 0x1000;
constexpr uint32_t kAlhMapDevice = uint32_t(kPcm4Link) << 8 | kPcm4Pdi;

uint32_t little32(const uint8_t *p) {
    return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}

const uint8_t *control(const uint8_t *p, uint32_t bytes) {
    const auto *header = p - 32;
    return little32(header) == kSof4 && little32(header + 4) == 0 &&
           little32(header + 8) == bytes && little32(header + 12) == kControlAbi &&
           little32(p) == bytes ? p : nullptr;
}

void wordsPayload(Pcm4Request &r, uint32_t count) {
    r.payload = reinterpret_cast<const uint8_t *>(r.words);
    r.payloadBytes = count * sizeof(uint32_t);
}

void setFormat(uint32_t *words, uint32_t format) {
    words[0] = kPcm4Rate;
    words[1] = 32;         // container depth; valid width is in fmt_cfg
    words[2] = 0xffffff10; // channel map: front left/right
    words[3] = 1;          // stereo channel configuration
    words[4] = 0;          // interleaved
    words[5] = format;
}

void initialize(Pcm4Request &r, uint32_t id, uint8_t pipeline, uint32_t count) {
    r.primary = 0x40000000 | id;
    r.extension = uint32_t(pipeline) << 16 | count;
    wordsPayload(r, count);
    r.words[1] = kBytesPerMillisecond;
    r.words[2] = kBytesPerMillisecond;
    setFormat(r.words + 4, kHostFormat);
}

void gateway(Pcm4Request &r, uint32_t id, uint8_t pipeline, uint32_t count,
             uint32_t node, uint32_t dmaBytes) {
    initialize(r, id, pipeline, count);
    r.words[0] = kCopierCycles;
    r.words[3] = 1; // one page of module state
    setFormat(r.words + 10, kHostFormat);
    r.words[17] = node;
    r.words[18] = dmaBytes;
    r.words[19] = count - 20;
}

void setControl(Pcm4Request &r, uint32_t id, uint8_t parameter, const uint8_t *payload, uint32_t bytes) {
    r.primary = 0x44000000 | id;
    r.extension = 0x30000000 | uint32_t(parameter) << 20 | bytes; // initial and final block
    r.payload = payload;
    r.payloadBytes = bytes;
}

void setScalar(Pcm4Request &r, uint32_t id, uint8_t parameter, uint32_t value) {
    wordsPayload(r, 7);
    r.words[0] = 0x00010000; // index 0, one channel
    r.words[6] = value;
    setControl(r, id, parameter, r.payload, r.payloadBytes);
}
} // namespace

Pcm4Topology parsePcm4Topology(const uint8_t *data, size_t size) {
    if (!data || size != kPcm4TopologyBytes || little32(data) != 0x41536f43) return {};
    return {control(data + kEqiirOffset, kEqiirBytes), control(data + kTdfbOffset, kTdfbBytes),
            control(data + kDrcOffset, kDrcBytes)};
}

bool buildPcm4Request(const Pcm4Topology &topology, const Pcm4Resources &resources,
                      Pcm4Step step, Pcm4Request &r) {
    r = {};
    const auto link = resources.linkPipeline, host = resources.hostPipeline;
    const auto linkTag = resources.linkStreamTag, hostTag = resources.hostStreamTag;
    if (!topology.valid() || link == host || !linkTag || linkTag > 15 || !hostTag || hostTag > 15) return false;

    switch (step) {
    case Pcm4Step::CreateLink:
    case Pcm4Step::CreateHost:
        r.primary = 0x11000006 | uint32_t(step == Pcm4Step::CreateLink ? link : host) << 16;
        r.extension = 0x20000000; // extended pipeline config, core zero
        wordsPayload(r, 7);
        r.words[0] = 0x01000007;
        r.words[3] = 0x00030003;
        break;
    case Pcm4Step::InitAlh:
        gateway(r, kAlh, link, 63, kAlhInputNode | kPcm4AlhIndex, kDmaBytes);
        setFormat(r.words + 4, kLinkFormat);
        r.words[21] = 1;                 // ALH device count
        r.words[22] = kAlhMapDevice;
        r.words[23] = kPcm4ChannelMask;
        r.words[24] = kDmaConfigTlv;
        r.words[25] = 148;               // packed sof_ipc4_dma_config
        r.words[26] = 0x00000101;        // HDA DMA, preallocated by host
        r.words[27] = linkTag - 1;       // DMA channel index
        r.words[28] = linkTag;           // HDA stream tag
        r.words[29] = 1;                 // one DMA mapping
        r.words[30] = kAlhMapDevice;
        r.words[31] = kPcm4ChannelMask;
        break;
    case Pcm4Step::InitEqIir:
        initialize(r, kEq, link, 10);
        break;
    case Pcm4Step::SetEqIir:
        setControl(r, kEq, 0, topology.eqiir, kEqiirBytes);
        break;
    case Pcm4Step::InitBridge:
        gateway(r, kBridge, link, 21, 0xffffffff, 0); // module-to-module; no gateway
        break;
    case Pcm4Step::InitTdfb:
        initialize(r, kBeamformer, host, 30);
        r.words[10] = 0x00010001; // one input pin and one output pin
        r.words[15] = r.words[23] = kBytesPerMillisecond;
        setFormat(r.words + 16, kHostFormat);
        setFormat(r.words + 24, kHostFormat);
        break;
    case Pcm4Step::SetTdfbAngle:
        setScalar(r, kBeamformer, 201, 6);
        break;
    case Pcm4Step::SetTdfbBeam:
        setScalar(r, kBeamformer, 200, 1);
        break;
    case Pcm4Step::SetTdfb:
        setControl(r, kBeamformer, 0, topology.tdfb, kTdfbBytes);
        break;
    case Pcm4Step::InitDrc:
        initialize(r, kDrc, host, 10);
        break;
    case Pcm4Step::SetDrcEnabled:
        setScalar(r, kDrc, 200, 1);
        break;
    case Pcm4Step::SetDrc:
        setControl(r, kDrc, 0, topology.drc, kDrcBytes);
        break;
    case Pcm4Step::InitHost:
        gateway(r, kHost, host, 21, kHostInputNode | (hostTag - 1), kDmaBytes);
        break;
    case Pcm4Step::BindDrcHost: r.primary = 0x45000000 | kDrc; r.extension = kHost; break;
    case Pcm4Step::BindTdfbDrc: r.primary = 0x45000000 | kBeamformer; r.extension = kDrc; break;
    case Pcm4Step::BindBridgeTdfb: r.primary = 0x45000000 | kBridge; r.extension = kBeamformer; break;
    case Pcm4Step::BindEqBridge: r.primary = 0x45000000 | kEq; r.extension = kBridge; break;
    case Pcm4Step::BindAlhEq: r.primary = 0x45000000 | kAlh; r.extension = kEq; break;
    case Pcm4Step::PauseHost: r.primary = 0x13000003 | uint32_t(host) << 16; break;
    case Pcm4Step::RunHost: r.primary = 0x13000004 | uint32_t(host) << 16; break;
    case Pcm4Step::PauseLink: r.primary = 0x13000003 | uint32_t(link) << 16; break;
    case Pcm4Step::RunLink: r.primary = 0x13000004 | uint32_t(link) << 16; break;
    case Pcm4Step::ResetBoth:
        r.primary = 0x13000002;
        r.extension = 1; // multi-pipeline state
        wordsPayload(r, 3);
        r.words[0] = 2;
        r.words[1] = host;
        r.words[2] = link;
        break;
    case Pcm4Step::UnbindBridgeTdfb:
        r.primary = 0x46000000 | kBridge;
        r.extension = kBeamformer;
        break;
    case Pcm4Step::DeleteLink: r.primary = 0x12000000 | uint32_t(link) << 16; break;
    case Pcm4Step::DeleteHost: r.primary = 0x12000000 | uint32_t(host) << 16; break;
    default: return false;
    }
    return true;
}
} // namespace Sof
} // namespace BigSurfAudio
