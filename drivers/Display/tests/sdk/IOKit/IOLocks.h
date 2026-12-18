#pragma once
// Host stand-in for the IORecursiveLock calls BigSurfFramebuffer.cpp uses.
// A sleep ends on a wakeup, at the mock deadline (checked on each wakeup), or
// after one real second (a test that never wakes it fails instead of hanging).
#include <mach/mach_time.h>
#include <chrono>
#include <condition_variable>
#include <mutex>
enum { THREAD_UNINT = 0, THREAD_AWAKENED = 0, THREAD_TIMED_OUT = 1 };
inline bool &mockLockAllocFailure() { static bool fail=false; return fail; }
struct IORecursiveLock { std::recursive_mutex mutex; std::condition_variable_any cv; };
inline IORecursiveLock *IORecursiveLockAlloc() { return mockLockAllocFailure() ? nullptr : new IORecursiveLock; }
inline void IORecursiveLockFree(IORecursiveLock *l) { delete l; }
inline void IORecursiveLockLock(IORecursiveLock *l) { l->mutex.lock(); }
inline void IORecursiveLockUnlock(IORecursiveLock *l) { l->mutex.unlock(); }
inline int IORecursiveLockSleepDeadline(IORecursiveLock *l, void *, uint64_t deadline, unsigned) {
    if (mach_absolute_time() >= deadline) return THREAD_TIMED_OUT;
    // The caller holds the lock exactly once (as the kernel requires).
    const auto status = l->cv.wait_for(l->mutex, std::chrono::seconds(1));
    return status == std::cv_status::timeout || mach_absolute_time() >= deadline ? THREAD_TIMED_OUT : THREAD_AWAKENED;
}
inline void IORecursiveLockWakeup(IORecursiveLock *l, void *, bool) { l->cv.notify_all(); }
// IOLock and IOSimpleLock (#107 B2 KmsHead): plain mutexes on the host.
struct IOLock { std::mutex mutex; };
inline IOLock *IOLockAlloc() { return mockLockAllocFailure() ? nullptr : new IOLock; }
inline void IOLockFree(IOLock *l) { delete l; }
inline void IOLockLock(IOLock *l) { l->mutex.lock(); }
inline void IOLockUnlock(IOLock *l) { l->mutex.unlock(); }
struct IOSimpleLock { std::mutex mutex; };
inline IOSimpleLock *IOSimpleLockAlloc() { return mockLockAllocFailure() ? nullptr : new IOSimpleLock; }
inline void IOSimpleLockFree(IOSimpleLock *l) { delete l; }
inline void IOSimpleLockLock(IOSimpleLock *l) { l->mutex.lock(); }
inline void IOSimpleLockUnlock(IOSimpleLock *l) { l->mutex.unlock(); }
