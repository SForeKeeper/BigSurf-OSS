/* the xe types nmx_xe_hmm.c reads (xe_vm_types.h, xe_vm.h); the generated test includes the override
 * linux/mmu_notifier.h first */
#ifndef USERPTR_XE_VM_H
#define USERPTR_XE_VM_H
#include "userptr_env.h"
struct xe_device { struct { void *dev; } drm; };
struct xe_vm { struct xe_device *xe; struct { struct rw_semaphore notifier_lock; } userptr; u64 size; };
static inline bool xe_vm_is_closed(struct xe_vm *vm) { return !vm->size; }   /* xe_vm.h; xe_vm_close zeroes size */
#define XE_VMA_DESTROYED 0x100
struct xe_vma { struct { unsigned int flags; } gpuva; struct xe_vm *vm; u64 start, size, userptr; bool read_only;
                unsigned char tile_present; };
/* the VM's reservation object as nmx_xe_hmm.c uses it: busy while a job submitted on the VM has not ended; the
 * wait returns once it has (resv_on_wait sees the state the wait began in) */
#define DMA_RESV_USAGE_BOOKKEEP 3
#define MAX_SCHEDULE_TIMEOUT LONG_MAX
#define NMX_OWNER_PID() 42
static int resv_busy, resv_waits;
static void (*resv_on_wait)(void);
static inline int *xe_vm_resv(struct xe_vm *vm) { (void)vm; return &resv_busy; }
static inline bool dma_resv_test_signaled(int *resv, int usage) { (void)usage; return !*resv; }
static inline long dma_resv_wait_timeout(int *resv, int usage, bool intr, long timeout)
{
    (void)usage; (void)intr; (void)timeout;
    resv_waits++;
    if (resv_on_wait) resv_on_wait();
    *resv = 0;
    return 1;
}
struct xe_userptr {
    struct mmu_interval_notifier notifier;
    unsigned long notifier_seq;
    struct sg_table sgt;
    struct sg_table *sg;
    struct mutex unmap_mutex;
    bool mapped;
};
struct xe_userptr_vma { struct xe_vma vma; struct xe_userptr userptr; };
static inline struct xe_vm *xe_vma_vm(struct xe_vma *v) { return v->vm; }
static inline bool xe_vma_read_only(struct xe_vma *v) { return v->read_only; }
static inline u64 xe_vma_userptr(struct xe_vma *v) { return v->userptr; }
static inline u64 xe_vma_size(struct xe_vma *v) { return v->size; }
#define xe_assert(xe, cond) assert(cond)
#endif
