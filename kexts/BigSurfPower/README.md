# Power policy and counters

Run `python3 -I tools/test-policy.py power` from the repository root on macOS with Python 3.9 or newer and Xcode Command Line Tools providing C++17, AddressSanitizer and UndefinedBehaviorSanitizer. The runner builds seven temporary executables. No device or external SDK download is required.

Start with [Policy.hpp](Policy.hpp) for Intel hardware-controlled performance requests and [Engine.hpp](Engine.hpp) for mode selection, thermal limits and the standby row. [EngineTests.cpp](tests/EngineTests.cpp) supplies an in-memory register bank. Other tests exercise idle admission, thread pinning decisions, PMT requirement decoding, energy counters and SMC value encodings. The model assumes Lunar Lake CPU types and a four-performance, four-efficiency core topology. The host can use a different CPU.

Synthetic capability words and a synthetic PMT byte image stand in for hardware. BigSurf code is GPL-2.0-or-later. The [two PMT tables](PMT-NOTICE.md) retain Linux GPL-2.0 terms. Linux v7.3 `intel_pstate.c`, `intel_hfi.c` and the Intel PMC driver informed the register handling. BigSurf applies a separate standby request while work remains runnable and assigns PMT masks when the enabled modes are known.

This is a host build. The device integration needs kernel-specific PM interfaces, Lilu, VirtualSMC and other drivers. No such adapters, firmware, boot configuration or power transitions are included.
