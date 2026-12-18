#pragma once
#include <IOKit/IOUserClient.h>
inline void *IOMalloc(size_t n) { return malloc(n); }
inline void IOFree(void *p, size_t) { free(p); }
inline void IOSleep(int) {}
inline void IOLog(const char *, ...) {}
// A lock that aborts on a second lock by its holder or an unlock without one.
struct IOLock { bool held = false; };
inline IOLock *IOLockAlloc() { return new IOLock; }
inline void IOLockFree(IOLock *lock) { if (lock->held) abort(); delete lock; }
inline void IOLockLock(IOLock *lock) { if (lock->held) abort(); lock->held = true; }
inline void IOLockUnlock(IOLock *lock) { if (!lock->held) abort(); lock->held = false; }
// The test's clock; absolute time is nanoseconds, as on an Intel Mac.
extern uint64_t stubNow;
inline uint64_t mach_absolute_time() { return stubNow; }
inline void absolutetime_to_nanoseconds(uint64_t absolute, uint64_t *ns) { *ns = absolute; }
inline void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *absolute) { *absolute = ns; }
