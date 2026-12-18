# BigSurfAMFI

`BigSurfAMFI` (`org.bigsurf.BigSurfAMFI`) is a Lilu kernel plugin targeting x86_64 macOS build `25G241` (`AppleMobileFileIntegrity`). It replaces the `testb $1, getOutOfMyWay(%rip)` check inside `_vnode_check_signature` with a call into a gate so root-owned, non-group/world-writable binaries under `/Library/GPUBundles/BigSurfMTLDriver.bundle/` and `/Library/Application Support/BigSurf/Bluetooth/bin/` keep the platform stamp while third-party applications receive stock AMFI behavior and can trigger TCC prompts.

- [AMFILogic.hpp](AMFILogic.hpp): kernel-free byte profile, near-call gate encoder, file ownership/prefix predicate, and mode machine (`Waiting`, `Global`, `Scoped`, `FailsafeGlobal`).
- [BigSurfAMFI.cpp](BigSurfAMFI.cpp): Lilu kext-load callback, anchor probe, and `BigSurfAMFI` IORegistry root property publication. Passes `-bigsurf-amfi-off` to disable or `bigsurf-amfi-scope=0` to stay in global mode.
- [Module.cpp](Module.cpp) and [Info.plist](Info.plist): kext entry glue and bundle metadata (requires Lilu `1.7.2` and MacKernelSDK to build the kext).

## Host tests

[tests/AMFITests.cpp](tests/AMFITests.cpp) exercises the byte profile against a synthetic image, near-call encoding, file predicate boundaries, and mode transitions without a KDK. Run via `python3 -I tools/test-system.py` on macOS with Xcode Command Line Tools (C++17, ASan, UBSan).

BigSurf original code is licensed under GPL-2.0-or-later.
