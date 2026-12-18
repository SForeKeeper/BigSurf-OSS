// SPDX-License-Identifier: MIT
// debug.bigsurfxe_env tunables (glue-plan.md §2.2 with PLAN.md D21: no xe.intx): space-separated key=value
// pairs, e.g. "xe.pg=0 xe.guard=1 xe.wdog_panic=0 xe.engines=rcs0,bcs0 xe.dma=mapped".
#include <pexpert/pexpert.h>

#include "ServiceInternal.hpp"
#include "bsxe_hooks.h"
#include "bsxe_boost.h"

namespace bsxe {
namespace {

IOLock *gEnvLock;
char gEnv[kEnvBytes];
bool gPowerGuardFound;

bool envChar(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '.' ||
           c == ',' || c == ':' || c == '/' || c == '=' || c == '+' || c == '-' || c == ' ';
}

// Every space-separated token is key=value with a non-empty key and value.
bool envValid(const char *s) {
    size_t i = 0;
    while (s[i]) {
        while (s[i] == ' ') ++i;
        if (!s[i]) break;
        size_t keyLen = 0, eq = 0;
        bool seenEq = false;
        size_t start = i;
        for (; s[i] && s[i] != ' '; ++i) {
            if (!envChar(s[i])) return false;
            if (s[i] == '=' && !seenEq) { seenEq = true; eq = i; keyLen = i - start; }
        }
        if (!seenEq || keyLen == 0 || eq + 1 == i) return false;
    }
    return true;
}

bool parseInt(const char *s, size_t n, int &out) {
    if (n == 0) return false;
    bool neg = false;
    size_t i = 0;
    if (s[0] == '-') { neg = true; i = 1; }
    int64_t v = 0;
    unsigned base = 10;
    if (i + 1 < n && s[i] == '0' && (s[i + 1] == 'x' || s[i + 1] == 'X')) { base = 16; i += 2; }
    if (i >= n) return false;
    for (; i < n; ++i) {
        char c = s[i];
        int d;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (base == 16 && c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (base == 16 && c >= 'A' && c <= 'F') d = c - 'A' + 10;
        else return false;
        v = v * base + d;
        if (v > INT32_MAX) return false;
    }
    out = static_cast<int>(neg ? -v : v);
    return true;
}

}  // namespace

bool envInit() {
    if (!gEnvLock) gEnvLock = IOLockAlloc();
    gEnv[0] = 0;
    return gEnvLock != nullptr;
}

void envFini() {
    if (gEnvLock) {
        IOLockFree(gEnvLock);
        gEnvLock = nullptr;
    }
    gEnv[0] = 0;
}

void envGet(char *dst, size_t cap) {
    if (!dst || cap == 0) return;
    if (!gEnvLock) { dst[0] = 0; return; }
    IOLockLock(gEnvLock);
    copyStr(dst, cap, gEnv);
    IOLockUnlock(gEnvLock);
}

int envSet(const char *text) {
    if (!text || strLen(text, kEnvBytes) >= kEnvBytes || !envValid(text) || !gEnvLock) return kEINVAL;
    IOLockLock(gEnvLock);
    copyStr(gEnv, sizeof gEnv, text);
    IOLockUnlock(gEnvLock);
    return 0;
}

int envInt(const char *key, int dflt) {
    if (!key || !gEnvLock) return dflt;
    size_t keyLen = strLen(key, kEnvBytes);
    if (keyLen == 0) return dflt;
    int result = dflt;
    IOLockLock(gEnvLock);
    const char *s = gEnv;
    size_t i = 0;
    while (s[i]) {
        while (s[i] == ' ') ++i;
        size_t start = i;
        while (s[i] && s[i] != ' ') ++i;
        size_t len = i - start;
        if (len > keyLen && s[start + keyLen] == '=') {
            bool same = true;
            for (size_t k = 0; k < keyLen; ++k)
                if (s[start + k] != key[k]) { same = false; break; }
            int v;
            // The last occurrence wins.
            if (same && parseInt(s + start + keyLen + 1, len - keyLen - 1, v)) result = v;
        }
    }
    IOLockUnlock(gEnvLock);
    return result;
}

StageConfig envStageConfig() {
    StageConfig c;
    c.maxStage = BSXE_MAX_STAGE;
    c.guardEnabled = envInt("xe.guard", 1) != 0;
    c.watchdogPanic = envInt("xe.wdog_panic", 0) != 0;
    c.uapi = BSXE_UAPI != 0;
    return c;
}

StageMachine::PowerConfig envPowerConfig() {
    PowerInputs in;
    in.bootArgPresent = PE_parse_boot_argn("bigsurf-gpu-power", &in.bootArg, sizeof in.bootArg);
    in.env = envInt("xe.power", INT32_MIN);
    in.envPresent = in.env != INT32_MIN;
    in.guardPresent = gPowerGuardFound;
    in.compiledDefault = BSXE_GPU_POWER_DEFAULT;
    return resolvePowerLevel(in);
}

void envSetPowerGuardFound(bool found) { gPowerGuardFound = found; }

// The boost worker snapshots both settings when the render device becomes available.
extern "C" int bsxe_gpu_boost_ms(void) {
    int ms = BSXE_BOOST_DEFAULT_MS;
    int arg = 0;
    if (PE_parse_boot_argn("bigsurf-gpu-boost", &arg, sizeof arg)) ms = arg;
    ms = envInt("xe.boost", ms);
    return ms <= 0 ? 0 : (ms > BSXE_BOOST_MAX_MS ? BSXE_BOOST_MAX_MS : ms);
}

extern "C" int bsxe_gpu_animation_boost(void) {
    int arg = 0;
    PE_parse_boot_argn("bigsurf-gpu-animation-boost", &arg, sizeof arg);
    return envInt("xe.animation_boost", arg) == 1;
}

// #112 K1: HuC switch, read by the xe module init. Boot-arg because an accelerated boot probes before anything can
// write debug.bigsurfxe_env; the env value wins when set (a probe started by hand).
extern "C" int bsxe_huc_wanted(void) {
    int on = BSXE_HUC_DEFAULT;
    int arg = 0;
    if (PE_parse_boot_argn("bigsurf-xe-huc", &arg, sizeof arg)) on = arg;
    return envInt("xe.huc", on) != 0;
}

// #100: xe's wedged_mode, read by the xe module init (bsxe_xe_module.c validates it). Boot-arg for the same reason as
// the HuC switch; the env value wins when set.
extern "C" int bsxe_wedged_mode_wanted(int dflt) {
    int mode = dflt;
    int arg = 0;
    if (PE_parse_boot_argn("bigsurf-xe-wedged-mode", &arg, sizeof arg)) mode = arg;
    return envInt("xe.wedged_mode", mode);
}

}  // namespace bsxe
