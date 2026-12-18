// SPDX-License-Identifier: MIT
// DMAR parser and DMA policy. The Surface table is synthesised here byte for byte (208 bytes,
// HAW 0x25, flags 0x5, GFX DRHD 0xfc800000 scope 00:02.0, a second unit 0xfc810000, catch-all 0xfc820000,
// then SATC and SIDP structures). When BSXE_DMAR_PATH points to a captured table it must parse identically
// and equal the synthesised bytes.
#include "../../glue/core/DmaPolicy.hpp"
#include "../../glue/core/Dmar.hpp"
#include "Check.hpp"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

using namespace bsxe;

namespace {

using Bytes = std::vector<uint8_t>;

void le(Bytes &b, uint64_t v, int n) { for (int i = 0; i < n; ++i) b.push_back(static_cast<uint8_t>(v >> (8 * i))); }
void str(Bytes &b, const char *s, size_t n) { for (size_t i = 0; i < n; ++i) b.push_back(static_cast<uint8_t>(s[i])); }

Bytes scope(uint8_t type, uint8_t enumId, uint8_t bus, std::vector<std::pair<uint8_t, uint8_t>> path,
            uint8_t flags = 0) {
    Bytes s{type, static_cast<uint8_t>(6 + 2 * path.size()), flags, 0, enumId, bus};
    for (auto p : path) { s.push_back(p.first); s.push_back(p.second); }
    return s;
}

Bytes drhd(uint8_t flags, uint64_t base, std::vector<Bytes> scopes) {
    Bytes body;
    for (auto &s : scopes) body.insert(body.end(), s.begin(), s.end());
    Bytes d;
    le(d, 0, 2);
    le(d, 16 + body.size(), 2);
    d.push_back(flags);
    d.push_back(4);  // size field (revision 1 tables use 0; this table has 4)
    le(d, 0, 2);
    le(d, base, 8);
    d.insert(d.end(), body.begin(), body.end());
    return d;
}

Bytes structure(uint16_t type, Bytes body) {
    Bytes d;
    le(d, type, 2);
    le(d, 4 + body.size(), 2);
    d.insert(d.end(), body.begin(), body.end());
    return d;
}

void fixChecksum(Bytes &t) {
    t[9] = 0;
    uint8_t sum = 0;
    for (auto c : t) sum = static_cast<uint8_t>(sum + c);
    t[9] = static_cast<uint8_t>(0x100 - sum);
}

Bytes header(std::vector<Bytes> parts) {
    Bytes t;
    str(t, "DMAR", 4);
    le(t, 0, 4);  // length, patched below
    t.push_back(1);  // revision
    t.push_back(0);  // checksum
    str(t, "INTEL ", 6);
    str(t, "EDK2    ", 8);
    le(t, 2, 4);
    str(t, "    ", 4);
    le(t, 0x01000013, 4);
    t.push_back(0x25);  // HAW: 38 address bits
    t.push_back(0x05);  // INTR_REMAP | DMA_CTRL_PLATFORM_OPT_IN
    for (int i = 0; i < 10; ++i) t.push_back(0);
    for (auto &p : parts) t.insert(t.end(), p.begin(), p.end());
    uint32_t n = static_cast<uint32_t>(t.size());
    for (int i = 0; i < 4; ++i) t[4 + i] = static_cast<uint8_t>(n >> (8 * i));
    fixChecksum(t);
    return t;
}

Bytes surfaceDmar() {
    Bytes satcBody{1, 0, 0, 0};  // flags (ATC_REQUIRED), reserved, segment
    for (auto s : {scope(1, 0, 0, {{2, 0}}), scope(1, 0, 0, {{5, 0}}), scope(1, 0, 0, {{0xb, 0}})})
        satcBody.insert(satcBody.end(), s.begin(), s.end());
    Bytes sidpBody{0, 0, 0, 0};
    // SIDP scopes carry a non-zero scope flags byte (0x1f, 0x1f, 0x1c) in the capture.
    for (auto s : {scope(1, 0, 0, {{2, 0}}, 0x1f), scope(1, 0, 0, {{5, 0}}, 0x1f), scope(1, 0, 0, {{0xb, 0}}, 0x1c)})
        sidpBody.insert(sidpBody.end(), s.begin(), s.end());
    return header({
        drhd(0, 0xfc800000, {scope(1, 0, 0, {{2, 0}})}),
        drhd(0, 0xfc810000, {scope(1, 0, 0, {{5, 0}}), scope(1, 0, 0, {{0xa, 0}}), scope(1, 0, 0, {{0xb, 0}})}),
        drhd(1, 0xfc820000, {scope(3, 2, 0, {{0x1e, 7}}), scope(4, 0, 0, {{0x1e, 6}})}),  // IOAPIC 2, HPET
        structure(5, satcBody),
        structure(6, sidpBody),
    });
}

Bytes readFile(const std::string &path) {
    Bytes b;
    FILE *f = std::fopen(path.c_str(), "rb");
    if (!f) return b;
    int c;
    while ((c = std::fgetc(f)) != EOF) b.push_back(static_cast<uint8_t>(c));
    std::fclose(f);
    return b;
}

bool realChecked = false;

void surface() {
    Bytes t = surfaceDmar();
    CHECK_EQ(t.size(), 208u);
    DmarInfo info;
    CHECK_EQ(parseDmar(t.data(), t.size(), info), 0);
    CHECK_EQ(info.hostAddressWidth, 0x25);
    CHECK_EQ(info.flags, 0x05);
    CHECK_EQ(info.unitCount, 3u);
    CHECK_EQ(info.structureCount, 5u);
    CHECK_EQ(info.gfxUnit, 0);
    CHECK_EQ(info.units[0].base, 0xfc800000ull);
    CHECK_EQ(info.units[0].scopes, 1u);
    CHECK(info.units[0].gfx);
    CHECK_EQ(info.units[1].base, 0xfc810000ull);
    CHECK(!info.units[1].gfx);
    CHECK_EQ(info.units[2].base, 0xfc820000ull);
    CHECK_EQ(info.units[2].flags, 1);
    CHECK(!info.units[2].gfx);  // catch-all never counts as the GFX unit

    if (const char *dmarPath = std::getenv("BSXE_DMAR_PATH")) {
        Bytes real = readFile(dmarPath);
        if (!real.empty()) {
            realChecked = true;
            DmarInfo r;
            CHECK_EQ(parseDmar(real.data(), real.size(), r), 0);
            CHECK_EQ(r.gfxUnit, 0);
            CHECK_EQ(r.units[0].base, 0xfc800000ull);
            CHECK(real == t);
        }
    }
}

void malformed() {
    const Bytes good = surfaceDmar();
    DmarInfo info;
    CHECK_EQ(parseDmar(nullptr, 0, info), -kEINVAL);
    CHECK_EQ(parseDmar(good.data(), 47, info), -kEINVAL);
    CHECK_EQ(parseDmar(good.data(), good.size() - 1, info), -kEINVAL);  // length beyond buffer
    Bytes t = good; t[0] = 'X'; fixChecksum(t);
    CHECK_EQ(parseDmar(t.data(), t.size(), info), -kEINVAL);
    t = good; t[100] ^= 1;  // checksum
    CHECK_EQ(parseDmar(t.data(), t.size(), info), -kEINVAL);
    t = good; t[4] = 40; fixChecksum(t);  // length below header
    CHECK_EQ(parseDmar(t.data(), t.size(), info), -kEINVAL);
    t = good; t[48 + 2] = 3; fixChecksum(t);  // structure length < 4
    CHECK_EQ(parseDmar(t.data(), t.size(), info), -kEINVAL);
    t = good; t[48 + 2] = 0xff; fixChecksum(t);  // structure overruns the table
    CHECK_EQ(parseDmar(t.data(), t.size(), info), -kEINVAL);
    t = good; t[48 + 2] = 12; fixChecksum(t);  // DRHD shorter than 16 (rest misparses, but must reject first)
    CHECK_EQ(parseDmar(t.data(), t.size(), info), -kEINVAL);
    t = good; t[48 + 16 + 1] = 5; fixChecksum(t);  // scope length < 6
    CHECK_EQ(parseDmar(t.data(), t.size(), info), -kEINVAL);
    t = good; t[48 + 16 + 1] = 7; fixChecksum(t);  // odd path
    CHECK_EQ(parseDmar(t.data(), t.size(), info), -kEINVAL);
    t = good; t[48 + 16 + 1] = 10; fixChecksum(t);  // scope overruns the DRHD
    CHECK_EQ(parseDmar(t.data(), t.size(), info), -kEINVAL);
    // trailing bytes beyond the declared length are ignored
    t = good; t.push_back(0xee);
    CHECK_EQ(parseDmar(t.data(), t.size(), info), 0);
    // missing GFX scope: the first unit's scope names 00:03.0
    t = good; t[48 + 16 + 6] = 3; fixChecksum(t);
    CHECK_EQ(parseDmar(t.data(), t.size(), info), 0);
    CHECK_EQ(info.gfxUnit, -1);
    // bridge path 00:02.0 -> 00.0 is not the iGPU endpoint
    Bytes deep = header({drhd(0, 0xfc800000, {scope(1, 0, 0, {{2, 0}, {0, 0}})})});
    CHECK_EQ(parseDmar(deep.data(), deep.size(), info), 0);
    CHECK_EQ(info.gfxUnit, -1);
    // segment 1 is not GFX0
    Bytes seg = header({drhd(0, 0xfc800000, {scope(1, 0, 0, {{2, 0}})})});
    seg[48 + 6] = 1; fixChecksum(seg);
    CHECK_EQ(parseDmar(seg.data(), seg.size(), info), 0);
    CHECK_EQ(info.gfxUnit, -1);
    // two units claiming GFX0 are rejected
    Bytes dup = header({drhd(0, 0xfc800000, {scope(1, 0, 0, {{2, 0}})}), drhd(0, 0xfc801000, {scope(1, 0, 0, {{2, 0}})})});
    CHECK_EQ(parseDmar(dup.data(), dup.size(), info), -kEINVAL);
    // no structures at all
    Bytes empty = header({});
    CHECK_EQ(parseDmar(empty.data(), empty.size(), info), 0);
    CHECK_EQ(info.unitCount, 0u);
    CHECK_EQ(info.gfxUnit, -1);
}

void policy() {
    Bytes t = surfaceDmar();
    DmarInfo info;
    CHECK_EQ(parseDmar(t.data(), t.size(), info), 0);
    DmarInfo noGfx = info;
    noGfx.gfxUnit = -1;
    unsigned cases = 0;
    for (int mapper = 0; mapper < 2; ++mapper)
    for (int sys = 0; sys < 4; ++sys)
    for (int parent = 0; parent < 2; ++parent)
    for (int dmar = 0; dmar < 3; ++dmar)      // 0 missing, 1 valid w/o GFX unit, 2 Surface
    for (int gsts = 0; gsts < 3; ++gsts)      // 0 unread, 1 TES clear, 2 TES set
    for (int force = 0; force < 3; ++force) {
        DmaInputs in{};
        in.deviceMapper = mapper;
        in.systemMapper = static_cast<SystemMapper>(sys);
        in.iommuParent = parent;
        in.dmarValid = dmar != 0;
        in.dmar = dmar == 0 ? nullptr : dmar == 1 ? &noGfx : &info;
        in.gstsRead = gsts != 0;
        in.gsts = gsts == 2 ? (kDmarGstsTes | 0x40000000u) : 0x40000000u;  // other bits do not matter
        in.force = static_cast<DmaForce>(force);
        DmaDecision d = decideDma(in);
        // Oracle from glue-plan.md §4.1 / D22 / xe.dma.
        DmaMode want;
        if (mapper) want = force == 2 ? DmaMode::Refuse : DmaMode::DeviceMapped;
        else if (force == 1) want = DmaMode::Refuse;
        else want = sys == 0 && !parent && dmar == 2 && gsts == 1 ? DmaMode::QualifiedIdentity : DmaMode::Refuse;
        CHECK(d.mode == want);
        CHECK_EQ(d.rc, want == DmaMode::Refuse ? kRcDmaRefused : 0);
        if (dmar == 2) CHECK_EQ(d.gfxUnitBase, 0xfc800000ull);
        ++cases;
    }
    CHECK_EQ(cases, 2u * 4 * 2 * 3 * 3 * 3);
    // Reasons on the Surface path.
    DmaInputs s{};
    s.dmarValid = true; s.dmar = &info; s.gstsRead = true; s.gsts = 0;
    CHECK(decideDma(s).reason == DmaReason::Identity);
    s.gsts = kDmarGstsTes; CHECK(decideDma(s).reason == DmaReason::TranslationOn);
    s.gstsRead = false; CHECK(decideDma(s).reason == DmaReason::GstsUnread);
    s.iommuParent = true; CHECK(decideDma(s).reason == DmaReason::IommuParent);
    s.systemMapper = SystemMapper::Pending; CHECK(decideDma(s).reason == DmaReason::SystemMapperSet);
    s = DmaInputs{}; CHECK(decideDma(s).reason == DmaReason::NoDmar);
    s.dmarValid = true; s.dmar = &noGfx; CHECK(decideDma(s).reason == DmaReason::NoGfxUnit);
    s.deviceMapper = true; CHECK(decideDma(s).reason == DmaReason::Mapper);
    s.force = DmaForce::Identity; CHECK(decideDma(s).reason == DmaReason::ForcedMismatch);
    CHECK_EQ(std::string(dmaModeName(DmaMode::QualifiedIdentity)), std::string("identity"));
    CHECK_EQ(std::string(dmaModeName(DmaMode::DeviceMapped)), std::string("mapped"));
    CHECK_EQ(std::string(dmaReasonName(DmaReason::TranslationOn)), std::string("tes-set"));
    DmaForce f;
    CHECK(parseDmaForce(nullptr, f) && f == DmaForce::Auto);
    CHECK(parseDmaForce("", f) && f == DmaForce::Auto);
    CHECK(parseDmaForce("mapped", f) && f == DmaForce::Mapped);
    CHECK(parseDmaForce("identity", f) && f == DmaForce::Identity);
    CHECK(!parseDmaForce("unqualified", f));
    CHECK(!parseDmaForce("Mapped", f));
    CHECK_EQ(static_cast<int>(DmaMode::DeviceMapped), 1);  // bsxe_dma_set_policy numbering
    CHECK_EQ(static_cast<int>(DmaMode::QualifiedIdentity), 2);
}

}  // namespace

int main() {
    surface();
    malformed();
    policy();
    return finishSuite("dmar-dma-policy", realChecked ? "\"real_dmar\":true" : "\"real_dmar\":false");
}
