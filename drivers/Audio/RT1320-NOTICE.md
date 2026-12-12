# RT1320 register data

The Linux source is [rt1320-sdw.c at v7.3](https://github.com/torvalds/linux/blob/c03c1a14507dfaf8b856c2608f9ac216021fc222/sound/soc/codecs/rt1320-sdw.c). Copyright(c) 2024 Realtek Semiconductor Corp. Covered material from this source retains [GPL-2.0-only](../../LICENSE). The original BSD-3-Clause notices apply to the separately authored BigSurf code in these files. Use GPL version 2 when distributing the combined preset implementation.

| File | Material and adaptation |
| --- | --- |
| [Rt1320.hpp](Rt1320.hpp) | The four ordered arrays `kVcPresetVendor`, `kVcPresetMailbox`, `kVcPs0Parameters` and `kVcAnalogTail` hold 78, 14, 37 and 9 writes from `rt1320_vc_blind_write`. The driver handles the two PDE23 power requests separately. The register cache model produces the resume list `kVcResync`. |
| [Rt1320Readback.hpp](Rt1320Readback.hpp) | `kReadbackExcluded` converts the volatile register cases and gaps in the readable register ranges to an exclusion table. |
| [tests/LinuxVcPreset.hpp](tests/LinuxVcPreset.hpp) | `kEntries` keeps all 140 entries in original order for independent comparison. The test models the v7.4-rc3 readable and volatile ranges and describes the changes relative to v7.3. |

The changes split register programming across the firmware load, power transition and restart phases. The test data includes no MCU firmware. BigSurf's source adaptations predate this export. Attribution and source boundaries were documented on 12 December 2026.
