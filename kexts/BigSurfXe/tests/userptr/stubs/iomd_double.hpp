/*
 * The IOKit and Mach surface nmx_mm.cpp's nmx_xnu_user_wire uses, for the userptr pin test. A descriptor's prepare
 * wires through the C side (userptr_env.h: iomd_wire_prepare / iomd_wire_complete), which owns the task's mappings
 * and the fault knobs; the return codes are the ones IOGeneralMemoryDescriptor::wireVirtual passes up from
 * vm_map_create_upl (KERN_PROTECTION_FAILURE for a writable UPL over an entry without VM_PROT_WRITE).
 */
#include <assert.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

typedef int IOReturn;
typedef uint32_t IOOptionBits;
typedef uint64_t IOByteCount;
typedef uint64_t addr64_t;
typedef uint64_t mach_vm_address_t;
typedef uint64_t mach_vm_size_t;
typedef struct task *task_t;
enum IODirection { kIODirectionNone = 0, kIODirectionIn = 1, kIODirectionOut = 2, kIODirectionOutIn = 3 };
#define kIOReturnSuccess 0
#define kIOReturnNoMemory ((IOReturn)0xe00002bd)
#define kIOReturnVMError ((IOReturn)0xe00002d0)
#define kIOReturnNotWritable ((IOReturn)0xe00002e2)
#define KERN_PROTECTION_FAILURE 2
#define kIOMemoryMapperNone 0x00000800
#define PAGE_SIZE 4096UL
#define PAGE_MASK (PAGE_SIZE - 1)
#define PA_BIAS 0x100000000ULL
#define IONew(T, n) (new T[n])
#define IODelete(p, T, n) (delete[] (p))
#define IOLog printf

#include "../../../glue/include/bsxe_stall.h"

extern "C" uint64_t iomd_segment(uint64_t addr, uint64_t off, uint64_t *len);
extern "C" int iomd_wire_prepare(uint64_t uaddr, size_t npages, int write, void **out);
extern "C" void iomd_wire_complete(void *handle);
extern "C" int live_task_refs;
int live_task_refs;

struct task { int pid; };
static struct task the_task = { 42 };
static task_t current_task() { return &the_task; }
static void task_reference(task_t) { live_task_refs++; }
static void task_deallocate(task_t) { live_task_refs--; }
/* the mm's task with a reference: the binding process (nmx_mm.cpp find_ref) */
static task_t find_ref(void *) { task_reference(&the_task); return &the_task; }
extern "C" int proc_selfpid(void) { return the_task.pid; }

class IOMemoryDescriptor {
    uint64_t addr_;
    uint64_t len_;
    IODirection dir_;
    void *wire_ = nullptr;
    IOMemoryDescriptor(uint64_t a, uint64_t l, IODirection d) : addr_(a), len_(l), dir_(d) {}

public:
    static IOMemoryDescriptor *withAddressRange(mach_vm_address_t a, mach_vm_size_t len, IODirection d, task_t)
    {
        return new IOMemoryDescriptor(a, len, d);
    }
    IOReturn prepare()
    {
        assert(wire_ == nullptr);
        switch (iomd_wire_prepare(addr_, len_ / PAGE_SIZE, (dir_ & kIODirectionIn) != 0, &wire_)) {
        case 0: return kIOReturnSuccess;
        case 2: return KERN_PROTECTION_FAILURE;
        default: return kIOReturnVMError;
        }
    }
    IOReturn complete()
    {
        iomd_wire_complete(wire_);
        wire_ = nullptr;
        return kIOReturnSuccess;
    }
    /* every path in nmx_mm.cpp completes a prepared descriptor before releasing it */
    void release()
    {
        assert(wire_ == nullptr);
        delete this;
    }
    addr64_t getPhysicalSegment(IOByteCount off, IOByteCount *len, IOOptionBits options)
    {
        assert(wire_ != nullptr && off < len_ && options == kIOMemoryMapperNone);
        uint64_t length;
        const auto addr = iomd_segment(addr_, off, &length);
        *len = length;
        return addr;
    }
};
