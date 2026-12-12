# Intel BE201 PCIe Bluetooth

[Controller.cpp](Controller.cpp) drives firmware startup, PCIe DMA and
interrupts. [BigSurfBluetooth.cpp](BigSurfBluetooth.cpp) owns the service
and coordinates controller resets with Wi-Fi. The optional
[native adapter](../BigSurfBluetoothNative/README.md) consumes the packet
interface. The transport can operate independently of it.

## Host tests

Run from the snapshot root on macOS with Python 3 and the Xcode Command Line Tools.

```sh
python3 -I tools/test-be201-runtime.py --target bluetooth
```

The ten suites run with AddressSanitizer and UndefinedBehaviorSanitizer and use
host doubles for OS and device interactions. They include native link-state
tests. FirmwareDownloadTests requires an Intel IML image and is excluded.
Omit `--target bluetooth` to run both radio suites.

## Sources and dependencies

The existing driver and test sources carry GPL-2.0-or-later. See
[COPYING](COPYING). PCIe register definitions, transfer layouts and startup
sequences derive from Linux commit `c03c1a14507dfaf8b856c2608f9ac216021fc222`,
under `drivers/bluetooth/`.

- `btintel_pcie.c` and `btintel_pcie.h` — Copyright (C) 2024 Intel Corporation
- `btintel.c` and `btintel.h` — Copyright (C) 2015 Intel Corporation

Firmware bootstrap code also builds on BigSurf's earlier diagnostic.
The device build and hardware validation remain pending. They require
MacKernelSDK, matching x86_64 macOS 25G241 interfaces and Intel's
`ibt-0190-0291` IML, PCI and DDC files. The firmware and packaging tools are
external. The snapshot contains no loadable kernel extension.

The shared [standby interface](../BigSurfPower/StandbyPeer.hpp) and BigSurf property list use GPL-2.0-or-later.
This guide is licensed under GPL-2.0-or-later.
