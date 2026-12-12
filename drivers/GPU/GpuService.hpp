// SPDX-License-Identifier: MIT
#pragma once
#include "GpuBufferTypes.hpp"
#ifdef BIGSURF_GPU_SERVICE_HOST
// Host tests compile the production service state machine with instrumented
// kernel ports; the real ports are built/audited separately against the KDK.
#include "tests/ServicePorts.hpp"
#else
#include "GpuMmio.hpp"
#include "GpuRam.hpp"
#include <IOKit/IOCommandGate.h>
#include <IOKit/IOWorkLoop.h>
#endif

namespace BigSurfGpu {
struct MemorySnapshot {
    uint64_t generation=0, writes=0, barriers=0, externalUsers=0;
    Span window{};
    uint32_t buffers=0;
    uint32_t patWrites=0; // PAT index 3 entries programmed at initialization
    uint8_t pat=0;
    PatDecision patDecision=PatDecision::None;
    bool ready=false, faulted=false, powerIdle=false;
};
enum class ExercisePhase : uint32_t {
    Allocate, Acquire, Publish, Verify, AllocateDpt, VerifyDpt,
    Retire, DestroyDpt, Destroy, Complete
};
struct ExerciseEvent {
    uint32_t sequence=0, pages=0;
    ExercisePhase phase=ExercisePhase::Allocate;
    bool beginning=false;
    Result result=Result::NotReady;
    uint64_t elapsedUs=0;
    MemorySnapshot memory{};
};
// Synchronous observer: must not call back into Controller or MemoryService.
using ExerciseObserver = void (*)(void *, const ExerciseEvent &);

// Controller-private service. The controller holds its sleepable lifecycle
// mutex across these calls; callers must not already hold a workloop gate.
// Allocation/DMA preparation/completion run outside our command gate. Only
// register operations and mapping/consumer state transitions run inside it.
class MemoryService final {
public:
    MemoryService() : registers_(mmio_), io_(registers_), ggtt_(io_) {}
    MemoryService(const MemoryService &)=delete;
    MemoryService &operator=(const MemoryService &)=delete;
    // PatPolicy::Inspect (#36 K5 probe) reads PAT and reports the decision
    // without programming it; see LnlRegisters::prepareScanoutPat.
    Result initialize(IOPCIDevice *, IOService *, Span window, DmaMode, uint64_t generation,
                      PatPolicy = PatPolicy::Program);
    Result stop();
    // contiguous: one CPU-physically contiguous backing (IOKitRam::configure).
    Result create(uint64_t bytes, uint64_t alignment, BufferHandle &, bool contiguous = false);
    Result createDpt(BufferHandle source, BufferHandle &);
    // #103: bind source's pages a second time at another GPU address (aligned
    // to alignment), for a plane that alternates between two addresses of one
    // CPU buffer. The source stays pinned until the alias is destroyed.
    Result createAlias(BufferHandle source, uint64_t alignment, BufferHandle &, uint64_t &gpuAddress);
    Result acquire(BufferHandle, BufferView &);
    // Caller must first synchronize CPU producers; this fences only the caller.
    Result publish(BufferHandle);
    Result verify(BufferHandle);
    // Read-only, under FORCEWAKE: every GGTT entry of the inherited plane's
    // span must be the firmware's stolen mapping, DM|present with DSM offset
    // stolenOffset + i*4K (Linux xe_initial_plane.c:94-104 checks the first
    // entry's DM bit; this checks every page). Conflict on any other entry.
    Result verifyInherited(Span gpu, uint64_t stolenOffset);
    MemorySnapshot snapshot() const;
    // Bounded, one-shot diagnostic. Requires an initialized, otherwise unused
    // service. It never programs a plane or submits GPU commands.
    Result exercise(ExerciseObserver, void *context);
    // Caller asserts that this particular display use has retired in hardware.
    // Mere completion of CPU drawing or issuance of a plane update is not enough.
    Result retire(BufferHandle);
    Result destroy(BufferHandle);
private:
    struct Slot {
        Slot(Ggtt &table, bool aliased) : buffer(aliased ? static_cast<RamIo &>(alias) : ram, table) {}
        IOKitRam ram;
        AliasRam alias;
        RamBuffer buffer;
        uint64_t id=0, bytes=0, alignment=0, parent=0;
        uint32_t externalUsers=0;
        bool aliased=false;
    };
    enum class Action { Initialize, Bind, Unmap, Acquire, Retire, Verify, Publish, VerifyInherited };
    struct Request { MemoryService *service; Action action; Slot *slot; Result result; Span span; uint64_t stolen; };
    static IOReturn gated(OSObject *,void *,void *,void *,void *);
    Result invoke(Action, Slot * = nullptr, Span = {}, uint64_t stolen = 0);
    Result checkInherited(Span, uint64_t stolen);
    Result beginPower();
    Result endPower(Result);
    Result createSlot(uint64_t bytes, uint64_t alignment, Slot *source, BufferHandle &, bool contiguous = false,
                      bool alias = false);
    Slot *find(BufferHandle) const;
    IOKitMmio mmio_;
    LnlRegisters registers_;
    DisplayGgttIo io_;
    Ggtt ggtt_;
    IOWorkLoop *loop_=nullptr;
    IOCommandGate *gate_=nullptr;
    IOPCIDevice *device_=nullptr; // Controller retains/open-owns the provider.
    Span window_{};
    DmaMode mode_=DmaMode::DeviceMapped;
    PatPolicy patPolicy_=PatPolicy::Program;
    Slot *slots_[8]{};
    uint64_t next_=1;
    uint64_t generation_=0;
    uint8_t pat_=0;
    bool primary_=false,media_=false,ready_=false;
    bool exercised_=false;
};
}
