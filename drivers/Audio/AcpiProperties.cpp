// SPDX-License-Identifier: BSD-3-Clause
// Audio A0 decoder; see AcpiProperties.hpp. Line references are to Linux v7.3.
#include "AcpiProperties.hpp"

namespace BigSurfAudio {

const uint8_t kDevicePropertiesUuid[16] = {0x14, 0xd8, 0xff, 0xda, 0xba, 0x6e, 0x8c, 0x4d,
                                           0x8a, 0x91, 0xbc, 0x9b, 0xbf, 0x4a, 0xa3, 0x01};
const uint8_t kHierarchicalUuid[16] = {0xe6, 0xe3, 0xb8, 0xdb, 0x86, 0x58, 0xa6, 0x4b,
                                       0x87, 0x95, 0x13, 0x19, 0xf5, 0x2a, 0x96, 0x6b};
const uint8_t kBufferUuid[16] = {0xd0, 0x2d, 0xb1, 0xed, 0x3d, 0x36, 0x85, 0x40,
                                 0xa3, 0xd2, 0x49, 0x52, 0x2c, 0xa1, 0x60, 0xc4};

const char *statusName(AcpiStatus status) {
    switch (status) {
    case AcpiStatus::Ok: return "ok";
    case AcpiStatus::Missing: return "missing";
    case AcpiStatus::Truncated: return "truncated";
    case AcpiStatus::BadType: return "bad-type";
    case AcpiStatus::BadLength: return "bad-length";
    case AcpiStatus::OutOfRange: return "out-of-range";
    case AcpiStatus::TooMany: return "too-many";
    case AcpiStatus::NoLinks: return "no-links";
    }
    return "unknown";
}

bool AcpiNode::isString(const char *text) const {
    if (kind() != AcpiKind::String) return false;
    size_t length = 0;
    const char *s = ops->string(handle, &length);
    size_t i = 0;
    for (; i < length && text[i]; ++i)
        if (s[i] != text[i]) return false;
    return i == length && !text[i];
}

const uint8_t *AcpiNode::bytes(size_t &length) const {
    length = 0;
    return kind() == AcpiKind::Buffer ? ops->buffer(handle, &length) : nullptr;
}

namespace {

bool sameUuid(const AcpiNode &node, const uint8_t *uuid) {
    size_t length = 0;
    const uint8_t *b = node.bytes(length);
    if (!b || length != 16) return false;
    for (unsigned i = 0; i < 16; ++i)
        if (b[i] != uuid[i]) return false;
    return true;
}

// A _DSD-shaped package: UUID buffer, package, repeated. A short or odd
// package, a UUID that is not 16 bytes, or a section that is not a package of
// (string, value) pairs is Truncated. Linux drops a malformed property set
// whole (drivers/acpi/property.c:330-340); the decoder reports it instead,
// because a partial table would program the codec from partial data.
AcpiStatus validate(const AcpiNode &dsd) {
    if (dsd.kind() != AcpiKind::Package) return AcpiStatus::BadType;
    const size_t n = dsd.count();
    if (n < 2 || n % 2) return AcpiStatus::Truncated;
    for (size_t i = 0; i < n; i += 2) {
        size_t length = 0;
        if (!dsd.at(i).bytes(length) || length != 16) return AcpiStatus::Truncated;
        const AcpiNode section = dsd.at(i + 1);
        if (section.kind() != AcpiKind::Package) return AcpiStatus::Truncated;
        for (size_t j = 0; j < section.count(); ++j) {
            const AcpiNode pair = section.at(j);
            if (pair.kind() != AcpiKind::Package || pair.count() != 2 || pair.at(0).kind() != AcpiKind::String)
                return AcpiStatus::Truncated;
        }
    }
    return AcpiStatus::Ok;
}

// The value of NAME in the section tagged UUID; None when absent.
AcpiNode lookup(const AcpiNode &dsd, const uint8_t *uuid, const char *name) {
    for (size_t i = 0; i + 1 < dsd.count(); i += 2) {
        if (!sameUuid(dsd.at(i), uuid)) continue;
        const AcpiNode section = dsd.at(i + 1);
        for (size_t j = 0; j < section.count(); ++j) {
            const AcpiNode pair = section.at(j);
            if (pair.at(0).isString(name)) return pair.at(1);
        }
    }
    return AcpiNode();
}

// A target names a local object: one NameSeg of 1-4 characters, never a path
// or a method elsewhere in the namespace.
bool nameSeg(const AcpiNode &value, char out[5]) {
    if (value.kind() != AcpiKind::String) return false;
    size_t length = 0;
    const char *s = value.ops->string(value.handle, &length);
    if (!length || length > 4) return false;
    for (size_t i = 0; i < length; ++i) {
        const char c = s[i];
        if (!((c >= 'A' && c <= 'Z') || c == '_' || (i && c >= '0' && c <= '9'))) return false;
        out[i] = c;
    }
    out[length] = 0;
    return true;
}

// A hierarchical child (drivers/acpi/property.c:196-250): a string naming a
// package, or the package embedded in place.
AcpiStatus child(const AcpiNode &dsd, const AcpiScope &scope, const char *name, AcpiNode &out) {
    const AcpiNode value = lookup(dsd, kHierarchicalUuid, name);
    if (value.kind() == AcpiKind::None) return AcpiStatus::Missing;
    if (value.kind() == AcpiKind::Package) {
        out = value;
    } else {
        char seg[5];
        if (!nameSeg(value, seg)) return AcpiStatus::BadType;
        out = scope.resolve ? scope.resolve(scope.context, seg) : AcpiNode();
        if (out.kind() == AcpiKind::None) return AcpiStatus::Missing;
    }
    return validate(out);
}

// fwnode_property_read_u32/u16 on an integer property (drivers/acpi/property.c:1128-1150).
// Absent keeps the default; a non-integer or a value over the width is BadType.
AcpiStatus readInt(const AcpiNode &dsd, const char *name, uint64_t max, uint64_t &value, bool *present = nullptr) {
    const AcpiNode v = lookup(dsd, kDevicePropertiesUuid, name);
    if (present) *present = v.kind() != AcpiKind::None;
    if (v.kind() == AcpiKind::None) return AcpiStatus::Ok;
    if (v.kind() != AcpiKind::Integer || v.integer() > max) return AcpiStatus::BadType;
    value = v.integer();
    return AcpiStatus::Ok;
}

template <class T> AcpiStatus read(const AcpiNode &dsd, const char *name, T &value, bool *present = nullptr) {
    uint64_t v = value;
    const AcpiStatus s = readInt(dsd, name, T(~T(0)), v, present);
    if (s == AcpiStatus::Ok) value = T(v);
    return s;
}

// mipi_fwnode_property_read_bool (drivers/soundwire/mipi_disco.c:25-37): present
// and a nonzero u8; anything unreadable is false.
bool flag(const AcpiNode &dsd, const char *name) {
    const AcpiNode v = lookup(dsd, kDevicePropertiesUuid, name);
    if (v.kind() == AcpiKind::Integer) return v.integer() <= 0xff && v.integer();
    if (v.kind() == AcpiKind::Package && v.count() && v.at(0).kind() == AcpiKind::Integer)
        return v.at(0).integer() <= 0xff && v.at(0).integer();
    return false;
}

// fwnode_property_count_u32 then read_u32_array: a package of integers or one
// integer. COUNT is -1 when absent.
AcpiStatus readArray(const AcpiNode &dsd, const char *name, uint32_t *out, uint8_t &stored, int &count) {
    const AcpiNode v = lookup(dsd, kDevicePropertiesUuid, name);
    count = -1;
    stored = 0;
    if (v.kind() == AcpiKind::None) return AcpiStatus::Ok;
    if (v.kind() == AcpiKind::Integer) {
        if (v.integer() > 0xffffffffull) return AcpiStatus::BadType;
        out[0] = uint32_t(v.integer());
        stored = 1;
        count = 1;
        return AcpiStatus::Ok;
    }
    if (v.kind() != AcpiKind::Package) return AcpiStatus::BadType;
    if (v.count() > kMaxClockEntries) return AcpiStatus::TooMany;
    for (size_t i = 0; i < v.count(); ++i) {
        const AcpiNode e = v.at(i);
        if (e.kind() != AcpiKind::Integer || e.integer() > 0xffffffffull) return AcpiStatus::BadType;
        out[i] = uint32_t(e.integer());
    }
    stored = uint8_t(v.count());
    count = int(v.count());
    return AcpiStatus::Ok;
}

#define TRY(expr) do { const AcpiStatus s_ = (expr); if (s_ != AcpiStatus::Ok) return s_; } while (0)

void linkName(unsigned link, char *out) {
    const char prefix[] = "mipi-sdw-link-";
    const char suffix[] = "-subproperties";
    unsigned n = 0;
    for (unsigned i = 0; prefix[i]; ++i) out[n++] = prefix[i];
    out[n++] = char('0' + link);
    for (unsigned i = 0; suffix[i]; ++i) out[n++] = suffix[i];
    out[n] = 0;
}

AcpiStatus decodeLink(const AcpiNode &node, LinkProperties &p) {
    // drivers/soundwire/mipi_disco.c:73-79
    if (flag(node, "mipi-sdw-clock-stop-mode0-supported")) p.clockStopModes |= 1u << 0;
    if (flag(node, "mipi-sdw-clock-stop-mode1-supported")) p.clockStopModes |= 1u << 1;
    // :81-112
    TRY(read(node, "mipi-sdw-max-clock-frequency", p.maxClockFreq));
    int count = 0;
    TRY(readArray(node, "mipi-sdw-clock-frequencies-supported", p.clockFreqs, p.clockFreqCount, count));
    if (!p.maxClockFreq && p.clockFreqCount) {
        p.maxClockFreq = p.clockFreqs[0];
        for (unsigned i = 1; i < p.clockFreqCount; ++i)
            if (p.clockFreqs[i] > p.maxClockFreq) p.maxClockFreq = p.clockFreqs[i];
    }
    // :115-130; the gears name is tried only when the scales list is present and empty.
    TRY(readArray(node, "mipi-sdw-supported-clock-scales", p.clockGears, p.clockGearCount, count));
    if (count == 0) TRY(readArray(node, "mipi-sdw-supported-clock-gears", p.clockGears, p.clockGearCount, count));
    // :133-147
    TRY(read(node, "mipi-sdw-default-frame-rate", p.defaultFrameRate));
    TRY(read(node, "mipi-sdw-default-frame-row-size", p.defaultRow));
    TRY(read(node, "mipi-sdw-default-frame-col-size", p.defaultCol));
    p.dynamicFrame = flag(node, "mipi-sdw-dynamic-frame-shape");
    TRY(read(node, "mipi-sdw-command-error-threshold", p.errThreshold));
    // drivers/soundwire/intel_auxdevice.c:172-236
    TRY(read(node, "intel-sdw-ip-clock", p.ipClock));
    p.mclkFreq = p.ipClock / 2;
    TRY(read(node, "intel-quirk-mask", p.quirkMask));
    TRY(read(node, "intel-sdw-clde", p.clde));
    TRY(read(node, "intel-sdw-doaise2", p.doaise2));
    TRY(read(node, "intel-sdw-dodse2", p.dodse2));
    TRY(read(node, "intel-sdw-clds", p.clds));
    TRY(read(node, "intel-sdw-clss", p.clss));
    TRY(read(node, "intel-sdw-doaise", p.doaise));
    TRY(read(node, "intel-sdw-doais", p.doais));
    TRY(read(node, "intel-sdw-dodse", p.dodse));
    TRY(read(node, "intel-sdw-dods", p.dods));
    return AcpiStatus::Ok;
}

unsigned popcount(uint32_t v) {
    unsigned n = 0;
    for (; v; v &= v - 1) ++n;
    return n;
}

}  // namespace

AcpiStatus decodeController(AcpiNode dsd, const AcpiScope &scope, ControllerProperties &out) {
    out = ControllerProperties();
    TRY(validate(dsd));
    TRY(read(dsd, "mipi-sdw-sw-interface-revision", out.revision));
    // sound/hda/core/intel-sdw-acpi.c:84-108
    bool present = false;
    TRY(read(dsd, "mipi-sdw-manager-list", out.managerList, &present));
    if (present) {
        out.count = popcount(out.managerList);
    } else {
        TRY(read(dsd, "mipi-sdw-master-count", out.count, &present));
        if (!present) return AcpiStatus::Missing;
        if (out.count > kMaxLinks) return AcpiStatus::TooMany;
        out.managerList = out.count ? (1u << out.count) - 1 : 0;
    }
    if (out.count > kMaxLinks) return AcpiStatus::TooMany;
    if (!out.count) return AcpiStatus::NoLinks;
    // :115-130 and is_link_enabled (:28-53)
    for (unsigned i = 0; i < kMaxLinks; ++i) {
        if (!(out.managerList & (1u << i))) continue;
        char name[40];
        linkName(i, name);
        AcpiNode node;
        const AcpiStatus s = child(dsd, scope, name, node);
        if (s == AcpiStatus::Missing) continue;   // "not selected in firmware"
        TRY(s);
        LinkProperties &p = out.links[i];
        TRY(decodeLink(node, p));
        if (p.quirkMask & kQuirkBusDisable) continue;
        p.enabled = true;
        out.linkMask |= 1u << i;
    }
    return AcpiStatus::Ok;
}

PeripheralAddress decodePeripheralAddress(uint64_t adr) {
    PeripheralAddress a;
    a.link = uint8_t((adr >> 48) & 0xf);
    a.version = uint8_t((adr >> 44) & 0xf);
    a.unique = uint8_t((adr >> 40) & 0xf);
    a.mfg = uint16_t((adr >> 24) & 0xffff);
    a.part = uint16_t((adr >> 8) & 0xffff);
    a.classId = uint8_t(adr & 0xff);
    return a;
}

AcpiStatus decodePeripheralRevision(AcpiNode dsd, uint32_t &sdcaRevision) {
    sdcaRevision = 0;
    TRY(validate(dsd));
    // sound/soc/sdca/sdca_device.c:26
    return read(dsd, "mipi-sdw-sdca-interface-revision", sdcaRevision);
}

bool decodePeripheralSimpleClockStop(AcpiNode dsd) {
    if (validate(dsd) != AcpiStatus::Ok) return false;
    return flag(dsd, "mipi-sdw-simplified-clockstopprepare-sm-supported");
}

AcpiStatus decodeInitTable(const uint8_t *data, size_t length, const AddressRange *ranges, size_t rangeCount,
                           InitTable &out) {
    out = InitTable();
    if (!length) return AcpiStatus::Ok;   // no table (sdca_functions.c:218-219)
    if (!data) return AcpiStatus::Missing;
    if (length % 5) return AcpiStatus::BadLength;
    InitTable t;
    t.data = data;
    t.count = length / 5;
    for (size_t i = 0; i < t.count; ++i) {
        const uint32_t a = t.address(i);
        bool inside = false;
        for (size_t r = 0; r < rangeCount && !inside; ++r) inside = a >= ranges[r].first && a <= ranges[r].last;
        if (!inside) return AcpiStatus::OutOfRange;
    }
    out = t;
    return AcpiStatus::Ok;
}

AcpiStatus decodeFunction(uint64_t adr, AcpiNode dsd, const AcpiScope &scope, uint32_t sdcaRevision,
                          const AddressRange *ranges, size_t rangeCount, FunctionProperties &out) {
    out = FunctionProperties();
    // sdca_functions.c:111-115
    if (!adr || adr > 7) return AcpiStatus::BadType;
    out.number = uint8_t(adr);
    TRY(validate(dsd));
    // :117-136: the type is the DC value of control 0x5
    AcpiNode control5;
    TRY(child(dsd, scope, "mipi-sdca-control-0x5-subproperties", control5));
    bool present = false;
    TRY(read(control5, "mipi-sdca-control-dc-value", out.type, &present));
    if (!present) return AcpiStatus::Missing;
    // patch_sdca_function_type (:28-60)
    if (sdcaRevision < 0x0801) {
        static const uint32_t renumber[] = {0, 0x01, 0x03, 0x05, 0x06, 0x07, 0x0a};
        if (!out.type || out.type > 6) return AcpiStatus::BadType;
        out.type = renumber[out.type];
    }
    // find_sdca_init_table (:208-252): a buffer-extension property naming a Buffer.
    const AcpiNode ref = lookup(dsd, kBufferUuid, "mipi-sdca-function-initialization-table");
    if (ref.kind() == AcpiKind::None) return AcpiStatus::Ok;
    char seg[5];
    if (!nameSeg(ref, seg)) return AcpiStatus::BadType;
    const AcpiNode buffer = scope.resolve ? scope.resolve(scope.context, seg) : AcpiNode();
    if (buffer.kind() == AcpiKind::None) return AcpiStatus::Missing;
    size_t length = 0;
    const uint8_t *bytes = buffer.bytes(length);
    if (!bytes) return AcpiStatus::BadType;
    return decodeInitTable(bytes, length, ranges, rangeCount, out.init);
}

PlaneDevice findSoundWireController(const PlaneDevice &hdas, unsigned depth) {
    if (!hdas.context || !hdas.child || !depth) return PlaneDevice();
    for (unsigned i = 0;; ++i) {
        const PlaneDevice d = hdas.child(hdas.context, i);
        if (!d.context) return PlaneDevice();
        uint64_t adr = 0;
        if (d.address && d.address(d.context, adr) && adr == kControllerAddress) return d;
        const PlaneDevice below = findSoundWireController(d, depth - 1);
        if (below.context) return below;
    }
}

}  // namespace BigSurfAudio
