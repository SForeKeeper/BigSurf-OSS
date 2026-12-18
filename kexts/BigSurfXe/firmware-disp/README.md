# BigSurfXe firmware, stage profile disp

The firmware table of build profile `disp` (#107, xe display compiled in): `stage_profiles.disp.firmware_lock`
in `build-config.json` points here instead of `../firmware/firmware.lock`, so d0/d1/d2 embed exactly what they did.
Same format and checks as `../firmware/README.md`; no blob is committed.

- `xe/lnl_guc_70.bin`: the GuC row of `../firmware/firmware.lock`, unchanged.
- `i915/xe2lpd_dmc.bin`: the display DMC that `intel_dmc.c` requests on Lunar Lake (`XE2LPD_DMC_PATH`,
  intel_dmc.c:119), DMC 2.29, 60,448 bytes, SHA-256 `eb6f1283f714b9a8af3492802d1478e774e7795e09d75b56865ddaca3ae07abc`
  (Linux on this Surface loaded v2.29).
- `xe/lnl_huc.bin`: the HuC that xe requests for Lunar Lake (`XE_HUC_FIRMWARE_DEFS`, xe_uc_fw.c:123; #112 K1),
  "HuC API/APB ver 9.4.13 for Lunarlake" (`WHENCE:5753-5754`), 643,072 bytes, SHA-256
  `320e765cbe42b0f5f95333794a6a00a4e67246d6ad8393b59b64efdc3506cfe9` (Linux on this Surface used 9.4.13). Used only when the switch is on: env `xe.huc=1` or boot-arg
  `bigsurf-xe-huc=1` (default off, `glue/xe/bsxe_xe_module.c`); otherwise the empty path keeps HuC disabled.
- `LICENSE.xe`, `LICENSE.i915`: verbatim copies of `refs/linux-firmware/LICENSES/LICENSE.{xe,i915}`.

When the GuC row in `../firmware/firmware.lock` moves, move it here too.
