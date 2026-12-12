<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
# Surface Type Cover and Flex Keyboard

This port targets the Intel Lunar Lake Surface Pro 11 on macOS. VoodooSerial
carries UART traffic to the Surface Aggregator Module (SAM). BigSurface publishes
the serial hub and its HID endpoint. BigSurfaceHIDDriver handles keyboard,
touchpad and accessory reports. The [telemetry clients](../SAMClients/README.md)
and [optional wake consumer](../SAMWake/README.md) depend on that transport.

## Run the host tests

Use Python 3, Clang with C++14 support (both `c++` and `clang++` on PATH),
AddressSanitizer and UndefinedBehaviorSanitizer. On macOS these compiler tools
come with Xcode Command Line Tools. From the repository root run

```sh
python3 -I tools/test-typecover.py
```

The UART tests exercise interrupt sharing, flow control and register handling
with doubles. The SAM tests cover framing, acknowledgements, retries, event
registration, power transitions and detach recovery. The HID tests exercise
the production keyboard mappings, publication, report handling and touch logic.
A work-loop double drives the HID driver and device through detach and teardown.
The keyboard, touchpad and UART resource fixtures are synthetic. Two Python
tests compile the pairing and legacy battery routines from source.

These tests need no kexts or device. They cannot verify kernel scheduling,
physical pairing, wake routing or compatibility with a particular macOS build.

## Source lineage

The three directories contain modified versions of Xiashangning's projects.
[dependencies.json](dependencies.json) pins each source revision. BigSurf
changed the following areas between 2026-10-30 and 2026-12-02.

| Source and original path | Changes in this tree | Supplied license |
| --- | --- | --- |
| [VoodooSerial](https://github.com/Xiashangning/VoodooSerial/tree/71e459e2dae79593808dc968f7e4c8e5bbb56163/VoodooSerial) | Lunar Lake UART, shared interrupts and power transitions | [GPL v3](VoodooSerial/LICENSE.txt) |
| [BigSurface](https://github.com/Xiashangning/BigSurface/tree/82826312a429ede6e6f8441d49de2e2096b69ae4/BigSurface/BigSurface) | SAM framing, queueing, event lifetime, HID discovery and reconnect | [GPL v3](BigSurface/LICENSE.txt) |
| [BigSurfaceHIDDriver](https://github.com/Xiashangning/BigSurfaceHIDDriver/tree/f1aab181c3050602780a7ef34b3a123928a4d53f/BigSurfaceHIDDriver) | HID publication, key remapping, Flex reports, touchpad configuration and teardown | [GPL v3](BigSurfaceHIDDriver/LICENSE) |

The first two upstream license files are incomplete. The
[complete GPL v3](BigSurfaceHIDDriver/LICENSE) accompanies both. Original file
credits and distinct SPDX terms apply. BigSurface credits VoodooI2CHID for
input, Linux MEI and linux-surface IPTS and IPTSDaemon for touch support, and
thanks @he1833. VoodooSerial also includes VoodooI2C work. This source set omits the older MEI and IPTS drivers and their original
matching dictionaries. The independently tested BigSurf length check in
`MEIReceive.hpp` remains. The candidate property lists describe the Type Cover drivers. The HID translation
units are listed in [candidate-sources.json](BigSurfaceHIDDriver/candidate-sources.json).

For protocol comparisons see Linux
[`drivers/platform/surface/aggregator`](https://github.com/torvalds/linux/tree/c03c1a14507dfaf8b856c2608f9ac216021fc222/drivers/platform/surface/aggregator)
and `drivers/hid` at the same revision. Keyboard handling also follows
[IOHIDFamily](https://github.com/apple-oss-distributions/IOHIDFamily/tree/777ccd9698845aadf711e32d843c8c9b777431d9)
and the [Flex Bluetooth notes](https://github.com/turbineBMW/surface-pro-11-linux/blob/15e590c3c3298dd75a0b79256efa815c15dc0897/docs/BLUETOOTH.md).

A kernel build additionally needs matching macOS kernel interfaces, the
MacKernelSDK and VoodooInput revisions in `dependencies.json`, and compatible
IOHIDFamily headers and ABI. The touchpad integration expects VoodooInput to
honor the provider's `VoodooInputTrackpointEnabled` opt-out. This tree supplies
driver sources and host tests only. The ordinary Type Cover path does not
require the optional GPIO wake consumer.
