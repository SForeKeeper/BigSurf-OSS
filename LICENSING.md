# Component licenses and credits

BigSurf's original work, including previously unmarked project-owned files, is available under the [GNU General Public License, version 2](LICENSE) or any later version at your option (`GPL-2.0-or-later`), except where existing file or component terms specify otherwise. Upstream licenses, copyright notices and exceptions continue to apply to upstream material and adaptations.

| Source | Applicable terms and attribution |
| --- | --- |
| [Audio](drivers/Audio/README.md#sources-and-credits) | BSD-3-Clause identifiers on existing BigSurf audio files. See the [SOF terms](drivers/Audio/SOF-NOTICE.txt) and [Realtek GPL-2.0-only register data](drivers/Audio/RT1320-NOTICE.md). |
| [BE201 Wi-Fi](kexts/BigSurfWiFi/README.md#sources-and-dependencies) and [CNVi reset](kexts/CNViTopReset.hpp) | [BSD-3-Clause](kexts/BigSurfWiFi/LICENSE) on the runtime and shared reset logic. |
| [Bluetooth PCIe](kexts/BigSurfBluetooth/README.md#sources-and-dependencies) and [native adapter](kexts/BigSurfBluetoothNative/README.md) | [GPL-2.0-or-later](kexts/BigSurfBluetooth/COPYING), including Intel Linux Bluetooth adaptations. |
| [Type Cover and Flex Keyboard](drivers/TypeCover/README.md#source-lineage) | BigSurface, VoodooSerial and BigSurfaceHIDDriver retain their own GPL terms and credits. See the [full GPLv3 text](drivers/TypeCover/BigSurfaceHIDDriver/LICENSE) and individual file headers. |
| [SAM clients](drivers/SAMClients/README.md), [SAM wake](drivers/SAMWake/README.md) and [shared power headers](kexts/BigSurfPower/) | GPL-2.0-or-later for BigSurf-owned work. The device build depends on additional external projects. |
| [Thunderbolt](kexts/BigSurfThunderbolt/README.md#wire-definitions) | Linux wire headers keep their GPL-2.0 notices. The GPL version 2 text accompanies them. |
| [Watchdog and heartbeat](kexts/BigSurfWatchdog/README.md) | GPL-2.0-or-later for the BigSurf logic, userspace heartbeat and tests. |
| [Ace](userspace/BigSurfAce/README.md), [touch and pen](userspace/BigSurfTouch/README.md) and [Chrome decisions](tools/chrome-gpu-launcher/README.md) | BSD-3-Clause on the existing Ace and touch Swift files. GPL-2.0-or-later on BigSurf's Chrome decision code and the host runner. |
| [SurfinAir](userspace/SurfinAir/README.md#origins-and-terms) | [MIT](userspace/SurfinAir/frontend/LICENSE) on the air2ir3 frontend and marked extensions. BigSurf's standalone compiler tools and examples use GPL-2.0-or-later. |
| [ACPI](acpi/README.md) | [OpenCorePkg BSD-3-Clause](acpi/LICENSE.txt) on the three sample-derived tables. |
| [LPSS](drivers/LPSS/README.md#sources-and-terms) | VoodooGPIO, VoodooI2C and HID sources retain their component grants and notices. The [transfer helper](drivers/LPSS/I2C/Dependencies/BigSurfTransfer.hpp) uses GPL-2.0-or-later. Use GPLv3 when combining it with the VoodooI2C controller. |
| [Power](kexts/BigSurfPower/README.md), [scheduler](kexts/BigSurfSched/README.md) and [package diagnostics](diagnostics/PackageMapDiag/README.md) | GPL-2.0-or-later on original code. Two [Linux PMT tables](kexts/BigSurfPower/PMT-NOTICE.md) retain GPL-2.0. |
| [Radio service, UI, USB and Flex](docs/RADIO.md#sources-and-terms) | BSD-3-Clause on marked Wi-Fi files. GPL-2.0-or-later on Bluetooth and original test support. |
| [Bluetooth probe](diagnostics/BE201Bluetooth/README.md) and [Wi-Fi parser](diagnostics/BE201WiFi/README.md) | GPL-2.0-or-later with Intel credits for Bluetooth and BSD-3-Clause for Wi-Fi. |
| [Display](drivers/Display/LICENSE.md), [GPU memory](drivers/GPU/README.md) and [VA input](userspace/BigSurfVA/input/) | MIT on marked files. The display license includes the Intel and other upstream notices. |
| [Video helpers](docs/MEDIA.md) | GPL-2.0-or-later for original ordering and surface layout code. Referenced external libraries retain their own terms. |
| [External GPU projects](docs/GPU.md#license-boundaries) | Each linked project retains its own license. The integrated GPU driver is not included. |
