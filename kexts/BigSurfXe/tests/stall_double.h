/* Lifetime tests do not require the display stall recorder. */
#include "../glue/include/bsxe_stall.h"

int bsxe_gpu_stats;
uint64_t bsxe_stall_userptr_tick(void) { return 0; }
uint64_t bsxe_stall_now(void) { return 0; }

void bsxe_stall_note(unsigned int row, uint64_t t0, uint64_t t1, uint64_t size,
                     uintptr_t site, uintptr_t other, const char *name)
{
    (void)row; (void)t0; (void)t1; (void)size; (void)site; (void)other; (void)name;
}
