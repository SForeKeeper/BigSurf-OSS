<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
# Optional SAM wake consumer

This experimental macOS component is disabled by default. It coordinates
the [SAM serial hub](../TypeCover/README.md) with a GPIO provider during
power transitions on the Intel Lunar Lake Surface Pro 11. The resource check
requires the exact interrupt configuration for `\_SB.GPI5` pin 40.
Arming this pin does not establish that the platform can wake the machine.

After the Type Cover tests, use Python 3 and C++14 Clang with ASan and UBSan
to run the following command from the repository root.

```sh
python3 -I tools/test-sam-wake.py
```

The four host executables exercise resource rejection, binding epochs, power
reconciliation and the transport's shared power policy. Source and plist checks
cover the default policy, trigger and callback ordering. No sleep or wake
operation is performed.

A kernel build needs the serial hub and a compatible Lunar Lake GPIO provider
with the BigSurf wake interfaces derived from
[VoodooGPIO](https://github.com/VoodooI2C/VoodooGPIO/tree/44fc744d26b3e4971d6d8f0027d75c25e1388637).
This tree includes the [LPSS provider](../LPSS/README.md#device-dependencies).
Add `drivers/LPSS/GPIO` to the include path. Platform routing still requires
target integration. The rising-edge trigger
follows `ssam_irq_setup` in Linux
[`drivers/platform/surface/aggregator/controller.c`](https://github.com/torvalds/linux/blob/c03c1a14507dfaf8b856c2608f9ac216021fc222/drivers/platform/surface/aggregator/controller.c).
