// SPDX-License-Identifier: MIT
// D2 (#98) IOKit DRM user client for sandboxed callers, freestanding core. glue/xnu/uapi/BigSurfXeAccel.cpp is the XNU adapter: BigSurfXeAccel (an IOService; PLAN-ADDENDA
// A-HW1-1) vends IOAccelBigSurfXeDRMClient, whose IOKit entry points call this
// core one to one. The core owns the admission rule, the selector's argument marshalling, the errno convention and
// the open/close lifetime; the adapter supplies the transport (bsxe_devfs.cpp nmx_xnu_uc_open/ioctl/close, the gated
// entry points that keep an OpenTable record for the calling task) through DrmClientOps.
//
// Admission (IOService::newUserClient and IOUserClient::initWithTask, both on the IOServiceOpen caller's thread):
// connection type 'BSXD' only, a 64-bit caller (section 2.1), and root or a member of group admin (OD6: the same
// callers renderD128's 0660 root:admin admits). The type is checked first, so another client's probe of the
// accelerator gets Unsupported without the credential being looked at.
//
// Selector 0 = one ioctl (addendum A-T1-8's convention, adopted):
//   scalar in   exactly one: the BSD-encoded command word (IOC_IN 0x80000000, IOC_OUT 0x40000000, 13-bit length at
//               bit 16), < 2^32
//   struct in   IOCPARM_LEN(cmd) bytes when the word has IOC_IN, else none
//   struct out  room for IOCPARM_LEN(cmd) bytes when the word has IOC_OUT, else none; written only on errno 0
//               (XNU's ioctl(2) copy-out rule), otherwise 0 bytes come back
//   scalar out  one: the ioctl's errno, 0 or positive (ERESTART and other negative kernel codes become EINTR, which
//               libdrm's drmIoctl retries; the fd path restarts the system call instead)
// The method returns Done (kIOReturnSuccess) whenever the call reached the errno stage; Unsupported for another
// selector and BadArgument when the call's shape contradicts its command word (counts, sizes, a descriptor). A
// word longer than 4096 bytes is answered errno ENOTTY without the argument being looked at: the transport's
// filter rule 1 for the same word (so SYSFS_GET/PUT, 4168 bytes, get ENOTTY on both paths, addendum A-T1-1).
// The data block is a kernel copy (DrmClientOps::alloc); nested user pointers in it are copied by the driver on
// this, the caller's, thread, because the selector is synchronous (K0 audit F4).
//
// Lifetime: start() opens the node once (the record's task is the calling task); revoke() (the provider is going
// away) refuses new calls with ENXIO but keeps the open, as a removed device node keeps its live opens; close()
// (clientClose, clientDied) runs once, waits for calls in flight, then closes the open. A call after close or
// revoke is errno ENXIO.
#ifndef BSXE_DRMCLIENTCORE_HPP
#define BSXE_DRMCLIENTCORE_HPP

#include "Core.hpp"

namespace bsxe {

constexpr uint32_t kDrmClientType = 0x42535844u;  // 'BSXD'
constexpr uint32_t kDrmClientSelectorIoctl = 0;
constexpr uint32_t kDrmClientArgMax = 4096;       // the transport's rule-1 bound (UapiFilter kUapiArgMax)
constexpr uint32_t kDrmClientGidAdmin = 80;       // OD6
constexpr const char *kDrmClientNode = "dri/renderD128";
constexpr uint32_t kDrmIocIn = 0x80000000u;
constexpr uint32_t kDrmIocOut = 0x40000000u;
constexpr int kDrmEINTR = 4;
constexpr int kDrmENXIO = 6;
constexpr int kDrmENOMEM = 12;
constexpr int kDrmEBUSY = 16;
constexpr int kDrmENOTTY = 25;

inline uint32_t drmIocLen(uint32_t cmd) { return (cmd >> 16) & 0x1fff; }

// What the adapter reads from the calling thread at IOServiceOpen time.
struct DrmClientCaller {
    uint32_t type;  // the connection type IOServiceOpen passed
    bool root;      // kauth_cred_issuser
    bool admin;     // kauth_cred_ismember_gid(cred, 80)
    bool is64;      // proc_is64bit(proc_self())
};

enum class DrmClientAdmit : uint8_t { Ok, WrongType, Not64Bit, NotAdmin };
DrmClientAdmit drmClientAdmit(const DrmClientCaller &who);

// The adapter maps these to IOReturn: Done kIOReturnSuccess, Unsupported kIOReturnUnsupported, BadArgument
// kIOReturnBadArgument.
enum class DrmClientStatus : uint8_t { Done, Unsupported, BadArgument };

// One external method call (the IOExternalMethodArguments fields selector 0 uses). scalarOutCount and
// structOutSize are capacities on entry and what was written on return.
struct DrmClientCall {
    uint32_t selector;
    const uint64_t *scalarIn;
    uint32_t scalarInCount;
    const void *structIn;
    uint32_t structInSize;
    bool structInDescriptor;   // an out-of-line input (more than 4096 bytes): never read
    uint64_t *scalarOut;
    uint32_t scalarOutCount;
    void *structOut;
    uint32_t structOutSize;
    bool structOutDescriptor;  // an out-of-line output: never written
};

struct DrmClientOps {
    int (*open)(void *ctx, const char *node, int *minor);       // errno; *minor >= 0 on success
    int (*ioctl)(void *ctx, int minor, uint32_t cmd, void *data);  // errno (negative = restart)
    void (*close)(void *ctx, int minor);
    void *(*alloc)(void *ctx, size_t bytes);                     // the data block; null = ENOMEM
    void (*release)(void *ctx, void *p, size_t bytes);
    void (*pause)(void *ctx);                                    // close()'s wait for calls in flight
    void *ctx;
};

class DrmClientCore {
public:
    void init(const DrmClientOps &ops);
    // Opens the node; errno. ENXIO after revoke or close, EBUSY when already open.
    int start();
    DrmClientStatus call(DrmClientCall &c);
    // New calls answer ENXIO from here on; nothing waits and the open stays (closed by close()).
    void revoke();
    // Once (false on a repeat): no new calls, wait for the ones in flight, close the open if there is one.
    bool close();

    int minor() const { return __atomic_load_n(&minor_, __ATOMIC_ACQUIRE); }
    uint32_t inflight() const { return __atomic_load_n(&state_, __ATOMIC_ACQUIRE) & kCountMask; }
    bool closed() const { return (__atomic_load_n(&state_, __ATOMIC_ACQUIRE) & kClosed) != 0; }

private:
    static constexpr uint32_t kClosed = 1u << 31;
    static constexpr uint32_t kRevoked = 1u << 30;
    static constexpr uint32_t kCountMask = kRevoked - 1;

    bool enter();
    void leave();

    DrmClientOps ops_;
    uint32_t state_;  // kClosed | kRevoked | calls in flight
    int32_t minor_;   // -1 until start() opened the node, again -1 after close()
};

}  // namespace bsxe

#endif
