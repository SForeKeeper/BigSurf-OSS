# Package snapshot diagnostics

Run `python3 -I tools/test-policy.py package-diag` from the repository root on macOS with Python 3.9 or newer and Xcode Command Line Tools supporting C++17, AddressSanitizer, UndefinedBehaviorSanitizer and ThreadSanitizer.

[SnapshotCoreTests.cpp](tests/SnapshotCoreTests.cpp) supplies a synthetic reader and layout to [SnapshotCore.hpp](SnapshotCore.hpp). The model uses up to eight CPU slots, 64-bit addresses in the x86-64 upper canonical range and 4 KiB pages. Change a mock mapping or fail a read to exercise anomaly tracking and bounded history. [PublicationTests.cpp](tests/PublicationTests.cpp) checks that a concurrent writer cannot replace a frozen report. The runner uses ThreadSanitizer for this test and AddressSanitizer plus UndefinedBehaviorSanitizer for the reader.

These BigSurf headers and tests use GPL-2.0-or-later. No actual memory reader, recovered kernel layout, Lilu integration or captured data is provided. A kernel plugin would require an independently validated layout and matching SDK. The host tests require neither.
