# LPSS remote qualification consumer

This diagnostic personality is intentionally enabled in this candidate's plist
(`EnableQualification`, `EnableLocalPowerCycle`). Remove the personality for a
production HID bundle. Do not deploy a second HID satellite for these nubs.
It exclusively opens the nub and publishes no input interface.

The service accepts only the exact IOName MSHW0584 or MSHW0585, GPIO mode with
BigSurfGPIOReady=true, or firmware-routed APIC mode. It evaluates only HID-over-I2C's standard descriptor DSM
function 1, revision 1, accepts an integer register within 16 bits, and performs
one combined write/read of that register for the 30-byte descriptor. No address
scan, arbitrary register writes or extra ACPI methods occur. Fixed descriptor
length/version, bounded report/input lengths, reserved bytes, command register
and IDs are checked. Command writes additionally require ELAN 04f3:4374 for
MSHW0584 or 04f3:4375 for MSHW0585, matching the saved Surface Linux identities.

After standard SET_POWER ON and 60 ms settling it enables the GPIO source and
sends standard RESET. Only a hardware device interrupt followed by a successful
2-byte input read returning length zero qualifies reset completion. The source
is disabled on completion, timeout, read error or unexpected packet. An enabled
local cycle sends SET_POWER SLEEP, waits 100 ms, sends ON, waits 60 ms, and
qualifies a second RESET using the same physical interrupt/read path. This
proves command acceptance and post-cycle response; it does not measure the
peripheral's power rail or system suspend/wake. There is no arbitrary userclient
or runtime power API; the reviewed plist enables a single cycle per attachment.

After loading the reviewed pair, collect without physical input:

```
ioreg -r -c BigSurfI2CQualification -l
ioreg -r -c VoodooI2CControllerDriver -l
ioreg -r -c BigSurfGPIO -l
ioreg -p IOACPIPlane -l
```

Pass for the exact device requires QualificationStage=cycle-reset-complete,
DescriptorTransactionCount=1, ResetCompletionCount=2, DeviceInterruptCount>=2,
IRQReadCount>=2, IRQPacketLength=0 and LastIOReturn=0. Confirm VendorID/ProductID
and HIDDescriptor. Controller BigSurfTransferCount and
BigSurfControllerInterruptCount must be positive, BigSurfLastTransferIOReturn=0,
BigSurfLastAbortSource=0. Those controller snapshots follow gated transactions;
the IRQ counter is incremented atomically without allocation in hard IRQ context.

If GPIO never publishes, inspect its persistent ACPI provider's
BigSurfGPIOProbeStage. It records firmware-dsd, map-registers,
validate-revid-padbar-topology, canonical-acpi-path,
register-parent-interrupt or ready, with BigSurfGPIOMapLength, BigSurfGPIOREVID
and BigSurfGPIOPADBAR once mapped. No speculative MMIO fixups are performed.
If a nub never publishes, inspect its BigSurfGPIOResourceSource/BigSurfGPIOReady
and the matching GPIO BigSurfACPIResourceSource. Existing nub i2cAddress, sclHz,
gpioPin and gpioIRQ are the actual parsed ACPI values; controller numbering is
not inferred from Linux adapter numbering.

Failure stages distinguish descriptor-dsm-failed, descriptor-transfer-failed,
descriptor-invalid, descriptor-identity-mismatch, power-on-failed,
reset-write-failed, reset-irq-timeout, irq-read-failed,
unexpected-input-packet, sleep-command-failed and cycle-power-on-failed.
LastCommandIOReturn preserves the actual failed command return even when the
stage uses a generic failure category. InterruptRoute explicitly identifies GPIO or APIC. The corresponding
GPIOInterruptCount or APICInterruptCount must be >=2; the other remains zero.
APIC success makes no GPIO delivery claim. Boot-002 TPL1 is firmware-routed
io-apic-0 GSI108, not a GPIO source. Its parsed address is 0x16, 400kHz.
BigSurfAPICGSI/BigSurfAPICController expose the accepted platform metadata.

A positive interrupt count alone is not
a pass, and a valid descriptor alone proves no GPIO delivery.

Host tests use a mock combined transport and literal descriptor/command byte
fixtures under ASan/UBSan. They do not execute IOKit, ACPI evaluation, MMIO or
hardware interrupts. Cross-build evidence pins source and SDK inputs; a real
remote registry capture remains mandatory. Do not unload while callbacks or
transactions are being exercised; use the established deployment rollback path.


The diagnostic can now repeat the same local HID sleep/power-on/reset cycle
without reloading. An administrator may send a setProperties dictionary with
`RunLocalPowerCycle = true` to the BigSurfI2CQualification service after stage
reset-complete or cycle-reset-complete. The kernel checks administrator privilege
and rejects requests while busy/asleep. LocalPowerCycleCount counts completed
cycles, with existing reset/IRQ counters cumulative. EnableLocalPowerCycle still
requests just one automatic cycle after initial qualification. The per-device
HID command cycle is distinct from a real system/controller power transition.

The diagnostic joins the PM tree, cancels timers and device IRQ observations
before provider sleep, and restarts descriptor/identity/reset qualification after
resume. It starts no nested I2C transactions from the PM-off callback. A generation
guard discards continuations of blocking transactions interrupted by a PM change.
SystemSleepCount/SystemResumeCount, DescriptorTransactionCount, IRQReadCount,
LocalPowerCycleCount and route/interrupt/reset counters start explicitly at zero.
A real transition must produce new descriptor and reset/IRQ evidence after resume;
a positive cumulative count from before sleep is insufficient. Registry stage
system-suspended and system-resume-scheduled identify this boundary. Host tests
cover command bytes and structural PM/privilege guards only; real PM ordering,
transaction cancellation, exclusive lifetime and IRQ recovery remain hardware
gates.
