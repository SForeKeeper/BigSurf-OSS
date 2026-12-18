// SPDX-License-Identifier: MIT
// C ABI of the service (PLAN.md §4.1 "glue/xnu/service (X6)") and the C++ stage-body API (bsxe_service.hpp).
// These run in any thread context that may sleep; none takes the command gate except the stage-body API,
// which only the worker calls.
#include <libkern/OSAtomic.h>

#include "BigSurfXe.hpp"
#include "bsxe_hooks.h"
#include "bsxe_service.hpp"

namespace bsxe {
namespace {
BigSurfXe *volatile gService;
Glue *volatile gGlue;
volatile SInt32 gStage;
volatile SInt32 gPowerLevel;
volatile SInt32 gUnloadRefused;
}  // namespace

void hooksAttach(BigSurfXe *service, Glue *glue) {
    gGlue = glue;
    gService = service;
}

void hooksDetach() {
    gService = nullptr;
    gGlue = nullptr;
    __atomic_store_n(&gStage, 0, __ATOMIC_RELEASE);
}

void hooksSetStage(int stage) {
    __atomic_store_n(&gStage, static_cast<SInt32>(stage), __ATOMIC_RELEASE);
}

void hooksSetPowerLevel(int level) {
    __atomic_store_n(&gPowerLevel, static_cast<SInt32>(level), __ATOMIC_RELEASE);
}

void serviceRefuseUnload() { OSIncrementAtomic(&gUnloadRefused); }
bool serviceUnloadAllowed() { return OSAddAtomic(0, &gUnloadRefused) == 0; }

int serviceRecordNumber(const char *key, int64_t value) {
    BigSurfXe *s = gService;
    return s && s->onWorker() ? s->recordNumber(key, value) : kEINVAL;
}

int serviceRecordString(const char *key, const char *value) {
    BigSurfXe *s = gService;
    return s && s->onWorker() ? s->recordString(key, value) : kEINVAL;
}

void serviceStep(unsigned step) {
    if (BigSurfXe *s = gService) s->step(step);
}

void servicePublish() {
    if (BigSurfXe *s = gService) s->publishNow();
}

WorkItem serviceCurrentWork() {
    BigSurfXe *s = gService;
    return s ? s->currentWork() : WorkItem{};
}

bool serviceStageOverrun() {
    BigSurfXe *s = gService;
    return s && s->onWorker() && s->stageOverrun();
}

}  // namespace bsxe

using namespace bsxe;

extern "C" int bsxe_gate(int gate) {
    BigSurfXe *s = gService;
    return s ? s->gate(gate) : -BSXE_ECANCELED;
}

extern "C" int bsxe_current_stage(void) { return static_cast<int>(__atomic_load_n(&gStage, __ATOMIC_ACQUIRE)); }

extern "C" void bsxe_log_v1(const char *ev, int rc, const char *pairs) {
    Event e = Event::Step;
    const char *bad = nullptr;
    if (!ev || !eventFromName(ev, e)) {
        e = Event::Step;
        bad = ev ? ev : "null";
    }
    Glue *g = gGlue;
    logV1(g ? &g->seq : nullptr, bsxe_current_stage(), e, rc, pairs, bad);
}

extern "C" unsigned long long bsxe_log_now_ms(void) { return logNowMs(); }

extern "C" void bsxe_log_kmsg(int level, const char *who, const char *text) { logKmsg(level, who, text); }

extern "C" int bsxe_tunable(const char *key, int dflt) { return envInt(key, dflt); }

extern "C" int bsxe_gpu_power_level(void) {
    return static_cast<int>(__atomic_load_n(&gPowerLevel, __ATOMIC_ACQUIRE));
}

#if BSXE_UAPI
IOService *bsxe::serviceProvider() { return gService; }
#endif
