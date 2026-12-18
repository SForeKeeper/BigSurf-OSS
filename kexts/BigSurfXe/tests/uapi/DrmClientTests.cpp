// SPDX-License-Identifier: MIT
// D2 K3 host suite: the IOKit DRM client core
// (glue/core/DrmClientCore) against a fake transport and a fake IOUserClient harness that drives it in IOKit's order
// (xnu-12377 is_io_service_open_extended: newUserClient -> initWithTask -> attach -> start -> MACF check, a refusal
// calling clientClose; IOServiceClose and the no-senders notification -> clientClose/clientDied once; provider
// termination -> stop).
//
// Expected values come from the selector convention in DrmClientCore.hpp (addendum A-T1-8) and from the real
// command words of the userspace header copies (tests/uapi/HostCommands.c), not from the code under test.
#include "../core/Check.hpp"
#include "../../glue/core/DrmClientCore.hpp"
#include "../../glue/include/bsxe_uapi_cmds.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

using namespace bsxe;

namespace {

// Independent copies of the numbers the convention names (BSD <sys/ioccom.h>, <sys/errno.h>).
constexpr uint32_t IN = 0x80000000u, OUT = 0x40000000u, VOID_ = 0x20000000u;
constexpr int eINTR = 4, eNXIO = 6, eNOMEM = 12, eBUSY = 16, eNOENT = 2, eINVAL = 22, eNOTTY = 25, eTIME = 101;

uint32_t len(uint32_t cmd) { return (cmd >> 16) & 0x1fff; }
uint32_t word(uint32_t dir, uint32_t size, uint32_t group, uint32_t nr) {
    return dir | ((size & 0x1fff) << 16) | (group << 8) | nr;
}

std::vector<std::pair<std::string, uint32_t>> hostWords() {
    bsxe_uapi_commands c;
    std::memset(&c, 0, sizeof c);
    bsxe_uapi_commands_fill(&c);
    std::vector<std::pair<std::string, uint32_t>> out;
#define BSXE_TEST_WORD(name, def) out.emplace_back(#name, c.name);
    BSXE_UAPI_CMD_LIST(BSXE_TEST_WORD)
#undef BSXE_TEST_WORD
    return out;
}

// ---- fake transport ------------------------------------------------------------------------------------------------

struct Fake {
    int openErr = 0;
    int openMinor = 300;
    int opens = 0;
    std::string openedNode;
    int closes = 0;
    int closedMinor = -1;
    int ioctls = 0;
    uint32_t lastCmd = 0;
    int lastMinor = -1;
    std::vector<uint8_t> seen;          // the data block as the driver saw it
    int ioctlErr = 0;                   // returned errno
    uint8_t fill = 0xA5;                // what the driver writes over the whole block
    bool failAlloc = false;
    std::atomic<size_t> allocs{0}, releases{0};  // called from the thread test too
    std::atomic<int> active{0};         // ioctls running now (thread test)
    std::atomic<int> maxActive{0};
    std::atomic<int> threadedCalls{0};
    std::atomic<bool> closeSawActive{false};
    std::atomic<int> pauses{0};
    unsigned spinUs = 0;

    static Fake &of(void *ctx) { return *static_cast<Fake *>(ctx); }
    static int open(void *ctx, const char *node, int *minor) {
        Fake &f = of(ctx);
        ++f.opens;
        f.openedNode = node;
        if (f.openErr) return f.openErr;
        *minor = f.openMinor;
        return 0;
    }
    static int ioctl(void *ctx, int minor, uint32_t cmd, void *data) {
        Fake &f = of(ctx);
        if (f.spinUs) {
            const int now = ++f.active;
            int prev = f.maxActive.load();
            while (now > prev && !f.maxActive.compare_exchange_weak(prev, now)) {
            }
            ++f.threadedCalls;
            std::this_thread::sleep_for(std::chrono::microseconds(f.spinUs));
            --f.active;
            return 0;
        }
        ++f.ioctls;
        f.lastCmd = cmd;
        f.lastMinor = minor;
        const uint32_t n = len(cmd);
        f.seen.assign(static_cast<uint8_t *>(data), static_cast<uint8_t *>(data) + (n ? n : 8));
        if (n) std::memset(data, f.fill, n);
        return f.ioctlErr;
    }
    static void close(void *ctx, int minor) {
        Fake &f = of(ctx);
        ++f.closes;
        f.closedMinor = minor;
        if (f.active.load() != 0) f.closeSawActive = true;
    }
    static void *alloc(void *ctx, size_t n) {
        Fake &f = of(ctx);
        if (f.failAlloc) return nullptr;
        ++f.allocs;
        return std::malloc(n);
    }
    static void release(void *ctx, void *p, size_t) {
        ++of(ctx).releases;
        std::free(p);
    }
    static void pause(void *ctx) {
        ++of(ctx).pauses;
        std::this_thread::sleep_for(std::chrono::microseconds(50));
    }
    DrmClientOps ops() { return DrmClientOps{open, ioctl, close, alloc, release, pause, this}; }
};

// One prepared call: buffers sized as the convention asks for `cmd`.
struct Call {
    uint64_t scalarIn[2] = {0, 0};
    uint64_t scalarOut[2] = {~0ull, ~0ull};
    std::vector<uint8_t> in, out;
    DrmClientCall c{};

    explicit Call(uint32_t cmd, uint8_t inByte = 0x3C) {
        scalarIn[0] = cmd;
        c.selector = 0;
        c.scalarIn = scalarIn;
        c.scalarInCount = 1;
        c.scalarOut = scalarOut;
        c.scalarOutCount = 1;
        const uint32_t n = len(cmd);
        if ((cmd & IN) && n <= 4096) {
            in.assign(n, inByte);
            for (uint32_t i = 0; i < n; ++i) in[i] = static_cast<uint8_t>(inByte + i);
            c.structIn = in.data();
            c.structInSize = n;
        }
        if ((cmd & OUT) && n <= 4096) {
            out.assign(n, 0x11);
            c.structOut = out.data();
            c.structOutSize = n;
        }
    }
};

DrmClientCore fresh(Fake &f) {
    DrmClientCore core;
    core.init(f.ops());
    return core;
}

// ---- admission -----------------------------------------------------------------------------------------------------

void admission() {
    const uint32_t types[] = {kDrmClientType, 0, 0x4E4D5844u /* 'NMXD' */, kDrmClientType + 1};
    for (uint32_t type : types)
        for (int root = 0; root < 2; ++root)
            for (int admin = 0; admin < 2; ++admin)
                for (int is64 = 0; is64 < 2; ++is64) {
                    DrmClientCaller who{type, root != 0, admin != 0, is64 != 0};
                    DrmClientAdmit want = DrmClientAdmit::Ok;
                    if (type != 0x42535844u) want = DrmClientAdmit::WrongType;  // 'BSXD'
                    else if (!is64) want = DrmClientAdmit::Not64Bit;
                    else if (!root && !admin) want = DrmClientAdmit::NotAdmin;
                    CHECK(drmClientAdmit(who) == want);
                }
    CHECK_EQ(kDrmClientType, 0x42535844u);
    CHECK_EQ(kDrmClientGidAdmin, 80u);
    CHECK_EQ(std::string(kDrmClientNode), std::string("dri/renderD128"));
}

// ---- marshalling over every real command word ---------------------------------------------------------------------

void everyWord() {
    for (const auto &[name, cmd] : hostWords()) {
        const uint32_t n = len(cmd);
        CHECK(cmd != 0);
        Fake f;
        DrmClientCore core = fresh(f);
        CHECK_EQ(core.start(), 0);
        if (n > 4096) {
            // SYSFS_GET/PUT (4168 bytes): rule 1's ENOTTY, the argument never looked at, even out of line.
            Call call(cmd);
            call.c.structInDescriptor = (cmd & IN) != 0;
            call.c.structOutDescriptor = (cmd & OUT) != 0;
            CHECK(core.call(call.c) == DrmClientStatus::Done);
            CHECK_EQ(call.scalarOut[0], uint64_t(eNOTTY));
            CHECK_EQ(call.c.scalarOutCount, 1u);
            CHECK_EQ(call.c.structOutSize, 0u);
            CHECK_EQ(f.ioctls, 0);
            CHECK_EQ(f.allocs.load(), size_t(0));
            continue;
        }
        // exact shape, errno 0: the driver sees the input (or zeros), the output comes back whole
        {
            Call call(cmd);
            CHECK(core.call(call.c) == DrmClientStatus::Done);
            CHECK_EQ(f.ioctls, 1);
            CHECK_EQ(f.lastCmd, cmd);
            CHECK_EQ(f.lastMinor, 300);
            CHECK_EQ(call.scalarOut[0], 0ull);
            CHECK_EQ(call.c.scalarOutCount, 1u);
            for (uint32_t i = 0; i < n; ++i)
                CHECK_EQ(int(f.seen[i]), (cmd & IN) ? int(uint8_t(0x3C + i)) : 0);
            if (cmd & OUT) {
                CHECK_EQ(call.c.structOutSize, n);
                for (uint32_t i = 0; i < n; ++i) CHECK_EQ(int(call.out[i]), 0xA5);
            } else {
                CHECK_EQ(call.c.structOutSize, 0u);
            }
            CHECK_EQ(f.allocs.load(), size_t(n ? 1 : 0));
            CHECK_EQ(f.releases.load(), f.allocs.load());
        }
        // errno != 0: nothing copied out
        {
            f.ioctlErr = eINVAL;
            Call call(cmd);
            CHECK(core.call(call.c) == DrmClientStatus::Done);
            CHECK_EQ(call.scalarOut[0], uint64_t(eINVAL));
            CHECK_EQ(call.c.structOutSize, 0u);
            for (uint8_t b : call.out) CHECK_EQ(int(b), 0x11);
            f.ioctlErr = 0;
        }
        const int before = f.ioctls;
        // input of the wrong size (+8, or one where the word has none)
        {
            Call call(cmd);
            std::vector<uint8_t> big(n + 8, 0);
            call.c.structIn = big.data();
            call.c.structInSize = n + 8;
            CHECK(core.call(call.c) == DrmClientStatus::BadArgument);
            CHECK_EQ(call.c.structOutSize, 0u);
        }
        // output room missing where the word has IOC_OUT, or present where it has none
        {
            Call call(cmd);
            uint8_t spare[8];
            if (cmd & OUT) {
                call.c.structOut = nullptr;
                call.c.structOutSize = 0;
            } else {
                call.c.structOut = spare;
                call.c.structOutSize = sizeof spare;
            }
            CHECK(core.call(call.c) == DrmClientStatus::BadArgument);
        }
        // the struct sizes of the word with its direction flipped
        if (n && ((cmd & IN) != 0) != ((cmd & OUT) != 0)) {
            Call call(cmd);
            Call flipped((cmd & ~(IN | OUT)) | ((cmd & IN) ? OUT : IN));
            call.c.structIn = flipped.c.structIn;
            call.c.structInSize = flipped.c.structInSize;
            call.c.structOut = flipped.c.structOut;
            call.c.structOutSize = flipped.c.structOutSize;
            CHECK(core.call(call.c) == DrmClientStatus::BadArgument);
        }
        CHECK_EQ(f.ioctls, before);  // no malformed call reached the driver
        core.close();
        CHECK_EQ(f.closes, 1);
        CHECK_EQ(f.closedMinor, 300);
    }
}

void callShape() {
    Fake f;
    DrmClientCore core = fresh(f);
    CHECK_EQ(core.start(), 0);
    const uint32_t cmd = word(IN | OUT, 16, 'd', 0x00);
    {
        Call call(cmd);
        call.c.selector = 1;
        CHECK(core.call(call.c) == DrmClientStatus::Unsupported);
    }
    for (uint32_t count : {0u, 2u}) {
        Call call(cmd);
        call.c.scalarInCount = count;
        CHECK(core.call(call.c) == DrmClientStatus::BadArgument);
    }
    {
        Call call(cmd);
        call.c.scalarOutCount = 0;
        CHECK(core.call(call.c) == DrmClientStatus::BadArgument);
    }
    {
        Call call(cmd);
        call.c.scalarOut = nullptr;
        CHECK(core.call(call.c) == DrmClientStatus::BadArgument);
    }
    {
        Call call(cmd);
        call.scalarIn[0] = (1ull << 32) | cmd;  // a word wider than ioctl(2)'s
        CHECK(core.call(call.c) == DrmClientStatus::BadArgument);
    }
    {
        Call call(cmd);
        call.c.structInDescriptor = true;
        CHECK(core.call(call.c) == DrmClientStatus::BadArgument);
    }
    {
        Call call(cmd);
        call.c.structOutDescriptor = true;
        CHECK(core.call(call.c) == DrmClientStatus::BadArgument);
    }
    {
        Call call(cmd);
        call.c.structIn = nullptr;  // size says 16, no buffer
        CHECK(core.call(call.c) == DrmClientStatus::BadArgument);
    }
    {
        Call call(cmd);
        call.c.scalarOutCount = 2;  // room for more is fine; one comes back
        CHECK(core.call(call.c) == DrmClientStatus::Done);
        CHECK_EQ(call.c.scalarOutCount, 1u);
        CHECK_EQ(call.scalarOut[1], ~0ull);
    }
    CHECK_EQ(f.ioctls, 1);
    // boundaries of rule 1: 4096 passes, 4097 is ENOTTY
    {
        Call call(word(IN | OUT, 4096, 'd', 0x7f));
        CHECK(core.call(call.c) == DrmClientStatus::Done);
        CHECK_EQ(call.scalarOut[0], 0ull);
        CHECK_EQ(call.c.structOutSize, 4096u);
        CHECK_EQ(f.ioctls, 2);
        Call over(word(IN | OUT, 4097, 'd', 0x7f));
        CHECK(core.call(over.c) == DrmClientStatus::Done);
        CHECK_EQ(over.scalarOut[0], uint64_t(eNOTTY));
        CHECK_EQ(f.ioctls, 2);
    }
    // a word of length 0 (and IOC_VOID) gets zeroed scratch space and no allocation
    {
        const size_t allocs = f.allocs.load();
        Call call(word(VOID_, 0, 'd', 0x1f));
        CHECK(core.call(call.c) == DrmClientStatus::Done);
        CHECK_EQ(f.ioctls, 3);
        CHECK_EQ(f.allocs.load(), allocs);
        for (uint8_t b : f.seen) CHECK_EQ(int(b), 0);
    }
}

void errnoMapping() {
    Fake f;
    DrmClientCore core = fresh(f);
    CHECK_EQ(core.start(), 0);
    const uint32_t cmd = word(IN | OUT, 24, 'd', 0xC3);
    const struct {
        int driver;
        uint64_t scalar;
        bool copied;
    } rows[] = {{0, 0, true}, {eINVAL, uint64_t(eINVAL), false}, {eTIME, uint64_t(eTIME), false},
                {60, 60, false}, {-1 /* ERESTART */, uint64_t(eINTR), false},
                {-2 /* EJUSTRETURN */, uint64_t(eINTR), false}, {eNOENT, uint64_t(eNOENT), false}};
    for (const auto &r : rows) {
        f.ioctlErr = r.driver;
        Call call(cmd);
        CHECK(core.call(call.c) == DrmClientStatus::Done);
        CHECK_EQ(call.scalarOut[0], r.scalar);
        CHECK_EQ(call.c.structOutSize, r.copied ? 24u : 0u);
        CHECK_EQ(int(call.out[0]), r.copied ? 0xA5 : 0x11);
    }
    f.ioctlErr = 0;
    f.failAlloc = true;
    const int before = f.ioctls;
    Call call(cmd);
    CHECK(core.call(call.c) == DrmClientStatus::Done);
    CHECK_EQ(call.scalarOut[0], uint64_t(eNOMEM));
    CHECK_EQ(f.ioctls, before);
}

// ---- lifetime ------------------------------------------------------------------------------------------------------

void lifetime() {
    {
        Fake f;
        DrmClientCore core = fresh(f);
        CHECK_EQ(core.minor(), -1);
        Call early(word(OUT, 8, 'd', 1));
        CHECK(core.call(early.c) == DrmClientStatus::Done);  // before start: no open to call
        CHECK_EQ(early.scalarOut[0], uint64_t(eNXIO));
        CHECK_EQ(core.start(), 0);
        CHECK_EQ(f.opens, 1);
        CHECK_EQ(f.openedNode, std::string("dri/renderD128"));
        CHECK_EQ(core.minor(), 300);
        CHECK_EQ(core.start(), eBUSY);
        CHECK_EQ(f.opens, 1);
        CHECK(core.close());
        CHECK(!core.close());
        CHECK_EQ(f.closes, 1);
        CHECK_EQ(core.minor(), -1);
        Call late(word(OUT, 8, 'd', 1));
        CHECK(core.call(late.c) == DrmClientStatus::Done);
        CHECK_EQ(late.scalarOut[0], uint64_t(eNXIO));
        CHECK_EQ(f.ioctls, 0);
        CHECK_EQ(core.start(), eNXIO);
        CHECK_EQ(f.opens, 1);
    }
    {
        Fake f;  // the open fails (window closed, node gone): nothing to close later
        f.openErr = eNOENT;
        DrmClientCore core = fresh(f);
        CHECK_EQ(core.start(), eNOENT);
        CHECK_EQ(core.minor(), -1);
        CHECK(core.close());
        CHECK_EQ(f.closes, 0);
    }
    {
        Fake f;  // revoke: calls ENXIO, the open stays until close
        DrmClientCore core = fresh(f);
        CHECK_EQ(core.start(), 0);
        core.revoke();
        Call call(word(OUT, 8, 'd', 1));
        CHECK(core.call(call.c) == DrmClientStatus::Done);
        CHECK_EQ(call.scalarOut[0], uint64_t(eNXIO));
        CHECK_EQ(f.ioctls, 0);
        CHECK_EQ(f.closes, 0);
        CHECK_EQ(core.minor(), 300);
        core.revoke();  // repeatable
        CHECK(core.close());
        CHECK_EQ(f.closes, 1);
    }
    {
        Fake f;  // revoke before start: never opens
        DrmClientCore core = fresh(f);
        core.revoke();
        CHECK_EQ(core.start(), eNXIO);
        CHECK_EQ(f.opens, 0);
        CHECK(core.close());
        CHECK_EQ(f.closes, 0);
    }
}

// ---- fake IOUserClient harness: the adapter's sequence in IOKit's order --------------------------------------------

// Mirrors glue/xnu/uapi/BigSurfXeAccel.cpp: newUserClient reads the caller's credential and process once and admits,
// initWithTask inits the core, start opens (the transport's open trusts that admission: bsxeOpen with no proc), stop
// revokes, clientClose closes; IOKit's own `closed` flag makes clientClose/clientDied run once.
// AUDIT-OV F-15: callerFacts (kauth_cred_issuser, kauth_cred_ismember_gid, proc_is64bit) runs once per open.
unsigned gCallerQueries = 0;
DrmClientCaller callerFacts(const DrmClientCaller &who) {  // BigSurfXeAccel.cpp callerFacts
    ++gCallerQueries;
    return who;
}

struct FakeClient {
    Fake &f;
    DrmClientCore core;
    bool iokitClosed = false;  // IOUserClient::closed (OSCompareAndSwap8 in is_io_service_close / clientDied)
    bool terminated = false;
    explicit FakeClient(Fake &fake) : f(fake) {}

    bool initWithTask() {
        core.init(f.ops());
        return true;
    }
    bool start() { return core.start() == 0; }
    void stop() { core.revoke(); }
    void clientClose() {
        core.close();
        terminated = true;
    }
    void serviceClose() {  // is_io_service_close
        if (iokitClosed) return;
        iokitClosed = true;
        clientClose();
    }
    void clientDied() {  // IOUserClient::clientDied from iokit_connect_no_senders
        if (iokitClosed) return;
        iokitClosed = true;
        clientClose();
    }
};

enum class OpenResult { Ok, Refused, StartFailed, SandboxDenied };

// is_io_service_open_extended + BigSurfXeAccel::newUserClient.
OpenResult serviceOpenOnce(FakeClient &c, const DrmClientCaller &who, bool macfAllows) {
    if (drmClientAdmit(callerFacts(who)) != DrmClientAdmit::Ok) return OpenResult::Refused;
    if (!c.initWithTask()) return OpenResult::Refused;
    if (!c.start()) return OpenResult::StartFailed;
    if (!macfAllows) {
        c.clientClose();  // IOKit: clientClose(), then the client is released
        return OpenResult::SandboxDenied;
    }
    return OpenResult::Ok;
}

OpenResult serviceOpen(FakeClient &c, const DrmClientCaller &who, bool macfAllows) {
    const unsigned before = gCallerQueries;
    const OpenResult r = serviceOpenOnce(c, who, macfAllows);
    CHECK_EQ(gCallerQueries - before, 1u);  // admitted or refused, the caller is read exactly once
    return r;
}

void iokitHarness() {
    const DrmClientCaller admin{kDrmClientType, false, true, true};
    {
        Fake f;  // sandbox refusal after start: the open made in start is closed again at once
        FakeClient c(f);
        CHECK(serviceOpen(c, admin, false) == OpenResult::SandboxDenied);
        CHECK_EQ(f.opens, 1);
        CHECK_EQ(f.closes, 1);
    }
    {
        Fake f;  // non-admin, 32-bit, other type: nothing opened
        for (const DrmClientCaller &who : {DrmClientCaller{kDrmClientType, false, false, true},
                                           DrmClientCaller{kDrmClientType, true, true, false},
                                           DrmClientCaller{0x4E4D5844u, true, true, true}}) {
            FakeClient c(f);
            CHECK(serviceOpen(c, who, true) == OpenResult::Refused);
        }
        CHECK_EQ(f.opens, 0);
    }
    {
        Fake f;  // root outside group admin is admitted (the node's owner)
        FakeClient c(f);
        CHECK(serviceOpen(c, DrmClientCaller{kDrmClientType, true, false, true}, true) == OpenResult::Ok);
        c.serviceClose();
        CHECK_EQ(f.closes, 1);
    }
    {
        Fake f;  // start fails (gate not open): IOServiceOpen fails, nothing to close
        f.openErr = eNXIO;
        FakeClient c(f);
        CHECK(serviceOpen(c, admin, true) == OpenResult::StartFailed);
        CHECK_EQ(f.closes, 0);
    }
    {
        Fake f;  // IOServiceClose, then the port dies: one close
        FakeClient c(f);
        CHECK(serviceOpen(c, admin, true) == OpenResult::Ok);
        Call call(word(IN | OUT, 32, 'd', 0x3a));
        CHECK(c.core.call(call.c) == DrmClientStatus::Done);
        c.serviceClose();
        c.clientDied();
        CHECK_EQ(f.closes, 1);
        CHECK_EQ(f.ioctls, 1);
    }
    {
        Fake f;  // close on death: the task exits without IOServiceClose
        FakeClient c(f);
        CHECK(serviceOpen(c, admin, true) == OpenResult::Ok);
        c.clientDied();
        CHECK_EQ(f.closes, 1);
        CHECK_EQ(f.closedMinor, 300);
        CHECK(c.terminated);
    }
    {
        Fake f;  // window closes (provider terminated): calls ENXIO, the record stays until the task closes
        FakeClient c(f);
        CHECK(serviceOpen(c, admin, true) == OpenResult::Ok);
        c.stop();
        Call call(word(IN | OUT, 32, 'd', 0x3a));
        CHECK(c.core.call(call.c) == DrmClientStatus::Done);
        CHECK_EQ(call.scalarOut[0], uint64_t(eNXIO));
        CHECK_EQ(f.closes, 0);
        c.clientDied();
        CHECK_EQ(f.closes, 1);
    }
}

// ---- concurrency: close waits for every call in flight ------------------------------------------------------------

void closeWaitsForCalls() {
    Fake f;
    f.spinUs = 200;
    DrmClientCore core = fresh(f);
    CHECK_EQ(core.start(), 0);
    constexpr int kThreads = 8;
    std::atomic<int> enxio{0}, done{0};
    std::atomic<bool> go{false};
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t)
        threads.emplace_back([&] {
            while (!go.load()) std::this_thread::yield();
            for (int i = 0; i < 200; ++i) {
                Call call(word(IN | OUT, 16, 'd', 0x10));
                if (core.call(call.c) != DrmClientStatus::Done) std::abort();
                if (call.scalarOut[0] == uint64_t(eNXIO))
                    ++enxio;
                else if (call.scalarOut[0] == 0)
                    ++done;
                else
                    std::abort();
            }
        });
    go = true;
    while (f.threadedCalls.load() < 50) std::this_thread::yield();
    CHECK(core.close());
    CHECK_EQ(core.inflight(), 0u);
    for (auto &t : threads) t.join();
    CHECK_EQ(f.closes, 1);
    CHECK(!f.closeSawActive.load());  // the driver close never overlapped a call
    CHECK(f.maxActive.load() >= 2);    // calls did run concurrently (read-side locking)
    CHECK_EQ(enxio.load() + done.load(), kThreads * 200);
    CHECK_EQ(done.load(), f.threadedCalls.load());
    CHECK(enxio.load() > 0);
    CHECK(core.closed());
}

}  // namespace

int main() {
    admission();
    everyWord();
    callShape();
    errnoMapping();
    lifetime();
    iokitHarness();
    closeWaitsForCalls();
    return finishSuite("uapi-drm-client");
}
