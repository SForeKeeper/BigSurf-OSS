// SPDX-License-Identifier: BSD-3-Clause
// IPC4 request plan for the pinned single-amplifier PCM2 playback topology.
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace BigSurfAudio {
const uint8_t *sofSpeakerTopology(size_t &size);

namespace Sof {
constexpr size_t kPcm2TopologyBytes = 12102;
constexpr uint8_t kPcm2Link = 0, kPcm2Pdi = 2, kPcm2AlhIndex = 7;
constexpr uint8_t kPcm2ChannelMask = 3, kPcm2CodecPort = 1;
constexpr uint32_t kPcm2Rate = 48000, kPcm2Channels = 2;
constexpr uint16_t kPcm2LinkStreamFormat = 0x0041;

struct Pcm2Resources {
    uint8_t hostPipeline = 0, linkPipeline = 1;
    uint8_t hostStreamTag = 1, linkStreamTag = 5;
};

struct Pcm2Topology {
    const uint8_t *highPass = nullptr;
    const uint8_t *fir = nullptr;
    const uint8_t *drc = nullptr;
    bool valid() const { return highPass && fir && drc; }
};
Pcm2Topology parsePcm2Topology(const uint8_t *data, size_t size);

enum class Pcm2Step : uint8_t {
    CreateHost, InitHost, InitHostGate, CloseHostGate, InitMixIn,
    CreateLink, InitMixOut, InitLinkGain, SetLinkGain, InitHighPass, SetHighPass,
    InitFir, SetFir, InitDrc, EnableDrc, SetDrc, InitCeiling, CloseCeiling, InitAlh,
    BindHostGate, BindGateMixIn, BindMixInMixOut, BindMixOutGain, BindGainHighPass,
    BindHighPassFir, BindFirDrc, BindDrcCeiling, BindCeilingAlh,
    OpenHostGate, PauseLink, RunLink, PauseHost, RunHost,
    ResetBoth, UnbindMix, DeleteHost, DeleteLink, ReadHostGate, Count
};

struct Pcm2Request {
    uint32_t primary = 0, extension = 0;
    const uint8_t *payload = nullptr;
    uint32_t payloadBytes = 0;
    uint32_t words[63] = {};
};

// Consume the request in place. Its payload may point into the request or
// immutable topology. Muted preparation ends at BindCeilingAlh. Link and host
// RUN must be sequenced with their respective DMA triggers by the caller.
bool buildPcm2Request(const Pcm2Topology &topology, const Pcm2Resources &resources,
                      Pcm2Step step, Pcm2Request &request, uint32_t hostGain = 0x7fffffff);

// Translate the Core Audio volume step into the gain ahead of speaker DRC.
// The RT1320 stays at the current ceiling.
uint32_t pcm2HostVolumeGain(unsigned step, unsigned ceilingStep);

// Call only with the driver's current authorized ceiling. Apply the DSP
// ceiling before opening the host gate, and apply the FU21 limit and verify
// its readback while the physical amp is still muted. The caller owns codec
// power and mutes independently of IPC, including on errors.
bool buildPcm2Ceiling(unsigned level, Pcm2Request &request, unsigned &fu21Step);

constexpr size_t kPcm2CeilingReadBytes = 48; // two ipc4_peak_volume_config records
void buildPcm2CeilingRead(Pcm2Request &request);
bool checkPcm2CeilingRead(const uint8_t *data, size_t bytes, uint32_t expected, uint32_t (&gain)[2]);
} // namespace Sof
} // namespace BigSurfAudio
