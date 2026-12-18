/* SPDX-License-Identifier: MIT */
#ifndef BSXE_BIND_PROBE_H
#define BSXE_BIND_PROBE_H

/* Stack-owned by the sampled single-range ioctl. All consumers return before the ioctl does.
 * A zero fallback or wait tick denotes a path Xe did not take. Ticks are mach_absolute_time. */
struct bsxe_bind_probe {
    unsigned long long parsed, execute, prepare, prepared, update, checked, gpu, updated, wait, waited;
    unsigned int cpu_start, cpu_end;
};
struct bsxe_bind_probe *bsxe_bind_probe_begin(struct bsxe_bind_probe *storage);
void bsxe_stall_userptr_bind(unsigned long long start, unsigned long long pages,
                             struct bsxe_bind_probe *probe);

#endif
