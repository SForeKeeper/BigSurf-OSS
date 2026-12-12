# Surface Pro 11 ACPI samples

These three source tables adapt [OpenCorePkg ACPI samples](https://github.com/acidanthera/OpenCorePkg/tree/78d5ff824992d5b227f842e34d8221eb8f31baf1/Docs/AcpiSamples/Source) for the Intel Surface Pro 11. The [upstream BSD-3-Clause terms and credits](LICENSE.txt) apply to all three. Each filename matches its upstream source.

| Source | Surface-specific change |
| --- | --- |
| [SSDT-EC-USBX.dsl](SSDT-EC-USBX.dsl) | Adds an EC at the PC00 LPC bridge and USB power properties. The firmware has no PNP0C09 EC to disable. |
| [SSDT-PLUG-ALT.dsl](SSDT-PLUG-ALT.dsl) | Declares CP00 through CP07 with IDs 0 through 7 for macOS. |
| [SSDT-RTC0.dsl](SSDT-RTC0.dsl) | Supplies a PNP0B00 RTC under the PC00 LPC bridge. |

With ACPICA's `iasl` on the path, compile into a temporary directory from the repository root.

```sh
out=$(mktemp -d)
for src in acpi/*.dsl; do
    iasl -p "$out/$(basename "$src" .dsl)" "$src" || break
done
```

The PLUG sample intentionally uses legacy `Processor()` objects because the firmware already supplies ACPI0007 devices that macOS does not use here. With iASL 20260408 this produces warning 3168 once per processor. Compilation checks the ASL syntax only. The namespace and CPU IDs are specific to this machine family.
