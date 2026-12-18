// SPDX-License-Identifier: GPL-2.0-or-later
#include <Headers/kern_api.hpp>
#include <Headers/kern_patcher.hpp>
#include <Headers/kern_util.hpp>
#include <Headers/plugin_start.hpp>
#include <IOKit/IORegistryEntry.h>
#include <libkern/libkern.h>

#include "KernelContract.hpp"
#include "Publication.hpp"
#include "SnapshotCore.hpp"

#ifndef PMD_BUILD_ID
#error PMD_BUILD_ID must identify the preflighted build
#endif

namespace {

using CopyFn = uint64_t (*)(uint64_t, uint64_t, uint64_t);
using PhysicalFn = uint32_t (*)(void *, uint64_t);
using PanicAppendFn = void (*)(const char *, ...);
using KdpCallback = void (*)(void *, int);
using RegisterFn = void (*)(KdpCallback, void *);
using ThreadCallback = void (*)(void *, void *);
using AllocateFn = void *(*)(ThreadCallback, void *);
using ScheduleFn = int (*)(void *, uint64_t);
using DeadlineFn = void (*)(uint32_t, uint32_t, uint64_t *);
using TimeFn = uint64_t (*)();

uintptr_t symbols[contract::SymbolCount] {};
CopyFn copyNofault;
PhysicalFn findPhysical;
PanicAppendFn appendPanic;
DeadlineFn makeDeadline;
ScheduleFn scheduleCall;
TimeFn absoluteTime;
void *samplerCall;
pmd::State states[2] {};
pmd::Snapshot panicSnapshot {};
pmd::Publication publication {};
char panicText[pmd::ReportCapacity] {};
bool baselineReported;
bool anomalyReported;

static_assert(__atomic_always_lock_free(sizeof(uint32_t), nullptr), "panic atomics must be lock-free");
static_assert(sizeof(uintptr_t) == 8, "x86_64 only");

bool kernelAddress(uint64_t value, size_t size) {
    return size != 0 && value >= UINT64_C(0xffff800000000000) &&
           value <= UINT64_MAX - (size - 1);
}

// These helpers observe kernel_pmap. They are not a protected probe of arbitrary
// memory and cannot guarantee safety if the page-table hierarchy is corrupted.
bool readMemory(void *, uint64_t address, void *out, size_t size) {
    if (!kernelAddress(address, size) || size > 64)
        return false;
    return copyNofault(address, reinterpret_cast<uintptr_t>(out), size) == size;
}

uint64_t physicalPage(void *, uint64_t address) {
    if (!kernelAddress(address, 1))
        return 0;
    return findPhysical(reinterpret_cast<void *>(symbols[contract::KernelPmap]), address);
}

const pmd::Reader reader {nullptr, readMemory, physicalPage};

// Only called in ordinary execution context, never by the panic callback.
void status(const char *message) {
    char text[256];
    snprintf(text, sizeof(text), "build=%s kernel=%s %s", PMD_BUILD_ID,
             contract::KernelUUID, message);
    IOLog("PackageMapDiag: %s\n", text);
    auto root = IORegistryEntry::getRegistryRoot();
    if (root)
        root->setProperty("PackageMapDiag", text);
}

bool registryCount(uint32_t &count) {
    count = 0;
    return readMemory(nullptr, symbols[contract::Registered], &count, sizeof(count)) &&
           count > 0 && count <= pmd::MaxCpus;
}

pmd::Layout layoutFor(uint32_t registered) {
    return {symbols[contract::CpuData], registered, contract::PackageOffset, contract::IdleOffset};
}

void armSampler() {
    if (publication.isFrozen())
        return;
    uint64_t deadline = 0;
    makeDeadline(1, 1000000000U, &deadline);
    // The return value reports whether it was already pending, not success.
    scheduleCall(samplerCall, deadline);
}

void sampleTimer(void *, void *) {
    unsigned current = 0, next = 0;
    if (!publication.beginWrite(current, next))
        return;
    states[next] = states[current];
    uint32_t count = 0;
    registryCount(count); // Zero produces an explicit invalid-layout snapshot.
    pmd::sample(states[next], reader, layoutFor(count), absoluteTime());
    publication.commit(next);
    if (publication.isFrozen())
        return;
    if (!baselineReported && states[next].baseline.validMask) {
        baselineReported = true;
        status("active: first valid baseline captured; registered != active; interval=1s");
    }
    if (!anomalyReported && states[next].anomalyValid) {
        anomalyReported = true;
        status("active: first pointer/mapping anomaly retained");
    }
    armSampler();
}

size_t literal(char *out, size_t capacity, size_t used, const char *text) {
    while (*text && used + 1 < capacity)
        out[used++] = *text++;
    out[used] = 0;
    return used;
}

size_t hexadecimal(char *out, size_t capacity, size_t used, uint64_t value) {
    const char digits[] = "0123456789abcdef";
    used = literal(out, capacity, used, "0x");
    bool started = false;
    for (int shift = 60; shift >= 0; shift -= 4) {
        const unsigned digit = (value >> shift) & 15;
        if (digit || started || shift == 0) {
            if (used + 1 < capacity)
                out[used++] = digits[digit];
            started = true;
        }
    }
    out[used] = 0;
    return used;
}

void panicCallout(void *, int event) {
    if (event != 2 || !publication.enterPanic())
        return;
    const unsigned committed = publication.freeze();
    const pmd::State &saved = states[committed];
    const uint64_t now = absoluteTime();

    // Put a minimal committed record into the panic log before any new probes.
    // If a best-effort helper nested-panics, CPU 0's cached pointers survive.
    size_t used = literal(panicText, sizeof(panicText), 0, "\nPMD build=" PMD_BUILD_ID " cache0 B=");
    used = hexadecimal(panicText, sizeof(panicText), used,
                       saved.baseline.validMask & 1 ? saved.baseline.snapshot.cpus[0].package : 0);
    used = literal(panicText, sizeof(panicText), used, " L=");
    used = hexadecimal(panicText, sizeof(panicText), used, saved.latest.cpus[0].package);
    used = literal(panicText, sizeof(panicText), used, " seq=");
    used = hexadecimal(panicText, sizeof(panicText), used, saved.latest.seq);
    used = literal(panicText, sizeof(panicText), used, "\n");
    appendPanic("%s", panicText);

    // A fresh probe is optional. This conservative sufficient check deliberately
    // skips systems with offline registered CPUs or incomplete debugger rendezvous.
    // Do not call mp_kdp_all_cpus_halted: it directly dereferences CPU-data pointers.
    uint32_t count = 0;
    int32_t outsideDebugger = 1;
    uint64_t stopped = 0;
    const pmd::Snapshot *fresh = nullptr;
    if (registryCount(count) &&
        readMemory(nullptr, symbols[contract::NotInKdp], &outsideDebugger, sizeof(outsideDebugger)) &&
        readMemory(nullptr, symbols[contract::KdpCpuCount], &stopped, sizeof(stopped)) &&
        outsideDebugger == 0 && stopped == count) {
        pmd::capture(panicSnapshot, reader, layoutFor(count), saved, now);
        fresh = &panicSnapshot;
    }
    // Both appends together remain below 1 KiB, including the initial record.
    pmd::formatReport(saved, fresh, now, panicText + used, sizeof(panicText) - used);
    appendPanic("%s", panicText + used);
}

void touch(void *memory, size_t size) {
    auto bytes = static_cast<volatile uint8_t *>(memory);
    for (size_t i = 0; i < size; ++i)
        bytes[i] = 0;
}

void patcherLoaded(void *, KernelPatcher &patcher) {
    if (getKernelVersion() != KernelVersion::Tahoe || getKernelMinorVersion() != 6) {
        status("inactive: unsupported Darwin version");
        return;
    }
    for (unsigned i = 0; i < contract::SymbolCount; ++i) {
        symbols[i] = patcher.solveSymbol(KernelPatcher::KernelID, contract::SymbolNames[i]);
        patcher.clearError();
        if (!kernelAddress(symbols[i], 64)) {
            status("inactive: required kernel symbol missing");
            return;
        }
    }
    // Resolved kernel TEXT is trusted to be mapped during initialization. No
    // package pointers are accessed directly, here or in the sampler.
    for (size_t i = 0; i < contract::CheckCount; ++i) {
        const auto &check = contract::Checks[i];
        const auto address = symbols[check.symbol] + check.offset;
        if (!kernelAddress(address, check.length) ||
            memcmp(reinterpret_cast<const void *>(address), check.bytes, check.length) != 0) {
            status("inactive: kernel instruction contract mismatch");
            return;
        }
    }
    copyNofault = reinterpret_cast<CopyFn>(symbols[contract::CopyNofault]);
    char uuid[37] {};
    if (!readMemory(nullptr, symbols[contract::KernelUUIDString], uuid, sizeof(uuid)) ||
        memcmp(uuid, contract::KernelUUID, sizeof(uuid)) != 0) {
        status("inactive: kernel UUID mismatch");
        return;
    }
    findPhysical = reinterpret_cast<PhysicalFn>(symbols[contract::FindPhysical]);
    appendPanic = reinterpret_cast<PanicAppendFn>(symbols[contract::AppendPanic]);
    makeDeadline = reinterpret_cast<DeadlineFn>(symbols[contract::Deadline]);
    scheduleCall = reinterpret_cast<ScheduleFn>(symbols[contract::ScheduleCall]);
    absoluteTime = reinterpret_cast<TimeFn>(symbols[contract::AbsoluteTime]);
    uint32_t count = 0;
    if (!registryCount(count)) {
        status("inactive: unsupported CPU registry bounds");
        return;
    }
    touch(states, sizeof(states));
    touch(&panicSnapshot, sizeof(panicSnapshot));
    touch(panicText, sizeof(panicText));
    auto allocate = reinterpret_cast<AllocateFn>(symbols[contract::AllocateCall]);
    samplerCall = allocate(sampleTimer, nullptr);
    if (!samplerCall) {
        status("inactive: sampler allocation failed");
        return;
    }
    // All fallible setup is done before permanent registration. The standard
    // Lilu glue refuses unloading while startSuccess is true; never clear it.
    auto registerCallout = reinterpret_cast<RegisterFn>(symbols[contract::RegisterCallout]);
    registerCallout(panicCallout, nullptr);
    status("active: callback registered; awaiting first baseline; interval=1s");
    armSampler();
}

void pluginStart() {
    if (lilu.onPatcherLoad(patcherLoaded) != LiluAPI::Error::NoError)
        status("inactive: Lilu callback registration failed");
}

const char *disableArgs[] {"-pmd-off"};

}

PluginConfiguration ADDPR(config) {
    xStringify(PRODUCT_NAME), parseModuleVersion(xStringify(MODULE_VERSION)),
    LiluAPI::AllowNormal | LiluAPI::AllowInstallerRecovery,
    disableArgs, 1, nullptr, 0, nullptr, 0,
    KernelVersion::Tahoe, KernelVersion::Tahoe, pluginStart
};
