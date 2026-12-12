# BE201 radio components

These host tests exercise the radio software for an Intel Surface Pro 11 with an Intel BE201. They run on a Mac without a Surface, a Bluetooth accessory or a network connection. **The full Wi-Fi and Bluetooth kernel extensions cannot be built from this source collection.**

## Run the host tests

Use a regular user account, Python 3.9 or later and the Xcode command line tools with Clang, Swift and the macOS SDK. The tested host is Apple silicon with macOS 27.0.1, SDK 27.0, Apple Clang 21 and Swift 6.4 in Swift 5 language mode. Run from the source root.

```sh
python3 -I tools/test-radio.py
```

Select one group with `--target bluetooth`, `--target service` or `--target ui`. The runner uses the default SDK selected by `xcrun`, builds for the Mac's native architecture and removes its temporary files on exit. C and Objective-C use AddressSanitizer and UndefinedBehaviorSanitizer. Swift tests use AddressSanitizer.

The service and UI create synthetic profiles under a fresh directory inside `HOME`. Use a short, absolute home path on a local filesystem. The production profile store rejects writable shared ancestors, symlinks and unsafe ACL grants. The service reserves part of Darwin's Unix socket path for its control directory and interface name, leaving at most 71 bytes for its root. A shared temporary directory such as `/tmp` will fail these checks.

| Group | What runs | Limits |
| --- | --- | --- |
| [USB bridge and Flex](../userspace/BigSurfBluetooth/usb/) | Stall detection, Slim Pen event recognition, Flex GATT report mapping, connection attempts, device selection and connection sessions. The separate IOUSBHost test drives the SDK's endpoint state machine with synthetic messages and an in-memory interrupt sink. | Host-tested components only. No controller interface, physical HID input, pairing engine, stored bonds, helper executable or USB daemon. The local `BTUSBFlex.h` excerpt contains only the shared process result codes. |
| [Wi-Fi service](../userspace/BigSurfSupplicant/) | Configuration rendering, network settings, control policy, XPC request handling, profile format and storage, startup validation, broker execution and the driver client against IOKit doubles. | Host-tested components only. The shared [supplicant protocol header](../kexts/BigSurfWiFi/src/SupplicantABI.h) is BigSurf's own wire interface. No system broker registration, real network configuration or authentication. |
| [Wi-Fi UI](../userspace/BigSurfWiFiUI/) | Swift state transitions and captive portal classification with synthetic responses, then the C broker and profile store over anonymous XPC. The AppKit sources are also type-checked. | The UI tests run without launching the menu bar app. No app bundle, launch agent, live probe or radio service. |

## Device builds and external inputs

The [PCIe Bluetooth transport](../kexts/BigSurfBluetooth/README.md), [optional native adapter](../kexts/BigSurfBluetoothNative/README.md) and [Wi-Fi controller](../kexts/BigSurfWiFi/README.md) target x86_64 macOS 26 build `25G241`. The three missing headers below are **reference only**. No redistributable replacement has been established. A port would need independently authorized declarations and validation against the target build. The host tests use none of these headers.

| Omitted path under `kexts/` | Consumer and missing contract |
| --- | --- |
| `BigSurfBluetoothNative/NativeControlBase.hpp` | `NativeControl.hpp` derives the control endpoint from `AppleConvergedIPCControl`. Its platform base declaration is absent. |
| `BigSurfBluetoothNative/NativeInterfaceBase.hpp` | `NativeInterface.hpp` derives the transport interface from `AppleConvergedIPCInterface`. Its platform base declaration is absent. |
| `BigSurfWiFi/src/NetworkAbi.hpp` | `BigSurfWiFi.hpp` depends on target-specific IOKit networking ABI checks. The matching networking header overlay is also absent. |

The following upstream projects identify the device dependencies. None are fetched by the host runner. Supplying them alone would still leave the platform declarations, device integration and packaging unavailable.

- Kernel builds depend on [MacKernelSDK](https://github.com/acidanthera/MacKernelSDK/tree/3f750085caa17ec3a7880f11c11bf4f48cd6a164). Wi-Fi also uses the net80211, ClientKit and crypto portions of [itlwm](https://github.com/OpenIntelWireless/itlwm/tree/53c51c2cdd6e4b69beb91f310d74c53422b0f8bd).
- [linux-firmware 20261019](https://gitlab.com/kernel-firmware/linux-firmware/-/tree/a2dcb924f0897368b0b4f305cbf9808cdda90ce0/intel) is the reference for Wi-Fi `iwlwifi/iwlwifi-bz-b0-fm-c0-c107.ucode` and `iwlwifi/iwlwifi-bz-b0-fm-c0.pnvm`, and Bluetooth `ibt-0190-0291-iml.sfi`, `ibt-0190-0291-pci.sfi` and `ibt-0190-0291-pci.ddc`. Firmware remains external.
- A complete Wi-Fi service would also need [hostap 2.12](https://git.w1.fi/cgit/hostap/tree/?id=831364bf02710ad09c2f27d3efa92abeeb5634c0), [OpenSSL 3.5.9](https://github.com/openssl/openssl/tree/45e844fa2a14ec92d146bd8f5778ac130b6625fb), the BigSurf driver and authentication adapters, supervisor and service integration. The executable and these dependencies are omitted.

## Sources and terms

BigSurf's Bluetooth components and tests use [GPL-2.0-or-later](../LICENSE). The Flex GATT implementation, header and test, the two Swift module maps and the Python runner use the same grant. Wi-Fi service and UI files marked BSD-3-Clause retain the [BigSurf BSD terms](../kexts/BigSurfWiFi/LICENSE).

The Flex protocol work references the [Surface Pro 11 Linux project](https://github.com/turbineBMW/surface-pro-11-linux/tree/15e590c3c3298dd75a0b79256efa815c15dc0897). The attempt parser uses Bluetooth event layouts described in [Linux v7.3](https://github.com/torvalds/linux/blob/c03c1a14507dfaf8b856c2608f9ac216021fc222/include/net/bluetooth/hci.h) and [Zephyr v4.2.1](https://github.com/zephyrproject-rtos/zephyr/blob/v4.2.1/include/zephyr/bluetooth/hci_types.h). These are protocol references. The host targets compile BigSurf sources against the locally installed macOS SDK.
