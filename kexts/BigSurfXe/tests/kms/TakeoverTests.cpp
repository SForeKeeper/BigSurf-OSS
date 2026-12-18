// SPDX-License-Identifier: MIT
// #107 S2 B4 host test (PLAN-s2-bridge.md section 4, "Now" column): E-DISP-INIT's block test (T1), the initial plane
// rule on DisplayEarly's programmed plane 1 (T2), and the DBUF check on BigSurfInheritedCursor's captured
// PLANE_BUF_CFG/CUR_BUF_CFG values (T3), the last against Linux's own slice arithmetic (DbufOracle.c).
#include <cstdio>
#include <initializer_list>
#include "TakeoverChecks.hpp"
#include "bsxe_kms_internal.h"

extern "C" int linux_dbuf_misconfigured(const uint32_t cfg[6], bool joined_mbus, uint8_t *used, uint8_t *allowed);

static int failures;
#define CHECK(c) do { if (!(c)) { ++failures; std::fprintf(stderr, "FAIL %s:%d: %s\n", __func__, __LINE__, #c); } } while (0)

using namespace bsxe::takeover;

// hw46 (kit display-46-ram-early-2880-223): BigSurfRamScanoutGpu 16777216, Bytes 22122496 at 2880x1920.
static const bsxe_kms_ram kRam = {0x1000000, 555626496, 22122496, 0, 0, 0};

static void t1BlockMatch() {
    uint64_t off = 1;
    const uint64_t frame = 2880ull * 4 * 1920;
    CHECK(bsxe_kms_initial_match(&kRam, 0x1000000, frame, &off) && off == 0);
    CHECK(bsxe_kms_initial_match(&kRam, 0x1001000, 22122496 - 4096, &off) && off == 0x1000);
    CHECK(!bsxe_kms_initial_match(&kRam, 0xfe000000, frame, &off));          // the GOP plane's own surface
    CHECK(!bsxe_kms_initial_match(&kRam, 0x0fff000, frame, &off));           // below the block
    CHECK(!bsxe_kms_initial_match(&kRam, 0x1000000 + 22122496, 4096, &off)); // just past it
    CHECK(!bsxe_kms_initial_match(&kRam, 0x1001000, frame + 8192, &off));    // runs past the end
    CHECK(!bsxe_kms_initial_match(&kRam, 0x1000800, 4096, &off));            // unaligned base
    CHECK(!bsxe_kms_initial_match(&kRam, 0x1000000, 0, &off));
    const bsxe_kms_ram none = {0, 0, 0, 0, 0, 0};
    CHECK(!bsxe_kms_initial_match(&none, 0, frame, &off));                   // unpublished
}

// PLAN-xe-internal G2: #104's daily HiDPI mode scans the alias binding 0x2540000 of the same pages (#103's runtime
// switch), inside the boot-arg window 0x1000000 + 0x3000000. The offset is into the block either way.
static void t1AliasMatch() {
    uint64_t off = 1;
    const uint64_t frame = 2880ull * 4 * 1920;
    const bsxe_kms_ram ram = {0x1000000, 555626496, 22122496, 0x2540000, 0x1000000, 0x3000000};
    CHECK(bsxe_kms_initial_match(&ram, 0x2540000, frame, &off) && off == 0);
    CHECK(bsxe_kms_initial_match(&ram, 0x2541000, frame, &off) && off == 0x1000);
    CHECK(bsxe_kms_initial_match(&ram, 0x1000000, frame, &off) && off == 0);       // the main binding still
    CHECK(!bsxe_kms_initial_match(&ram, 0x2540000 + 22122496, 4096, &off));       // just past the alias
    CHECK(!bsxe_kms_initial_match(&ram, 0x2541000, 22122496, &off));               // runs past the block
    bsxe_kms_ram outside = ram;
    outside.alias = 0x3800000;                       // binding ends past the window's end 0x4000000
    CHECK(!bsxe_kms_initial_match(&outside, 0x3800000, frame, &off));
    outside.alias = 0x0800000;                       // below the window
    CHECK(!bsxe_kms_initial_match(&outside, 0x0800000, frame, &off));
    bsxe_kms_ram noAlias = ram;
    noAlias.alias = 0;
    CHECK(!bsxe_kms_initial_match(&noAlias, 0x2540000, frame, &off));
}

// What DisplayEarly programs for the 2880x1920 RAM scanout (PLAN-102; InheritedPlane.cpp:239): the firmware's
// PLANE_CTL kept (0x84000008, as the hw44 baseline log shows), stride 2880*4/64, size, surface = block.
static PlaneRegs earlyPlane() {
    return PlaneRegs{0x84000008u, 0, 180, (1919u << 16) | 2879u, 0x1000000, 0, false};
}

static void t2InitialPlane() {
    uint64_t bytes = 0;
    const RamBlock block{kRam.gpu, kRam.bytes};
    CHECK(initialPlane(earlyPlane(), block, &bytes) == PlaneVerdict::Adopt && bytes == 22118400);
    PlaneRegs firmware{0x84000008u, 0, 0x40, 0x2ff03ffu, 0x1000000, 0, false};   // hw44 baseline at 1024x768
    CHECK(initialPlane(firmware, RamBlock{0x1000000, 3149824}, &bytes) == PlaneVerdict::Adopt && bytes == 3145728);
    PlaneRegs r = earlyPlane();
    r.ctl &= ~(1u << 31);
    CHECK(initialPlane(r, block, &bytes) == PlaneVerdict::Disabled && bytes == 0);
    r = earlyPlane(); r.joiner = true;
    CHECK(initialPlane(r, block, &bytes) == PlaneVerdict::Joiner);
    r = earlyPlane(); r.ctl = (r.ctl & ~(0x1fu << 23)) | (2u << 24);                    // XRGB_2101010
    CHECK(initialPlane(r, block, &bytes) == PlaneVerdict::NotXrgb8888);
    r = earlyPlane(); r.ctl |= 1u << 20;                                                // RGBX order
    CHECK(initialPlane(r, block, &bytes) == PlaneVerdict::NotXrgb8888);
    r = earlyPlane(); r.colorCtl = 2u << 4;                                             // premultiplied alpha
    CHECK(initialPlane(r, block, &bytes) == PlaneVerdict::NotXrgb8888);
    r = earlyPlane(); r.ctl |= 1u << 10;                                                // X tiled
    CHECK(initialPlane(r, block, &bytes) == PlaneVerdict::Tiled);
    r = earlyPlane(); r.ctl |= 1u;                                                      // 90 degrees
    CHECK(initialPlane(r, block, &bytes) == PlaneVerdict::Rotated);
    r = earlyPlane(); r.offset = 1;
    CHECK(initialPlane(r, block, &bytes) == PlaneVerdict::Offset);
    r = earlyPlane(); r.surf = 0xfe000000;                                              // still on the GOP surface
    CHECK(initialPlane(r, block, &bytes) == PlaneVerdict::OutsideBlock);
    r = earlyPlane(); r.stride = 200;                                                   // 12800 x 1920 > block
    CHECK(initialPlane(r, block, &bytes) == PlaneVerdict::OutsideBlock);
    CHECK(initialPlane(earlyPlane(), RamBlock{0, 0}, &bytes) == PlaneVerdict::OutsideBlock);
}

static void dbufCase(const uint32_t (&cfg)[kPipeAPlanes], bool expectMisconfigured) {
    for (bool joined : {false, true}) {
        uint8_t used = 0, allowed = 0;
        const int linux = linux_dbuf_misconfigured(cfg, joined, &used, &allowed);
        const DbufResult ours = dbufPipeAAlone(cfg, joined);
        CHECK(ours.misconfigured == (linux != 0) && ours.used == used && ours.allowed == allowed);
        if (!joined) CHECK(ours.misconfigured == expectMisconfigured);
    }
}

static void t3Dbuf() {
    // BigSurfInheritedCursor (d4b run-001): plane_buf_cfg_1=0x7ff0000, cur_buf_cfg=0x0; planes 2-5 off
    const uint32_t captured[kPipeAPlanes] = {0x07ff0000, 0, 0, 0, 0, 0};
    dbufCase(captured, false);
    const DbufResult r = dbufPipeAAlone(captured, false);
    CHECK(r.used == 0x3 && r.allowed == 0x3);
    const uint32_t intoS3[kPipeAPlanes] = {0x0bff0000, 0, 0, 0, 0, 0};      // blocks 0-3071: S1-S3
    dbufCase(intoS3, true);
    const uint32_t cursorS4[kPipeAPlanes] = {0x07ff0000, 0, 0, 0, 0, (0xfffu << 16) | 0xfc0};
    dbufCase(cursorS4, true);
    const uint32_t s2only[kPipeAPlanes] = {(0x7ffu << 16) | 0x400, 0, 0, 0, 0, 0};
    dbufCase(s2only, false);
    const uint32_t none[kPipeAPlanes] = {0, 0, 0, 0, 0, 0};
    dbufCase(none, false);
}

int main() {
    t1BlockMatch();
    t1AliasMatch();
    t2InitialPlane();
    t3Dbuf();
    if (failures) return 1;
    std::printf("takeover PASS\n");
    return 0;
}
