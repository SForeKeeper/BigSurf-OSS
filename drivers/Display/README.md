# Lunar Lake display calculations

Run `python3 -I tools/test-graphics.py --target display` from the repository root on macOS with Apple Clang, C++14, ASan and UBSan.

Start with [HostTests.cpp](tests/HostTests.cpp). It supplies a simulated display register interface, synthetic EDIDs and example Surface plane parameters. The suite exercises inherited panel timing, power and resource decisions, bandwidth and watermarks, scanout handoff and fallback. No monitor or Surface is required.

The production framebuffer also needs WTL's VRAM interface, ScanoutCopy and the Xe integration. Those remain [external build references](../../docs/GPU.md). The host model cannot establish that a real panel lights up or survives a modeset.

The [MIT license and Intel notices](LICENSE.md) cover the display code and identify the Linux sources for register definitions, C10 tables and hardware sequences.
