// SPDX-License-Identifier: MIT
// SHA-256 against FIPS 180-4 / NIST vectors and CommonCrypto, the GuC file hash from firmware.lock
// (when refs/linux-firmware is fetched; the blob is read as data only), and the embedded firmware table.
#include "../../glue/core/FirmwareTable.hpp"
#include "../../glue/core/Sha256.hpp"
#include "Check.hpp"

#include <CommonCrypto/CommonDigest.h>

#include <cstdio>
#include <random>
#include <string>
#include <vector>

using namespace bsxe;

namespace {

constexpr const char kGucSha[] = "0583117763d2721b1b3a96c84d610229c18e644dce3a624b4e0ccc32952f5eaa";
constexpr size_t kGucBytes = 348992;
bool gucChecked = false;

std::string hex(const void *data, size_t n) {
    uint8_t d[kSha256Bytes];
    sha256(data, n, d);
    char h[65];
    CHECK(sha256Hex(d, h, sizeof h));
    return h;
}

void vectors() {
    CHECK_EQ(hex("", 0), std::string("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
    CHECK_EQ(hex("abc", 3), std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    const char *m448 = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    CHECK_EQ(hex(m448, 56), std::string("248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"));
    const char *m896 = "abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmnhijklmnoijklmnopjklmnopqklmnopqrlmnopqrs"
                       "mnopqrstnopqrstu";
    CHECK_EQ(hex(m896, 112), std::string("cf5b16a778af8380036ce59e7b0492370b249b11e8f07a51afac45037afee9d1"));
    std::string million(1000000, 'a');
    CHECK_EQ(hex(million.data(), million.size()),
             std::string("cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"));
    // Incremental in 1..130-byte pieces equals one shot; context resets after final().
    Sha256 s;
    for (size_t step = 1; step <= 130; step += 7) {
        for (size_t off = 0; off < million.size() / 10; off += step) {
            size_t n = off + step <= million.size() / 10 ? step : million.size() / 10 - off;
            s.update(million.data() + off, n);
        }
        uint8_t a[kSha256Bytes], b[kSha256Bytes];
        s.final(a);
        sha256(million.data(), million.size() / 10, b);
        CHECK(byteEq(a, b, kSha256Bytes));
    }
}

void againstCommonCrypto() {
    std::mt19937 rng(7);
    std::vector<uint8_t> buf(4096);
    for (auto &b : buf) b = static_cast<uint8_t>(rng());
    for (size_t n = 0; n <= 300; ++n) {
        uint8_t a[kSha256Bytes], b[CC_SHA256_DIGEST_LENGTH];
        sha256(buf.data(), n, a);
        CC_SHA256(buf.data(), static_cast<CC_LONG>(n), b);
        CHECK(byteEq(a, b, kSha256Bytes));
    }
    uint8_t a[kSha256Bytes], b[CC_SHA256_DIGEST_LENGTH];
    sha256(buf.data(), buf.size(), a);
    CC_SHA256(buf.data(), static_cast<CC_LONG>(buf.size()), b);
    CHECK(byteEq(a, b, kSha256Bytes));
}

void hexCodec() {
    uint8_t d[kSha256Bytes], e[kSha256Bytes];
    CHECK(sha256FromHex(kGucSha, d));
    char h[65];
    CHECK(sha256Hex(d, h, sizeof h));
    CHECK_EQ(std::string(h), std::string(kGucSha));
    CHECK(sha256FromHex("0583117763D2721B1B3A96C84D610229C18E644DCE3A624B4E0CCC32952F5EAA", e));
    CHECK(byteEq(d, e, kSha256Bytes));
    CHECK(!sha256FromHex(nullptr, e));
    CHECK(!sha256FromHex("00", e));
    CHECK(!sha256FromHex("g583117763d2721b1b3a96c84d610229c18e644dce3a624b4e0ccc32952f5eaa", e));
    CHECK(!sha256FromHex("0583117763d2721b1b3a96c84d610229c18e644dce3a624b4e0ccc32952f5eaa0", e));
    CHECK(!sha256Hex(d, h, 64));
}

std::string repoRoot() {
    std::string f = __FILE__;
    size_t k = f.rfind("/kexts/BigSurfXe/");
    return k == std::string::npos ? std::string() : f.substr(0, k);
}

void gucFile() {
    std::string root = repoRoot();
    if (root.empty()) return;
    FILE *f = std::fopen((root + "/refs/linux-firmware/xe/lnl_guc_70.bin").c_str(), "rb");
    if (!f) return;
    std::vector<uint8_t> blob;
    uint8_t chunk[65536];
    size_t n;
    while ((n = std::fread(chunk, 1, sizeof chunk, f)) > 0) blob.insert(blob.end(), chunk, chunk + n);
    std::fclose(f);
    gucChecked = true;
    CHECK_EQ(blob.size(), kGucBytes);
    CHECK_EQ(hex(blob.data(), blob.size()), std::string(kGucSha));
    FirmwareEntry e{"xe/lnl_guc_70.bin", blob.data(), blob.size(), {}};
    CHECK(sha256FromHex(kGucSha, e.sha256));
    CHECK(firmwareVerify(e));
}

void table() {
    static const uint8_t blob[] = {1, 2, 3, 4, 5};
    FirmwareEntry t[2] = {{"xe/lnl_guc_70.bin", blob, sizeof blob, {}}, {"i915/foo-bar.bin", blob, 2, {}}};
    sha256(blob, sizeof blob, t[0].sha256);
    sha256(blob, 2, t[1].sha256);
    const char *hits[] = {"xe/lnl_guc_70.bin", "lnl_guc_70.bin", "xe_lnl_guc_70.bin", "xe_lnl_guc_70_bin"};
    for (const char *h : hits) CHECK(firmwareLookup(t, 2, h) == &t[0]);
    const char *hits2[] = {"i915/foo-bar.bin", "foo-bar.bin", "i915_foo-bar.bin", "i915_foo-bar_bin", "i915_foo_bar_bin"};
    for (const char *h : hits2) CHECK(firmwareLookup(t, 2, h) == &t[1]);
    const char *misses[] = {"", "xe/lnl_guc_70.bin ", "xe/lnl_guc_70", "XE/lnl_guc_70.bin", "xe/lnl_huc.bin",
                            "lnl_guc_70_bin", "xe/lnl_guc_70.bin/", "/xe/lnl_guc_70.bin", "xe//lnl_guc_70.bin",
                            "xe/lnl_guc_70_bin", "guc_70.bin", "xe/lnl_gsc_104.bin", "foo_bar.bin", "foo_bar_bin"};
    for (const char *m : misses) CHECK(firmwareLookup(t, 2, m) == nullptr);
    CHECK(firmwareLookup(t, 2, nullptr) == nullptr);
    CHECK(firmwareLookup(nullptr, 2, "xe/lnl_guc_70.bin") == nullptr);
    CHECK(firmwareLookup(t, 0, "xe/lnl_guc_70.bin") == nullptr);
    std::string longName = "xe/lnl_guc_70.bin" + std::string(200, 'x');
    CHECK(firmwareLookup(t, 2, longName.c_str()) == nullptr);
    // A name at the length limit with no NUL inside the first 128 bytes misses without reading further.
    std::string limit(kFirmwareNameMax, 'a');
    CHECK(firmwareLookup(t, 2, limit.c_str()) == nullptr);
    // A table entry with no basename after '/' does not match an empty basename.
    FirmwareEntry odd[1] = {{"dir/", blob, 1, {}}};
    CHECK(firmwareLookup(odd, 1, "dir_") == &odd[0]);
    CHECK(firmwareLookup(odd, 1, "") == nullptr);
    CHECK(firmwareVerify(t[0]));
    CHECK(firmwareVerify(t[1]));
    t[0].sha256[0] ^= 1;
    CHECK(!firmwareVerify(t[0]));
    FirmwareEntry bad{"x", nullptr, 4, {}};
    CHECK(!firmwareVerify(bad));
}

}  // namespace

int main() {
    vectors();
    againstCommonCrypto();
    hexCodec();
    gucFile();
    table();
    return finishSuite("firmware", gucChecked ? "\"guc_file\":true" : "\"guc_file\":false");
}
