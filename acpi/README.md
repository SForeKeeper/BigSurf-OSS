# Surface Pro 11 ACPI tables and CNVi patches

## OpenCore sample-derived tables

These three source tables adapt [OpenCorePkg ACPI samples](https://github.com/acidanthera/OpenCorePkg/tree/78d5ff824992d5b227f842e34d8221eb8f31baf1/Docs/AcpiSamples/Source) for the Intel Surface Pro 11. The [upstream BSD-3-Clause terms and credits](LICENSE.txt) apply to all three. Each filename matches its upstream source.

| Source | Surface-specific change |
| --- | --- |
| [SSDT-EC-USBX.dsl](SSDT-EC-USBX.dsl) | Adds an EC at the PC00 LPC bridge and USB power properties. The firmware has no PNP0C09 EC to disable. |
| [SSDT-PLUG-ALT.dsl](SSDT-PLUG-ALT.dsl) | Declares CP00 through CP07 with IDs 0 through 7 for macOS. |
| [SSDT-RTC0.dsl](SSDT-RTC0.dsl) | Supplies a PNP0B00 RTC under the PC00 LPC bridge. |

## BigSurf-authored tables and patches

The remaining files in this directory are BigSurf additions (`GPL-2.0-or-later`):

| File | Purpose |
| --- | --- |
| [SSDT-XHCI-PORTS.dsl](SSDT-XHCI-PORTS.dsl) | Declares macOS-only (`_OSI ("Darwin")`) xHCI root hub ports (`PH01`-`PH06`, `PR01`-`PR02`, `PS01`-`PS02`) under `\_SB.PC00.XHCI.RHUB`, working around macOS skipping module-level `If (PU2C/PU3C)` blocks in the firmware DSDT. |
| [SSDT-BS-LPS0.dsl](SSDT-BS-LPS0.dsl) | Declares `\_SB.LPS0 = One` for BigSurf Deep Idle / S0ix kit experiments. |
| [cnvi.py](cnvi.py) | Generates OpenCore `ACPI.Patch` entries (`add_reset_patches`) for the Intel 831W `DSDT` (`LNL`) and `SSDT` (`Cnv_Ssdt`) to defer firmware USB port scopes and synchronize `BRMD`/`RSTT` reset state. |

When an ACPI firmware dump directory is passed explicitly (or set via `BIGSURF_ACPI_CAPTURE` or `local/acpi/`), `cnvi.py` verifies the pinned tables and emits both `ACPI.Patch` dictionaries; otherwise it verifies that the caller's existing `config.plist` already carries both enabled CNVi patches.

## Compilation

With ACPICA's `iasl` on the path, compile into a temporary directory from the repository root.

```sh
out=$(mktemp -d)
for src in acpi/*.dsl; do
    iasl -p "$out/$(basename "$src" .dsl)" "$src" || break
done
```

The PLUG sample intentionally uses legacy `Processor()` objects because the firmware already supplies ACPI0007 devices that macOS does not use here. With iASL 20260408 this produces warning 3168 once per processor. Compilation checks the ASL syntax only. The namespace and CPU IDs are specific to this machine family.
