// SPDX-License-Identifier: MIT
#pragma once
#include "DisplayCore.hpp"

namespace BigSurfDisplay {
// Required across capture, RAM publication, surface programming and retirement.
// The concrete owner must hold display power, prevent reset/modeset, exclude
// PSR/FBC/DC transitions, quiesce pending updates, exclude scaler/joiner use,
// and qualify inherited clocks/DDB/watermarks for RAM.
// This is stronger than a GT FORCEWAKE lease. No helper fabricates that lease.
class PlaneLease {
public:
    virtual Status ready(uint8_t pipe) const = 0;
protected:
    ~PlaneLease() = default;
};
struct PlaneSnapshot {
    uint32_t control=0, stride=0, position=0, size=0, surface=0, offset=0;
    uint32_t live=0, color=0, chicken=0, pipeSource=0, transcoder=0;
    uint32_t htotal=0, vtotal=0;
    // Pipe scaler 1 (pfit) of this pipe: PS_CTRL, PS_WIN_POS, PS_WIN_SZ.
    // Inherited and preserved, never written (#36).
    uint32_t scaler=0, scalerPosition=0, scalerSize=0;
    bool scaled() const {return (scaler&0x80000000U)!=0;}
};
// Read-only primitives shared with initial pending-state retirement. Caller
// holds actual pipe power/exclusion; reading alone does not acquire PlaneLease.
Status readInheritedPlaneSnapshot(Registers &,uint8_t pipe,PlaneSnapshot &);
bool samePlaneConfiguration(const PlaneSnapshot &,const PlaneSnapshot &);
// check (optional) names the first failed check (#46): plane-ctl, plane-size,
// plane-stride, pipesrc, timing, scaler, scaler-window, active-area,
// surface-range, surface, live; nullptr when it passes.
Status validateInheritedPlaneSnapshot(const PlaneSnapshot &,const Scanout &,uint64_t gpuAddress,
                                       bool requireLive=true,const char **check=nullptr);
enum class RelocationState : uint8_t { Empty, Captured, Armed, Retired, Faulted };
// #103: the source geometry a runtime mode switch writes on the scaled plane:
// PIPESRC, PLANE_SIZE, PLANE_STRIDE and pipe scaler 1's PS_VPHASE/PS_HPHASE.
struct PlaneGeometry { uint32_t pipeSource=0,size=0,stride=0,verticalPhase=0,horizontalPhase=0; };
// Scaler 1 phase registers of a pipe (not part of PlaneSnapshot).
Status readScalerPhases(Registers &,uint8_t pipe,uint32_t &vertical,uint32_t &horizontal);
struct PlaneRetirement {
    uint32_t previousSurface=0, currentSurface=0, observedFrame=0, retiredFrame=0;
};

// Xe2/LNL primary plane, pipes A/B. Only a linear, unrotated XRGB8888 surface
// with zero offset and no plane scaling is accepted. The plane must equal the
// pipe source (PIPESRC); with the inherited pipe scaler that is the scaler
// input and its window lies inside the transcoder's active area, otherwise
// the source equals the active area. Format/timing/stride/control
// registers are never rewritten: the sole write is PLANE_SURF.
class InheritedPlane final {
public:
    InheritedPlane(Registers &r, Delay &d, PlaneLease &lease,uint8_t pipe)
        : registers_(r),delay_(d),lease_(lease),pipe_(pipe) {}
    InheritedPlane(const InheritedPlane &)=delete;
    InheritedPlane &operator=(const InheritedPlane &)=delete;
    // expectedGpuAddress must independently match the captured GOP aperture
    // offset. expected describes its checked CPU aperture and visible geometry.
    Status capture(const Scanout &expected,uint64_t expectedGpuAddress);
    // RAM must already be pinned, published and mapped in the shared GGTT.
    // Caller retains both old and new storage until retirement succeeds. A
    // failed write may have landed; attemptedWrite() covers that ambiguity.
    Status relocate(uint64_t gpuAddress,uint64_t bytes,uint32_t timeoutUs,
                    PlaneRetirement &);
    // #44: after a failed relocate whose write may have landed, write the
    // captured surface back and prove its two-frame retirement. Only with the
    // configuration captured before the flip, under a ready lease (a Busy one
    // is polled to the deadline), and only while PLANE_SURF and the live latch
    // hold one of this transaction's two addresses. Retired on success.
    Status revert(uint32_t timeoutUs,PlaneRetirement &);
    // #103: after a retired relocate (the plane scans RAM), change the source
    // geometry and the surface together at one vblank: PS_CTRL, PS_VPHASE,
    // PS_HPHASE, PS_WIN_POS, PS_WIN_SZ (unchanged values except the phases;
    // WIN_SZ arms the scaler), PIPESRC, PLANE_STRIDE, PLANE_SIZE, PLANE_SURF
    // (arms the plane), written a quiet interval after a frame counter edge
    // (vblank evasion, intel_vblank_evade). gpuAddress must be another GGTT
    // binding of the same RAM, so PLANE_SURFLIVE proves the latch. The caller
    // checked the lease immediately before and has already retargeted it to
    // the target configuration; the pre-write check here reads the registers
    // without it. After the writes the latch is awaited without the lease
    // (double-buffered values may read pending until then), then read back
    // and retired as relocate (two frames, lease Busy polled to the deadline).
    Status reconfigure(const PlaneGeometry &target,uint64_t gpuAddress,uint32_t frameUs,uint32_t timeoutUs,
                       PlaneRetirement &);
    // After a failed reconfigure whose writes may have landed: the previous
    // geometry and surface back, under the lease the caller has retargeted
    // to it. Only while every changed field and both surface registers hold
    // either transaction value. Retired on success.
    Status revertGeometry(uint32_t frameUs,uint32_t timeoutUs,PlaneRetirement &);
    // D4b: the zero-copy flip. One PLANE_SURF write (PLANE_CTL and the
    // geometry hold their values; it arms the plane for the next vblank, as
    // skl_plane_update_arm's last write) and one PLANE_SURFLIVE read. The
    // caller checked the address and serializes them with reconfigure.
    Status flip(uint32_t address);
    Status live(uint32_t &address);
    // The last reconfigure reached its writes and has not retired or been
    // reverted: only then does revertGeometry apply.
    bool geometryWritten() const { return reconfiguring_; }
    // The geometry before the last reconfigure (with its read phases).
    const PlaneGeometry &previousGeometry() const { return previous_; }
    // The last reconfigure/revert's writes straddled a frame counter edge.
    bool torn() const { return torn_; }
    RelocationState state() const { return state_; }
    // Lease Busy results of the last relocate/revert (before and after the
    // write) and the busyCheck name of the latest one (nullptr: none).
    uint32_t busyCount() const { return busyCount_; }
    const char *busyName() const { return busyName_; }
    // The last relocate retired on a latch verified under a ready lease while
    // the closing lease re-check stayed Busy to the deadline.
    bool latchedLeaseBusy() const { return latchedBusy_; }
    bool attemptedWrite() const { return attemptedWrite_; }
    const PlaneSnapshot &snapshot() const { return captured_; }
private:
    Registers &registers_; Delay &delay_; PlaneLease &lease_; uint8_t pipe_;
    PlaneSnapshot captured_{};
    uint64_t requiredBytes_=0;
    RelocationState state_=RelocationState::Empty;
    bool attemptedWrite_=false;
    uint64_t target_=0; // the last written address, for revert
    uint32_t busyCount_=0;const char *busyName_=nullptr;bool latchedBusy_=false;
    PlaneSnapshot before_{}; // the configuration a reconfigure started from
    PlaneGeometry previous_{},written_{};
    uint32_t reconfigureFrom_=0; // the surface the reconfigure started from
    bool reconfiguring_=false,torn_=false;
    Status evade(uint32_t frameUs,uint64_t started,uint64_t &previous,uint32_t timeoutUs,uint32_t &frame);
    Status writeGeometry(const PlaneSnapshot &config,const PlaneGeometry &,uint32_t surface,uint32_t frame,
                         uint32_t frameUs);
    Status awaitLatch(uint32_t surface,uint64_t started,uint64_t &previous,uint32_t timeoutUs);
    Status readBack(const PlaneGeometry &,uint32_t surface);
    Status leaseReady(bool &busy);
    Status read(PlaneSnapshot &,bool *leaseBusy=nullptr);
    // Two-frame retirement of target (PLANE_SURF already posted) from `from`.
    Status retire(uint32_t target,uint32_t from,uint64_t started,uint64_t previous,
                  uint32_t timeoutUs,PlaneRetirement &);
    Status fail(Status error) { state_=RelocationState::Faulted; return error; }
};
}
