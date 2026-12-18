// The Metal submit path gives earlier texture destruction a bounded chance to free GPU memory.
#pragma once
#include <dispatch/dispatch.h>

/* A retire block can enter nvmtl_vk_queue_recover and need the submit mutex held by the ENOMEM caller.
   Wait at most 250 ms for earlier retire blocks. Reopen the park before the resubmit takes the ANV device mutex. */
#define NVMTL_ENOMEM_RETIRE_WAIT_NS (250ull * 1000000ull)
static int tpark_retire_late_for_exec(dispatch_queue_t queue)
{
    dispatch_semaphore_t done = dispatch_semaphore_create(0);   /* ARC: the block keeps it past a timeout */
    dispatch_async(queue, ^{ dispatch_semaphore_signal(done); });
    return dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, (int64_t)NVMTL_ENOMEM_RETIRE_WAIT_NS)) != 0;
}
