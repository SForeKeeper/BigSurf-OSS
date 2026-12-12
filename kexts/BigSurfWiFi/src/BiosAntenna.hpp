// SPDX-License-Identifier: BSD-3-Clause
// Attach caches PPAG. Each firmware start reapplies PPAG and reads WTAS when capable.
// Both use the GLAI-selected BIOS provider. A rejected table leaves no partial gains or MCCs.
#pragma once
#include "BiosSar.hpp"

namespace bigsurf {
struct BiosPpag {
    static constexpr const char *method() { return "PPAG"; }
    static constexpr unsigned minimumBytes() { return 27; }
    BiosSource source = BiosSource::None;
    uint8_t revision = 0;
    uint32_t flags = 0;
    uint8_t gains[2][12] = {};

    // iwl_bios_get_ppag_flags passes the entire mode word through from revision 4.
    static uint32_t modes(uint32_t raw, unsigned rev) {
        if (rev >= 4) return raw;
        return raw & (rev == 3 ? 0x7ffU : 3U);
    }

    template<class Access> bool acpi(typename Access::Node root) {
        uint64_t rev = 0, raw = 0;
        constexpr unsigned widths[] = {12, 11, 5};
        for (unsigned bands : widths) {
            auto pkg = BiosSar::package<Access>(root, 2 + 2 * bands, rev);
            if (!pkg) continue;
            if (rev > 5 || bands != (rev == 5 ? 12U : rev ? 11U : 5U) ||
                !Access::integer(Access::at(pkg, 1), raw)) return false;
            BiosPpag table;
            table.revision = static_cast<uint8_t>(rev);
            table.flags = modes(static_cast<uint32_t>(raw), table.revision);
            for (unsigned chain = 0; chain < 2; ++chain) {
                for (unsigned band = 0; band < bands; ++band) {
                    if (!Access::integer(Access::at(pkg, 2 + chain * bands + band), raw)) return false;
                    table.gains[chain][band] = static_cast<uint8_t>(raw);
                }
            }
            table.source = BiosSource::Acpi;
            *this = table;
            return true;
        }
        return false;
    }

    bool uefi(Bytes bytes) {
        if (bytes.size < minimumBytes()) return false;
        // iwl_uefi_get_ppag_table tries the larger minimum length first, then
        // checks its revision. Trailing data cannot turn a v5-sized table into v4.
        const unsigned bands = bytes.size >= 29 ? 12 : 11;
        const uint8_t rev = bytes.data[0];
        if (bands == 12 ? rev != 5 : rev < 1 || rev > 4) return false;
        BiosPpag table;
        table.revision = rev;
        table.flags = modes(u32(bytes.data + 1), rev);
        for (unsigned chain = 0; chain < 2; ++chain)
            for (unsigned band = 0; band < bands; ++band)
                table.gains[chain][band] = bytes.data[5 + chain * bands + band];
        table.source = BiosSource::Uefi;
        *this = table;
        return true;
    }

    // iwl_mld_ppag_send_cmd also sends an all-zero v8 on approved platforms
    // with no table. The firmware owns the default antenna gain in that case.
    template<class Send> Error configure(bool approved, uint8_t maxAcpi, uint8_t maxUefi, Send send) const {
        if (!approved || revision > (source == BiosSource::Uefi ? maxUefi : maxAcpi)) return Error::None;
        uint8_t payload[32] = {};
        payload[0] = static_cast<uint8_t>(source);
        payload[1] = revision;
        put32(payload + 4, flags);
        for (unsigned chain = 0; chain < 2; ++chain)
            for (unsigned band = 0; band < 12; ++band)
                payload[8 + 12 * chain + band] = gains[chain][band];
        return send(PlatformAntennaGain, Bytes{payload, sizeof(payload)});
    }
};

struct BiosTas {
    static constexpr const char *method() { return "WTAS"; }
    static constexpr unsigned MaxCountries = 16;
    static constexpr unsigned minimumBytes() { return 6 + 2 * MaxCountries; }
    BiosSource source = BiosSource::None;
    uint8_t revision = 0, count = 0;
    uint32_t selection = 0;
    uint16_t countries[MaxCountries] = {};

    template<class Access> bool acpi(typename Access::Node root) {
        uint64_t rev = 0, raw = 0, length = 0;
        auto pkg = BiosSar::package<Access>(root, 3 + MaxCountries, rev);
        if (!pkg || rev > 2 || !Access::integer(Access::at(pkg, 1), raw) ||
            !BiosSar::number<Access>(pkg, 2, MaxCountries, length)) return false;
        BiosTas table;
        table.selection = static_cast<uint32_t>(raw);
        table.count = static_cast<uint8_t>(length);
        for (unsigned i = 0; i < length; ++i) {
            if (!Access::integer(Access::at(pkg, 3 + i), raw)) return false;
            table.countries[i] = static_cast<uint16_t>(raw);
        }
        table.revision = static_cast<uint8_t>(rev);
        table.source = BiosSource::Acpi;
        *this = table;
        return true;
    }

    bool uefi(Bytes bytes) {
        if (bytes.size < minimumBytes() || bytes.data[0] < 1 || bytes.data[0] > 2 ||
            bytes.data[5] > MaxCountries) return false;
        BiosTas table;
        table.revision = bytes.data[0];
        table.selection = u32(bytes.data + 1);
        table.count = bytes.data[5];
        for (unsigned i = 0; i < table.count; ++i) table.countries[i] = u16(bytes.data + 6 + 2 * i);
        table.source = BiosSource::Uefi;
        *this = table;
        return true;
    }

    // iwl_add_mcc_to_tas_block_list retains BIOS ordering and duplicates already present.
    static bool addCountry(uint8_t *list, unsigned &length, uint16_t country) {
        for (unsigned i = 0; i < length; ++i) if (u16(list + 2 * i) == country) return true;
        if (length == MaxCountries) return false;
        put16(list + 2 * length, country);
        ++length;
        return true;
    }

    // iwl_mld_init_tas sends disabled selections too. An unapproved vendor
    // needs both US and Canada blocked, or firmware must keep its default.
    template<class Send> void configure(bool approved, Send send) const {
        if (source == BiosSource::None) return;
        uint8_t payload[44] = {};
        unsigned length = count;
        for (unsigned i = 0; i < length; ++i) put16(payload + 2 + 2 * i, countries[i]);
        if (!approved && (!addCountry(payload + 2, length, 0x5553) ||
                          !addCountry(payload + 2, length, 0x4341))) return;
        put16(payload, static_cast<uint16_t>(length));
        payload[36] = static_cast<uint8_t>(source);
        payload[37] = revision;
        put32(payload + 40, selection);
        send(TasConfiguration, Bytes{payload, sizeof(payload)});
    }
};

// GET_BIOS_TABLE falls back per table, including when a locked EFI variable
// has a bad revision. A successfully decoded disabled selection owns the result.
template<class Provider, class Table>
void loadAntennaTable(Provider &provider, uint8_t lockStatus, Table &table) {
    table = Table{};
    if (lockStatus && provider.uefi(table)) return;
    provider.acpi(table);
}
}
