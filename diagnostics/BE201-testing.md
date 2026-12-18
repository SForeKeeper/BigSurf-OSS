# BE201 prototype hardware session

These independent diagnostic kexts target the Intel Surface's Wi-Fi PCI
`8086:a840` and Bluetooth PCI `8086:a876`. They do not supply desktop networking
or Bluetooth pairing. Read each driver's README for the exact implemented
milestone and opt-in flags; compilation is not a hardware result.

## Build and prepare

The build uses Xcode 27.1 and the independently staged MacKernelSDK dependency
already used by PackageMapDiag. It verifies that staged SDK files match the
pinned archive. It does not compile or execute code from `refs/`.

```sh
python3 -I tools/build-be201.py --output build/be201-session
for radio in WiFi Bluetooth; do
  python3 -I tools/prepare-kit.py --base <baseline-EFI-dir> \
    --kext build/be201-session/BE201$radio.kext --identifier org.bigsurf.BE201$radio \
    --name be201-$radio-session --holder <holder> --min-kernel 25.0.0 --max-kernel 25.99.99 \
    --refuse-boot-arg bigsurf-wifi --refuse-boot-arg bigsurf-bt --refuse-boot-arg be201bt \
    --output <output-kit-dir>/kit-be201-$radio-session
done
```

Output directories must be new. Each candidate contains only one radio
prototype. The preparation tool does not install either EFI and does not alter
the baseline. Its manifest records input hashes. A failed validator means the
candidate must not be used. Firmware files are not automatically bundled.
Add `--include-firmware` to the build command to embed the pinned c107/PNVM
and Bluetooth 0190-0291 files as personality data. This preserves Intel notices
and records hashes; it does not turn on active boot flags. The Bluetooth build
also includes the exact Surface's captured DSBR calibration (enable 1, value 15);
the firmware stage must reject other PCI subsystem/revision profiles.

Run focused host checks with `python3 -I tools/test-be201.py`. This runs protocol
tests under AddressSanitizer and UndefinedBehaviorSanitizer, EFI preparation
tests and shell syntax validation. It does not test the hardware transport.

Before testing, confirm the baseline is still the Surface's current working
configuration. Preserve that current EFI separately and retain a tested boot
path to it. Keep wired Ethernet and keyboard available. Do not combine active
radio experiments with unrelated changes.

## Linux control

Enable both radios in Surface UEFI, then run from Linux:

```sh
sudo bash tools/collect-be201-linux.sh /path/to/be201-linux-control
```

The collector reads driver bindings, BAR metadata, kernel logs, radio state and
capabilities. It does not initiate scans, reset devices or change rfkill state.
Missing optional commands are recorded. Keep logs private: they can contain
MAC addresses and other identifiers.

An earlier Surface Linux capture shows Wi-Fi c101/iwlmld startup and Bluetooth
`ibt-0190-0291-iml.sfi`, then `-pci.sfi` and `-pci.ddc`. It proves that Linux
initialized these devices on this Surface; it does not establish success with
newer pinned firmware or with the macOS prototypes.

## macOS sequence

1. Boot the unchanged control EFI. Record `sw_vers`, `uname -a`, UEFI version,
   and `nvram boot-args`. Check actual NVRAM for active prototype flags: OpenCore
   NVRAM Add does not overwrite an existing variable.
2. Boot one candidate in its default probe mode. Collect its IORegistry record:
   `ioreg -r -c BigSurfBE201WiFi -l` or
   `ioreg -r -c BigSurfBE201Bluetooth -l`.
3. Capture kernel logs promptly over wired SSH. Record the kext/build hash,
   exact boot flags, cold/warm start, stage, register identity and error fields.
4. Advance only through the implemented opt-in stages documented by that
   driver's README. A false completion property, unsupported stage or timeout
   is a failed milestone, even if macOS remains responsive.
5. Reboot through the control EFI after each active experiment. Test a genuine
   cold start as well as Linux-to-macOS reboot: inherited Linux firmware must
   not be confused with firmware uploaded by the prototype.

For Wi-Fi the eventual startup acceptance is a real firmware ALIVE with a valid
status/SKU, followed by PNVM completion. For Bluetooth it is first a matching
Read Version command-completion event, then operational firmware readback after
the two-stage load. Neither is evidence of networking, pairing or sleep/wake.

If a driver times out or the machine hangs, save available logs/panic evidence,
boot the control EFI and remove the active flag before retrying. Do not hot-unload
a driver that reports DMA could not be quiesced. Record hardware results in #59
(Wi-Fi) or #64 (Bluetooth) and its Wi-Fi/Bluetooth sub-issues.
