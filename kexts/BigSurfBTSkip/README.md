# BigSurfBTSkip

`BigSurfBTSkip` (`org.bigsurf.BigSurfBTSkip`) is a Lilu kernel plugin targeting x86_64 macOS build `25G241`. It routes `_cs_validate_page` to patch `/usr/sbin/bluetoothd` pages as they are validated, widening the `05ac:110a` ignore check at two sites (`Found_USB_Dongle` and `GetProductAndVendorID`) to skip any `0x05ac` USB device (avoiding disruptive probing of the Studio Display XDR `05ac:1116` while leaving the `8087:0037` Bluetooth bridge untouched).

- [BTSkipLogic.hpp](BTSkipLogic.hpp): kernel-free pattern bytes, 4 KiB page patcher, `/usr/sbin/bluetoothd` path check, and `25G241` build guard.
- [BigSurfBTSkip.cpp](BigSurfBTSkip.cpp): Lilu patcher-load route, `kauth` exec counter, and `BigSurfBTSkip` IORegistry root property publication. Pass `-bigsurf-btskip-off` to disable.
- [Module.cpp](Module.cpp) and [Info.plist](Info.plist): kext entry glue and bundle metadata (requires Lilu `1.7.2` and MacKernelSDK to build the kext).

## Host tests

[tests/BTSkipTests.cpp](tests/BTSkipTests.cpp) exercises the pattern offsets, x86 instruction decode, 4 KiB page patcher, and build/path decision logic under ASan and UBSan via `python3 -I tools/test-system.py`.

BigSurf original code is licensed under GPL-2.0-or-later.
