// SPDX-License-Identifier: MIT
// #47 xe internal I3 host test: the stage-2
// pre-checks T2 (pipe), T4 (CDCLK readout and sanitize on Xe2 LPD) and T5 (OpRegion VBT, eDP on port A), the
// admission order, the refusals once xe owns the display, and the dark timer. Production code:
// glue/xnu/probe/TakeoverChecks.cpp and glue/xnu/display/DisplayTakeover.cpp. Run by tools/tests/test_xe_kms.py.
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <vector>

#include "DisplayTakeover.hpp"
#include "TakeoverChecks.hpp"

static int failures;
#define CHECK(c) do { if (!(c)) { ++failures; std::fprintf(stderr, "FAIL %s:%d: %s\n", __func__, __LINE__, #c); } } while (0)

using namespace bsxe::takeover;
namespace d = bsxe::display;

// ---- T2 pipe ------------------------------------------------------------------------------------------------

static void t2Pipe() {
    const uint32_t planeSize = (1919u << 16) | 2879u, pipeSrc = (2879u << 16) | 1919u;
    CHECK(pipeUnscaled(planeSize, pipeSrc, 0, 0));
    CHECK(!pipeUnscaled(planeSize, (2879u << 16) | 1079u, 0, 0));      // source smaller than the plane
    CHECK(!pipeUnscaled(planeSize, pipeSrc, 1u << 31, 0));             // scaler 1 on
    CHECK(!pipeUnscaled(planeSize, pipeSrc, 0, 1u << 31));             // scaler 2 on
}

// ---- T4 CDCLK -----------------------------------------------------------------------------------------------

// The firmware's 192 MHz (#46): 38.4 MHz reference, PLL ratio 16 (VCO 614.4 MHz), CD2X divider 1, squash waveform
// 0xb6b6 over 16 cycles, MDCLK from the CDCLK PLL, CD2X pipe field "none".
static CdclkRegs fw192() { return CdclkRegs{2u << 29, (1u << 31) | (1u << 30) | 16u, (1u << 25) | (7u << 19), (1u << 31) | (15u << 24) | 0xb6b6u}; }

static void t4Cdclk() {
    uint32_t khz = 0;
    CHECK(cdclkKept(fw192(), &khz) == CdclkVerdict::Kept && khz == 192000);
    CdclkRegs r = fw192();
    r.ctl = (1u << 25) | (0u << 19);                                    // pipe A instead of none: ignored
    CHECK(cdclkKept(r, &khz) == CdclkVerdict::Kept);
    r = fw192();
    r.ctl |= 0x17e;                                                     // a decimal field Linux would not write
    CHECK(cdclkKept(r, &khz) == CdclkVerdict::CtlMismatch);
    r = fw192();
    r.ctl &= ~(1u << 25);                                               // MDCLK from CD2X
    CHECK(cdclkKept(r, &khz) == CdclkVerdict::CtlMismatch);
    r = fw192();
    r.pllEnable &= ~(1u << 30);                                         // not locked
    CHECK(cdclkKept(r, &khz) == CdclkVerdict::PllOff);
    r = fw192();
    r.dssm = 1u << 29;                                                  // 19.2 MHz reference
    CHECK(cdclkKept(r, &khz) == CdclkVerdict::RefClock);
    r = fw192();
    r.squash = (1u << 31) | (15u << 24) | 0xb6b7u;                      // 11 of 16: 211.2 MHz is ratio 16, waveform differs -> still an entry
    CHECK(cdclkKept(r, &khz) == CdclkVerdict::Kept && khz == 211200);
    r = fw192();
    r.squash = 0;                                                       // no squash: 307.2 MHz, entry 0xffff
    CHECK(cdclkKept(r, &khz) == CdclkVerdict::Kept && khz == 307200);
    r = fw192();
    r.pllEnable = (1u << 31) | (1u << 30) | 25u;                        // VCO 960 MHz with waveform 10/16: 300 MHz
    CHECK(cdclkKept(r, &khz) == CdclkVerdict::NotInTable && khz == 300000);
    r = fw192();
    r.pllEnable = (1u << 31) | (1u << 30) | 25u;
    r.squash = (1u << 31) | (15u << 24) | 0xa000u;                      // 2/16 of 480: 60 MHz, below the table's 153.6
    CHECK(cdclkKept(r, &khz) == CdclkVerdict::NotInTable);
    r = fw192();
    r.pllEnable = (1u << 31) | (1u << 30) | 20u;                        // VCO 768: 0xb6b6 gives 240 MHz, not an entry
    CHECK(cdclkKept(r, &khz) == CdclkVerdict::NotInTable);
    r = fw192();
    r.pllEnable = (1u << 31) | (1u << 30) | 25u;                        // 25 * 38.4 * 0xfefe(14/16) / 2 = 420 MHz
    r.squash = (1u << 31) | (15u << 24) | 0xfefeu;
    CHECK(cdclkKept(r, &khz) == CdclkVerdict::Kept && khz == 420000);
    r = fw192();
    r.pllEnable = (1u << 31) | (1u << 30) | 29u;                        // 29 * 38.4 * 9/16 / 2 = 313.2: not an entry
    r.squash = (1u << 31) | (15u << 24) | 0xff80u;
    CHECK(cdclkKept(r, &khz) == CdclkVerdict::NotInTable);
    r = fw192();
    r.pllEnable = (1u << 31) | (1u << 30) | 34u;                        // VCO 1305.6 with 0xb6b6: 408 MHz -> not entry
    CHECK(cdclkKept(r, &khz) == CdclkVerdict::NotInTable);
}

// ---- T5 OpRegion and VBT ------------------------------------------------------------------------------------

static void put16(std::vector<uint8_t> &b, size_t at, uint16_t v) { b[at] = uint8_t(v); b[at + 1] = uint8_t(v >> 8); }
static void put32(std::vector<uint8_t> &b, size_t at, uint32_t v) { for (int i = 0; i < 4; ++i) b[at + i] = uint8_t(v >> (8 * i)); }
static void put64(std::vector<uint8_t> &b, size_t at, uint64_t v) { put32(b, at, uint32_t(v)); put32(b, at + 4, uint32_t(v >> 32)); }

// A VBT with a BDB of version 260: block 254 (skipped), a MIPI sequence v3 block with a 32-bit size, then general
// definitions with two children of 40 bytes: an HDMI on port B and `edp` (type, dvo_port) second.
static std::vector<uint8_t> vbt(uint16_t edpType, uint8_t edpPort, uint8_t childSize = 40) {
    std::vector<uint8_t> b(48, 0);
    std::memcpy(b.data(), "$VBT LUNARLAKE      ", 20);
    put32(b, 28, 48);                                    // bdb_offset
    std::vector<uint8_t> bdb(22, 0);
    std::memcpy(bdb.data(), "BIOS_DATA_BLOCK ", 16);
    put16(bdb, 16, 260);
    put16(bdb, 18, 22);
    auto block = [&](uint8_t id, std::vector<uint8_t> data, bool size32 = false) {
        bdb.push_back(id);
        if (size32) {  // MIPI sequence v3+: version at block+3, the size (from block+3) as u32 at block+4
            std::vector<uint8_t> body{3, 0, 0, 0, 0};
            body.insert(body.end(), data.begin(), data.end());
            const uint32_t n = uint32_t(body.size());
            for (int k = 0; k < 4; ++k) body[1 + k] = uint8_t(n >> (8 * k));
            bdb.push_back(0xff); bdb.push_back(0xff);    // the u16 size is not used
            bdb.insert(bdb.end(), body.begin(), body.end());
            return;
        }
        bdb.push_back(uint8_t(data.size()));
        bdb.push_back(uint8_t(data.size() >> 8));
        bdb.insert(bdb.end(), data.begin(), data.end());
    };
    block(254, std::vector<uint8_t>(10, 0xaa));
    block(53, std::vector<uint8_t>(12, 0x55), true);
    std::vector<uint8_t> defs(5, 0);
    defs[4] = childSize;
    std::vector<uint8_t> hdmi(childSize, 0), edp(childSize, 0);
    hdmi[2] = 0xd6; hdmi[3] = 0x60;                      // DP/HDMI on port B (DVO_PORT_HDMIB)
    if (childSize > 16) hdmi[16] = 1;
    edp[2] = uint8_t(edpType); edp[3] = uint8_t(edpType >> 8);
    if (childSize > 16) edp[16] = edpPort;
    defs.insert(defs.end(), hdmi.begin(), hdmi.end());
    defs.insert(defs.end(), edp.begin(), edp.end());
    block(2, defs);
    put16(bdb, 20, uint16_t(bdb.size()));
    b.insert(b.end(), bdb.begin(), bdb.end());
    put16(b, 24, uint16_t(b.size()));                    // vbt_size
    return b;
}

static std::vector<uint8_t> opregion(const std::vector<uint8_t> &mailboxVbt, uint8_t major, uint8_t minor,
                                     uint64_t rvda, uint32_t rvds, uint32_t mboxes) {
    std::vector<uint8_t> op(8192, 0);
    std::memcpy(op.data(), "IntelGraphicsMem", 16);
    op[0x16] = minor;
    op[0x17] = major;
    put32(op, 0x58, mboxes);
    put64(op, 0x300 + 0xba, rvda);
    put32(op, 0x300 + 0xc2, rvds);
    std::memcpy(op.data() + 0x400, mailboxVbt.data(), mailboxVbt.size());
    return op;
}

static void t5Vbt() {
    const uint16_t edpType = 0x1806;                     // DP output | internal connector | ...
    uint32_t version = 0;
    std::vector<uint8_t> good = vbt(edpType, 10);
    CHECK(vbtEdpPortA(good.data(), uint32_t(good.size()), &version) == VbtVerdict::EdpPortA && version == 260);
    std::vector<uint8_t> v = vbt(edpType, 0);            // HDMI-A is port A too
    CHECK(vbtEdpPortA(v.data(), uint32_t(v.size()), &version) == VbtVerdict::EdpPortA);
    v = vbt(edpType, 11);                                // DP-B
    CHECK(vbtEdpPortA(v.data(), uint32_t(v.size()), &version) == VbtVerdict::NoEdpPortA);
    v = vbt(0x0806, 10);                                 // not an internal connector
    CHECK(vbtEdpPortA(v.data(), uint32_t(v.size()), &version) == VbtVerdict::NoEdpPortA);
    v = vbt(0x1004, 10);                                 // internal connector and DP output only
    CHECK(vbtEdpPortA(v.data(), uint32_t(v.size()), &version) == VbtVerdict::EdpPortA);
    v = vbt(edpType, 10, 16);                            // children too short for dvo_port
    CHECK(vbtEdpPortA(v.data(), uint32_t(v.size()), &version) == VbtVerdict::ChildSize);
    v = good;
    v[0] = 'X';
    CHECK(vbtEdpPortA(v.data(), uint32_t(v.size()), &version) == VbtVerdict::VbtSignature);
    CHECK(vbtEdpPortA(good.data(), uint32_t(good.size()) - 1, &version) == VbtVerdict::VbtBounds);
    v = good;
    put32(v, 28, uint32_t(v.size()) - 10);               // BDB header past the end
    CHECK(vbtEdpPortA(v.data(), uint32_t(v.size()), &version) == VbtVerdict::BdbBounds);

    VbtSource src{};
    std::vector<uint8_t> op = opregion(good, 2, 1, 0, 0, 1u << 2);
    CHECK(opregionVbt(op.data(), 8192, 0x7a000000, src) == VbtVerdict::EdpPortA && !src.external &&
          src.offset == 0x400 && src.size == 8192 - 0x400);
    CHECK(vbtEdpPortA(op.data() + src.offset, src.size, &version) == VbtVerdict::EdpPortA);
    op = opregion(good, 2, 1, 0, 0, (1u << 2) | (1u << 4));  // ASLE ext in use: the mailbox ends at 0x1c00
    CHECK(opregionVbt(op.data(), 8192, 0x7a000000, src) == VbtVerdict::EdpPortA && src.size == 0x1c00 - 0x400);
    op = opregion(good, 2, 1, 0x2000, 0x3000, 1u << 2);  // 2.1+: RVDA relative to the OpRegion
    CHECK(opregionVbt(op.data(), 8192, 0x7a000000, src) == VbtVerdict::EdpPortA && src.external &&
          src.rvda == 0x7a002000 && src.size == 0x3000);
    op = opregion(good, 2, 0, 0x7b000000, 0x3000, 1u << 2);  // 2.0: physical
    CHECK(opregionVbt(op.data(), 8192, 0x7a000000, src) == VbtVerdict::EdpPortA && src.rvda == 0x7b000000);
    op = opregion(good, 2, 1, 0x2000, 0x3000, 0);        // no ASLE mailbox: RVDA not read
    CHECK(opregionVbt(op.data(), 8192, 0x7a000000, src) == VbtVerdict::EdpPortA && !src.external);
    opregionMailboxVbt(op.data(), src);
    CHECK(src.offset == 0x400 && src.size == 8192 - 0x400);
    op[0] = 'i';
    CHECK(opregionVbt(op.data(), 8192, 0x7a000000, src) == VbtVerdict::OpRegionSignature);
}

// ---- #108 I7: R0's words and firmware layout -----------------------------------------------------------------

// R0 (2026-11-11) read CDCLK_CTL 0x02380000, BXT_DE_PLL_ENABLE 0xc0000010, CDCLK_SQUASH_CTL 0x8f00b6b6. With the
// 38.4 MHz reference from SKL_DSSM Linux keeps 192 MHz; read as 24 MHz (DSSM 0, icl_readout_refclk's default) the
// readout is not a table entry and sanitize would reprogram, so T4 reads DSSM itself.
static void r0Cdclk() {
    uint32_t khz = 0;
    CHECK(cdclkKept(CdclkRegs{2u << 29, 0xc0000010u, 0x02380000u, 0x8f00b6b6u}, &khz) == CdclkVerdict::Kept &&
          khz == 192000);
    CHECK(cdclkKept(CdclkRegs{0, 0xc0000010u, 0x02380000u, 0x8f00b6b6u}, &khz) == CdclkVerdict::RefClock);
}

static std::vector<uint8_t> file(const std::string &path) {
    std::ifstream f(path, std::ios::binary);
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(f), {});
}

// R0's layout: ASLS 0x71f32018 (page + 0x18), OpRegion 3.2, mailboxes 0x3d, relative RVDA 0x2000, RVDS 7680: the
// VBT Linux maps lies at 0x71f34018, right after the 8 KiB. With BSXE_R0_INPUTS (the private R0 capture: opregion.bin,
// vbt.bin) the same checks run on the Surface's bytes; without it that part is skipped.
static void r0Firmware() {
    constexpr uint64_t kAsls = 0x71f32018;
    uint32_t version = 0;
    VbtSource src{};
    std::vector<uint8_t> good = vbt(0x1806, 10);
    std::vector<uint8_t> op = opregion(good, 3, 2, 0x2000, 7680, 0x3d);
    CHECK(opregionVbt(op.data(), 8192, kAsls, src) == VbtVerdict::EdpPortA && src.external &&
          src.rvda == 0x71f34018 && src.size == 7680);
    const char *dir = std::getenv("BSXE_R0_INPUTS");
    if (!dir) {
        std::printf("r0 firmware bytes SKIP (BSXE_R0_INPUTS unset)\n");
        return;
    }
    op = file(std::string(dir) + "/opregion.bin");
    const std::vector<uint8_t> v = file(std::string(dir) + "/vbt.bin");
    CHECK(op.size() == 8192 && v.size() == 7680);
    if (op.size() != 8192 || v.size() != 7680) return;
    CHECK(opregionVbt(op.data(), 8192, kAsls, src) == VbtVerdict::EdpPortA && src.external &&
          src.rvda == 0x71f34018 && src.size == 7680);
    CHECK(vbtEdpPortA(v.data(), src.size, &version) == VbtVerdict::EdpPortA && version == 262);
    std::printf("r0 firmware bytes checked\n");
}

// ---- admission, refusals, dark timer ------------------------------------------------------------------------

static d::AdmitInputs passing() {
    d::AdmitInputs in{};
    in.ramBlock = in.registersRead = in.t1 = in.t2Pipe = in.t3 = true;
    in.t2 = PlaneVerdict::Adopt;
    in.t4 = CdclkVerdict::Kept;
    in.t5 = VbtVerdict::EdpPortA;
    return in;
}

static void admitOrder() {
    CHECK(d::admit(passing()) == d::Decline::None);
    d::AdmitInputs in = passing(); in.guard = true;       CHECK(d::admit(in) == d::Decline::Guard);
    in = passing(); in.ramBlock = false;                  CHECK(d::admit(in) == d::Decline::NoRamBlock);
    in = passing(); in.registersRead = false;             CHECK(d::admit(in) == d::Decline::ReadFault);
    in = passing(); in.t1 = false;                        CHECK(d::admit(in) == d::Decline::T1);
    in = passing(); in.t2 = PlaneVerdict::Tiled;          CHECK(d::admit(in) == d::Decline::T2);
    in = passing(); in.t2Pipe = false;                    CHECK(d::admit(in) == d::Decline::T2Pipe);
    in = passing(); in.t3 = false;                        CHECK(d::admit(in) == d::Decline::T3);
    in = passing(); in.t4 = CdclkVerdict::CtlMismatch;    CHECK(d::admit(in) == d::Decline::T4);
    in = passing(); in.t5 = VbtVerdict::NoEdpPortA;       CHECK(d::admit(in) == d::Decline::T5);
    in = passing(); in.guard = true; in.t1 = false;       CHECK(d::admit(in) == d::Decline::Guard);  // guard first
    // I8: the claim follows a pass only; refused, the boot declines.
    CHECK(d::afterClaim(d::Decline::None, true) == d::Decline::None);
    CHECK(d::afterClaim(d::Decline::None, false) == d::Decline::Claim);
    CHECK(d::afterClaim(d::Decline::T4, false) == d::Decline::T4 && d::afterClaim(d::Decline::T4, true) == d::Decline::T4);
}

static void reclaimSteps() {
    for (d::Step s : {d::Step::Noirq, d::Step::Noaccel, d::Step::Init, d::Step::Owned}) {
        CHECK(d::reclaims(s, d::Step::Dead));
        CHECK(!d::reclaims(s, d::Step::Owned));
    }
    for (d::Step s : {d::Step::Idle, d::Step::Declined, d::Step::Admitted, d::Step::Dead})
        CHECK(!d::reclaims(s, d::Step::Dead));  // never claimed, or already reclaimed once
}

// DisplayEarly can rewrite only a running pipe with its claim-time timing. The other hardware outcomes leave the
// panel dark, so every owning transition to Dead must arm one guarded restart; a successful rewrite needs none.
static void deadRecovery() {
    constexpr uint32_t none = 0, rewritten = 1, pipeOff = 2, timingChanged = 3;
    for (d::Step s : {d::Step::Noirq, d::Step::Noaccel, d::Step::Init, d::Step::Owned}) {
        CHECK(d::reclaimOutcome(s, d::Step::Dead, true, rewritten) == d::ReclaimOutcome::Rewritten);
        CHECK(d::reclaimOutcome(s, d::Step::Dead, true, pipeOff) == d::ReclaimOutcome::PipeOff);
        CHECK(d::reclaimOutcome(s, d::Step::Dead, true, timingChanged) == d::ReclaimOutcome::TimingChanged);
        CHECK(d::reclaimOutcome(s, d::Step::Dead, true, none) == d::ReclaimOutcome::Failed);
        CHECK(d::reclaimOutcome(s, d::Step::Dead, false, rewritten) == d::ReclaimOutcome::Failed);
        for (d::ReclaimOutcome outcome : {d::ReclaimOutcome::PipeOff, d::ReclaimOutcome::TimingChanged,
                                          d::ReclaimOutcome::Failed}) {
            d::DarkTimer recovery;
            CHECK(recovery.recover(outcome) == d::DarkAction::GuardAndRestart);
            CHECK(recovery.recover(outcome) == d::DarkAction::None && recovery.fired());
        }
        d::DarkTimer rewrittenRecovery;
        CHECK(rewrittenRecovery.recover(d::ReclaimOutcome::Rewritten) == d::DarkAction::None);
        CHECK(!rewrittenRecovery.fired());
    }
    for (d::Step s : {d::Step::Idle, d::Step::Declined, d::Step::Admitted, d::Step::Dead}) {
        const auto outcome = d::reclaimOutcome(s, d::Step::Dead, true, pipeOff);
        CHECK(outcome == d::ReclaimOutcome::NotNeeded);
        d::DarkTimer recovery;
        CHECK(recovery.recover(outcome) == d::DarkAction::None && !recovery.fired());
    }
    d::DarkTimer shared;
    CHECK(shared.recover(d::ReclaimOutcome::PipeOff) == d::DarkAction::GuardAndRestart);
    for (uint32_t i = 0; i < 30; ++i)
        CHECK(shared.tick({true, false, false, 7}, false, i * d::DarkTimer::kSampleMs) == d::DarkAction::None);
}

static void refusals() {
    for (d::Step s : {d::Step::Noirq, d::Step::Noaccel, d::Step::Init, d::Step::Owned}) {
        CHECK(d::refuseStage(6, s) == EBUSY && d::refuseStage(99, s) == EBUSY && d::refuseUapi(0, s) == EBUSY);
        CHECK(d::refuseStage(5, s) == 0 && d::refuseUapi(1, s) == 0);
    }
    for (d::Step s : {d::Step::Idle, d::Step::Declined, d::Step::Admitted, d::Step::Dead})
        CHECK(d::refuseStage(6, s) == 0 && d::refuseStage(99, s) == 0 && d::refuseUapi(0, s) == 0);
}

// #108: from service start until the stage-2 decision the shim port (and the bridge's locks) does not exist yet.
static void bridgeGate() {
    CHECK(!d::bridgeReady(d::Step::Idle));
    // #108 R2: the boot task claims slot 0 before Ready once, only for an owned display with user access
    CHECK(d::claimsBeforeReady(d::Step::Owned, true, false));
    CHECK(!d::claimsBeforeReady(d::Step::Owned, true, true) && !d::claimsBeforeReady(d::Step::Owned, false, false));
    for (d::Step s : {d::Step::Idle, d::Step::Declined, d::Step::Admitted, d::Step::Noirq, d::Step::Noaccel,
                      d::Step::Init, d::Step::Dead})
        CHECK(!d::claimsBeforeReady(s, true, false));
    for (d::Step s : {d::Step::Declined, d::Step::Admitted, d::Step::Noirq, d::Step::Noaccel, d::Step::Init,
                      d::Step::Owned, d::Step::Dead})
        CHECK(d::bridgeReady(s));
    // #108: check and claim before U meet Linux's probing-thread rule; a declined boot leaves it to the bridge
    CHECK(d::bridgeEntry(d::Step::Idle, false) == ENXIO && d::bridgeEntry(d::Step::Idle, true) == ENXIO);
    CHECK(d::bridgeEntry(d::Step::Declined, false) == 0);
    for (d::Step s : {d::Step::Admitted, d::Step::Noirq, d::Step::Noaccel, d::Step::Init, d::Step::Owned,
                      d::Step::Dead}) {
        CHECK(d::bridgeEntry(s, false) == EACCES);
        CHECK(d::bridgeEntry(s, true) == 0);
    }
}

static void darkTimer() {
    const uint64_t T = d::DarkTimer::kSampleMs;
    {   // lit: the counter moves, never an action
        d::DarkTimer t;
        for (uint32_t i = 0; i < 30; ++i)
            CHECK(t.tick({true, true, true, 100 + i * 600}, false, i * T) == d::DarkAction::None);
        CHECK(!t.dark());
    }
    {   // DPMS off: the CRTC should not be lit, the frozen counter is no trigger
        d::DarkTimer t;
        for (uint32_t i = 0; i < 30; ++i)
            CHECK(t.tick({false, false, true, 7}, false, i * T) == d::DarkAction::None);
    }
    {   // dark with the hold: no trigger however long
        d::DarkTimer t;
        for (uint32_t i = 0; i < 30; ++i)
            CHECK(t.tick({true, true, true, 7}, true, i * T) == d::DarkAction::None);
        CHECK(t.dark() && !t.fired());
    }
    {   // dark without the hold: one guard write and restart at 90 s, then none
        d::DarkTimer t;
        int actions = 0;
        uint64_t at = 0;
        for (uint32_t i = 0; i < 30; ++i)
            if (t.tick({true, true, false, 7}, false, i * T) == d::DarkAction::GuardAndRestart) { ++actions; at = i * T; }
        CHECK(actions == 1 && at == T + d::DarkTimer::kDarkMs);  // dark from the second sample (first has no count)
    }
    {   // dark, lit again before 90 s: restarts the count
        d::DarkTimer t;
        int actions = 0;
        for (uint32_t i = 0; i < 8; ++i) actions += t.tick({true, false, true, 7}, false, i * T) != d::DarkAction::None;
        actions += t.tick({true, true, true, 8}, false, 8 * T) != d::DarkAction::None;
        CHECK(!t.dark());
        for (uint32_t i = 9; i < 18; ++i) actions += t.tick({true, false, true, 8}, false, i * T) != d::DarkAction::None;
        CHECK(actions == 0 && t.dark());
    }
    {   // the hold released after a long dark: 90 s from the release
        d::DarkTimer t;
        int fired = -1;
        for (uint32_t i = 0; i < 40; ++i)
            if (t.tick({true, true, true, 7}, i < 20, i * T) == d::DarkAction::GuardAndRestart) fired = int(i);
        CHECK(fired == 19 + 9);  // last held sample at 19 restarts the count; 90 s later
    }
}

int main() {
    t2Pipe();
    t4Cdclk();
    t5Vbt();
    r0Cdclk();
    r0Firmware();
    admitOrder();
    reclaimSteps();
    deadRecovery();
    refusals();
    bridgeGate();
    darkTimer();
    if (failures) return 1;
    std::printf("display takeover PASS\n");
    return 0;
}
