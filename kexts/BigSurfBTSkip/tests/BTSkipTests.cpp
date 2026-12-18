// Host tests for the BigSurfBTSkip page patcher and decision logic
// (BTSkipLogic.hpp), #618. Compiled and run on the host as ordinary userspace
// code. The patcher runs over the real 25G241 bluetoothd, page by page, the way
// the cs_validate_page route hands it over.
#include "../BTSkipLogic.hpp"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

static unsigned checks;
#define CHECK(x) do { ++checks; assert(x); } while (0)

using namespace bsbtskip;

// Minimal fat/Mach-O reader: return the file bytes of the x86_64 slice.
static std::vector<uint8_t> readFile(const char *path) {
    std::FILE *f = std::fopen(path, "rb");
    if (!f) { std::fprintf(stderr, "cannot open %s\n", path); std::exit(2); }
    std::fseek(f, 0, SEEK_END);
    long n = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    std::vector<uint8_t> v(static_cast<size_t>(n));
    size_t got = std::fread(v.data(), 1, v.size(), f);
    std::fclose(f);
    if (got != v.size()) { std::fprintf(stderr, "short read %s\n", path); std::exit(2); }
    return v;
}

static uint32_t be32(const uint8_t *p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

// Return [offset,size) of the x86_64 (cputype 0x01000007) slice inside a fat
// (0xcafebabe, big-endian) Mach-O. Exits if not found.
static std::vector<uint8_t> x86Slice(const std::vector<uint8_t> &fat, size_t *sliceOff = nullptr) {
    CHECK(fat.size() > 8);
    uint32_t magic = be32(fat.data());
    CHECK(magic == 0xcafebabe);  // FAT_MAGIC, big-endian
    uint32_t narch = be32(fat.data() + 4);
    for (uint32_t i = 0; i < narch; ++i) {
        const uint8_t *a = fat.data() + 8 + i * 20;  // fat_arch
        uint32_t cputype = be32(a);
        uint32_t off = be32(a + 8);
        uint32_t size = be32(a + 12);
        if (cputype == 0x01000007) {  // CPU_TYPE_X86_64
            CHECK(off + size <= fat.size());
            // Page-aligned, so a file page and a slice page hold the same
            // bytes at the same in-page offsets.
            CHECK(off % kPageSize == 0);
            if (sliceOff) *sliceOff = off;
            return std::vector<uint8_t>(fat.begin() + off, fat.begin() + off + size);
        }
    }
    std::fprintf(stderr, "no x86_64 slice\n");
    std::exit(2);
}

// All offsets of kFind in a buffer.
static std::vector<size_t> offsets(const std::vector<uint8_t> &buf) {
    std::vector<size_t> hits;
    if (buf.size() < kPatchSize) return hits;
    for (size_t p = 0; p + kPatchSize <= buf.size(); ++p)
        if (std::memcmp(buf.data() + p, kFind, kPatchSize) == 0)
            hits.push_back(p);
    return hits;
}

static uint32_t le32(const uint8_t *p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}
static uint64_t le64(const uint8_t *p) { return le32(p) | (uint64_t(le32(p + 4)) << 32); }

struct Section { uint64_t addr, size; uint32_t offset; };

// Find segname,sectname in a thin x86_64 Mach-O (mach_header_64, LC_SEGMENT_64).
static Section findSection(const std::vector<uint8_t> &mo, const char *seg, const char *sect) {
    CHECK(mo.size() > 32 && le32(mo.data()) == 0xfeedfacf);  // MH_MAGIC_64
    const uint32_t ncmds = le32(mo.data() + 16);
    size_t lc = 32;
    for (uint32_t i = 0; i < ncmds; ++i) {
        CHECK(lc + 8 <= mo.size());
        const uint32_t cmd = le32(mo.data() + lc), cmdsize = le32(mo.data() + lc + 4);
        if (cmd == 0x19 && std::strncmp(reinterpret_cast<const char *>(mo.data() + lc + 8), seg, 16) == 0) {
            const uint32_t nsects = le32(mo.data() + lc + 64);
            for (uint32_t k = 0; k < nsects; ++k) {
                const uint8_t *sc = mo.data() + lc + 72 + k * 80;  // section_64
                if (std::strncmp(reinterpret_cast<const char *>(sc), sect, 16) == 0)
                    return Section{le64(sc + 32), le64(sc + 40), le32(sc + 48)};
            }
        }
        lc += cmdsize;
    }
    std::fprintf(stderr, "no %s,%s\n", seg, sect);
    std::exit(2);
}

// 1. The pattern table against the real binary: exactly two sites in the whole
// fat file (the route patches every page of the file, whatever its slice or
// section), both inside the x86_64 slice's __TEXT,__text, located from its load
// commands, at the addresses the 25G241 disassembly shows.
static void patternTable(const std::vector<uint8_t> &fat) {
    std::vector<size_t> fileHits = offsets(fat);
    CHECK(fileHits.size() == kExpectedHits);
    CHECK(fileHits[0] == 0xed83a && fileHits[1] == 0xf2195);
    size_t sliceOff = 0;
    std::vector<uint8_t> slice = x86Slice(fat, &sliceOff);
    const Section text = findSection(slice, "__TEXT", "__text");
    std::vector<size_t> hits = offsets(slice);
    CHECK(hits.size() == kExpectedHits);
    for (size_t i = 0; i < kExpectedHits; ++i) {
        CHECK(sliceOff + hits[i] == fileHits[i]);
        CHECK(hits[i] >= text.offset && hits[i] + kPatchSize <= text.offset + text.size);
    }
    CHECK(text.addr + (hits[0] - text.offset) == 0x1000e983aull);  // Found_USB_Dongle
    CHECK(text.addr + (hits[1] - text.offset) == 0x1000ee195ull);  // GetProductAndVendorID
    CHECK(countMatches(slice.data(), slice.size()) == kExpectedHits);
    CHECK(countMatches(nullptr, 0) == 0);
}

// 2. The bytes around each site decode to "xor V, 0x5ac ... mov esi, ecx ;
// xor esi, 0x110a ; or esi, V ; jne", and the replacement decodes to
// "xor esi, esi" plus four nops, so the or tests V (vendor ^ 0x5ac) alone.
static void decode(const std::vector<uint8_t> &fat) {
    // x86 register numbers: eax 0, edx 2, esi 6.
    const size_t sites[kExpectedHits] = {0xed83a, 0xf2195};
    const unsigned vendorReg[kExpectedHits] = {0, 2};
    const size_t xorAt[kExpectedHits] = {0xed83a - 10, 0xf2195 - 14};
    for (size_t i = 0; i < kExpectedHits; ++i) {
        const uint8_t *s = fat.data() + sites[i];
        CHECK(std::memcmp(s, kFind, kPatchSize) == 0);
        CHECK(s[-2] == 0x89 && s[-1] == 0xCE);                         // mov esi, ecx
        CHECK(s[6] == 0x09 && (s[7] >> 6) == 3 && (s[7] & 7) == 6);    // or esi, r32
        CHECK(((s[7] >> 3) & 7) == vendorReg[i]);                      // ... r32 = V
        CHECK(s[8] == 0x75);                                           // jne rel8
        const uint8_t *x = fat.data() + xorAt[i];
        if (vendorReg[i] == 0)
            CHECK(x[0] == 0x35 && x[1] == 0xAC && x[2] == 0x05 && x[3] == 0 && x[4] == 0);  // xor eax, 0x5ac
        else
            CHECK(x[0] == 0x81 && x[1] == (0xF0 | vendorReg[i]) && x[2] == 0xAC && x[3] == 0x05 &&
                  x[4] == 0 && x[5] == 0);                                                 // xor edx, 0x5ac
        // Each site lies inside one 4 KiB page at the expected in-page offset.
        CHECK(sites[i] % kPageSize == kSiteInPage[i]);
        CHECK(sites[i] % kPageSize + kPatchSize <= kPageSize);
    }
    CHECK(kFind[0] == 0x81 && kFind[1] == 0xF6);                       // xor esi, imm32 (81 /6, rm esi)
    CHECK(kReplace[0] == 0x31 && kReplace[1] == 0xF6);                 // xor esi, esi (31 /r, reg esi, rm esi)
    for (size_t j = 2; j < kPatchSize; ++j)
        CHECK(kReplace[j] == 0x90);
}

// 3. The page patcher over the whole file in 4 KiB pages, as cs_validate_page
// hands bluetoothd's pages over: both sites replaced once, nothing else
// changed, and a page validated again after eviction gets the same result.
static void pagePatcher(const std::vector<uint8_t> &fat) {
    std::vector<uint8_t> mem = fat;
    size_t hits = 0;
    uint32_t sites = 0;
    for (size_t off = 0; off < mem.size(); off += kPageSize) {
        size_t len = mem.size() - off < kPageSize ? mem.size() - off : kPageSize;
        CHECK(pageAction(kBluetoothdPath, kExpectedBuild) == PageAction::Patch);
        hits += patchPage(mem.data() + off, len, &sites);
    }
    CHECK(hits == kExpectedHits);
    CHECK(sites == kAllSites);
    size_t changed = 0;
    for (size_t i = 0; i < mem.size(); ++i)
        if (mem[i] != fat[i]) {
            ++changed;
            CHECK((i >= 0xed83a && i < 0xed83a + kPatchSize) || (i >= 0xf2195 && i < 0xf2195 + kPatchSize));
        }
    CHECK(changed <= 2 * kPatchSize);
    CHECK(std::memcmp(mem.data() + 0xed83a, kReplace, kPatchSize) == 0);
    CHECK(std::memcmp(mem.data() + 0xf2195, kReplace, kPatchSize) == 0);
    CHECK(countMatches(mem.data(), mem.size()) == 0);

    // A fresh copy of one site's page (re-validation after eviction).
    std::vector<uint8_t> page(fat.begin() + 0xf2000, fat.begin() + 0xf3000);
    uint32_t s1 = 0;
    CHECK(patchPage(page.data(), page.size(), &s1) == 1 && s1 == 2u);
    // Patching an already patched page changes nothing.
    std::vector<uint8_t> again = page;
    CHECK(patchPage(again.data(), again.size(), &s1) == 0 && again == page);

    // A match at another offset is patched and reported as unexpected; one
    // that runs off the end of the page is left alone.
    std::vector<uint8_t> synth(kPageSize, 0xCC);
    std::memcpy(synth.data() + 0x10, kFind, kPatchSize);
    std::memcpy(synth.data() + kPageSize - 3, kFind, 3);
    uint32_t s2 = 0;
    CHECK(patchPage(synth.data(), synth.size(), &s2) == 1 && s2 == kSiteUnexpected);
    CHECK(std::memcmp(synth.data() + 0x10, kReplace, kPatchSize) == 0);
    CHECK(std::memcmp(synth.data() + kPageSize - 3, kFind, 3) == 0);
    CHECK(patchPage(nullptr, 0, &s2) == 0);
}

// 4. Which pages the route touches: only bluetoothd's exact path, and only on
// the build the bytes were proven against (osversion is empty before launchd
// sets kern.osversion).
static void pageDecision() {
    CHECK(pageAction("/usr/sbin/bluetoothd", "25G241") == PageAction::Patch);
    CHECK(pageAction("/usr/sbin/bluetoothd", "") == PageAction::WrongBuild);
    CHECK(pageAction("/usr/sbin/bluetoothd", "25G240") == PageAction::WrongBuild);
    CHECK(pageAction("/usr/sbin/bluetoothd", "25G2410") == PageAction::WrongBuild);
    CHECK(pageAction("/usr/sbin/bluetoothd", "25G24") == PageAction::WrongBuild);
    CHECK(pageAction("/usr/sbin/bluetoothd", nullptr) == PageAction::WrongBuild);
    CHECK(pageAction("/usr/sbin/BlueTool", "25G241") == PageAction::Ignore);
    CHECK(pageAction("/usr/sbin/bluetoothd-helper", "25G241") == PageAction::Ignore);
    CHECK(pageAction("/usr/sbin/bluetooth", "25G241") == PageAction::Ignore);
    CHECK(pageAction("/System/Volumes/Data/usr/sbin/bluetoothd", "25G241") == PageAction::Ignore);
    CHECK(pageAction(nullptr, "25G241") == PageAction::Ignore);
}

int main(int argc, char **argv) {
    const char *path = argc > 1 ? argv[1]
                                 : "build/be201-userspace-25G241/extracted/usr/sbin/bluetoothd";
    std::vector<uint8_t> fat = readFile(path);
    patternTable(fat);
    decode(fat);
    pagePatcher(fat);
    pageDecision();
    std::printf("BTSkipTests: %u checks passed\n", checks);
    return 0;
}
