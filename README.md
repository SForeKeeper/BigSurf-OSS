# BigSurf

BigSurf is a personal, noncommercial collection of drivers, GPU/Metal/shader components, system kexts, and tooling I
wrote and adapted to run macOS Tahoe on the Intel Surface Pro 11.

I use the Surface as my everyday computer. The built-in screen runs smoothly at 120 Hz, and I’ve tested variable refresh rate (VRR) on both the Surface and an Apple Studio Display XDR.

Chrome needed [custom launch settings](tools/chrome-gpu-launcher/README.md) to keep its frame rate in sync with the display. My workaround also disables Chrome’s GPU sandbox, which reduces browser security.

## What’s available

The full driver, GPU (`BigSurfXe`, `BigSurfAccel`, `BigSurfXe` userspace, `BigSurfMetal`), display, shader compiler
(`SurfinAir`), media, radio, input, system (`BigSurfAMFI`, `BigSurfBTSkip`, `BigSurfField`), and build/test tooling
stack is in this repository. Note that [Thunderbolt support](kexts/BigSurfThunderbolt/README.md) is **not fully
verified yet**.

You can use this code to see how macOS talks to the Surface hardware, adapt a driver, or run the host test suites on a
Mac. **You can’t install macOS on a Surface from this repository alone.** Prebuilt binaries, Intel firmware blobs
(`*.bin`), and Apple Kernel Debug Kit (KDK) / proprietary macOS inputs are not included and must be obtained separately
under their own terms.

## Tested hardware

| Component | Configuration |
| --- | --- |
| Model | Microsoft Surface Pro for Business, 11th Edition (Intel) |
| CPU | Intel Core Ultra 5 238V (Lunar Lake), 4 performance cores and 4 low-power efficiency cores |
| GPU | Intel Arc 130V (Xe2), PCI ID `8086:64a0` |
| Memory and storage | 32 GB RAM, internal NVMe SSD |
| Display | 2880 × 1920, up to 120 Hz |
| Wi-Fi and Bluetooth | Intel BE201 |
| Software | macOS Tahoe 26.7.1 (25G241), OpenCore 1.0.8, Lilu and VirtualSMC |

This is the Intel model. The Snapdragon Surface Pro 11 uses a different processor architecture. Some drivers also depend on the exact macOS build listed above.

## Guides and documentation

- [GPU stack guide](docs/GPU.md) — `BigSurfXe`, `BigSurfAccel`, `BigSurfXe` userspace, `BigSurfMetal`, `SurfinAir`, host tests, upstream pins, and license boundaries
- [Fresh installation](docs/fresh-installation.md) — OpenCore ESP seeding and first-boot provisioning
- [Working on the Surface itself](docs/on-device.md) — on-device bootstrap, build, install, and boot-argument workflows
- [Flex Keyboard design](docs/flex-keyboard.md) — attached SAM/KIP and detached Bluetooth LE split-SMP design
- [Field reports](docs/field-reports.md) — diagnosing everyday issues with `bigsurf-field`

<a id="run-the-host-suites"></a>

## Run the tests on a Mac

You’ll need Python 3 and the Xcode Command Line Tools. To try the display tests, run this from the project directory.

```sh
python3 -I tools/test-graphics.py --target display
```

You don’t need a Surface. The tests simulate the panel and check how the driver calculates timing and bandwidth. They won’t change your display settings.

<details>
<summary>All test commands and driver guides</summary>

| Component | Command |
| --- | --- |
| [BigSurfXe kernel driver](kexts/BigSurfXe/README.md) | `python3 -I tools/test-xe.py` |
| [BigSurfAccel & AGDC](kexts/BigSurfAccel/README.md) | `python3 -I tools/test-accel.py` |
| [BigSurfXe userspace & Vulkan](userspace/BigSurfXe/README.md) | `python3 -I tools/test-xe-userland.py` |
| [BigSurfMetal plugin & translator](userspace/BigSurfMetal/README.md) | `python3 -I tools/test-metal.py` |
| [Display](drivers/Display/README.md) and [GPU memory](drivers/GPU/README.md) | `python3 -I tools/test-graphics.py` |
| [Video and media](docs/MEDIA.md) | `python3 -I tools/test-media.py` |
| [Audio](drivers/Audio/README.md) | `python3 -I tools/test-audio.py` |
| [Wi-Fi](kexts/BigSurfWiFi/README.md), [Bluetooth PCIe](kexts/BigSurfBluetooth/README.md) and [native Bluetooth](kexts/BigSurfBluetoothNative/README.md) | `python3 -I tools/test-be201-runtime.py` |
| [Bluetooth over USB, Flex Keyboard and Wi-Fi apps](docs/RADIO.md) | `python3 -I tools/test-radio.py` |
| [Bluetooth transport](diagnostics/BE201Bluetooth/README.md) and [Wi-Fi startup](diagnostics/BE201WiFi/README.md) | `python3 -I tools/test-probes.py` |
| [Type Cover and Flex Keyboard](drivers/TypeCover/README.md) | `python3 -I tools/test-typecover.py` |
| GPIO, buttons, I2C, touch and pen | [Follow the LPSS guide](drivers/LPSS/README.md#run-on-a-mac) |
| [Battery, charging and temperature sensors](drivers/SAMClients/README.md) | `python3 -I tools/test-sam-clients.py` |
| [Surface Aggregator wake events](drivers/SAMWake/README.md) | `python3 -I tools/test-sam-wake.py` |
| [Thunderbolt (not fully verified yet)](kexts/BigSurfThunderbolt/README.md) and [Watchdog](kexts/BigSurfWatchdog/README.md) | `python3 -I tools/test-platform.py` |
| [AMFI](kexts/BigSurfAMFI/README.md), [BTSkip](kexts/BigSurfBTSkip/README.md) and [Field recorder](userspace/BigSurfField/README.md) | `python3 -I tools/test-system.py` |
| [Power](kexts/BigSurfPower/README.md), [scheduling](kexts/BigSurfSched/README.md) and [diagnostics](diagnostics/PackageMapDiag/README.md) | `python3 -I tools/test-policy.py` |
| [Ace settings](userspace/BigSurfAce/README.md), [touch and pen](userspace/BigSurfTouch/README.md) and [Chrome launcher](tools/chrome-gpu-launcher/README.md) | `python3 -I tools/test-apps.py` |

The Swift tests require macOS 26 or later. Check the radio guide for home directory requirements. Two optional media tests use external libva headers. The [ACPI examples](acpi/README.md) and [SurfinAir](userspace/SurfinAir/README.md) have their own build instructions.

The tests ran on an Apple silicon Mac running macOS 27.0.1 with Apple Clang 21. The tests use simulated hardware, so a passing result can’t tell you whether a driver will work on your machine.

</details>

If you get stuck, ask your preferred coding agent to run the failing command in your checkout. Point it to the relevant guide above and give it the first error message, your Mac model, and your macOS and Xcode versions. Remove personal details and credentials from logs before sharing them.

## License

BigSurf is a personal, noncommercial project. Original BigSurf code is `GPL-2.0-or-later` unless a file says otherwise; several vendored GPU and Metal components carry `PolyForm Noncommercial 1.0.0`, `LGPL-3.0-or-later`, `GPL-2.0-only`, `MIT`, or `BSD` terms. See [licenses and credits](LICENSING.md) for the terms that apply to each component.
