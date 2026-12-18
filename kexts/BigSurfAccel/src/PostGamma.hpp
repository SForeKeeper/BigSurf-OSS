// SPDX-License-Identifier: MIT
// #604 (Night Shift): the pipe's post-CSC gamma from IOPresentment to the framebuffer, behind bigsurf-gamma=1.
// Shared with drivers/Display (the framebuffer selector and its request, GammaTable.hpp); host-tested through the
// display pipe (tests/PresentationTests.cpp) and the AGDC (tests/AGDCTests.cpp). No floating point: the kext reads
// the family's float entries as bits.
#pragma once
#include <stdint.h>
#include <string.h>

namespace bsaccel {

// bigsurf-gamma=1: the framebuffers take IOGraphics' gamma tables and publish IOFBGammaWidth/Count, and the
// accelerator answers AGDC 0x711 type 2 for the head CoreDisplay drives through IOPresentment and applies the
// transactions' post-gamma tables. Absent or 0: none of it (the type stays refused, no IOFBGamma* properties).
constexpr const char *kGammaBootArg = "bigsurf-gamma";
constexpr uint32_t kGammaEntries = 1024;   // per channel, BSXE_KMS_GAMMA_ENTRIES of the KMS contract version 6

// Framebuffer selector, through callPlatformFunction(kGammaSelector, false, a, 0, 0, 0): a = GammaRequest *.
// entries kGammaEntries: lut is red[1024], green[1024], blue[1024], 0 black .. 0xffff full; entries 0: gamma off.
// Success: the head keeps the table (Linux loads it within a frame); BadArgument: version or entries;
// Unsupported: the head's bridge has no contract version 6 (bigsurf-gamma absent, or an older BigSurfXe).
constexpr const char *kGammaSelector = "BigSurfGamma";
constexpr uint32_t kGammaRequestVersion = 1;
struct GammaRequest { uint32_t version, entries; uint16_t lut[3 * kGammaEntries]; };

// AGDC transaction dirty bit of a post-gamma table (25G241 IOAcceleratorFamily2
// IOAccelDisplayPipeTransaction2::set_pipe_postgamma_table: orb $0x80, 0x48(%rbx)).
constexpr uint64_t kDirtyPostGamma = 0x80;

// An IEEE-754 single (as bits) on [0, 1] to 0..65535, rounded to nearest: negative, zero and NaN give 0, 1.0 and
// above (infinity included) 65535. The pipe's LUT spans [0, 1] (the capability's range, entry +0x20/+0x24).
inline uint16_t unitToU16(uint32_t bits)
{
    const uint32_t exponent = (bits >> 23) & 0xffu, mantissa = bits & 0x7fffffu;
    if (exponent == 0xffu) return mantissa ? 0 : (bits >> 31 ? 0 : 0xffff);   // NaN 0; -inf 0; +inf full
    if (bits >> 31 || exponent == 0) return 0;                                    // negative, zero, denormal
    if (exponent >= 127) return 0xffff;                                           // >= 1.0
    const uint32_t shift = 150 - exponent;                                        // value = m24 >> (150 - e)
    if (shift > 63) return 0;
    const uint64_t scaled = uint64_t(mantissa | 0x800000u) * 65535u;
    return uint16_t((scaled + (uint64_t(1) << (shift - 1))) >> shift);
}

// A table of `count` entries (read(i, rgb) gives entry i's red, green, blue float bits) as kGammaEntries entries
// per channel in out: the same entries when count is kGammaEntries, otherwise linear interpolation at
// i * (count - 1) / 1023 between the two nearest entries (count 1: that entry everywhere). count 0: false (off).
// Reads at most 2 * kGammaEntries entries, each index below count.
template <class Read> bool convertPostGamma(uint32_t count, Read read, uint16_t (&out)[3 * kGammaEntries])
{
    if (!count) return false;
    uint32_t rgb[3], next[3];
    for (uint32_t i = 0; i < kGammaEntries; ++i) {
        const uint64_t position = uint64_t(i) * (count - 1);
        const uint32_t index = uint32_t(position / (kGammaEntries - 1)), frac = uint32_t(position % (kGammaEntries - 1));
        read(index, rgb);
        if (frac) read(index + 1, next);
        for (unsigned c = 0; c < 3; ++c) {
            const uint32_t a = unitToU16(rgb[c]);
            const uint32_t b = frac ? unitToU16(next[c]) : a;
            out[c * kGammaEntries + i] = uint16_t((a * (kGammaEntries - 1 - frac) + b * frac + (kGammaEntries - 1) / 2) /
                                                  (kGammaEntries - 1));
        }
    }
    return true;
}

// The float bits of num / den (den > 0, num / den in [2^-20, 2^20)), rounded to nearest: AGDC 0x711 type 2's
// +0x0c, Apple's kIOPresentmentNonAtomicApplicationPeriod, 3000 / refresh (three frames in milliseconds).
inline uint32_t ratioBits(uint64_t num, uint64_t den)
{
    if (!num || !den) return 0;
    int exponent = 0;   // normalised so that den <= num < 2 den
    while (num < den) { num <<= 1; --exponent; }
    while (num >= 2 * den) { den <<= 1; ++exponent; }
    // num / den in [1, 2): mantissa = round((num / den - 1) * 2^23)
    uint64_t m = ((num - den) << 23) + den / 2;
    m /= den;
    if (m >> 23) { m = 0; ++exponent; }
    return uint32_t(exponent + 127) << 23 | uint32_t(m);
}

// Entry 0 of Apple's ICL reply to 0x711 type 2 (25G241 AppleIntelICLLPGraphicsFramebuffer 0x81d42-0x81dcd, the
// reply's count 1 when the framebuffer's 0x85fc bit 0 is clear, 0x82258), 0x32c bytes:
//   +0x00 0x101001 (AGDCExtendedCapabilityFlags), +0x04 u64 1 (the plane mask IsEOTFSupportedInHW tests with
//   1 << plane; Apple writes 3 when its controller's 0xe45 bit 0 is clear), +0x0c float 3000 / refresh
//   (kIOPresentmentNonAtomicApplicationPeriod; refresh = pixel clock / (htotal x vtotal) + 1, SetupTimings 0x5d549),
//   +0x10 u64 0x10 (AGDCGammaType_t: a sampled table, kIOPresentmentType), +0x14 fixed format 0, +0x18
//   configuration ID 0, +0x20 float 0.0 and +0x24 float 1.0 (kIOPresentmentMinimum/MaximumValue), +0x28 u64 1024
//   (kIOPresentmentMaximumSize); the rest zero.
inline void fillPostGammaEntry(uint8_t *e, uint32_t refreshHz)
{
    auto put32 = [e](unsigned at, uint32_t v) { memcpy(e + at, &v, 4); };
    memset(e, 0, 0x32c);
    put32(0x00, 0x101001); put32(0x04, 1);
    put32(0x0c, ratioBits(3000, refreshHz ? refreshHz : 61));
    put32(0x10, 0x10); put32(0x24, 0x3f800000); put32(0x28, kGammaEntries);
}

}
