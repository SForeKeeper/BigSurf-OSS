#ifndef NVMTL_TILED_COPY_H
#define NVMTL_TILED_COPY_H
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>

// The copy path of -[BigSurfMTLBuffer newTiledTextureWithDescriptor:offset:bytesPerRow:], counted (#1045). When a
// linear view of the buffer is refused, the plugin copies the buffer's bytes into a new texture on the CPU and, for a
// mip chain, builds the levels with a blit and waits for the GPU, all in the caller's thread. How often
// WindowServer takes that path, and for how long, was not known: the path logged its first use only.
//
// Each finished copy is added here, per process, with its bytes and its two times. A log line is due at copies
// 1, 2, 4, 8, ...: at most 64 lines for the life of a process, the newest one within a factor of two of the count,
// and each carries the process's uptime clock, so two lines give a rate. The cost on the path is two clock reads
// around each part and the relaxed atomics below. Plain C.
typedef struct {
    _Atomic uint64_t copies, with_mips, bytes, copy_ns, mip_ns, max_ns;
} nvmtl_tiled_copy;

// One finished copy: `bytes` copied in copy_ns; has_mips with mip_ns for the mip build and its GPU wait.
// Returns the number of copies so far when a line is due, 0 when not. Any thread.
static inline uint64_t nvmtl_tiled_copy_add(nvmtl_tiled_copy *c, uint64_t bytes, uint64_t copy_ns, int has_mips,
                                            uint64_t mip_ns)
{
    const uint64_t ns = copy_ns + mip_ns;
    uint64_t max = atomic_load_explicit(&c->max_ns, memory_order_relaxed);

    atomic_fetch_add_explicit(&c->bytes, bytes, memory_order_relaxed);
    atomic_fetch_add_explicit(&c->copy_ns, copy_ns, memory_order_relaxed);
    if (has_mips) {
        atomic_fetch_add_explicit(&c->with_mips, 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&c->mip_ns, mip_ns, memory_order_relaxed);
    }
    while (ns > max && !atomic_compare_exchange_weak_explicit(&c->max_ns, &max, ns, memory_order_relaxed,
                                                              memory_order_relaxed)) {}
    // Counted last, so a line printed for this count holds this copy's bytes and times.
    const uint64_t n = atomic_fetch_add_explicit(&c->copies, 1, memory_order_relaxed) + 1;
    return (n & (n - 1)) == 0 ? n : 0;
}

// The line for copy number n (nvmtl_tiled_copy_add's result): totals so far, the copy that made the line due
// (width x height, bytes per row), and uptime_ns, the caller's CLOCK_UPTIME_RAW.
static inline int nvmtl_tiled_copy_line(const nvmtl_tiled_copy *c, uint64_t n, unsigned long width, unsigned long height,
                                        unsigned long bpr, uint64_t uptime_ns, char *out, size_t cap)
{
    return snprintf(out, cap, "tiled texture copy (no linear view): %llu copies, %llu with a mip chain, %llu KB, "
                    "copy %.2f ms, mip build and wait %.2f ms, longest %.2f ms; this one %lux%lu bpr %lu; uptime %.1f s",
                    (unsigned long long)n,
                    (unsigned long long)atomic_load_explicit(&c->with_mips, memory_order_relaxed),
                    (unsigned long long)(atomic_load_explicit(&c->bytes, memory_order_relaxed) >> 10),
                    atomic_load_explicit(&c->copy_ns, memory_order_relaxed) / 1e6,
                    atomic_load_explicit(&c->mip_ns, memory_order_relaxed) / 1e6,
                    atomic_load_explicit(&c->max_ns, memory_order_relaxed) / 1e6, width, height, bpr, uptime_ns / 1e9);
}
#endif
