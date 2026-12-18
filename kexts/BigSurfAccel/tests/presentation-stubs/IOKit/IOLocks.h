#pragma once
#include <mutex>
using IOSimpleLock = std::mutex;
inline IOSimpleLock *IOSimpleLockAlloc(){return new IOSimpleLock;}
inline void IOSimpleLockFree(IOSimpleLock *p){delete p;}
inline void IOSimpleLockLock(IOSimpleLock *p){p->lock();}
inline void IOSimpleLockUnlock(IOSimpleLock *p){p->unlock();}
