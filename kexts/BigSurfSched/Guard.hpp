// SPDX-License-Identifier: GPL-2.0-or-later
// Pure guard decisions and record codec. Two consecutive unclean active sessions keep
// the policy disabled. Missing or malformed records also fail closed.
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace bss {
enum class GuardVerdict : uint8_t { MayArm, StockThisBoot, Held };
inline const char *guardName(GuardVerdict v) {
    return v == GuardVerdict::MayArm ? "may-arm" : v == GuardVerdict::StockThisBoot ? "stock-this-boot" : "held";
}

struct GuardDisk { bool session, sessionThisBoot; uint8_t streak; };
struct GuardStart { GuardVerdict verdict; uint8_t streak; bool moveSession; };

// At daemon start. A session from this boot is a daemon restart, not an unclean boot.
inline GuardStart guardAtStart(const GuardDisk &d) {
    if (d.session && !d.sessionThisBoot) {
        const uint8_t streak = d.streak < 255 ? uint8_t(d.streak + 1) : d.streak;
        return {streak >= 2 ? GuardVerdict::Held : GuardVerdict::StockThisBoot, streak, true};
    }
    return {d.streak >= 2 ? GuardVerdict::Held : GuardVerdict::MayArm, d.streak, false};
}

// Streak after a clean stop: an armed boot that ended cleanly clears it; an unarmed one leaves it.
inline uint8_t guardCleanStop(bool armed, uint8_t streak) { return armed ? 0 : streak; }

// NVRAM record: "routed:N" or "clean:N", N a decimal 0..255; length counts the bytes stored (no NUL needed).
struct GuardRecord { bool routed; uint8_t streak; };
constexpr size_t GuardRecordMax = 12;   // "routed:255" + NUL

inline bool parseGuard(const char *text, size_t length, GuardRecord &out) {
    static const char routed[] = "routed:", clean[] = "clean:";
    size_t i = 0;
    bool isRouted;
    auto prefix = [&](const char *p, size_t n) {
        if (length < n) return false;
        for (size_t k = 0; k < n; ++k)
            if (text[k] != p[k]) return false;
        return true;
    };
    if (prefix(routed, 7)) { isRouted = true; i = 7; }
    else if (prefix(clean, 6)) { isRouted = false; i = 6; }
    else return false;
    while (length > i && text[length - 1] == 0) --length;   // a NUL-terminated copy is accepted
    if (i == length || length - i > 3) return false;
    unsigned n = 0;
    for (; i < length; ++i) {
        if (text[i] < '0' || text[i] > '9') return false;
        n = n * 10 + unsigned(text[i] - '0');
    }
    if (n > 255) return false;
    out = {isRouted, uint8_t(n)};
    return true;
}

// Writes the record and its NUL; returns the length without the NUL.
inline size_t formatGuard(char (&out)[GuardRecordMax], GuardRecord r) {
    const char *p = r.routed ? "routed:" : "clean:";
    size_t i = 0;
    while (*p) out[i++] = *p++;
    char digits[3];
    unsigned n = r.streak, d = 0;
    do { digits[d++] = char('0' + n % 10); n /= 10; } while (n);
    while (d) out[i++] = digits[--d];
    out[i] = 0;
    return i;
}

// What the kext found at boot and what it writes. A routed record is this boot's predecessor's session.
struct GuardBoot { GuardVerdict verdict; uint8_t streak; bool rewrite; GuardRecord write; };
inline GuardBoot guardAtBoot(const GuardRecord &r) {
    const GuardStart s = guardAtStart({r.routed, false, r.streak});
    return {s.verdict, s.streak, s.moveSession, {false, s.streak}};
}
}  // namespace bss
