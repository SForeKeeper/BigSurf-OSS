// SPDX-License-Identifier: BSD-3-Clause
// IPC4 request plan for the pinned single-link PCM4 SmartMic topology.
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace BigSurfAudio {
const uint8_t *sofMicTopology(size_t &size);

namespace Sof {

constexpr size_t kPcm4TopologyBytes = 12422;
constexpr uint16_t kPcm4DrcModule = 0x1000; // slot 1, first module in signed drc.llext
constexpr uint8_t kPcm4Link = 0, kPcm4Pdi = 3, kPcm4AlhIndex = 8;
constexpr uint8_t kPcm4ChannelMask = 3;
constexpr uint32_t kPcm4Rate = 48000, kPcm4Channels = 2;
constexpr uint8_t kPcm4HostValidBits = 32, kPcm4LinkValidBits = 24;
constexpr uint16_t kPcm4LinkStreamFormat = 0x0041; // observed HDA link controller format

struct Pcm4Resources {
    uint8_t linkPipeline = 2, hostPipeline = 3;
    uint8_t linkStreamTag = 1, hostStreamTag = 1;
};

// An immutable view over the build-verified sof-sdca-mic-id4.tplg. The three
// coefficient blocks remain borrowed throughout the lifetime of the plan.
struct Pcm4Topology {
    const uint8_t *eqiir = nullptr;
    const uint8_t *tdfb = nullptr;
    const uint8_t *drc = nullptr;
    bool valid() const { return eqiir && tdfb && drc; }
};
Pcm4Topology parsePcm4Topology(const uint8_t *data, size_t size);

// Lifecycle is the caller's responsibility. Only issue cleanup steps for
// resources that have been acquired. Match the four start messages to the
// host and link DMA triggers, which belong to the transport/controller.
enum class Pcm4Step : uint8_t {
    CreateLink, InitAlh, InitEqIir, SetEqIir, InitBridge,
    CreateHost, InitTdfb, SetTdfbAngle, SetTdfbBeam, SetTdfb,
    InitDrc, SetDrcEnabled, SetDrc, InitHost,
    BindDrcHost, BindTdfbDrc, BindBridgeTdfb, BindEqBridge, BindAlhEq,
    PauseHost, RunHost, PauseLink, RunLink,
    ResetBoth, UnbindBridgeTdfb, DeleteLink, DeleteHost,
    Count
};

struct Pcm4Request {
    uint32_t primary = 0, extension = 0;
    const uint8_t *payload = nullptr;
    uint32_t payloadBytes = 0;
    uint32_t words[63] = {}; // longest synthesized payload, the ALH copier
};

// The request may borrow bytes from topology or from its own words. Consume
// it in place before rebuilding it, without moving or copying the result.
bool buildPcm4Request(const Pcm4Topology &topology, const Pcm4Resources &resources,
                      Pcm4Step step, Pcm4Request &request);

} // namespace Sof
} // namespace BigSurfAudio
