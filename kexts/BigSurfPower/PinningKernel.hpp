#pragma once
// Private exact-25G241 adapter. Offsets are independently checked against KDK
// DWARF and captured instructions by verify-power-kdk.py/preflight-power.py.
namespace bsp { namespace pin { namespace layout {
constexpr unsigned SchedLock=contract::PinThreadSchedLock,
    State=contract::PinThreadState, Mode=contract::PinThreadMode, SavedMode=contract::PinThreadSavedMode, Priority=contract::PinThreadPriority,
    Holds=contract::PinThreadHolds, Binding=contract::PinThreadBinding,
    Active=contract::PinThreadActive, Mutex=contract::PinThreadMutex, TID=contract::PinThreadTID;
constexpr unsigned ProcessorState=contract::PinProcessorState, ProcessorID=contract::PinProcessorID,
    ProcessorShutdown=contract::PinProcessorShutdown;
} } }
