#pragma once
#include <cstddef>
#include <cstdlib>
inline int &ioMallocLive() { static int n = 0; return n; }
inline void *IOMalloc(size_t n) { ++ioMallocLive(); return std::calloc(1, n); }
inline void IOFree(void *p, size_t) { if (p) { --ioMallocLive(); std::free(p); } }
