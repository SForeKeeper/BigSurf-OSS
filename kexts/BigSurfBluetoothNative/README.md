# Native Bluetooth adapter

This optional BigSurf adapter connects the [BE201 packet transport](../BigSurfBluetooth/README.md)
to the macOS converged IPC interface. Its design targets the behavior of
AppleConvergedPCI on x86_64 macOS 25G241. The driver depends on the transport
and the system's converged IPC services.

From the snapshot root on macOS with Python 3 and the Xcode Command Line Tools,
run the reset and link-state test with the following command.

```sh
python3 -I tools/test-be201-runtime.py --target bluetooth --test NativeTopResetLinkTests
```

The suite exercises [NativeLinkState.hpp](NativeLinkState.hpp) using host
doubles. Device builds, native service binding, pairing and audio validation
remain pending. The snapshot omits the platform-specific declarations
`NativeControlBase.hpp` and `NativeInterfaceBase.hpp`, ABI records, SDKs and
packaging tools. Building the full adapter requires suitable declarations and
validation against the target system.

Source headers and implementations carry GPL-2.0-or-later. See
[COPYING](../BigSurfBluetooth/COPYING). The BigSurf property list uses GPL-2.0-or-later. This guide is licensed under GPL-2.0-or-later.
