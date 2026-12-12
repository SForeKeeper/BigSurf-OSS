// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include "Protocol.hpp"

namespace bigsurf {

// MCC_UPDATE_RESP v8 fixed prefix. Firmware's advertised v10 response uses
// this same prefix and appends channel DWORDs; trailing extension bytes are not
// accepted because the channel count defines the complete variable payload.
struct MccResponse {
    static constexpr unsigned MaxFirmwareChannels = 115;
    enum class Meaning : uint8_t { Changed, Current, Fallback };
    uint32_t status = 0;
    uint16_t mcc = 0;
    uint32_t capabilities = 0;
    uint16_t elapsed = 0;
    uint16_t geographicInfo = 0;
    uint8_t source = 0;
    uint32_t channelCount = 0;
    uint32_t channelFlags[MaxFirmwareChannels] = {};
    Meaning meaning = Meaning::Fallback;

    // Parse into a local candidate first; invalid input never partially changes
    // the caller's previously published response.
    bool parse(Bytes bytes) {
        if (!bytes.data || bytes.size < 24) return false;
        const uint32_t count = u32(bytes.data + 20);
        if (count > MaxFirmwareChannels || bytes.size != 24 + size_t(count) * 4) return false;
        const uint32_t rawStatus = u32(bytes.data);
        Meaning parsedMeaning;
        switch (rawStatus) {
        case 0: case 4: parsedMeaning = Meaning::Changed; break;
        case 1: parsedMeaning = Meaning::Current; break;
        // Linux parses every defined status; its changed flag is true only for
        // NEW_CHAN_PROFILE (0) and ILLEGAL (4). Keep other statuses distinct
        // as fallback metadata without discarding their structurally valid map.
        case 2: case 3: case 5: case 6: case 7: case 8:
            parsedMeaning = Meaning::Fallback; break;
        default: return false; // unknown status has no safe policy semantics
        }
        MccResponse candidate;
        candidate.status = rawStatus;
        candidate.mcc = u16(bytes.data + 4);
        candidate.capabilities = u32(bytes.data + 8);
        candidate.elapsed = u16(bytes.data + 12);
        candidate.geographicInfo = u16(bytes.data + 14);
        candidate.source = bytes.data[16];
        candidate.channelCount = count;
        candidate.meaning = parsedMeaning;
        for (uint32_t i = 0; i < count; ++i) candidate.channelFlags[i] = u32(bytes.data + 24 + size_t(i) * 4);
        *this = candidate;
        return true;
    }

    // Parsing accepts only known status values 0-8. Meaning is diagnostic;
    // every known status carries a map Linux parses and can refresh.
    bool usableProfile() const { return status <= 8; }
};

struct MccChannel {
    uint8_t number = 0;
    uint8_t nvmFlags = 0;
};
struct EffectiveChannel {
    uint8_t number = 0;
    bool enabled = false;
    bool passive = true;
};
struct MccEffectivePolicy {
    static constexpr unsigned BandCapacity = 51;
    EffectiveChannel band2G[BandCapacity] = {};
    EffectiveChannel band5G[BandCapacity] = {};
    uint8_t count2G = 0, count5G = 0;

    // Construct from immutable NVM input on every refresh. MCC channel entries
    // are in NVM order; NVM existence and passive restrictions are intersected
    // with the response, so a later profile cannot inherit stale restrictions
    // or enable a channel absent/disabled in NVM.
    bool refresh(const MccChannel *base, size_t baseCount, const MccResponse &response) {
        if ((!base && baseCount) || !response.usableProfile() ||
            baseCount > MccResponse::MaxFirmwareChannels) return false;
        MccEffectivePolicy candidate;
        for (size_t i = 0; i < baseCount; ++i) {
            const MccChannel &nvm = base[i];
            EffectiveChannel *out = nullptr;
            if (nvm.number >= 1 && nvm.number <= 14) {
                if (candidate.count2G == BandCapacity) return false;
                out = &candidate.band2G[candidate.count2G++];
            } else if (nvm.number >= 15 && nvm.number <= 196) {
                if (candidate.count5G == BandCapacity) return false;
                out = &candidate.band5G[candidate.count5G++];
            } else return false;
            // A shorter firmware map is valid; omitted NVM-order entries are
            // disabled, never inferred from prior policy or read out of bounds.
            const uint32_t mcc = i < response.channelCount ? response.channelFlags[i] : 0;
            out->number = nvm.number;
            out->enabled = (nvm.nvmFlags & 1) && (mcc & 1);
            // NVM/MCC bit 3 is ACTIVE; bit 4 is RADAR. Keep DFS scans
            // passive even with ACTIVE set: association uses an observed BSS,
            // and needs no host passive-to-active probe exception.
            out->passive = !out->enabled || !(nvm.nvmFlags & 8) || (nvm.nvmFlags & 16) ||
                           !(mcc & 8) || (mcc & 16);
        }
        *this = candidate;
        return true;
    }
};

enum class MccSource : uint8_t {
    OldFirmware=0, Modem=1, Bios=2, CellularHost=3, CellularDevice=4,
    Wifi=5, Reserved=6, Default=7, Uninitialized=8, MccApi=9,
    GetCurrent=16, GettingTestMode=17
};
// Explicitly audited layouts: c107 advertises command v1 / response v10.
// v8 and v10 responses share the 24-byte prefix; no legacy v3/v4 guessing.
inline bool mccVersions(CommandVersions versions) {
    const auto response = versions.notification(wireCommand(MccUpdate));
    const auto chub = versions.notification(MccChubNotification);
    return versions.command(MccUpdate) == 1 && (response == 8 || response == 10) &&
           (chub == 1 || chub == 2);
}

enum class ChubAction : uint8_t { Invalid, IgnoreAssociatedWifi, RequestUpdate };
struct ChubUpdate {
    uint16_t mcc = 0;
    uint8_t source = 0;
    ChubAction action = ChubAction::Invalid;

    // CHUB v1/v2 have the same 4-byte layout. Permit appended bytes, as Linux's
    // versioned notification validator does, but reject invalid country/source.
    bool parse(Bytes bytes, uint8_t version, bool associated) {
        if (!bytes.data || (version != 1 && version != 2) || bytes.size < 4) return false;
        const uint16_t code = u16(bytes.data);
        const uint8_t src = bytes.data[2];
        const bool alpha = ((code >> 8) >= 'A' && (code >> 8) <= 'Z' &&
                            (code & 0xff) >= 'A' && (code & 0xff) <= 'Z');
        if (!alpha && code != uint16_t('0' << 8 | '0') && code != uint16_t('Z' << 8 | 'Z')) return false;
        if (!((src <= 9 && src != static_cast<uint8_t>(MccSource::Reserved)) || src == 16 || src == 17)) return false;
        ChubUpdate candidate;
        candidate.mcc = code;
        candidate.source = src;
        candidate.action = associated && src == static_cast<uint8_t>(MccSource::Wifi)
            ? ChubAction::IgnoreAssociatedWifi : ChubAction::RequestUpdate;
        *this = candidate;
        return true;
    }
};

// Client-workloop-owned mailbox. Taking work clears it BEFORE sending, so an
// inline CHUB during the query remains pending. Epoch zero is the pre-start
// window; the first notification/query binds it to the new transport epoch.
// A pending refresh does not gate host work: as in Linux mld/mcc.c, the
// applied map stays in force until the deferred query answers. Only a missing
// or invalid policy, or the brief synchronous query itself, is blocking.
struct MccDeferred {
    uint64_t epoch = 0;
    bool accepting = false, valid = false, pending = false, invalid = false, querying = false;
    bool interrupted = false, starting = false, stateDeferred = false;
    ChubUpdate latest, applied;
    void reset(bool start = false) { *this = {}; accepting = starting = start; }
    bool bind(uint64_t observed) {
        if (!accepting || !observed) return false;
        if (!epoch) epoch = observed;
        return epoch == observed;
    }
    bool blocked() const { return !valid || invalid || querying; }
};

// Scan results are published only from channels the applied map enables, so a
// scan in flight across an in-place refresh cannot offer a newly disabled BSS.
template<class Channel>
inline bool scanChannelEnabled(const Channel *channels, unsigned number) {
    return channels && number >= 1 && number <= 196 && channels[number].ic_flags;
}

// Only a confirmed regulatory teardown may create this new-epoch configuration
// intent. It is not live mailbox work: the old transport epoch is discarded,
// and only the same owner's immediately replacing supplicant lease may use it.
struct MccRestartIntent {
    ChubUpdate target;
    uint64_t generation = 0;
    bool valid = false;
    void reset() { *this = {}; }
};

} // namespace bigsurf
