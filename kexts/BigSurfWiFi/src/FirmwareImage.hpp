// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "FirmwareStart.hpp"

namespace be201 {
constexpr uint32_t FirmwareMagic = 0x0a4c5749;
constexpr size_t MaxImage = 16 * 1024 * 1024;
inline uint32_t le32(const uint8_t *p) {
    return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}
enum class Result { Valid, Header, Truncated, Malformed, MissingBootData, WrongCore };
// iwl_fw_lookup_cmd_bios_supported_revision defaults PPAG v8 to revision 5
// when TLV 73 omits the command. TAS requires capability bit 53.
struct AntennaCapabilities {
    bool tas = false;
    uint8_t ppagAcpi = 5, ppagUefi = 5;
};
// iwl_parse_tlv_firmware reads four independent 32-bit resource limits.
struct ResourceLimits {
    uint32_t stations=0,links=0,beacons=0,multicastKeys=0;
};
struct Image {
    ResourceLimits limits;
    AntennaCapabilities antenna;
    uint32_t core = 0, sections = 0, commands = 0;
    size_t imlOffset = 0, imlLength = 0;
    size_t pnvmOffset = 0, pnvmLength = 0;
    uint8_t aliveVersion = 0;
    bool fragmentedPnvm = false;
};
// Inspection only. A validated image is not permission to start device DMA.
inline Result inspect(const uint8_t *p, size_t n, Image &out) {
    out = {};
    if (!p || n < 88 || n > MaxImage || le32(p) || le32(p + 4) != FirmwareMagic)
        return Result::Header;
    bool version = false, biosTable = false;
    for (size_t pos = 88; pos < n;) {
        if (n - pos < 8) return Result::Truncated;
        const uint32_t type = le32(p + pos), len = le32(p + pos + 4);
        pos += 8;
        if (len > n - pos) return Result::Truncated;
        const size_t padded = (size_t(len) + 3) & ~size_t(3);
        if (padded > n - pos) return Result::Truncated;
        if (type == 36) {
            if (version || len != 12) return Result::Malformed;
            out.core = le32(p + pos); version = true;
        } else if (type == 52) {
            if (!len || out.imlLength) return Result::Malformed;
            out.imlOffset = pos; out.imlLength = len;
        } else if (type == 74) {
            // BZ c107 uses the PNVM bundled with this exact firmware, not the
            // older standalone .pnvm file (Linux fw/pnvm.c source selection).
            if (!len || out.pnvmLength) return Result::Malformed;
            out.pnvmOffset = pos; out.pnvmLength = len;
        } else if (type == 19) {
            if (len < 4) return Result::Malformed;
            ++out.sections;
        } else if (type == 30) {
            if (len != 8) return Result::Malformed;
            if (le32(p + pos) == 1 && (le32(p + pos + 4) & 1)) out.fragmentedPnvm = true;
            if (le32(p + pos) == 1 && (le32(p + pos + 4) & (1U << 21))) out.antenna.tas = true;
        } else if (type == 73) {
            if (biosTable || len % 4) return Result::Malformed;
            biosTable = true;
            for (size_t entry = 0; entry < len; entry += 4) {
                const auto *record = p + pos + entry;
                if (record[0] == 7 && record[1] == 4) {
                    out.antenna.ppagAcpi = record[2];
                    out.antenna.ppagUefi = record[3];
                    break;
                }
            }
        } else if (type >= 0x100 && type <= 0x103) {
            if (len != 4) return Result::Malformed;
            const uint32_t value=le32(p+pos);
            switch(type) {
            case 0x100: out.limits.stations=value; break;
            case 0x101: out.limits.links=value; break;
            case 0x102: out.limits.beacons=value; break;
            case 0x103: out.limits.multicastKeys=value; break;
            }
        } else if (type == 48) {
            if (len % 4) return Result::Malformed;
            out.commands += len / 4;
            // command, group, command version, notification version.
            for (size_t entry = 0; entry < len; entry += 4)
                if (p[pos + entry] == 1 && p[pos + entry + 1] == 0)
                    out.aliveVersion = p[pos + entry + 3];
        }
        pos += padded;
    }
    if (!version || !out.imlLength || !out.sections || !out.commands || !out.pnvmLength)
        return Result::MissingBootData;
    return out.core == 107 ? Result::Valid : Result::WrongCore;
}
inline bool target(uint16_t vendor, uint16_t device) { return vendor == 0x8086 && device == 0xa840; }
struct Alive { uint32_t sku[3] {}; uint16_t flags = 0; };
inline bool parseAlive(const uint8_t *p, size_t n, unsigned version, Alive &out) {
    out = {};
    // Two 48-byte LMAC records, 16-byte UMAC, 12-byte SKU and 16-byte IMR.
    if (!p || !((version == 7 && n == 144) || (version == 8 && n == 152))) return false;
    if ((uint16_t(p[0]) | uint16_t(p[1]) << 8) != 0xcafe) return false;
    out.flags = static_cast<uint16_t>(uint16_t(p[2]) | uint16_t(p[3]) << 8);
    for (unsigned i = 0; i < 3; ++i) out.sku[i] = le32(p + 116 + i * 4);
    return true;
}
struct PnvmSelection { size_t begin = 0, end = 0; unsigned chunks = 0; bool hardware = false; };
inline Result selectPnvm(const uint8_t *p, size_t n, const uint32_t sku[3],
                         uint16_t mac, uint16_t rf, PnvmSelection &out) {
    out = {};
    if (!p || !sku || n > MaxImage) return Result::Header;
    bool matching = false, seen = false;
    PnvmSelection candidate {};
    for (size_t pos = 0; pos < n;) {
        if (n - pos < 8) return Result::Truncated;
        const size_t start = pos;
        uint32_t type = le32(p + pos), len = le32(p + pos + 4); pos += 8;
        if (len > n - pos || ((size_t(len) + 3) & ~size_t(3)) > n - pos) return Result::Truncated;
        if (type == 64) {
            if (len != 12) return Result::Malformed;
            if (matching && candidate.hardware && candidate.chunks) {
                if (seen) return Result::Malformed;
                candidate.end = start; out = candidate; seen = true;
            }
            matching = le32(p + pos) == sku[0] && le32(p + pos + 4) == sku[1] && le32(p + pos + 8) == sku[2];
            candidate = {}; candidate.begin = start;
        } else if (matching && type == 58) {
            if (len < 4) return Result::Malformed;
            if ((uint16_t(p[pos]) | uint16_t(p[pos+1]) << 8) == mac &&
                (uint16_t(p[pos+2]) | uint16_t(p[pos+3]) << 8) == rf) candidate.hardware = true;
        } else if (matching && type == 19) {
            if (len <= 4) return Result::Malformed;
            if (le32(p + pos) != 0xddddeeee) ++candidate.chunks;
        }
        pos += (size_t(len) + 3) & ~size_t(3);
    }
    if (matching && candidate.hardware && candidate.chunks) {
        if (seen) return Result::Malformed;
        candidate.end = n; out = candidate; seen = true;
    }
    return seen ? Result::Valid : Result::MissingBootData;
}
enum class WakeResult { Ready, TimedOut, Removed, Busy };
template<class IO> bool stopBusMaster(IO &io) {
    uint32_t value=io.read(0x24);
    if(value==UINT32_MAX)return false;
    io.write(0x24,value|(1U<<29));
    bool stopped=false;
    for(unsigned elapsed=0;elapsed<100;elapsed+=10) {
        value=io.read(0x24);if(value==UINT32_MAX)break;
        if(value&(1U<<28)) {stopped=true;break;}
        io.delay(10);
    }
    io.delay(10000);
    return stopped;
}
enum class ResetResult { Ready, Inaccessible, Persistent, OwnershipTimeout, ActivationTimeout };
template<class IO> ResetResult resetAndActivate(IO &io) {
    constexpr uint32_t own = 0x00400000, alive = 1U << 5;
    const uint32_t oldInterface = io.read(0), oldMailbox = io.read(0x88);
    uint32_t control = io.read(0x24);
    if (oldInterface == UINT32_MAX || oldMailbox == UINT32_MAX || control == UINT32_MAX)
        return ResetResult::Inaccessible;
    // Persistence requires a separate CSME/platform handshake, not implemented.
    if (oldInterface & 0x40000000) return ResetResult::Persistent;
    ResetResult result = ResetResult::OwnershipTimeout;
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        if (io.read(0) == UINT32_MAX) { result = ResetResult::Inaccessible; break; }
        if (!prepareCardHw(io)) break;
        io.write(0x88, io.read(0x88) | alive);
        if (attempt == 0) {
            control = io.read(0x24);
            if (control == UINT32_MAX) { result = ResetResult::Inaccessible; break; }
            io.write(0x24, control | (1U << 31));
            io.delay(10000);
            continue;
        }
        control = io.read(0x24);
        if (control == UINT32_MAX) { result = ResetResult::Inaccessible; break; }
        const uint32_t acquiredBits = ((1U << 21) | (1U << 6)) & ~control;
        io.write(0x24, control | (1U << 21) | (1U << 6));
        result = ResetResult::ActivationTimeout;
        for (unsigned elapsed = 0; elapsed < 25000; elapsed += 10) {
            control = io.read(0x24);
            if (control == UINT32_MAX) { result = ResetResult::Inaccessible; break; }
            if (control & (1U << 20)) { result = ResetResult::Ready; break; }
            io.delay(10);
        }
        control = io.read(0x24);
        if (control != UINT32_MAX) io.write(0x24, control & ~acquiredBits);
    }
    uint32_t value = io.read(0x88);
    if (value != UINT32_MAX) io.write(0x88, (value & ~alive) | (oldMailbox & alive));
    value = io.read(0);
    if (value != UINT32_MAX) io.write(0, (value & ~own) | (oldInterface & own));
    return result;
}
// A small, real BZ transport operation. Never modify pre-existing ownership.
// IO supplies ordered read/write and a microsecond delay, including in mocks.
template<class IO> WakeResult wake(IO &io) {
    constexpr uint32_t request = 1U << 21, status = 1U << 20;
    uint32_t control = io.read(0x24);
    if (control == UINT32_MAX) return WakeResult::Removed;
    if (control & request) return WakeResult::Busy;
    io.write(0x24, control | request);
    io.delay(2);
    WakeResult result = WakeResult::TimedOut;
    for (unsigned elapsed = 0; elapsed < 15000; elapsed += 10) {
        control = io.read(0x24);
        if (control == UINT32_MAX) { result = WakeResult::Removed; break; }
        if (control & status) { result = WakeResult::Ready; break; }
        io.delay(10);
    }
    // Preserve other live bits; do not write to an inaccessible device.
    control = io.read(0x24);
    if (control != UINT32_MAX) io.write(0x24, control & ~request);
    return result;
}
}
