# Offline E/F qualification packages

Use `tools/prepare-ef-kit.py` to create baseline-derived foundation kits for
`tools/surface.py`. This directory's older `prepare.py` remains an EFI-copy/hash
validator; it does not create deploy-tool kits. Neither preparation tool contacts
the Surface. The historical `lane-bc` directory name is kept for existing script
paths and is not current ownership.

Supply a self-contained captured baseline with `config.plist`, `kit.json`, and
all enabled bundles under `Kexts/`. An incremental baseline that omits enabled
bundles residing on the ESP cannot be used directly; do not silently fill missing
bundles with arbitrary local builds. Use a complete captured baseline archive
whose provenance records the archive hash.

Example, after building candidates into new output directories:

```sh
python3 -I tools/prepare-ef-kit.py \
  --baseline <captured-baseline-dir> --lane E --name sam-diagnostics-001 \
  --bundle build/ef-typecover-001/TypeCoverSAM.kext \
  --output <output-kit-dir>
```

Preparation verifies x86_64, enabled bundle identities, dependency version ranges,
provider ordering, source-copy hashes and mandatory OpenCore validation. It disables
automatic local power cycles and candidate posture parsing. Its manifest freezes
kit files; keep it with build/test evidence. Hardware ABI compatibility and physical
behavior remain separate acceptance gates.

## Hardware procedure

1. Reconfirm the accepted baseline, external input and recovery access when the
   Surface returns. Use only `tools/surface.py` for deployment/NVRAM and hold the
   lease. Restore the baseline before releasing it unless a passed kit is
   deliberately promoted. Do not install into `/Library/Extensions`.
2. Test SAM timeout diagnostics first, then SAMTelemetry separately. Capture
   IORegistry, transport errors, query/event counters, actual posture source reply
   length/content and native battery state. A failed query must invalidate data.
   The SP12 posture candidate remains disabled until SP11 evidence supports it.
3. Test GPIO/button interrupt counters before input publication. Verify exact
   providers, individual presses, simultaneous buttons and absence of storms.
   Use the separately built PlatformButtons counter personality before its input
   variant. No button hardware acceptance is claimed by offline kits.
4. Test APIC-routed I2C descriptor/reset qualification before production HID.
   `EnableLocalPowerCycle` is false in foundation kits. With the owner present,
   request the separate local cycle only after initial reset completion. Require
   two reset completions, APICInterruptCount >= 2, successful transfers and
   QualificationStage=cycle-reset-complete. This proves no GPIO interrupt delivery.
5. Capture actual Elan descriptors/reports and validate the generic descriptor
   parser against them. The offline production pen candidate's qualifier is
   restricted to MSHW0585. Touch uses patched VoodooInput; native
   pressure/tilt/eraser/proximity use the foreground `Session/bigsurf-pen-session`
   helper with explicit macOS permissions. See `drivers/LPSS/HID/README.md` for
   its tests and manual session procedure. Never attach the exclusive qualifier
   and production input to the same nub.
6. Keep the accepted HID subtree-preserving detach path. Shared HID termination,
   cover replacement and Flex handoff need their own integrated candidate. Then
   test paired device-local off/on, with someone at the console; never issue off
   without a matching on. Preserve diagnostics and recover on failure.
7. Coordinate hibernate/restore with power-management testing. Ordinary S0ix sleep
   is not pursued. Record display-engine quiescence independently of SAM
   DISPLAY_OFF success; record USB-storage/controller recovery because the image
   is on an external SSD. Compare physical lid state and GPE observations before
   adopting changes. Linux delays, ASPM settings, GPE masks and lid overrides are
   not macOS fixes.
8. SAMWake remains disabled. Any later wake experiment must distinguish battery
   and adapter events from keyboard activity, and qualify subscription suppression,
   restoration and a full state refresh. Stopping polling does not silence the EC.

Only actual target observations count as physical acceptance. Host models do not
execute IOKit scheduling, ACPI, MMIO or interrupts. Keep `AppleACPILid` and the CMOS
RTC path. No firmware flashing, forced fan speeds or custom thermal limits.
