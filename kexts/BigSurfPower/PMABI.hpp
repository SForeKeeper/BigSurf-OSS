#pragma once
#include <stdint.h>
#include <stddef.h>
namespace bsp { namespace pm {
// Exact RELEASE KDK prefix. XNU cpu_exit_wait observes state while an AP is stopping.
struct LCPU { uint8_t reserved[0x58]; volatile uint32_t state; uint32_t stopped; uint64_t rtcPop; uint64_t rtcDeadline; };
static_assert(offsetof(LCPU,state)==0x58 && offsetof(LCPU,rtcPop)==0x60 && offsetof(LCPU,rtcDeadline)==0x68,"KDK LCPU halt and timers");
struct Core; struct Die; struct Package; struct Processor; struct Thread; struct Topology;
using Boolean=int; using Result=int;
struct Nanotime {uint64_t tscBase,nsBase;uint32_t scale,shift,generation;};
struct Dispatch {
    Result (*pmCPUStateInit)(); void (*cstateInit)(); uint64_t (*MachineIdle)(uint64_t);
    uint64_t (*GetDeadline)(LCPU*); uint64_t (*SetDeadline)(LCPU*,uint64_t); void (*Deadline)(LCPU*);
    Boolean (*exitIdle)(LCPU*); void (*markCPURunning)(LCPU*); int (*pmCPUControl)(uint32_t,void*);
    void (*pmCPUHalt)(); uint64_t (*getMaxSnoop)(); void (*setMaxBusDelay)(uint64_t);
    uint64_t (*getMaxBusDelay)(); void (*setMaxIntDelay)(uint64_t); uint64_t (*getMaxIntDelay)();
    void (*pmCPUSafeMode)(LCPU*,uint32_t); void (*pmTimerStateSave)(); void (*pmTimerStateRestore)();
    Result (*exitHalt)(LCPU*); Result (*exitHaltToOff)(LCPU*); void (*markAllCPUsOff)();
    void (*pmSetRunCount)(uint32_t); Boolean (*pmIsCPUUnAvailable)(LCPU*);
    int (*pmChooseCPU)(int,int,int); int (*pmIPIHandler)(void*);
    void (*pmThreadTellUrgency)(int,uint64_t,uint64_t); void (*pmActiveRTThreads)(Boolean);
    Boolean (*pmInterruptPrewakeApplicable)(); void (*pmThreadGoingOffCore)(Thread*,Boolean,uint64_t,Boolean);
};
struct Callbacks {
    uint64_t (*setRTCPop)(uint64_t); void (*resyncDeadlines)(int); void (*initComplete)();
    LCPU* (*GetLCPU)(int); Core* (*GetCore)(int); Die* (*GetDie)(int); Package* (*GetPackage)(int);
    LCPU* (*GetMyLCPU)(); Core* (*GetMyCore)(); Die* (*GetMyDie)(); Package* (*GetMyPackage)();
    Package* (*GetPkgRoot)(); void (*LockCPUTopology)(int); Boolean (*GetHibernate)(int);
    Processor* (*LCPUtoProcessor)(int); Processor* (*ThreadBind)(Processor*);
    uint32_t (*GetSavedRunCount)(); void (*pmSendIPI)(int); void (*GetNanotimeInfo)(Nanotime*);
    int (*ThreadGetUrgency)(uint64_t*,uint64_t*); uint32_t (*timerQueueMigrate)(int);
    void (*RTCClockAdjust)(uint64_t); Topology *topoParms; Boolean (*InterruptPending)();
    Boolean (*IsInterrupting)(uint8_t); void (*InterruptStats)(uint64_t[256]); void (*DisableApicTimer)();
};
static_assert(sizeof(Dispatch)==232 && sizeof(Callbacks)==216,"ABI 102 size");
#define BSP_PM_OFFSET(type,field,offset) static_assert(offsetof(type,field)==offset,"ABI 102 " #field)
BSP_PM_OFFSET(Dispatch,pmCPUStateInit,0x00);
BSP_PM_OFFSET(Dispatch,cstateInit,0x08);
BSP_PM_OFFSET(Dispatch,MachineIdle,0x10);
BSP_PM_OFFSET(Dispatch,GetDeadline,0x18);
BSP_PM_OFFSET(Dispatch,SetDeadline,0x20);
BSP_PM_OFFSET(Dispatch,Deadline,0x28);
BSP_PM_OFFSET(Dispatch,exitIdle,0x30);
BSP_PM_OFFSET(Dispatch,markCPURunning,0x38);
BSP_PM_OFFSET(Dispatch,pmCPUControl,0x40);
BSP_PM_OFFSET(Dispatch,pmCPUHalt,0x48);
BSP_PM_OFFSET(Dispatch,getMaxSnoop,0x50);
BSP_PM_OFFSET(Dispatch,setMaxBusDelay,0x58);
BSP_PM_OFFSET(Dispatch,getMaxBusDelay,0x60);
BSP_PM_OFFSET(Dispatch,setMaxIntDelay,0x68);
BSP_PM_OFFSET(Dispatch,getMaxIntDelay,0x70);
BSP_PM_OFFSET(Dispatch,pmCPUSafeMode,0x78);
BSP_PM_OFFSET(Dispatch,pmTimerStateSave,0x80);
BSP_PM_OFFSET(Dispatch,pmTimerStateRestore,0x88);
BSP_PM_OFFSET(Dispatch,exitHalt,0x90);
BSP_PM_OFFSET(Dispatch,exitHaltToOff,0x98);
BSP_PM_OFFSET(Dispatch,markAllCPUsOff,0xa0);
BSP_PM_OFFSET(Dispatch,pmSetRunCount,0xa8);
BSP_PM_OFFSET(Dispatch,pmIsCPUUnAvailable,0xb0);
BSP_PM_OFFSET(Dispatch,pmChooseCPU,0xb8);
BSP_PM_OFFSET(Dispatch,pmIPIHandler,0xc0);
BSP_PM_OFFSET(Dispatch,pmThreadTellUrgency,0xc8);
BSP_PM_OFFSET(Dispatch,pmActiveRTThreads,0xd0);
BSP_PM_OFFSET(Dispatch,pmInterruptPrewakeApplicable,0xd8);
BSP_PM_OFFSET(Dispatch,pmThreadGoingOffCore,0xe0);
BSP_PM_OFFSET(Callbacks,setRTCPop,0x00);
BSP_PM_OFFSET(Callbacks,resyncDeadlines,0x08);
BSP_PM_OFFSET(Callbacks,initComplete,0x10);
BSP_PM_OFFSET(Callbacks,GetLCPU,0x18);
BSP_PM_OFFSET(Callbacks,GetCore,0x20);
BSP_PM_OFFSET(Callbacks,GetDie,0x28);
BSP_PM_OFFSET(Callbacks,GetPackage,0x30);
BSP_PM_OFFSET(Callbacks,GetMyLCPU,0x38);
BSP_PM_OFFSET(Callbacks,GetMyCore,0x40);
BSP_PM_OFFSET(Callbacks,GetMyDie,0x48);
BSP_PM_OFFSET(Callbacks,GetMyPackage,0x50);
BSP_PM_OFFSET(Callbacks,GetPkgRoot,0x58);
BSP_PM_OFFSET(Callbacks,LockCPUTopology,0x60);
BSP_PM_OFFSET(Callbacks,GetHibernate,0x68);
BSP_PM_OFFSET(Callbacks,LCPUtoProcessor,0x70);
BSP_PM_OFFSET(Callbacks,ThreadBind,0x78);
BSP_PM_OFFSET(Callbacks,GetSavedRunCount,0x80);
BSP_PM_OFFSET(Callbacks,pmSendIPI,0x88);
BSP_PM_OFFSET(Callbacks,GetNanotimeInfo,0x90);
BSP_PM_OFFSET(Callbacks,ThreadGetUrgency,0x98);
BSP_PM_OFFSET(Callbacks,timerQueueMigrate,0xa0);
BSP_PM_OFFSET(Callbacks,RTCClockAdjust,0xa8);
BSP_PM_OFFSET(Callbacks,topoParms,0xb0);
BSP_PM_OFFSET(Callbacks,InterruptPending,0xb8);
BSP_PM_OFFSET(Callbacks,IsInterrupting,0xc0);
BSP_PM_OFFSET(Callbacks,InterruptStats,0xc8);
BSP_PM_OFFSET(Callbacks,DisableApicTimer,0xd0);
#undef BSP_PM_OFFSET
}}
