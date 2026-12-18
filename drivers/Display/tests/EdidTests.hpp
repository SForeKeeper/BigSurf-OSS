// SPDX-License-Identifier: MIT
// #125: each head's IODisplay reads its sink's EDID (bigsurf-edid: 0 none,
// 1 slots 1-3, 2 slot 0 as well). IODisplay's read sequence replayed against
// both framebuffer classes with the Studio Display XDR's and the panel's EDID,
// the faults the snapshot can carry, and the timing identity CoreDisplay's mode
// builder needs: a driver mode equal to an EDID timing in clock and blanking but
// not in sync is made NeverShow (_IOFBInstallMode, 25G241 0x7ff805362cd0).
// Included by FramebufferTests.cpp after KmsHeadTests.hpp.
#include "EdidFixtures.hpp"
#include <map>

namespace {
// IODisplay::readFramebufferEDID (IOGraphics-600 IODisplay.cpp:844-913): the
// selector with a null value, hasDDCConnect, block 1, then blocks 2..1+extension,
// stopping at the first failure, a short block or a copy of block 1. Returns
// the bytes IODisplay stores as IODisplayEDID; empty when it stores none.
std::vector<uint8_t> readFramebufferEdid(IOFramebuffer &fb, const std::function<void(UInt32)> &afterBlock = {}) {
    std::vector<uint8_t> out;
    if (fb.getAttributeForConnection(0, kConnectionSupportsHLDDCSense, nullptr)) return out;
    if (!fb.hasDDCConnect(0)) return out;
    UInt8 first[128]; IOByteCount length = sizeof(first);
    if (fb.getDDCBlock(0, 1, kIODDCBlockTypeEDID, 0, first, &length) || length != sizeof(first)) return out;
    out.assign(first, first + 128);
    if (afterBlock) afterBlock(1);
    for (UInt32 index = 2; index < 2u + first[126]; ++index) {
        UInt8 block[128]; length = sizeof(block);
        if (fb.getDDCBlock(0, index, kIODDCBlockTypeEDID, 0, block, &length) || length != sizeof(block)) break;
        if (!memcmp(block, first, 128)) break;
        out.insert(out.end(), block, block + 128);
        if (afterBlock) afterBlock(index);
    }
    return out;
}
// IODisplay::start's identity (IODisplay.cpp:586-606): vendor bytes 8-9, product bytes 11,10.
uint32_t edidVendor(const std::vector<uint8_t> &e) { return uint32_t(e[8]) << 8 | e[9]; }
uint32_t edidProduct(const std::vector<uint8_t> &e) { return uint32_t(e[11]) << 8 | e[10]; }

// The XDR's KMS snapshot as the bridge latched it on the Surface (x1a.ext1.txt
// modes 0-13: Linux's list for this EDID, bigsurf-ext-max-khz=1000000).
const BsxeKmsMode xdrModes[] = {
    {924140000, 5120, 5200, 5128, 5160, 2880, 2962, 2948, 2956, 1, 1, 60000, 0},
    {923220000, 5120, 5200, 5128, 5160, 2880, 2962, 2948, 2956, 1, 1, 59940, 0},
    {766480000, 5120, 5200, 5128, 5160, 2880, 2948, 2934, 2942, 1, 1, 50000, 0},
    {735320000, 5120, 5200, 5128, 5160, 2880, 2946, 2932, 2940, 1, 1, 48000, 0},
    {734590000, 5120, 5200, 5128, 5160, 2880, 2946, 2932, 2940, 1, 1, 47952, 0},
    {522610000, 3840, 3920, 3848, 3880, 2160, 2222, 2208, 2216, 1, 1, 59999, 0},
    {483290000, 2560, 2640, 2568, 2600, 1440, 1525, 1511, 1519, 1, 1, 120042, 0},
    {522080000, 3840, 3920, 3848, 3880, 2160, 2222, 2208, 2216, 1, 0, 59939, 0},
    {433350000, 3840, 3920, 3848, 3880, 2160, 2211, 2197, 2205, 1, 0, 49999, 0},
    {415630000, 3840, 3920, 3848, 3880, 2160, 2209, 2195, 2203, 1, 0, 47998, 0},
    {415220000, 3840, 3920, 3848, 3880, 2160, 2209, 2195, 2203, 1, 0, 47951, 0},
    {469180000, 2560, 2640, 2568, 2600, 2880, 2962, 2948, 2956, 1, 0, 60000, 0},
    {234590000, 2560, 2640, 2568, 2600, 1440, 1481, 1467, 1475, 1, 0, 60000, 0},
    {133320000, 1920, 2000, 1928, 1960, 1080, 1111, 1097, 1105, 1, 0, 60000, 0},
};
// The panel's two modes as slot 0 reported them (BigSurfPanelTiming in
// b45/run-20261112T122936Z/t1/t1.fb.txt and run-20261112T114921Z/s/s0.fb.txt).
const BsxeKmsMode panelModes[] = {
    {715201000, 2880, 2980, 2888, 2920, 1920, 2000, 1986, 1994, 1, kBsxeKmsModePreferred, 120000, 0},
    {355500000, 2880, 3000, 2928, 2960, 1920, 1975, 1925, 1930, 1, 0, 60000, 0},
};
// #968: the XDR's list under bigsurf-ext-joiner as the bridge lists it today (run-1121g/p1/ext-list.txt, IDs 4096-4113):
// 5K120 and 5K118.89 on joined pipes, 4K120 and 5K69 on one. The 120 Hz timings are the EDID's DisplayID ones
// (joiner/run-20261113T0945Z/a/ah0.edid-slot1.bin: 5K 1903.24 MHz v 3049/3035/3043, 4K 1076.18 MHz v 2287/2273/2281);
// 118.89 is the 5K120 timing at 1884.977 MHz and 69 Hz the bridge's 1067.43 MHz, vtotal 2975 timing.
constexpr uint32_t kJ = kBsxeKmsModeJoined;
const BsxeKmsMode xdrList[] = {
    {1903240000, 5120, 5200, 5128, 5160, 2880, 3049, 3035, 3043, 1, 1 | kJ, 120042, 0},
    xdrModes[0], xdrModes[1], xdrModes[2], xdrModes[3], xdrModes[4],
    {1076180000, 3840, 3920, 3848, 3880, 2160, 2287, 2273, 2281, 1, 1, 120042, 0},
    xdrModes[5], xdrModes[6],
    {1884977000, 5120, 5200, 5128, 5160, 2880, 3049, 3035, 3043, 1, kJ, 118890, 0},
    {1067430000, 5120, 5200, 5128, 5160, 2880, 2975, 2961, 2969, 1, 0, 69000, 0},
    xdrModes[7], xdrModes[8], xdrModes[9], xdrModes[10], xdrModes[11], xdrModes[12], xdrModes[13],
};
constexpr unsigned kXdrListed = sizeof(xdrList) / sizeof(xdrList[0]);
static_assert(kXdrListed == 18, "the XDR's 18 modes");
// #969: what a KmsHead bound to a sink with these modes lists: each mode's fixed ID (by list position) and, for the
// modes with a VRR twin, the twin's ID; every listed twin's timing is its mode's.
struct ListedIds { std::vector<IODisplayModeID> fixed; std::map<unsigned, IODisplayModeID> twin; };
ListedIds listedIds(const std::vector<BsxeKmsMode> &list, uint32_t vrr) {
    KmsDouble d; d.live.version = 1; d.live.epoch = 1; d.live.connected = 1; d.live.vrr = vrr;
    d.live.modeCount = uint32_t(list.size());
    std::copy(list.begin(), list.end(), d.live.modes);
    DeadClient c; KmsHead kms; CHECK(kms.init(c.client())); kms.setVrrOffer(true);
    CHECK(kms.bind(&d, 1, nullptr, 0) == kIOReturnSuccess);
    std::vector<IODisplayModeID> ids(kms.modeCount());
    CHECK(kms.modes(ids.data()) == kIOReturnSuccess && ids.size() >= list.size());
    ListedIds out;
    out.fixed.assign(ids.begin(), ids.begin() + std::min(ids.size(), list.size()));
    for (size_t i = list.size(); i < ids.size(); ++i) {
        const auto at = std::find(out.fixed.begin(), out.fixed.end(), IODisplayModeID(ids[i] & ~KmsHead::idTwin));
        CHECK((ids[i] & KmsHead::idTwin) && at != out.fixed.end());
        if (at == out.fixed.end()) continue;
        const unsigned k = unsigned(at - out.fixed.begin());
        IOTimingInformation t{};
        CHECK(kms.timing(ids[i], &t) == 0 && t.detailedInfo.v2.pixelClock == list[k].clockHz &&
              t.detailedInfo.v2.verticalBlankingExtension > 0);
        out.twin[k] = ids[i];
    }
    kms.unbind(); kms.free();
    return out;
}
bool sameMode(const BsxeKmsMode &a, const BsxeKmsMode &b) { return !memcmp(&a, &b, sizeof a); }
// Every mode of `variant` that is in `base` has the same fixed ID, and the same twin ID where both list a twin; every
// ID is distinct, in 0x20000000-0x3fffffff, and a twin is its fixed ID | idTwin.
void checkSameIds(const std::vector<BsxeKmsMode> &base, const std::vector<BsxeKmsMode> &variant, uint32_t vrr) {
    const ListedIds a = listedIds(base, vrr), b = listedIds(variant, vrr);
    for (const ListedIds *l : {&a, &b}) {
        std::vector<IODisplayModeID> all = l->fixed;
        for (const auto &t : l->twin) { all.push_back(t.second); CHECK(t.second == (l->fixed[t.first] | KmsHead::idTwin)); }
        for (auto id : all) CHECK(uint32_t(id) >= 0x20000000u && uint32_t(id) <= 0x3fffffffu);
        std::sort(all.begin(), all.end());
        CHECK(std::adjacent_find(all.begin(), all.end()) == all.end());
    }
    for (unsigned j = 0; j < variant.size(); ++j)
        for (unsigned i = 0; i < base.size(); ++i) {
            if (!sameMode(base[i], variant[j])) continue;
            CHECK(a.fixed[i] == b.fixed[j]);
            if (a.twin.count(i) && b.twin.count(j)) CHECK(a.twin.at(i) == b.twin.at(j));
        }
}
void sinkOf(KmsDouble &d, const BsxeKmsMode *modes, unsigned count, const uint8_t *edid, unsigned bytes) {
    d.live.connected = 1; d.live.modeCount = count;
    for (unsigned i = 0; i < count; ++i) d.live.modes[i] = modes[i];
    memcpy(d.live.edid, edid, bytes); d.live.edidBytes = bytes;
}
// A new snapshot, latched as processConnectChange does (kConnectionChanged).
void relatch(KmsDouble &d, IOFramebuffer &fb) { d.hotplug(); attribute(fb, kConnectionChanged); }

// An EDID timing as CoreDisplay's builder reads it. Detailed timing descriptors
// by EDIDDescToDetailedTiming (IOKitUser graphics.subproj IODisplayLib.c:851-910):
// 10 kHz clock, 12-bit active/blanking, 10/6-bit sync offset/width; polarity from
// digital separate sync. DisplayID type I/VII by the DisplayID rule (every field
// stored minus one; clock 10 kHz for type I, 1 kHz for VII), as Linux reads it.
struct EdidTiming {
    uint64_t clockHz; uint32_t hActive, hBlank, hOffset, hWidth, vActive, vBlank, vOffset, vWidth;
    int hPositive, vPositive;  // -1: no separate digital sync
    bool interlaced; unsigned block;
};
void addDtd(std::vector<EdidTiming> &out, const uint8_t *d, unsigned block) {
    const unsigned clock = d[0] | d[1] << 8;
    if (!clock) return;   // a display descriptor
    EdidTiming t{};
    t.clockHz = uint64_t(clock) * 10000;
    t.hActive = d[2] | (d[4] & 0xf0) << 4; t.hBlank = d[3] | (d[4] & 0x0f) << 8;
    t.vActive = d[5] | (d[7] & 0xf0) << 4; t.vBlank = d[6] | (d[7] & 0x0f) << 8;
    t.hOffset = d[8] | (d[11] & 0xc0) << 2; t.hWidth = d[9] | (d[11] & 0x30) << 4;
    t.vOffset = (d[10] >> 4) | (d[11] & 0x0c) << 2; t.vWidth = (d[10] & 0x0f) | (d[11] & 0x03) << 4;
    const bool separate = (d[17] & 0x18) == 0x18;
    t.hPositive = separate ? (d[17] >> 1) & 1 : -1; t.vPositive = separate ? (d[17] >> 2) & 1 : -1;
    t.interlaced = d[17] & 0x80; t.block = block;
    out.push_back(t);
}
void addDisplayId(std::vector<EdidTiming> &out, const uint8_t *p, bool type7, unsigned block) {
    auto le = [p](unsigned i) { return unsigned(p[i] | p[i + 1] << 8); };
    EdidTiming t{};
    t.clockHz = uint64_t((p[0] | p[1] << 8 | p[2] << 16) + 1) * (type7 ? 1000 : 10000);
    t.hActive = le(4) + 1; t.hBlank = le(6) + 1; t.hOffset = (le(8) & 0x7fff) + 1; t.hWidth = le(10) + 1;
    t.vActive = le(12) + 1; t.vBlank = le(14) + 1; t.vOffset = (le(16) & 0x7fff) + 1; t.vWidth = le(18) + 1;
    t.hPositive = p[9] >> 7; t.vPositive = p[17] >> 7; t.block = block;
    out.push_back(t);
}
std::vector<EdidTiming> edidTimings(const uint8_t *edid, unsigned bytes) {
    std::vector<EdidTiming> out;
    for (unsigned i = 0; i < 4; ++i) addDtd(out, edid + 54 + 18 * i, 0);
    for (unsigned b = 1; b < bytes / 128; ++b) {
        const uint8_t *x = edid + 128 * b;
        if (x[0] == 0x02 && x[2] >= 4) {       // CTA-861: DTDs from byte 2's offset to the checksum
            for (unsigned off = x[2]; off + 18 <= 127 && (x[off] | x[off + 1]); off += 18) addDtd(out, x + off, b);
        } else if (x[0] == 0x70) {             // DisplayID section: data blocks from byte 5
            const unsigned end = 5 + x[2];
            for (unsigned i = 5; i + 3 <= end && i + 3 + x[i + 2] <= end && end <= 127; i += 3 + x[i + 2]) {
                const bool type1 = x[i] == 0x03, type7 = x[i] == 0x22;
                if (!type1 && !type7) continue;
                for (unsigned e = 0; e + 20 <= x[i + 2]; e += 20) addDisplayId(out, x + i + 3 + e, type7, b);
            }
        }
    }
    return out;
}
// Every EDID timing that coincides with a listed mode in clock, active and
// blanking matches it in sync offset, width and polarity; returns how many did.
unsigned checkTimingIdentity(IOFramebuffer &fb, const uint8_t *edid, unsigned bytes, unsigned &listedMatched) {
    const auto timings = edidTimings(edid, bytes);
    const auto modes = modeList(fb);
    unsigned coincide = 0; std::vector<bool> matched(modes.size());
    for (const auto &t : timings) {
        bool found = false;
        for (size_t i = 0; i < modes.size(); ++i) {
            IOTimingInformation info{};
            CHECK(fb.getTimingInfoForDisplayMode(modes[i], &info) == 0 && (info.flags & kIODetailedTimingValid));
            const auto &v = info.detailedInfo.v2;
            if (v.pixelClock != t.clockHz || v.horizontalActive != t.hActive || v.horizontalBlanking != t.hBlank ||
                v.verticalActive != t.vActive || v.verticalBlanking != t.vBlank)
                continue;
            found = true; matched[i] = true;
            CHECK(v.horizontalSyncOffset == t.hOffset && v.horizontalSyncPulseWidth == t.hWidth);
            CHECK(v.verticalSyncOffset == t.vOffset && v.verticalSyncPulseWidth == t.vWidth);
            if (t.hPositive >= 0) CHECK(bool(v.horizontalSyncConfig & kIOSyncPositivePolarity) == bool(t.hPositive));
            if (t.vPositive >= 0) CHECK(bool(v.verticalSyncConfig & kIOSyncPositivePolarity) == bool(t.vPositive));
            CHECK(!t.interlaced);  // the bridge lists no interlaced mode
        }
        coincide += found;
    }
    listedMatched = unsigned(std::count(matched.begin(), matched.end(), true));
    return coincide;
}
}  // namespace

static void edidTests() {
    using edid_fixture::studioXdr; using edid_fixture::panel;
    // #564: absent (-1 in the fixture) is 1; explicit 0 still disables the XDR's identity.
    // #843 VRR11, #968 VRR12: the XDR head (slot 1) with bigsurf-vrr=1, its 18-mode list and EDID, and Linux's 47-120 Hz
    // range. The highest rate at each size gets a twin, joined and one-pipe modes apart: 5K120 (joined; not 118.89),
    // 5K69, 4K120, 2560x1440@120, 2560x2880@60 and 1080p60. The extension is CoreDisplay's CalculateRefreshLines to
    // 47 Hz (5K120: floor(1903.24e6 / (5200 x 47)) - 3049 = 7787 - 3049 = 4738, Linux's vmax 7787; 2560x1440@120:
    // floor(483.29e6 / (2640 x 47)) - 1525 = 2369), and the published IOFBTimingRange spans every twin with
    // kIORangeSupportsVRR. Withholding the joined modes leaves the other twins as they were.
    test("edid.968_xdr_head_offers_vrr_twins_with_the_joined_5k120_and_their_range", [] {
        Slot1 b(false, 1, 0, 6, 0, 0, 1);
        sinkOf(b.d, xdrList, kXdrListed, studioXdr, sizeof(studioXdr));
        b.d.live.vrr = kBsxeKmsVrrCapable | 47 | 120 << 12;
        relatch(b.d, *b.head);
        // the twins' (width, height, mHz, joined) and extensions, in list order
        auto twinsOf = [&b](const BsxeKmsMode *list, unsigned count) {
            std::vector<std::pair<IODisplayModeID, uint32_t>> out;
            for (auto id : modeList(*b.head)) {
                IOTimingInformation t{};
                if (!(id & KmsHead::idTwin)) continue;
                CHECK(b.head->getTimingInfoForDisplayMode(id, &t) == 0);
                unsigned i = 0;
                while (i < count && idIn(list, count, i, true) != id) ++i;
                CHECK(i < count);
                const BsxeKmsMode &m = list[i < count ? i : 0];
                CHECK(t.detailedInfo.v2.horizontalActive == m.hActive && t.detailedInfo.v2.pixelClock == m.clockHz);
                out.push_back({IODisplayModeID(m.refreshMilliHz | (m.flags & kJ ? 1u << 31 : 0)), t.detailedInfo.v2.verticalBlankingExtension});
            }
            return out;
        };
        const std::vector<std::pair<IODisplayModeID, uint32_t>> all{{IODisplayModeID(120042 | 1u << 31), 4738},
            {120042, 3554}, {120042, 2369}, {69000, 1392}, {60000, 819}, {60000, 307}};
        CHECK(twinsOf(xdrList, kXdrListed) == all);
        auto t = [](unsigned i) { return idIn(xdrList, kXdrListed, i, true); };
        auto f = [](unsigned i) { return idIn(xdrList, kXdrListed, i); };
        std::vector<IODisplayModeID> twins;
        for (auto id : modeList(*b.head)) if (id & KmsHead::idTwin) twins.push_back(id);
        CHECK((twins == std::vector<IODisplayModeID>{t(0), t(6), t(8), t(10), t(15), t(17)}));
        IOTimingInformation twin{}, base{};
        CHECK(b.head->getTimingInfoForDisplayMode(t(0), &twin) == 0 &&
              b.head->getTimingInfoForDisplayMode(f(0), &base) == 0);
        CHECK(twin.detailedInfo.v2.verticalBlankingExtension == 4738 && twin.detailedInfo.v2.pixelClock == 1903240000 &&
              twin.detailedInfo.v2.dynamicRange == kIODynamicRangeSDR && twin.detailedInfo.v2.verticalBlanking == 169);
        CHECK(base.detailedInfo.v2.verticalBlankingExtension == 0);
        CHECK(b.head->getTimingInfoForDisplayMode(t(9), &twin) != 0);    // 5K118.89 is below the joined 5K120
        CHECK(b.head->getTimingInfoForDisplayMode(t(1), &twin) != 0);    // 5K60 is below the one-pipe 5K69
        CHECK(b.head->getTimingInfoForDisplayMode(t(16), &twin) != 0);   // 2560x1440@60 is below the 120 Hz mode
        auto data = dynamic_cast<OSData *>(b.head->getProperty(kIOFBTimingRangeKey));
        CHECK(data != nullptr);
        BsTimingRange r{};
        CHECK(data && bsDecodeTimingRange(data->getBytesNoCopy(), data->getLength(), &r) == 1);
        CHECK(r.vrr && r.minFrameRate == 47 && r.maxFrameRate == 120 && r.minPixelClock == 133320000 &&
              r.maxPixelClock == 1903240000 && r.minLineRate == 66660 && r.maxLineRate == 366007 &&
              r.maxHorizontalTotal == 5200 && r.maxVerticalTotal == 7787 && r.minVerticalActive == 1080 &&
              r.maxVerticalActive == 2880 && r.minVerticalBlanking == 31 && r.maxVerticalBlanking == 4907 &&
              r.supportedDynamicRangeModes == kIODynamicRangeSDR);
        // #991: the joined 5K120 mode and its twin use the same buffer, putting the bridge on the same-timing path.
        CHECK(b.head->setDisplayMode(f(0), 0) == 0);
        const void *joinedBuffer = b.d.shown;
        CHECK(b.head->setDisplayMode(t(0), 0) == 0 && b.d.lastRequest == (0 | kBsxeKmsModeVrr) && b.d.vrrOn &&
              b.d.shown == joinedBuffer);
        CHECK(b.head->setDisplayMode(f(0), 0) == 0 && b.d.lastRequest == 0 && !b.d.vrrOn && b.d.shown == joinedBuffer);
        CHECK(b.head->setDisplayMode(t(8), 0) == 0 && b.d.lastRequest == (8 | kBsxeKmsModeVrr) && b.d.vrrOn &&
              b.d.shown != joinedBuffer);
        // the bridge withholds the joined modes (another display needs a pipe): the same one-pipe twins
        BsxeKmsMode onePipe[kXdrListed]; unsigned n = 0;
        for (const auto &m : xdrList) if (!(m.flags & kJ)) onePipe[n++] = m;
        sinkOf(b.d, onePipe, n, studioXdr, sizeof(studioXdr));
        relatch(b.d, *b.head);
        CHECK(twinsOf(onePipe, n) == std::vector<std::pair<IODisplayModeID, uint32_t>>(all.begin() + 1, all.end()));
        // #969: and under the same IDs (the twins of 5K69 ... 1080p60)
        std::vector<IODisplayModeID> left;
        for (auto id : modeList(*b.head)) if (id & KmsHead::idTwin) left.push_back(id);
        CHECK((left == std::vector<IODisplayModeID>{t(6), t(8), t(10), t(15), t(17)}));
        // without Linux's capability (bigsurf-vrr on, vrr word 0) there are no twins and no range
        b.d.live.vrr = 0;
        relatch(b.d, *b.head);
        for (auto id : modeList(*b.head)) CHECK(!(id & KmsHead::idTwin));
        CHECK(b.head->getProperty(kIOFBTimingRangeKey) == nullptr);
        b.end();
    });
    // #969: a mode's ID is its identity's, so removing any other mode, withholding the joined ones, adding modes or
    // reversing the list leaves every other mode's fixed and twin ID as it was (the XDR's 18 modes, 47-120 Hz, and the
    // panel's two, 30-120 Hz); the IDs stay distinct and in 0x20000000-0x3fffffff.
    test("edid.969_mode_ids_survive_list_changes", [] {
        const uint32_t xdrVrr = kBsxeKmsVrrCapable | 47 | 120 << 12, panelVrr = kBsxeKmsVrrCapable | 30 | 120 << 12;
        const std::vector<BsxeKmsMode> xdr(xdrList, xdrList + kXdrListed), panel(panelModes, panelModes + 2);
        for (const auto *list : {&xdr, &panel}) {
            const uint32_t vrr = list == &xdr ? xdrVrr : panelVrr;
            for (size_t i = 0; i < list->size(); ++i) {
                auto less = *list; less.erase(less.begin() + long(i));
                checkSameIds(*list, less, vrr);
            }
            std::vector<BsxeKmsMode> reversed(list->rbegin(), list->rend()), more = *list, onePipe;
            checkSameIds(*list, reversed, vrr);
            more.insert(more.begin(), {1556160000, 5120, 5200, 5128, 5160, 2880, 3325, 3311, 3319, 1, 0, 90000, 0});
            more.push_back({871640000, 3840, 3920, 3848, 3880, 2160, 2222, 2208, 2216, 1, 0, 100000, 0});
            checkSameIds(*list, more, vrr);
            for (const auto &m : *list) if (!(m.flags & kBsxeKmsModeJoined)) onePipe.push_back(m);
            checkSameIds(*list, onePipe, vrr);
        }
        // the listed fixed ID of a mode no other listed mode collides with is stableId's
        const ListedIds x = listedIds(xdr, xdrVrr);
        for (size_t i = 0; i < xdr.size(); ++i) CHECK(x.fixed[i] == KmsHead::stableId(xdr[i], false));
        CHECK(KmsHead::stableId(xdr[0], true) == (KmsHead::stableId(xdr[0], false) | KmsHead::idTwin));
        CHECK((KmsHead::stableId(xdr[0], false) & KmsHead::idJoined) && !(KmsHead::stableId(xdr[1], false) & KmsHead::idJoined));
    });
    // #969: two modes with the same size, rate and pipe class but other timings share a base ID; the one first in
    // timing order (the lower clock) keeps it and the other takes base+1, whatever their list order; the other modes
    // keep theirs.
    test("edid.969_colliding_modes_take_ids_in_timing_order", [] {
        const BsxeKmsMode rb2 = {924140000, 5120, 5200, 5128, 5160, 2880, 2962, 2948, 2956, 1, 0, 60000, 0};
        const BsxeKmsMode cvt = {921000000, 5120, 5200, 5128, 5160, 2880, 2952, 2883, 2891, 1, 0, 60000, 0};
        const IODisplayModeID base = KmsHead::stableId(rb2, false);
        CHECK(KmsHead::stableId(cvt, false) == base);
        std::vector<BsxeKmsMode> a{rb2, xdrModes[5], cvt, xdrModes[13]}, b{xdrModes[13], cvt, xdrModes[5], rb2};
        const ListedIds la = listedIds(a, 0), lb = listedIds(b, 0);
        const IODisplayModeID next = IODisplayModeID((uint32_t(base) & ~KmsHead::idHashMask) | ((uint32_t(base) + 1) & KmsHead::idHashMask));
        CHECK(la.fixed[2] == base && la.fixed[0] == next && lb.fixed[1] == base && lb.fixed[3] == next);
        CHECK(la.fixed[1] == lb.fixed[2] && la.fixed[1] == KmsHead::stableId(xdrModes[5], false));
        CHECK(la.fixed[3] == lb.fixed[0]);
        // alone, either keeps the base
        CHECK(listedIds({rb2}, 0).fixed[0] == base && listedIds({cvt}, 0).fixed[0] == base);
        // equal timings (the HDR test head's twin): list order decides, as nothing else can
        const ListedIds same = listedIds({rb2, rb2}, 0);
        CHECK(same.fixed[0] == base && same.fixed[1] == next);
    });
    // #969: the old position IDs (0x1000 + index, 0x2000 + index) are unknown: information, timing, connect flags,
    // check and setMode refuse them and the bridge is not asked; the new IDs round-trip through setMode, currentMode,
    // setDefaultMode and startupMode, the twin included, and the startup pin keeps its ID when the joined modes go.
    test("edid.969_old_position_ids_are_refused_and_new_ids_round_trip", [] {
        KmsDouble d; d.live.version = 1; d.live.epoch = 1; d.live.connected = 1;
        d.live.vrr = kBsxeKmsVrrCapable | 47 | 120 << 12; d.live.modeCount = kXdrListed;
        std::copy(xdrList, xdrList + kXdrListed, d.live.modes);
        DeadClient c; KmsHead kms; CHECK(kms.init(c.client())); kms.setVrrOffer(true);
        CHECK(kms.bind(&d, 1, nullptr, 0) == kIOReturnSuccess);
        const unsigned setModes = d.setModes, checks = d.checks;
        for (IODisplayModeID old : {0x1000, 0x1001, 0x1002, 0x1006, 0x1011, 0x2000, 0x2006, 0x2008, 0x200a, 0x2001}) {
            IODisplayModeInformation info{}; IOTimingInformation t{}; IOPixelInformation px{}; IOOptionBits f = 0;
            BsxeKmsPlan plan{}; uint32_t w = 0, h = 0, e = 0; uint64_t pitch = 0;
            CHECK(kms.information(old, &info) == kIOReturnBadArgument && kms.timing(old, &t) == kIOReturnBadArgument);
            CHECK(kms.pixelInformation(old, &px) == kIOReturnBadArgument && kms.connectFlags(old, &f) == kIOReturnUnsupported);
            CHECK(kms.setMode(kms.epoch(), old, nullptr, 0) == kIOReturnUnsupported && !kms.geometry(old, w, h, pitch, e));
            CHECK(kms.check(kms.epoch(), old, plan) == kIOReturnUnsupported);
        }
        CHECK(d.setModes == setModes && d.checks == checks);
        IODisplayModeID mode = 0;
        const IODisplayModeID twin5k = idOf(d, 0, true), fixed69 = idOf(d, 10);
        CHECK(kms.setMode(kms.epoch(), twin5k, nullptr, 0) == kIOReturnSuccess && d.lastRequest == (0 | kBsxeKmsModeVrr));
        CHECK(kms.currentMode(&mode) == 0 && mode == twin5k);
        CHECK(kms.setMode(kms.epoch(), fixed69, nullptr, 0) == kIOReturnSuccess && d.lastRequest == 10 && !d.vrrOn);
        CHECK(kms.currentMode(&mode) == 0 && mode == fixed69);
        CHECK(kms.startupMode(&mode) == 0 && mode == idOf(d, 0));   // the preferred 5K120 listed first
        kms.setDefaultMode(fixed69);
        CHECK(kms.startupMode(&mode) == 0 && mode == fixed69);
        // the joined modes withheld: 5K69 is index 8 now, under the same ID
        std::vector<BsxeKmsMode> onePipe;
        for (const auto &m : xdrList) if (!(m.flags & kBsxeKmsModeJoined)) onePipe.push_back(m);
        d.live.modeCount = uint32_t(onePipe.size()); std::copy(onePipe.begin(), onePipe.end(), d.live.modes);
        d.current = 8; d.hotplug(); CHECK(kms.latch() == kIOReturnSuccess);
        CHECK(kms.startupMode(&mode) == 0 && mode == fixed69 && kms.currentMode(&mode) == 0 && mode == fixed69);
        CHECK(kms.setMode(kms.epoch(), twin5k, nullptr, 0) == kIOReturnUnsupported && d.setModes == setModes + 2);
        CHECK(kms.setMode(kms.epoch(), fixed69 | KmsHead::idTwin, nullptr, 0) == kIOReturnSuccess &&
              d.lastRequest == (8 | kBsxeKmsModeVrr));
        CHECK(kms.currentMode(&mode) == 0 && mode == (fixed69 | KmsHead::idTwin));
        // offline: the head lists the offline mode only, and an ID of the gone sink is not ready
        d.live.connected = 0; d.hotplug(); CHECK(kms.latch() == kIOReturnSuccess);
        CHECK(kms.currentMode(&mode) == 0 && mode == KmsHead::offlineMode);
        CHECK(kms.setMode(kms.epoch(), fixed69, nullptr, 0) == kIOReturnNotReady);
        kms.unbind(); kms.free();
    });
    test("edid.head_serves_the_xdr_by_default_at_1_and_2_and_nothing_at_0", [] {
        for (int value : {-1, 0, 1, 2}) {
            Slot1 b(false, value);
            sinkOf(b.d, xdrModes, 14, studioXdr, sizeof(studioXdr)); relatch(b.d, *b.head);
            const auto got = readFramebufferEdid(*b.head);
            if (!value) {
                CHECK(got.empty() && !b.head->hasDDCConnect(0));
                CHECK(b.head->getAttributeForConnection(0, kConnectionSupportsHLDDCSense, nullptr) == kIOReturnBadArgument);
                UInt8 block[128]; IOByteCount n = sizeof(block);
                CHECK(b.head->getDDCBlock(0, 1, kIODDCBlockTypeEDID, 0, block, &n) == kIOReturnUnsupported);
            } else {
                CHECK(got.size() == 768 && !memcmp(got.data(), studioXdr, 768));
                CHECK(edidVendor(got) == 0x610 && edidProduct(got) == 0xae42);
                UInt8 block[128]; IOByteCount n = sizeof(block);
                CHECK(b.head->getDDCBlock(0, 7, kIODDCBlockTypeEDID, 0, block, &n) == kIOReturnBadArgument);
            }
            // Other null-value callers stay refused (kConnectionSupportsAppleSense IODisplay.cpp:622; post-wake
            // kConnectionChanged IOFramebuffer.cpp:6770).
            CHECK(b.head->getAttributeForConnection(0, kConnectionSupportsAppleSense, nullptr) == kIOReturnBadArgument);
            CHECK(b.head->getAttributeForConnection(0, kConnectionChanged, nullptr) == kIOReturnBadArgument);
            CHECK(b.head->getAttributeForConnection(1, kConnectionSupportsHLDDCSense, nullptr) == kIOReturnBadArgument);
            b.end();
        }
    });
    // #627: the bridge lists the XDR's 5K at 69 Hz (glue/display/bsxe_ext_modes.c, not preferred) first among the
    // modes Linux does not prefer. macOS gets it as a selectable 69 Hz mode at the native size; 5K60 stays Default.
    test("edid.xdr_69hz_selectable_60hz_default", [] {
        Slot1 b(false, 1);
        BsxeKmsMode modes[15];
        std::copy(xdrModes, xdrModes + 7, modes);
        modes[7] = {1067430000, 5120, 5200, 5128, 5160, 2880, 2975, 2961, 2969, 1, 0, 69000, 0};
        std::copy(xdrModes + 7, xdrModes + 14, modes + 8);
        sinkOf(b.d, modes, 15, studioXdr, sizeof(studioXdr)); relatch(b.d, *b.head);
        CHECK(b.head->getDisplayModeCount() == 15);
        IODisplayModeInformation info{};
        CHECK(b.head->getInformationForDisplayMode(idOf(b.d, 7), &info) == 0 && info.nominalWidth == 5120 &&
              info.nominalHeight == 2880 && info.refreshRate == (69U << 16) && (info.flags & kDisplayModeValidFlag) &&
              (info.flags & kDisplayModeSafeFlag) && (info.flags & kDisplayModeValidForHiResFlag) &&
              !(info.flags & kDisplayModeDefaultFlag) && !(info.flags & kDisplayModeNativeFlag));
        CHECK(b.head->getInformationForDisplayMode(idOf(b.d, 0), &info) == 0 && info.refreshRate == (60U << 16) &&
              (info.flags & kDisplayModeDefaultFlag) && (info.flags & kDisplayModeNativeFlag));
        CHECK(b.head->setDisplayMode(idOf(b.d, 7), 0) == 0 && b.d.current == 7);
        b.end();
    });
    // What the snapshot can hold: Linux's read failed (connected, no EDID); a CTA block Linux kept with a bad
    // checksum (edid_block_status_valid); the bridge's 1024-byte cap under an extension count that wants more;
    // a snapshot over the cap (KmsHead.cpp:158).
    test("edid.head_faults_the_snapshot_can_carry", [] {
        Slot1 b(false, 1);
        sinkOf(b.d, xdrModes, 14, studioXdr, 0); relatch(b.d, *b.head);
        CHECK(attribute(*b.head, kConnectionCheckEnable) == 1 && readFramebufferEdid(*b.head).empty());
        CHECK(b.head->getAttributeForConnection(0, kConnectionSupportsHLDDCSense, nullptr) == kIOReturnUnsupported);
        uint8_t bad[768]; memcpy(bad, studioXdr, sizeof(bad)); bad[128 + 127] ^= 0x5a;
        sinkOf(b.d, xdrModes, 14, bad, sizeof(bad)); relatch(b.d, *b.head);
        auto got = readFramebufferEdid(*b.head);
        CHECK(got.size() == 768 && !memcmp(got.data(), bad, 768));   // served as Linux keeps it
        uint8_t capped[1024]; memcpy(capped, studioXdr, 768);
        for (unsigned i = 768; i < 1024; ++i) capped[i] = uint8_t(i);
        capped[126] = 9;  // ten blocks claimed, eight held
        sinkOf(b.d, xdrModes, 14, capped, sizeof(capped)); relatch(b.d, *b.head);
        got = readFramebufferEdid(*b.head);
        CHECK(got.size() == 1024 && !memcmp(got.data(), capped, 1024));
        sinkOf(b.d, xdrModes, 14, studioXdr, 512); relatch(b.d, *b.head);   // five extensions claimed, three held
        got = readFramebufferEdid(*b.head);
        CHECK(got.size() == 512 && !memcmp(got.data(), studioXdr, 512));
        sinkOf(b.d, xdrModes, 14, studioXdr, 700); relatch(b.d, *b.head);   // a partial block is not served
        CHECK(readFramebufferEdid(*b.head).size() == 640);
        b.d.live.edidBytes = 1152; relatch(b.d, *b.head);
        CHECK(!b.head->hasDDCConnect(0) && readFramebufferEdid(*b.head).empty());
        b.end();
    });
    // An unplug between blocks: until the connect change is latched the head serves the latched EDID whole;
    // after the latch the next block fails and IODisplay keeps what it read. The IODisplay is rebuilt on the
    // connect change (IOFramebuffer.cpp:7852) and reads the new snapshot.
    test("edid.head_unplug_between_blocks", [] {
        Slot1 b(false, 1);
        sinkOf(b.d, xdrModes, 14, studioXdr, sizeof(studioXdr)); relatch(b.d, *b.head);
        auto got = readFramebufferEdid(*b.head, [&](UInt32 block) {
            if (block == 2) { b.d.live.connected = 0; b.d.live.modeCount = 0; b.d.live.edidBytes = 0; b.d.hotplug(); }
        });
        CHECK(got.size() == 768 && !memcmp(got.data(), studioXdr, 768));
        sinkOf(b.d, xdrModes, 14, studioXdr, sizeof(studioXdr)); relatch(b.d, *b.head);
        got = readFramebufferEdid(*b.head, [&](UInt32 block) {
            if (block == 3) { b.d.live.connected = 0; b.d.live.modeCount = 0; b.d.live.edidBytes = 0; relatch(b.d, *b.head); }
        });
        CHECK(got.size() == 384 && !memcmp(got.data(), studioXdr, 384));
        CHECK(!b.head->hasDDCConnect(0) && readFramebufferEdid(*b.head).empty());
        sinkOf(b.d, xdrModes, 14, studioXdr, sizeof(studioXdr)); relatch(b.d, *b.head);
        CHECK(readFramebufferEdid(*b.head).size() == 768);
        b.end();
    });
    // Slot 0: only bigsurf-edid=2 answers IODisplay, and only from a bound KMS snapshot.
    test("edid.slot0_serves_the_panel_only_at_2", [] {
        for (int value : {-1, 0, 1, 2}) {
            Slot0 a(-ENODEV, value);
            sinkOf(a.d, panelModes, 2, panel, sizeof(panel)); a.d.live.epoch = 2; relatch(a.d, a.fb);
            const auto got = readFramebufferEdid(a.fb);
            if (value == 2) {
                CHECK(got.size() == 256 && !memcmp(got.data(), panel, 256));
                CHECK(edidVendor(got) == 0x30e4 && edidProduct(got) == 0x7ac);
            } else {
                CHECK(got.empty());
                CHECK(a.fb.getAttributeForConnection(0, kConnectionSupportsHLDDCSense, nullptr) == kIOReturnBadArgument);
            }
            CHECK(a.fb.getAttributeForConnection(0, kConnectionSupportsAppleSense, nullptr) == kIOReturnBadArgument);
            if (value == 2) {   // the panel's AUX read failed: no EDID, the OpRegion bytes are not substituted
                a.d.live.edidBytes = 0; relatch(a.d, a.fb);
                CHECK(readFramebufferEdid(a.fb).empty() && !a.fb.hasDDCConnect(0));
            }
            a.end();
        }
        for (int value : {-1, 0, 1, 2}) {
            Surface s; withLargeRamBlock(s); withPanel(s, 1); if (value >= 0) mockBootArgs()["bigsurf-edid"] = value;
            BigSurfIntelFramebuffer fb; CHECK(fb.start(&s.gfx));
            CHECK(readFramebufferEdid(fb).empty());
            fb.stop(&s.gfx); fb.free();
        }
    });
    // The timing identity: the modes Linux listed for these EDIDs agree with the EDID's own timings wherever
    // CoreDisplay would pair them, so none is hidden.
    test("edid.listed_modes_agree_with_the_edid_timings", [] {
        // XDR: 2 base, 5 CTA, 12 DisplayID type I DTDs; five of them (5K and 4K at 120 Hz, a second 1440p 120 Hz)
        // over the link Linux did not list. Panel: the base DTD and two type VII timings (355.501 MHz not listed).
        CHECK(edidTimings(studioXdr, sizeof(studioXdr)).size() == 19 && edidTimings(panel, sizeof(panel)).size() == 3);
        Slot1 b(false, 1);
        sinkOf(b.d, xdrModes, 14, studioXdr, sizeof(studioXdr)); relatch(b.d, *b.head);
        unsigned listed = 0;
        CHECK(checkTimingIdentity(*b.head, studioXdr, sizeof(studioXdr), listed) == 14 && listed == 14);
        b.end();
        Slot0 a(-ENODEV, 2);
        sinkOf(a.d, panelModes, 2, panel, sizeof(panel)); a.d.live.epoch = 2; relatch(a.d, a.fb);
        CHECK(checkTimingIdentity(a.fb, panel, sizeof(panel), listed) == 2 && listed == 2);
        a.end();
    });
}
