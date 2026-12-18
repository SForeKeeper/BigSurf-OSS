// Intel CoreDisplay's Apple EDR SDP type-1 packet, from AGDC command 0x713 to the DisplayPort GMP slot. The
// framebuffer forwards this layout only when its served EDID declares SDP type 1; Apple SDP type 2 uses a different,
// unestablished payload contract. Shared by BigSurfAccel and BigSurfDisplay; plain functions, no IOKit.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace bsaccel {
// AGDC command 0x713, what IOPresentmentDisplayPipe::IOPresentmentSetSDP sends (25G241 IOPresentment
// 0x7ff81598eda4-0x7ff81598ee24): u32 version, u32 framebuffer index, then CoreDisplay's eleven payload bytes
// (sIOPresentmentSDPPacket after its version, CoreDisplay 0x7ff805384e22-0x7ff805384e7d), 20 bytes in all.
// The field offsets are the ones AppleIntelFramebufferController::updateAndEnableEDRDIP reads (ICL 0x69944,
// 0x69a7e-0x69b97). Brightness values use CoreDisplay's encoding: e << 12 | m, value (1 + m/4096) * 2^(e-4).
constexpr unsigned kAGDCSetEDRSDP = 0x713;
#pragma pack(push, 1)
struct EdrSdpPacket {
    uint32_t version, fbIndex;
    uint8_t maxDimmingValid, maxDimming;           // dimming factor * 255
    uint8_t backlightValid; uint16_t backlight;    // cd/m2, encoded
    uint8_t contrastValid; uint16_t contrast;      // contrast enhancement, encoded (CoreDisplay: 0x1000 = 1.0)
    uint8_t referenceWhiteValid; uint16_t referenceWhite;  // fraction * 65535
    uint8_t pad;
};
#pragma pack(pop)
static_assert(sizeof(EdrSdpPacket) == 20 && offsetof(EdrSdpPacket, maxDimmingValid) == 8 &&
              offsetof(EdrSdpPacket, backlight) == 0xb && offsetof(EdrSdpPacket, contrastValid) == 0xd &&
              offsetof(EdrSdpPacket, referenceWhite) == 0x11, "AGDCFBSDPPacket_t layout");
constexpr uint32_t kEdrSdpPacketVersion = 1;

// The 20 bytes as the client sent them: refused unless exactly 20 bytes of version 1.
inline bool decodeEdrSdp(const void *in, unsigned long size, EdrSdpPacket &out)
{
    if (!in || size != sizeof(EdrSdpPacket)) return false;
    memcpy(&out, in, sizeof out);
    return out.version == kEdrSdpPacketVersion;
}

// AppleIntelFramebufferController updateAndEnableEDRDIP on ICL writes this type-1 payload into the GMP data-island
// slot: header 00 04 20 00 (DP Extension SDP), DB0 = 0x10 and DB2 = dimming when it is valid, DB1 the valid bits
// (bit 0 backlight with DB4-5, bit 2 contrast with DB24-25, bit 3 reference white with DB26-27), the rest zero.
constexpr unsigned kEdrSdpBytes = 36;
inline void packEdrSdp(const EdrSdpPacket &p, uint8_t (&out)[kEdrSdpBytes])
{
    memset(out, 0, sizeof out);
    out[1] = 0x04; out[2] = 0x20;
    uint8_t *db = out + 4;
    if (p.maxDimmingValid == 1) { db[0] = 0x10; db[2] = p.maxDimming; }
    if (p.backlightValid == 1) { db[1] |= 0x01; db[4] = uint8_t(p.backlight); db[5] = uint8_t(p.backlight >> 8); }
    if (p.contrastValid == 1) { db[1] |= 0x04; db[24] = uint8_t(p.contrast); db[25] = uint8_t(p.contrast >> 8); }
    if (p.referenceWhiteValid == 1) {
        db[1] |= 0x08; db[26] = uint8_t(p.referenceWhite); db[27] = uint8_t(p.referenceWhite >> 8);
    }
}

// CoreDisplay's brightness encoding to cd/m2 x 100 (CoreDisplay InstallDisplayIDEXT's formula).
inline uint32_t edrNitsX100(uint16_t v)
{
    const uint32_t e = v >> 12, m = v & 0xfffu;
    if (!e) return uint32_t((uint64_t(m) * 100) >> 15);              // m/4096 * 0.125
    return uint32_t(((uint64_t(4096 + m) * 100) << e) >> 16);        // (1 + m/4096) * 2^(e-4)
}

// Framebuffer selector, through callPlatformFunction(kEdrSdpSelector, false, a, 0, 0, 0): a = EdrSdpRequest *.
// Success: the head holds the packet and sends it (now when lit, after each modeset of the head);
// Unsupported: the head has no DisplayPort SDP path (the panel, the test head, a bridge without contract 4).
constexpr const char *kEdrSdpSelector = "BigSurfEDRSDP";
constexpr uint32_t kEdrSdpRequestVersion = 1;
struct EdrSdpRequest { uint32_t version; uint8_t sdp[kEdrSdpBytes]; };
}
