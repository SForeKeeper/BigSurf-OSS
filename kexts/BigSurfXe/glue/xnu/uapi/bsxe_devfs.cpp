// SPDX-License-Identifier: MIT
// BigSurfXe device-node transport for profiles that expose the userspace DRM window.
//
// The d2 build compiles this file in place of the vendored NullMoth shim/nullmoth/xnu/nmx_devfs.cpp (build-config
// stage_profiles.d2.exclude; d0/d1 keep the vendored file and never compile glue/xnu/uapi). It provides the same C
// symbols (bsdcompat/include/nmx_xnu.h "device nodes"), so the LinuxKPI side (nmx_linux_cdev.c make_dev_s, nmx_mmap)
// links unchanged, and keeps NullMoth's design: one cdevsw for every node; clone nodes, so each open() gets a minor
// of its own (node minors 0..255, open minors 256..65535) with NullMoth-Xe 0014's free rule; the irq_check repair
// after every entry point; mmap(2) replaced by the 'N' 0x40/0x41 ioctl pair (a kext cannot implement it).
//
// What D2 adds around it:
//   - every entry point passes the uAPI gate (UapiGate::enter/leave: admission by window state, in-flight slots
//     for the 1 Hz overrun monitor) and, after open, holds a reference on its OpenTable record;
//   - open: 32-bit callers EINVAL; the record keeps a task reference (identity), pid and name as labels;
//   - ioctl: the section 5.2.3 filter in rule order (UapiFilter), DEBUG_DUMP for root only, MUNMAP only from the
//     opener's task, ETIME/ERESTART counted;
//   - close while the gate is frozen (quarantine, release) frees the BigSurf record only and never calls the driver;
//   - node lifetime: drm-kmod makes the minors' nodes in drm_minor_alloc (drm_sysfs_minor_alloc -> drm_dev_alias ->
//     make_dev_s -> nmx_xnu_devfs_make) when xe creates its drm_device, long before sub-stage U. Here that call only
//     records the node; U's open body publishes it last (uapiNodesPublish: all or none, so a failure fails U; the
//     gate refuses it ENXIO until it opens a moment later) and it is removed when the gate is revoked or frozen
//     (uapiNodesRemove), so /dev/dri exists only for an open window. Modes are OD6's: renderD* 0660
//     root:admin, card* 0600 root:wheel; any other node is refused (no accel node in D2);
//   - nmx_xnu_map_user: the page guard (every page outside BAR2 with BAR2 bounds known, and a page of the NullMoth
//     page pool, which TTM's pages come from); otherwise EFAULT, umap-refused-bar2 / umap-refused-foreign.
#include <sys/types.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/uio.h>
#include <sys/fcntl.h>
#include <sys/kauth.h>
#include <sys/proc.h>
#include <sys/vnode.h>
#include <miscfs/devfs/devfs.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOMultiMemoryDescriptor.h>
#include <IOKit/IOLocks.h>
#include <kern/thread.h>
#include <libkern/OSAtomic.h>

#include "Core.hpp"
#include "UapiClose.hpp"
#include "bsxe_boost.h"
#include "bsxe_busy.h"
#include "bsxe_hooks.h"
#include "bsxe_stage_xe.h"
#include "bsxe_uapi.hpp"
#include "nmx_xnu.h"

/* Exported to kexts (Mach.exports task_reference/task_deallocate/thread_tid; Unsupported.exports get_task_map,
   vm_deallocate, kauth_cred_issuser) but not declared in Kernel.framework's headers. */
extern "C" {
void task_reference(task_t task);
void task_deallocate(task_t task);
vm_map_t get_task_map(task_t task);
kern_return_t vm_deallocate(vm_map_t target, vm_offset_t address, vm_size_t size);
uint64_t thread_tid(thread_t thread);
int kauth_cred_issuser(kauth_cred_t cred);
int bsxe_map_phys_check(uint64_t pa, size_t size);
void bsxe_page_note_umap(unsigned long long pa);   // #676 readout (fork edit E-NMX-STALE-CLASS, nmx_page.c)
void nmx_crit_debug(int *nest, int *saved, void **who, void **self);
}

using namespace bsxe;

namespace bsxe {
UapiGate gUapiGate;
}

namespace {

constexpr int kNodeMinors = 256;
constexpr int kOpenMinorMax = 65536;
constexpr uint32_t kGidWheel = 0;
constexpr uint32_t kGidAdmin = 80;

// A DRM minor's node: recorded at nmx_xnu_devfs_make, in /dev only while the gate is Open.
struct Node {
    void *cookie;    // LinuxKPI cookie (struct cdev *), handed to nmx_cdev_open; null = free slot
    void *devfs;     // devfs handle while published
    char path[32];   // "dri/renderD128"
    uint32_t uid, gid;
    int mode;
};

int gMajor = -1;
IOLock *gLock;       // clone minors and node cookies (taken by devfs's clone callback: never held across devfs)
IOLock *gNodeLock;   // node publication (held across devfs_make_node_clone/devfs_remove)
IOLock *gTableLock;  // gTable
Node gNodes[kNodeMinors];
uint16_t gOpenNode[kOpenMinorMax];   // open minor -> node minor + 1 (0 = free)
uint8_t gOpenActive[kOpenMinorMax];  // 1 while an open() of that minor succeeded and is not closed
int gOpenNext = kNodeMinors;
OpenTable gTable;
UapiFilter gFilter;
// Close timing behind debug.bigsurfxe_slow_close (glue/core/UapiClose.hpp). gClosePhases is lock-free and usable
// from zeroed storage, so the fork edits' hooks may run whenever a close does; gCloseLog is under gTableLock.
ClosePhases gClosePhases;
CloseLog gCloseLog;
static_assert(BSXE_CLOSE_INFLIGHT_WAIT == static_cast<int>(ClosePhase::InflightWait) &&
                  BSXE_CLOSE_USERPTR_QUIESCE == static_cast<int>(ClosePhase::UserptrQuiesce) &&
                  BSXE_CLOSE_VM == static_cast<int>(ClosePhase::VmClose) &&
                  BSXE_CLOSE_GEM == static_cast<int>(ClosePhase::GemRelease) &&
                  BSXE_CLOSE_PHASES == static_cast<int>(kClosePhases),
              "bsxe_hooks.h BSXE_CLOSE_* are core ClosePhase; the fork edits pass these numbers");

// XNU's minor()/makedev() macros mix dev_t (int) and unsigned arithmetic; these keep -Wsign-conversion quiet.
int devMinor(dev_t d) { return static_cast<int>(static_cast<uint32_t>(d) & 0xffffffu); }
dev_t devMake(int maj, int mnr) {
    return static_cast<dev_t>((static_cast<uint32_t>(maj) << 24) | static_cast<uint32_t>(mnr));
}

// cdevsw slots D2 does not serve (XNU's eno_* stubs are declared with empty parameter lists).
int noWrite(dev_t, struct uio *, int) { return ENODEV; }
int noStop(struct tty *, int) { return 0; }
int noReset(int) { return 0; }

uint64_t threadKey() { return reinterpret_cast<uint64_t>(current_thread()); }
uint64_t threadLabel() { return thread_tid(current_thread()); }

// An entry that met Suspended sleeps here until the mode changes (uapiGateWake), interruptibly: a signal
// ends the entry EINTR, which libdrm's drmIoctl retries like Linux's restarted call after the thaw.
char gResumeEvent;
int waitOpen(void *) {
    if (!gLock) return kENXIO;
    int err = 0;
    IOLockLock(gLock);
    while (gUapiGate.mode() == UapiGateMode::Suspended)
        if (IOLockSleep(gLock, &gResumeEvent, THREAD_INTERRUPTIBLE) == THREAD_INTERRUPTED) {
            err = kEINTR;
            break;
        }
    IOLockUnlock(gLock);
    return err;
}

// A close admitted while Suspended would reach xe with the GuC down: xe_file_close kills its exec queues through
// the CT. Linux's process freezer prevents that call. XNU closes cannot fail, so they wait uninterruptibly outside
// the gate until resume; UapiGate::enterCloseWaiting closes the race with a suspend that starts after this wait.
void waitCloseOpen(void *) {
    if (!gLock) return;
    IOLockLock(gLock);
    while (gUapiGate.mode() == UapiGateMode::Suspended) IOLockSleep(gLock, &gResumeEvent, THREAD_UNINT);
    IOLockUnlock(gLock);
}

void closeEnter(int m, UapiTicket &t) {
    gUapiGate.enterCloseWaiting(threadKey(), threadLabel(), m, uapiBootMs, t, waitCloseOpen, nullptr);
}

int gateEnter(UapiKind kind, int m, uint64_t deadline, UapiTicket &t) {
    return gUapiGate.enterWaiting(kind, threadKey(), threadLabel(), m, uapiBootMs, deadline, t, waitOpen, nullptr);
}

// OD6. False for any node D2 does not serve.
bool nodePolicy(const char *path, uint32_t &uid, uint32_t &gid, int &mode) {
    auto prefixed = [path](const char *p) {
        size_t i = 0;
        for (; p[i]; ++i)
            if (path[i] != p[i]) return false;
        return path[i] != 0;
    };
    uid = 0;
    if (prefixed("dri/renderD")) {
        gid = kGidAdmin;
        mode = 0660;
        return true;
    }
    if (prefixed("dri/card")) {
        gid = kGidWheel;
        mode = 0600;
        return true;
    }
    return false;
}

// ---- clone minors ---------------------------------------------------------------------------------------------------

int clone_minor(dev_t dev, int action) {
    int node = devMinor(dev);
    if (action == DEVFS_CLONE_ALLOC) {
        IOLockLock(gLock);
        for (int tries = 0; tries < kOpenMinorMax - kNodeMinors; tries++) {
            int m = gOpenNext;
            gOpenNext = (gOpenNext + 1 < kOpenMinorMax) ? gOpenNext + 1 : kNodeMinors;
            if (gOpenNode[m] == 0) {
                gOpenNode[m] = static_cast<uint16_t>(node + 1);
                IOLockUnlock(gLock);
                return m;
            }
        }
        IOLockUnlock(gLock);
        return -1;
    }
    // DEVFS_CLONE_FREE (NullMoth-Xe 0014): a minor never opened, or already closed, is released here; an open minor
    // is released by close(), which comes first.
    IOLockLock(gLock);
    if (node >= kNodeMinors && node < kOpenMinorMax && !gOpenActive[node]) gOpenNode[node] = 0;
    IOLockUnlock(gLock);
    return 0;
}

void *cookieForOpen(int m) {
    void *cookie = nullptr;
    IOLockLock(gLock);
    if (m >= kNodeMinors && m < kOpenMinorMax && gOpenNode[m]) cookie = gNodes[gOpenNode[m] - 1].cookie;
    IOLockUnlock(gLock);
    return cookie;
}

void freeMinor(int m) {
    IOLockLock(gLock);
    if (m >= kNodeMinors && m < kOpenMinorMax) {
        gOpenNode[m] = 0;
        gOpenActive[m] = 0;
    }
    IOLockUnlock(gLock);
}

// ---- entry point helpers ------------------------------------------------------------------------------------------

bool irqsOn() {
    unsigned long fl;
    __asm__ __volatile__("pushfq; popq %0" : "=r"(fl));
    return (fl & 0x200) != 0;
}

// A driver call must hand the thread back with interrupts enabled (a thread returning to user space with them off
// died at exit: workq_exit -> "unsafe thread_call_cancel_wait"). Name the call, count it, turn them back on.
void irqCheck(const char *what, unsigned long cmd) {
    if (irqsOn()) return;
    int nest, saved;
    void *who, *self;
    nmx_crit_debug(&nest, &saved, &who, &self);
    IOLog("BigSurfXe devfs: IRQ LEAK: %s (cmd 0x%lx) returned with interrupts disabled (crit nest %d saved %d who %p, "
          "nmx_critical_enter at %p); re-enabling\n", what, cmd, nest, saved, who, self);
    __asm__ __volatile__("sti" ::: "memory");
    gUapiGate.count(UapiCounter::IrqLeaks);
}

int tableAcquire(int m) {
    IOLockLock(gTableLock);
    int rc = gTable.acquire(m);
    IOLockUnlock(gTableLock);
    return rc;
}

void tableRelease(int m) {
    IOLockLock(gTableLock);
    gTable.release(m);
    IOLockUnlock(gTableLock);
}

void logRefused(uint32_t cmd, int err) {
    const unsigned n = gUapiGate.noteRefused(cmd);
    if (n == 0) return;
    char pairs[48];
    Text t(pairs, sizeof pairs);
    t.put("cmd=");
    t.putHex(cmd);
    t.put(" n=");
    t.putUnsigned(n);
    bsxe_log_v1("uapi-refused", -err, pairs);
}

// ---- entry points -------------------------------------------------------------------------------------------------

int bsxeOpen(dev_t dev, int flags, int, struct proc *p) {
    const int m = devMinor(dev);
    UapiTicket t;
    int err = gateEnter(UapiKind::Open, m, kUapiNoDeadline, t);
    if (err) {
        gUapiGate.count(UapiCounter::OpensRefused);
        freeMinor(m);
        return err;
    }
    void *cookie = cookieForOpen(m);
    if (cookie == nullptr) {
        err = ENXIO;
    } else if (p && !proc_is64bit(p)) {
        err = EINVAL;  // section 2.1: the uAPI is 64-bit only. No proc: the user client's open (nmx_xnu_uc_open),
                       // whose caller BigSurfXeAccel::newUserClient already admitted (64-bit included; AUDIT-OV F-15)
    }
    task_t task = current_task();
    if (!err) {
        char name[17];
        proc_selfname(name, sizeof name);
        task_reference(task);
        IOLockLock(gTableLock);
        err = gTable.insert(m, task, proc_selfpid(), name);
        IOLockUnlock(gTableLock);
        if (err) {
            task_deallocate(task);
        } else {
            err = nmx_cdev_open(cookie, m, flags);
            irqCheck("open", 0);
            if (err) {
                const void *held = nullptr;
                IOLockLock(gTableLock);
                gTable.remove(m, held);
                IOLockUnlock(gTableLock);
                if (held) task_deallocate(static_cast<task_t>(const_cast<void *>(held)));
            }
        }
    }
    if (err) {
        gUapiGate.count(UapiCounter::OpensRefused);
        freeMinor(m);
    } else {
        IOLockLock(gLock);
        gOpenActive[m] = 1;
        IOLockUnlock(gLock);
        gUapiGate.count(UapiCounter::OpensLive);
        gUapiGate.count(UapiCounter::OpensTotal);
    }
    gUapiGate.leave(t);
    return err;
}

// The node's d_close (the last close of an open's file, at the latest when its process exits) and the user
// client's close (nmx_xnu_uc_close). Runs on the closing thread and sleeps. It has no time limit and cannot be
// interrupted: it waits for the open's other entries, then the driver releases everything the file owns
// (nmx_cdev_close -> drm_release -> xe_file_close), which waits for the file's jobs still on the engines. The
// window monitor never quarantines for it (uapiEntryOverdue); Linux's drm_release is unbounded in the same way and
// delays only the closing process.
//
// Timed for debug.bigsurfxe_slow_close: the whole call here, the driver's phases through bsxe_close_t0 /
// bsxe_close_span on this thread. A close costs two clock reads here and one pair per driver phase.
int bsxeClose(dev_t dev, int flags, int, struct proc *) {
    const int m = devMinor(dev);
    UapiTicket t;
    closeEnter(m, t);
    // From the gate's admission, the instant the monitor's age of this entry starts.
    const uint64_t key = threadKey();
    const uint64_t began = uapiBootNs();
    const int timed = gClosePhases.begin(key);
    CloseSample sample{};
    uint32_t refs = 0;
    IOLockLock(gTableLock);
    const int rc = gTable.beginClose(m, refs);
    IOLockUnlock(gTableLock);
    int err = 0;
    if (rc == 0) {
        // The fd path cannot race (XNU holds a fileproc reference across a call); the user client (K3) can.
        // beginClose stopped new entries, so a count of 0 stays 0 and only a close that waits reads the clock.
        const bool waited = refs != 0;
        for (;;) {
            IOLockLock(gTableLock);
            refs = gTable.refs(m);
            IOLockUnlock(gTableLock);
            if (refs == 0) break;
            IOSleep(1);
        }
        if (waited) gClosePhases.add(key, static_cast<unsigned>(ClosePhase::InflightWait), uapiBootNs() - began);
        if (!gUapiGate.recordOnly(t)) {  // re-read after the wait: a freeze meanwhile makes this close record-only
            err = nmx_cdev_close(m, flags);
            irqCheck("close", 0);
        }
        // recordOnly (quarantine or release): the drm_file and any user mapping stay as they are, never freed.
        gClosePhases.end(timed, sample.phaseNs);
        sample.totalNs = uapiBootNs() - began;
        sample.tid = threadLabel();
        const void *held = nullptr;
        IOLockLock(gTableLock);
        if (const OpenRecord *r = gTable.find(m)) sample.pid = static_cast<uint64_t>(r->pid);
        gTable.remove(m, held);
        gCloseLog.finish(sample);
        IOLockUnlock(gTableLock);
        if (held) task_deallocate(static_cast<task_t>(const_cast<void *>(held)));
        gUapiGate.count(UapiCounter::OpensLive, -1);
    } else {
        gClosePhases.end(timed, sample.phaseNs);  // no such open: nothing ran, the slot only goes back
    }
    freeMinor(m);
    gUapiGate.leave(t);
    return err;
}

int bsxeIoctl(dev_t dev, u_long cmdLong, caddr_t data, int fflag, struct proc *) {
    const int m = devMinor(dev);
    const uint32_t cmd = static_cast<uint32_t>(cmdLong);
    const bool root = kauth_cred_issuser(kauth_cred_get()) != 0;
    const UapiDecision d = gFilter.classify(cmd, root);
    const size_t len = uapiIocLen(cmd);
    const uint64_t deadline =
        d.err == 0 && d.kind == UapiKind::Wait ? gFilter.waitDeadlineMs(cmd, data, len, uapiBootNs()) : kUapiNoDeadline;
    UapiTicket t;
    int err = gateEnter(d.err ? UapiKind::Ioctl : d.kind, m, deadline, t);
    if (err) return err;
    err = d.err;
    if (!err) err = gFilter.checkArgs(cmd, data, len);
    if (err) {
        gUapiGate.count(UapiCounter::IoctlRefused);
        if (d.logRefusal) logRefused(cmd, err);
        gUapiGate.leave(t);
        return err;
    }
    if (cmd == gFilter.commands().nmxMunmap) {
        // section 2.1: the record's task is the opener's; a mapping is released only by it (or by close)
        IOLockLock(gTableLock);
        const bool owner = gTable.ownedBy(m, current_task());
        IOLockUnlock(gTableLock);
        if (!owner) {
            gUapiGate.leave(t);
            return EINVAL;
        }
    }
    err = tableAcquire(m);
    if (err) {
        gUapiGate.leave(t);
        return err;
    }
    gUapiGate.count(UapiCounter::Ioctls);
    err = nmx_cdev_ioctl(m, cmdLong, data, fflag);
    irqCheck("ioctl", cmdLong);
    tableRelease(m);
    const bool wait = d.kind == UapiKind::Wait;
    const UapiResult r = uapiMapResult(wait, err, wait && gUapiGate.aborted(t));
    if (r.etime) gUapiGate.count(UapiCounter::IoctlEtime);
    if (r.restart) gUapiGate.count(UapiCounter::IoctlRestart);
    gUapiGate.leave(t);
    if (wait) nmx_thread_abort_clear();  // after leave, so no abort can name this entry any more
    return r.err;
}

// read: the driver's read handler copies straight to the caller's buffer (Linux copy_to_user), so it gets the
// current user segment of the uio. Gated as an ioctl-kind entry.
int bsxeRead(dev_t dev, struct uio *uio, int ioflag) {
    const int m = devMinor(dev);
    if (uio_resid(uio) <= 0) return 0;
    if (!uio_isuserspace(uio)) return EFAULT;
    UapiTicket t;
    int err = gateEnter(UapiKind::Ioctl, m, kUapiNoDeadline, t);
    if (err) return err;
    err = tableAcquire(m);
    if (!err) {
        size_t done = 0;
        err = nmx_cdev_read(m, static_cast<uint64_t>(uio_curriovbase(uio)), static_cast<size_t>(uio_curriovlen(uio)),
                            &done, (ioflag & IO_NDELAY) ? 1 : 0);
        irqCheck("read", 0);
        tableRelease(m);
        if (done > 0) uio_update(uio, static_cast<user_size_t>(done));
    }
    gUapiGate.leave(t);
    return err;
}

// select/poll: XNU keeps struct selinfo opaque to kexts, so no waiter can be recorded; readiness only. Not ready
// while Suspended (enter's kGateWaitOpen), without waiting.
int bsxeSelect(dev_t dev, int which, void *, struct proc *) {
    const int m = devMinor(dev);
    UapiTicket t;
    if (gUapiGate.enter(UapiKind::Ioctl, threadKey(), threadLabel(), m, uapiBootMs(), kUapiNoDeadline, t)) return 0;
    int ready = 0;
    if (tableAcquire(m) == 0) {
        const int events = which == FREAD ? 0x0001 /* POLLIN */ : which == FWRITE ? 0x0004 /* POLLOUT */ : 0x0002;
        ready = nmx_cdev_poll(m, events) != 0;
        irqCheck("select", 0);
        tableRelease(m);
    }
    gUapiGate.leave(t);
    return ready;
}

struct cdevsw gCdevsw = {
    /* d_open */ bsxeOpen,
    /* d_close */ bsxeClose,
    /* d_read */ bsxeRead,
    /* d_write */ noWrite,
    /* d_ioctl */ bsxeIoctl,
    /* d_stop */ noStop,
    /* d_reset */ noReset,
    /* d_ttys */ nullptr,
    /* d_select */ bsxeSelect,
    /* d_mmap */ eno_mmap,
    /* d_strategy */ eno_strat,
    /* d_reserved_1 */ eno_getc,
    /* d_reserved_2 */ eno_putc,
    /* d_type */ 0,
};

// ---- page guard callbacks -------------------------------------------------------------------------------------------

int guardBar2(void *, uint64_t pa) { return bsxe_map_phys_check(pa, PAGE_SIZE); }
// #676: a run page goes back to xnu when freed, so a user mapping over one is counted when it is made
// (debug.bigsurfxe_stale_refs umap-run); buffer objects use chunk pages, which never do.
bool guardOwned(void *, uint64_t pa) {
    if (bsxe_page_owned(pa) == 0) return false;
    bsxe_page_note_umap(pa);
    return true;
}

}  // namespace

// ---- nodes ------------------------------------------------------------------------------------------------------------

// bsxe_hooks.h, called by the fork edits E-CLOSE-PHASE-*, E-D2-CDEV-REF and E-NMX-USERPTR-QUIESCE on whatever
// thread reaches them, in thread context. Neither sleeps nor locks. A thread that is not inside bsxeClose gets 0
// and reads no clock.
extern "C" unsigned long long bsxe_close_t0(void) {
    if (!gClosePhases.timing(threadKey())) return 0;
    const uint64_t now = uapiBootNs();
    return now ? now : 1;  // 0 is "not timed"
}

extern "C" void bsxe_close_span(int phase, unsigned long long t0) {
    if (t0 == 0 || phase < 0) return;
    const uint64_t now = uapiBootNs();
    gClosePhases.add(threadKey(), static_cast<unsigned>(phase), now > t0 ? now - t0 : 0);
}

extern "C" int nmx_xnu_devfs_init(void) {
    gLock = IOLockAlloc();
    gNodeLock = IOLockAlloc();
    gTableLock = IOLockAlloc();
    if (!gLock || !gNodeLock || !gTableLock) {
        if (gLock) IOLockFree(gLock);
        if (gNodeLock) IOLockFree(gNodeLock);
        if (gTableLock) IOLockFree(gTableLock);
        gLock = gNodeLock = gTableLock = nullptr;
        return ENOMEM;
    }
    gTable.init();
    bsxe_uapi_commands cmds;
    byteZero(&cmds, sizeof cmds);
    bsxe_uapi_commands_fill(&cmds);
    if (!gFilter.init(cmds)) IOLog("BigSurfXe devfs: uAPI command table unusable; every ioctl is refused\n");
    gMajor = cdevsw_add(-1, &gCdevsw);
    if (gMajor < 0) {
        IOLockFree(gLock);
        IOLockFree(gNodeLock);
        IOLockFree(gTableLock);
        gLock = gNodeLock = gTableLock = nullptr;
        return ENXIO;
    }
    return 0;
}

extern "C" int nmx_xnu_devfs_busy(void) {
    if (!gLock) return 0;
    int busy = 0;
    IOLockLock(gLock);
    for (int m = kNodeMinors; m < kOpenMinorMax; m++)
        if (gOpenNode[m]) busy++;
    IOLockUnlock(gLock);
    return busy;
}

extern "C" void nmx_xnu_devfs_fini(void) {
    if (gMajor >= 0) cdevsw_remove(gMajor, &gCdevsw);
    gMajor = -1;
    if (gLock) IOLockFree(gLock);
    if (gNodeLock) IOLockFree(gNodeLock);
    if (gTableLock) IOLockFree(gTableLock);
    gLock = gNodeLock = gTableLock = nullptr;
}

namespace bsxe {

namespace {

// Under gNodeLock only: devfs's clone callback takes gLock, never gNodeLock.
void removeNodesLocked() {
    for (Node &n : gNodes)
        if (n.devfs) {
            devfs_remove(n.devfs);
            n.devfs = nullptr;
        }
}

}  // namespace

// U's open body (StageXe::uapiPublish): every recorded node into /dev, or none. A gate frozen meanwhile (the body
// overran its watchdog) publishes nothing; a freeze after this removes them (uapiGateSet takes gNodeLock after it).
int uapiNodesPublish() {
    if (!gNodeLock || gMajor < 0) return -ENXIO;
    int err = 0;
    IOLockLock(gNodeLock);
    if (gUapiGate.mode() == UapiGateMode::Frozen) err = -ENXIO;
    for (int i = 0; i < kNodeMinors && !err; ++i) {
        Node &n = gNodes[i];
        if (!n.cookie || n.devfs) continue;
        n.devfs = devfs_make_node_clone(devMake(gMajor, i), DEVFS_CHAR, n.uid, n.gid, n.mode, clone_minor, "%s", n.path);
        if (!n.devfs) err = -ENXIO;
    }
    if (err) removeNodesLocked();
    IOLockUnlock(gNodeLock);
    return err;
}

void uapiGateWake() {
    if (!gLock) return;
    IOLockLock(gLock);
    IOLockWakeup(gLock, &gResumeEvent, false);
    IOLockUnlock(gLock);
}

// A Wait in flight at the suspend drain is interrupted like Linux's freezer does it (fake signal, -ERESTARTSYS):
// bsxeIoctl answers ERESTART, XNU restarts the call, and it waits in waitOpen until uapiGateResume.
static void uapiAbortWait(void *, const UapiWaitRef &w) {
    UapiWaitRef ref = w;
    nmx_thread_abort_wait(
        reinterpret_cast<void *>(w.threadKey), w.tid,
        [](void *c) { return gUapiGate.waitInFlight(*static_cast<const UapiWaitRef *>(c)) ? 1 : 0; }, &ref);
}

uint64_t uapiGateSuspend(unsigned timeoutMs) {
    return gUapiGate.suspend(timeoutMs, [](void *) { IOSleep(1); }, nullptr, uapiAbortWait);
}

void uapiGateResume() {
    gUapiGate.setMode(UapiGateMode::Open);
    uapiGateWake();
}

void uapiNodesRemove() {
    if (!gNodeLock || gMajor < 0) return;
    IOLockLock(gNodeLock);
    removeNodesLocked();
    IOLockUnlock(gNodeLock);
}

// #624 stage 5, debug.bigsurfxe_kill_queue: the kill pass runs as an ioctl-kind entry with no open (minor -1), so it
// is refused ENXIO unless the window is Open and the device cannot be handed back while it runs (quiet() counts it).
int uapiKillQueue(int pid) {
    UapiTicket t;
    int err = gateEnter(UapiKind::Ioctl, -1, kUapiNoDeadline, t);
    if (err) return err;
    err = bsxe_kill_queue(pid, kauth_cred_issuser(kauth_cred_get()) != 0);
    irqCheck("kill-queue", 0);
    gUapiGate.leave(t);
    return err;
}

// The sysctl thread can enter before stage 1 or during suspend. Admission pins the running port while the
// clock is raised. XNU userland_sysctl replays EAGAIN, so busy or suspended actions return EBUSY.
int uapiAnimationHint() {
    UapiTicket t;
    const int err = gUapiGate.enter(UapiKind::Ioctl, threadKey(), threadLabel(), -1, uapiBootMs(), kUapiNoDeadline, t);
    if (err) return (err == kGateWaitOpen || err == EAGAIN) ? EBUSY : err;
    const int rc = bsxe_boost_animation_hint();
    gUapiGate.leave(t);
    return rc == -EAGAIN ? EBUSY : -rc;
}

// #428, debug.bigsurfxe_clients: the read runs as an ioctl-kind entry with no open, as the kill pass above, so the
// device cannot be handed back while xe's file list and queues are walked. Returns the text's length or -errno.
extern "C" int bsxe_clients_copy(char *buf, unsigned long size);
int uapiClients(char *buf, unsigned long size) {
    UapiTicket t;
    int err = gateEnter(UapiKind::Ioctl, -1, kUapiNoDeadline, t);
    if (err) return -err;
    const int n = bsxe_clients_copy(buf, size);
    gUapiGate.leave(t);
    return n;
}

// debug.bigsurfxe_gt_freq (#1045): GT 0's frequency sample as an ioctl-kind entry with no open, as uapiClients above,
// so the device cannot be handed back while xe's GuC PC and MMIO are read. Not counted as an ioctl.
int uapiGtFreq(::bsxe_sx_gt_sample &out, int &sampleErr) {
    UapiTicket t;
    int err = gateEnter(UapiKind::Ioctl, -1, kUapiNoDeadline, t);
    if (err) return err;
    sampleErr = bsxe_sx_gt_read(0, &out);
    gUapiGate.leave(t);
    return 0;
}

// The window monitor's period for closes (bsxe_service.hpp). The gate counts each slow close once; the count is
// kept with the finished closes under the table lock. Before the transport is set up there is nothing to count.
void uapiNoteSlowCloses() {
    if (!gTableLock) return;
    UapiSlowClose longest;
    const unsigned fresh = gUapiGate.noteSlowCloses(uapiBootMs(), longest);
    if (fresh == 0) return;
    IOLockLock(gTableLock);
    gCloseLog.slow += fresh;
    IOLockUnlock(gTableLock);
}

// debug.bigsurfxe_slow_close's text (keys described at its handler in ServiceSysctl.cpp). The log is copied under
// the table lock and formatted outside it; the slow close in flight is read from the gate at this instant.
int uapiSlowCloseText(char *buf, size_t size) {
    CloseLog log{};
    UapiSlowClose running{};
    uint64_t runningPid = 0;
    const uint64_t nowMs = uapiBootMs();
    if (gTableLock) {
        gUapiGate.longestSlowClose(nowMs, running);
        IOLockLock(gTableLock);
        log = gCloseLog;
        if (running.any)
            if (const OpenRecord *r = gTable.find(running.minor)) runningPid = static_cast<uint64_t>(r->pid);
        IOLockUnlock(gTableLock);
    }
    const CloseSample &l = log.longest;
    const auto ms = [](uint64_t ns) { return ns / 1000000; };
    const auto phase = [&l](ClosePhase p) { return l.phaseNs[static_cast<unsigned>(p)]; };
    const uint64_t waitNs = phase(ClosePhase::InflightWait);
    Text t(buf, size);
    const auto pair = [&t](const char *key, uint64_t v) {
        t.put(key);
        t.putUnsigned(v);
    };
    pair("closes=", log.finished);
    pair(" slow=", log.slow);
    pair(" longest-ms=", ms(l.totalNs));
    pair(" wait-ms=", ms(waitNs));
    pair(" driver-ms=", ms(l.totalNs > waitNs ? l.totalNs - waitNs : 0));
    pair(" vm-close-ms=", ms(phase(ClosePhase::VmClose)));
    pair(" userptr-quiesce-ms=", ms(phase(ClosePhase::UserptrQuiesce)));
    pair(" gem-release-ms=", ms(phase(ClosePhase::GemRelease)));
    pair(" pid=", l.pid);
    pair(" tid=", l.tid);
    pair(" running-age-ms=", running.any && nowMs > running.startMs ? nowMs - running.startMs : 0);
    pair(" running-pid=", runningPid);
    pair(" running-tid=", running.any ? running.tid : 0);
    return t.overflow() ? -1 : static_cast<int>(t.length());
}

}  // namespace bsxe

// #1050, "bsxeClientBusy" (glue/include/bsxe_busy.h): a busy-time reading runs as an ioctl-kind entry, so the device
// cannot be handed back while xe's files and queues are walked. One open's reading holds the open's record as an
// ioctl on it does (bsxeIoctl), so a close waits for it and the minor cannot name another open meanwhile; the
// device's sum has no open, as uapiClients above. Not through bsxeIoctl: the command is not in the filter's
// allowlist, which is what keeps it from user processes.
extern "C" int bsxe_uapi_client_busy(int minor, struct bsxe_busy_reading *reading) {
    using namespace bsxe;
    if (!reading) return EINVAL;
    UapiTicket t;
    int err = gateEnter(UapiKind::Ioctl, minor < 0 ? -1 : minor, kUapiNoDeadline, t);
    if (err) return err;
    bsxe_busy_reading value = {};
    if (minor < 0) {
        err = bsxe_clients_busy(BSXE_CLIENT_BUSY_DEVICE, &value);
    } else if ((err = tableAcquire(minor)) == 0) {
        err = bsxe_clients_busy(minor, &value);
        tableRelease(minor);
    }
    gUapiGate.leave(t);
    if (!err) *reading = value;
    return err;
}

// Records a minor's node (drm_dev_alias at drm_minor_alloc time); the gate decides when it is in /dev. Returns the
// record as the handle (make_dev_s needs a non-null one), or null for a node OD6 does not cover.
extern "C" void *nmx_xnu_devfs_make(const char *path, uint32_t, uint32_t, int, void *cookie) {
    uint32_t uid, gid;
    int mode;
    if (gMajor < 0 || !path || !cookie || !nodePolicy(path, uid, gid, mode)) return nullptr;
    IOLockLock(gNodeLock);
    int slot = -1;
    IOLockLock(gLock);
    for (int i = 0; i < kNodeMinors; i++)
        if (gNodes[i].cookie == nullptr) {
            slot = i;
            gNodes[i].cookie = cookie;
            break;
        }
    IOLockUnlock(gLock);
    if (slot < 0) {
        IOLockUnlock(gNodeLock);
        return nullptr;
    }
    Node &n = gNodes[slot];
    copyStr(n.path, sizeof n.path, path);
    n.uid = uid;
    n.gid = gid;
    n.mode = mode;
    n.devfs = nullptr;
    if (gUapiGate.mode() == UapiGateMode::Open)
        n.devfs = devfs_make_node_clone(devMake(gMajor, slot), DEVFS_CHAR, uid, gid, mode, clone_minor, "%s", n.path);
    IOLockUnlock(gNodeLock);
    return &n;
}

extern "C" void nmx_xnu_devfs_remove(void *handle) {
    if (handle == nullptr || !gNodeLock) return;
    Node *n = static_cast<Node *>(handle);
    if (n < &gNodes[0] || n >= &gNodes[kNodeMinors]) return;
    IOLockLock(gNodeLock);
    if (n->devfs) devfs_remove(n->devfs);
    n->devfs = nullptr;
    IOLockLock(gLock);
    n->cookie = nullptr;
    IOLockUnlock(gLock);
    IOLockUnlock(gNodeLock);
}

// ---- user mappings of GPU memory (the mmap ioctl) ---------------------------------------------------------------

namespace {

IOOptionBits cacheOption(int cache) {
    switch (cache) {
    case NMX_CACHE_UC: return kIOMapInhibitCache;
    case NMX_CACHE_WC: return kIOMapWriteCombineCache;
    case NMX_CACHE_WT: return kIOMapWriteThruCache;
    default: return kIOMapDefaultCache;
    }
}

// As NullMoth's: a fixed (kIOMapOverwrite) mapping's range is never deallocated by IOKit, so the record keeps a task
// reference and removes the range itself before releasing the map. minor is the open the mapping was made through
// (for the record's map count), -1 when unknown.
struct UserMap {
    IOMemoryMap *map;
    task_t task;
    uint64_t addr;
    uint64_t size;
    uint64_t runs;  // physically contiguous runs, one descriptor each (umap-runs-live)
    int32_t minor;
};

}  // namespace

extern "C" int nmx_xnu_map_user(const uint64_t *pages, size_t npages, int cache, int writable, uint64_t fixed,
                                uint64_t *uaddr, void **handle) {
    *handle = nullptr;
    *uaddr = 0;
    if (npages == 0 || (fixed & PAGE_MASK) != 0) return EINVAL;
    const UapiPageOps ops{guardBar2, guardOwned, nullptr};
    switch (uapiPageGuard(pages, npages, ops, nullptr)) {
    case UapiPageVerdict::Ok: break;
    case UapiPageVerdict::RefusedBar2: gUapiGate.count(UapiCounter::UmapRefusedBar2); return EFAULT;
    case UapiPageVerdict::RefusedForeign: gUapiGate.count(UapiCounter::UmapRefusedForeign); return EFAULT;
    case UapiPageVerdict::Invalid: return EINVAL;
    }
    IOAddressRange *ranges = static_cast<IOAddressRange *>(IOMalloc(sizeof(IOAddressRange) * npages));
    if (ranges == nullptr) return ENOMEM;
    size_t n = 0;
    for (size_t i = 0; i < npages; i++) {
        if (n > 0 && ranges[n - 1].address + ranges[n - 1].length == pages[i]) {
            ranges[n - 1].length += PAGE_SIZE;
        } else {
            ranges[n].address = pages[i];
            ranges[n].length = PAGE_SIZE;
            n++;
        }
    }
    // One single-range physical descriptor per run, mapped back to back by an IOMultiMemoryDescriptor, as the kernel
    // vmap does (nmx_vm.cpp nmx_xnu_map_pages). On x86 xnu only a single-range descriptor gets the requested cache
    // mode: its device pager is physically contiguous and vm_fault block-maps it with the object's WIMG
    // (vm_fault.c pmap_map_block_addr). A multi-range descriptor's pages are entered one by one with no WIMG flags,
    // so each takes the page's own attribute, write-back for RAM, whatever kIOMapWriteCombineCache asked for
    // (b14 HW2: a WC store BO's batch stayed in the CPU cache and the GPU, non-coherent with PAT 3, hung on it;
    // NullMoth-Xe README "Cache coherency").
    IOMemoryDescriptor *md = nullptr;
    IOMemoryDescriptor **parts = static_cast<IOMemoryDescriptor **>(IOMalloc(sizeof(*parts) * n));
    size_t made = 0;
    if (parts != nullptr) {
        for (; made < n; made++) {
            parts[made] = IOMemoryDescriptor::withAddressRanges(&ranges[made], 1,
                                                               kIODirectionInOut | kIOMemoryTypePhysical64, nullptr);
            if (parts[made] == nullptr) break;
        }
        if (made == n)
            md = n == 1 ? parts[0]
                        : IOMultiMemoryDescriptor::withDescriptors(parts, static_cast<UInt32>(n), kIODirectionInOut,
                                                                   false);
        if (md != nullptr && n == 1) md->retain();   // parts[0] is released below with the others
        for (size_t i = 0; i < made; i++) parts[i]->release();
        IOFree(parts, sizeof(*parts) * n);
    }
    IOFree(ranges, sizeof(IOAddressRange) * npages);
    if (md == nullptr) return ENOMEM;
    UserMap *um = IONew(UserMap, 1);
    if (um == nullptr) {
        md->release();
        return ENOMEM;
    }
    const IOOptionBits opts =
        cacheOption(cache) | (writable ? 0 : kIOMapReadOnly) | (fixed ? kIOMapOverwrite : kIOMapAnywhere);
    IOMemoryMap *map = md->createMappingInTask(current_task(), fixed, opts);
    md->release();
    if (map == nullptr) {
        IODelete(um, UserMap, 1);
        return fixed ? EINVAL : ENOMEM;
    }
    um->map = map;
    um->addr = map->getAddress();
    um->size = static_cast<uint64_t>(npages) * PAGE_SIZE;
    um->runs = n;
    um->task = nullptr;
    um->minor = gUapiGate.minorOfThread(threadKey());
    if (fixed) {
        um->task = current_task();
        task_reference(um->task);
    }
    if (um->minor >= 0) {
        IOLockLock(gTableLock);
        gTable.noteMap(um->minor, 1, static_cast<int64_t>(um->size));
        IOLockUnlock(gTableLock);
    }
    gUapiGate.count(UapiCounter::UmapsLive);
    gUapiGate.count(UapiCounter::UmapsTotal);
    gUapiGate.count(UapiCounter::UmapBytesLive, static_cast<int64_t>(um->size));
    gUapiGate.count(UapiCounter::UmapRunsLive, static_cast<int64_t>(um->runs));
    *uaddr = um->addr;
    *handle = um;
    return 0;
}

extern "C" void nmx_xnu_unmap_user(void *handle) {
    UserMap *um = static_cast<UserMap *>(handle);
    if (um == nullptr) return;
    if (um->task != nullptr) {
        // the range goes first, while the map still holds the pages: the process never sees freed memory
        vm_deallocate(get_task_map(um->task), static_cast<vm_offset_t>(um->addr), static_cast<vm_size_t>(um->size));
        task_deallocate(um->task);
    }
    um->map->release();
    if (um->minor >= 0) {
        IOLockLock(gTableLock);
        gTable.noteMap(um->minor, -1, -static_cast<int64_t>(um->size));
        IOLockUnlock(gTableLock);
    }
    gUapiGate.count(UapiCounter::UmapsLive, -1);
    gUapiGate.count(UapiCounter::UmapBytesLive, -static_cast<int64_t>(um->size));
    gUapiGate.count(UapiCounter::UmapRunsLive, -static_cast<int64_t>(um->runs));
    IODelete(um, UserMap, 1);
}

// ---- the DRM user client's open-by-path entry points (K3's BigSurfXeAccel client drives them) --------------------
//
// One open of the node at path, through the same gated entry points as an open of the device file; the calling
// thread's task becomes the record's task. Callable only while the node is recorded (the gate decides admission).
extern "C" int nmx_xnu_uc_open(const char *path, int *open_minor) {
    *open_minor = -1;
    if (gMajor < 0 || !path) return ENXIO;
    int node = -1;
    IOLockLock(gLock);
    for (int i = 0; i < kNodeMinors; i++)
        if (gNodes[i].cookie != nullptr && strEq(gNodes[i].path, path)) {
            node = i;
            break;
        }
    IOLockUnlock(gLock);
    if (node < 0) return ENOENT;
    int m = clone_minor(devMake(gMajor, node), DEVFS_CLONE_ALLOC);
    if (m < 0) return ENFILE;
    int err = bsxeOpen(devMake(gMajor, m), FREAD | FWRITE, 0, nullptr);
    if (err == 0) *open_minor = m;
    return err;
}

extern "C" int nmx_xnu_uc_ioctl(int open_minor, unsigned long cmd, void *data) {
    return bsxeIoctl(devMake(gMajor, open_minor), cmd, static_cast<caddr_t>(data), FREAD | FWRITE, nullptr);
}

extern "C" void nmx_xnu_uc_close(int open_minor) { bsxeClose(devMake(gMajor, open_minor), FREAD | FWRITE, 0, nullptr); }
