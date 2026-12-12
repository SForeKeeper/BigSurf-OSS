<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
# SAM power and telemetry clients

These macOS drivers consume the [Type Cover serial hub](../TypeCover/README.md)
on the Intel Lunar Lake Surface Pro 11. They translate battery and AC state,
temperature, fan and posture events into native power and monitoring data.

After the transport tests, run the following command from the repository root
with Python 3 and a C++14 Clang toolchain with ASan and UBSan.

```sh
python3 -I tools/test-sam-clients.py
```

Nine host executables exercise production decoding, power publication policy,
profile selection, posture, charge limits, SMC keys, refresh and callback
handoff. The SMC test uses [BigSurfPower’s key table](../../kexts/BigSurfPower/SMCKeys.hpp)
and its telemetry header to check for key collisions. No power driver runs.
Source checks cover event invalidation and timer teardown. These checks
do not write device settings or exercise IOKit scheduling.

Kernel integration requires the serial hub, matching kernel headers and the
[VirtualSMC](https://github.com/acidanthera/VirtualSMC/tree/b5c62c2311540c529c00996d0d9cec33f8e571c9/VirtualSMCSDK)
and [Lilu](https://github.com/acidanthera/Lilu/tree/0249c3a918c68a43891350f35fded615b1575776/Lilu/Headers)
interfaces. Those external SDKs are unnecessary for the host tests.

Protocol references include Linux
[`drivers/power/supply/surface_battery.c`](https://github.com/torvalds/linux/blob/c03c1a14507dfaf8b856c2608f9ac216021fc222/drivers/power/supply/surface_battery.c),
`surface_charger.c`, `drivers/hwmon/surface_{temp,fan}.c` and
`drivers/platform/surface/surface_aggregator_tabletsw.c` at that revision.
The [posture resync](https://github.com/turbineBMW/surface-pro-11-linux/blob/15e590c3c3298dd75a0b79256efa815c15dc0897/kernel/sp11-tablet-mode-resume-resync.patch)
and [charge limit](https://github.com/turbineBMW/surface-pro-12-linux/blob/5eb8c1de20750287bec3add9f6fbe66a0f3d28f9/dkms/patches/0024-power-supply-surface-battery-add-a-charge-limit.patch)
patches describe the additional event and wire semantics.
