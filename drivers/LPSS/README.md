<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
# Lunar Lake GPIO, buttons, I2C and HID

These sources target the Intel Surface Pro 11. The host suites exercise interrupt
routing, button reports, ACPI resource parsing, DesignWare transfer and standby
logic, HID framing, touch and pen input, and the [contact protocol](HID/ContactProtocol.md).
The [synthetic digitizer](HID/SyntheticDigitizer.hpp) models five finger slots, a
pen and separate vendor reports. It contains no captured hardware descriptor.

## Run on a Mac

Use Python 3 and Xcode with an active macOS SDK, Apple Clang with C++14/17,
ASan and UBSan, and Swift with Swift 5 language support. AppKit, IOKit and
ApplicationServices come from macOS. From the repository root run

```sh
out=$(mktemp -d)
python3 -I tools/test-lpss-gpio.py --output "$out/gpio"
python3 -I tools/test-lpss-gpio-metadata.py
python3 -I tools/test-lpss-buttons.py
python3 -I tools/test-lpss-i2c.py
python3 -I tools/test-lpss-hid-probe.py
python3 -I tools/test-lpss-hid.py
python3 -I tools/test-sam-wake.py
```

The GPIO runner creates a new directory for its binaries and report. The
HID runner uses offline session self-tests and the [touch and pen Swift
suites](../../userspace/BigSurfTouch/README.md). The Swift tests use temporary local Unix sockets. Use `--swift-only` to run just those nine suites. The metadata test checks
the optional [SAM wake](../SAMWake/README.md) consumer. No kext, device,
device logs, developer kit for the kernel or network access is required.

## Device dependencies

Only the host path is supported here. Device sources target x86_64 and need
a local macOS SDK and [MacKernelSDK headers and libkmod](https://github.com/acidanthera/MacKernelSDK/tree/3f750085caa17ec3a7880f11c11bf4f48cd6a164).
The host commands do not build or validate any of these bundles.

| Target | Additional inputs for integration |
| --- | --- |
| LunarGPIO | The included VoodooGPIO provider exports ABI 0.4.0 with a 0.2.0 compatibility floor. SAM wake uses `drivers/LPSS/GPIO` on its include path and requires the serial hub. |
| Platform buttons | LunarGPIO 0.3.0 or later. Use target-compatible IOHIDDevice and IOHIDEventService headers and check imports against the provider and target kernel collection. Vtable checks need the matching KDK. |
| VoodooI2C and I2C qualification | LunarGPIO 0.4.0, the included ACPI parser, shared power headers and VoodooI2C provider for the qualification client. See the license boundary below. |
| BigSurfI2CHID and its trackpad bridge | VoodooI2C, the shared power and SAM callback headers, [VoodooInput](https://github.com/acidanthera/VoodooInput/tree/d897813718c2ef9ad143b6a86240fe52dcb1693e) including VoodooInputMessages.h and optional trackpoint support, target-compatible IOHIDDevice and IOHIDEventService headers, and the two local tablet headers below. Import and vtable verification also require the target kernel collection and matching KDK. |

Only `HID/NativePen.cpp` includes `Compatibility/IOHITabletPointer.h`, which
includes `IOHITablet.h`. Both are external. See
[IOHIDFamily at the checked revision](https://github.com/apple-oss-distributions/IOHIDFamily/tree/777ccd9698845aadf711e32d843c8c9b777431d9/IOHIDSystem/IOKit/hidsystem)
and [header hashes](HID/upstream.json). For authorized local integration the
include root must contain both files under `Compatibility/`.
[APSL 2.0](https://opensource.apple.com/apsl/) §§2.1 and 4 require retaining
the notices and license for distributed covered source even in a larger work.
No Apple header, SDK overlay, kernel collection or combined binary is supplied.

## Sources and terms

BigSurf adaptations dated 2026-12-12 retain upstream notices. File-level
terms apply, including BSD-3-Clause and GPL-3.0-or-later. Unmarked original
BigSurf work and new test support use [GPL-2.0-or-later](../../LICENSE).

- [VoodooGPIO](https://github.com/VoodooI2C/VoodooGPIO/tree/44fc744d26b3e4971d6d8f0027d75c25e1388637) supplies the GPIO base and IRQ headers. BigSurf added wake, input and direct interrupt slots. See [provider terms](GPIO/LICENSE.md) and [I2C copy](I2C/voodoogpio-LICENSE).
- [VoodooI2C](https://github.com/VoodooI2C/VoodooI2C/tree/6be653a2d2234ac1f7464ebf12716314975c3920) supplies the controller, device nub, helpers and ACPI parser. BigSurf changed selection, timing, interrupt routing, transfers and power recovery. The [upstream license file](../TypeCover/BigSurface/LICENSE.txt) begins mid-title and is identical to the copy supplied with BigSurface. The parser shares [CoolStar’s IRQ definitions](../TypeCover/VoodooSerial/VoodooSerial/ACPIParser/linuxirq.hpp) with VoodooSerial. See the [complete GPLv3](GPIO/LICENSE.md).
- [VoodooI2CHID](https://github.com/VoodooI2C/VoodooI2CHID/tree/27277936bc16c215ae7f9b31e76e3231778d04bd) informed the bounded transport and touch and pen adaptation. See the [GPLv3 text](HID/LICENSE.md) and [source paths and reference hashes](HID/upstream.json). Wacom and OpenTabletDriver were behavior references.
- [Linux](https://github.com/torvalds/linux/tree/c03c1a14507dfaf8b856c2608f9ac216021fc222/drivers) and [linux-surface](https://github.com/linux-surface/linux-surface/tree/8c62d84193a38bd097238b192a4f7262db8a9f7e) informed register behavior, buttons and transfer handling.

### I2C transfer helper

BigSurf offers [BigSurfTransfer.hpp](I2C/Dependencies/BigSurfTransfer.hpp) under
[GPL-2.0-or-later](../../LICENSE). This grant also covers earlier copies
of the same BigSurf implementation marked GPL-2.0-only.
Use [GPLv3](GPIO/LICENSE.md) for the helper when combining it with the GPLv3
VoodooI2C controller. The controller retains its existing license.

The helper follows the transfer, abort and power sequencing in the Linux
[DesignWare driver](https://github.com/torvalds/linux/tree/c03c1a14507dfaf8b856c2608f9ac216021fc222/drivers/i2c/busses)
(`i2c-designware-master.c`, `i2c-designware-common.c` and `i2c-designware-core.h`),
copyright 2006 Texas Instruments, 2007 MontaVista Software Inc. and 2009
Provigent Ltd. Retry behavior follows the [Linux I2C core](https://github.com/torvalds/linux/blob/c03c1a14507dfaf8b856c2608f9ac216021fc222/drivers/i2c/i2c-core-base.c),
copyright 1995–1999 Simon G. Vogl and 2013–2017 Wolfram Sang.
All four Linux files use GPL-2.0-or-later.

The separate HID target still requires external Apple tablet headers.
Redistribution of a HID build using those headers remains unresolved.
