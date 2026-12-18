# BigSurfField

`bigsurf-field` (`org.bigsurf.field`) is the userspace field recorder daemon, rolling-window telemetry sampler, automatic incident detector, and deterministic bundle packer.

- [bigsurf-field.cpp](bigsurf-field.cpp) and [System.hpp](System.hpp): LaunchDaemon main loop integrating the 50 ms stall recorder (`tools/stall-recorder`), Unix socket control thread, background Phase B capture, and per-boot records.
- [Sampler.hpp](Sampler.hpp), [Window.hpp](Window.hpp), [Telemetry.hpp](Telemetry.hpp), and [Control.hpp](Control.hpp): 1 Hz / 5 s rolling-window sampling, dark-standby edge polling, 30 s / 300 s JSONL telemetry, and socket peer authorization/routing.
- [Readouts.hpp](Readouts.hpp), [Snapshot.hpp](Snapshot.hpp), [Detectors.hpp](Detectors.hpp), [Limiter.hpp](Limiter.hpp), [Redact.hpp](Redact.hpp), [Run.hpp](Run.hpp), [Spool.hpp](Spool.hpp), [Bundle.hpp](Bundle.hpp), and [Json.hpp](Json.hpp): readout registry, Phase A/B snapshot execution, automatic triggers, boot rate limiting, secret scrubbing, retention, and `.tar.gz` bundle generation.
- [build.py](build.py): builds an ad-hoc signed `bigsurf-field` binary and `org.bigsurf.field.plist`, and runs the host C++17 unit suites.

## Host tests

- [tests/FieldTests.cpp](tests/FieldTests.cpp): exercises Phase A/B snapshot execution, limiter, retention, secret scrubbing, automatic detectors, and bundle packing against doubles.
- [tests/WindowTests.cpp](tests/WindowTests.cpp): exercises counter arithmetic, parsers, operation-count budgets, dark-standby edge polling, telemetry lines, window/file planning, and socket control routing.

Run the host tests on macOS with Xcode Command Line Tools (C++17, ASan, UBSan) via `python3 -I tools/test-system.py` or `python3 -I userspace/BigSurfField/build.py test --output <dir>`.

BigSurf original code is licensed under GPL-2.0-or-later.
