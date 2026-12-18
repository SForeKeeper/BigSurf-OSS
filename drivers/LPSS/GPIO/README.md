# Lunar Lake GPIO offline candidate

`BigSurfGPIO` implements the existing VoodooGPIO interrupt API as a subclass,
matching the INTC105F ACPI compatible ID. The bundle `org.bigsurf.LunarGPIO`
version `0.4.0` owns and exports the VoodooGPIO base class; consumers must depend
on this bundle and must not compile another definition of that class.

The provider's `_DSD` must contain the device-property and hierarchical-data
UUIDs, revision 1.0, five register offsets, 16-byte pad stride, and up to eight
groups. Each referenced local four-character package supplies pad count and
absolute pad register offset. The driver uses these firmware offsets, not a
chip-wide pad-number table. It rejects malformed values, overlapping pads and
writable register banks, out-of-map accesses, inaccessible REVID/PADBAR,
non-host ownership, configuration locks, alternate functions and firmware
SMI/NMI/SCI routes. Ownership uses legacy packed four-bit fields below revision
0x110 and per-pad three-bit ownership starting at 0x110, following Linux.

`BigSurfACPIResourceSource` is an OSString absolute namespace path, e.g.
`\_SB.GPI5`, derived from the actual provider's ACPI-plane path, with ACPI
NameSeg padding removed. I2C clients must require a unique exact source match.
The service is published only after the firmware/MMIO checks and parent IRQ
registration succeed. Consumers pass Linux IRQ_TYPE values (1 rising, 2 falling,
3 both, 4 high, 8 low); getInterruptType returns IOKit edge/level flags.

Only registered enabled pins are dispatched. Status is intersected with enable,
valid-pad and registration masks, then acknowledged with a direct W1C write.
A recursive lock serializes callback execution with unregister and stop, while
allowing a callback to disable/unregister itself. The lock and workloop survive stop until free, so retained callers paused before
locking safely observe the stopped state under the same lock. Pending bits are
rechecked against current enable state before each callback, including after
reentrant callbacks disable another pin. Client references must remain
valid until unregister returns. IRQ setup preserves unrelated pad fields and
enable bits. Stop disables registered pins and drains callback execution before
releasing the mapping. Ordinary GPIO registrations do not restore the firmware's
original pad settings; the narrowly authorized direct-IRQ takeover below keeps
and restores its own separate original image.

Reproduce from the repository root (output directories must not exist):

```
python3 -I tools/test-lpss-gpio.py --output /tmp/lunar-gpio-tests
python3 -I tools/build-lpss-gpio.py --deps build/typecover-deps --output /tmp/lunar-gpio-build
```

The build checks the pinned MacKernelSDK archive and extracted tree against the
existing TypeCover dependency lock, invokes only the local compiler/linker, and
records input digests and compiler commands in build.json. No refs code or
scripts are executed. Tests compile the same register header with a mock that
implements hardware W1C semantics, under ASan/UBSan. The GPI5 worked example is
from saved Surface DSDT: groups B 25 pads at 0x600, D 24 at 0x790, vGPIO 18 at
0x910; local wake pin40 is group1 bit15, PADCFG0 offset0x880.

This is an unsigned, offline kernel candidate. Real REVID/PADBAR, ownership,
ACPI-plane path spelling, parent interrupt routing/sharing, level interrupt
retrigger behavior and pad writes have not been observed on hardware. No
sleep/wake qualification claim is made. There are no general GPIO
output, pin multiplexing or ACPI OpRegion implementations.
Firmware packages are parsed in-kernel; the host tests cover register/topology
logic, not IOACPIPlatformDevice object conversion or IOKit lifecycle execution.
LifecycleTests.cpp exercises a host scheduling model, and the runner also checks
source structure; neither substitutes for IOKit lifecycle runtime validation.

The copied VoodooGPIO.hpp/cpp/linuxirq.h retain upstream copyright notices and
GPL-3.0 license in LICENSE.md (pin 44fc744d26b3e4971d6d8f0027d75c25e1388637).
New source is BSD-3-Clause. Register semantics were independently implemented
using Linux pinctrl-intel.c and pinctrl-intel-platform.c as reading material;
no Linux source is compiled or imported.


### Offline PM and optional wake groundwork (0.2.0)

The PM off transition drains callbacks under the registry lock, captures only
registered, configured, host-owned and unlocked interrupt pads (PADCFG0/1/2,
excluding volatile RX state), and masks their normal interrupt delivery. Only an
explicitly armed wake pin retains its enable bit. Resume first masks and clears
every group, as start() and Linux `intel_pinctrl_resume_noirq`
(`intel_gpio_irq_init`) do, then rechecks each captured pin's ownership/locks and
retained driver-mode HOSTSW_OWN, restores its pad fields, acknowledges only that
pin, then restores requested normal delivery. PM restoration does not reacquire
an ordinary pad that reverted to ACPI ownership. The one exception is the
registered direct-IRQ touch pad: after hibernation the firmware has rebuilt its
boot state, and when the pad holds exactly the recorded original it is taken
again with the registration's writes (Linux restores PADCFG and HOSTSW_OWN of
every requested pad), counted in `BigSurfGPIODirectRetakeCount`; any other state
fails closed and is left as found. Unrelated pad bits are preserved. Ownership/lock loss fails closed for software
delivery and increments BigSurfGPIORestoreFailureCount; inaccessible pads are
never written to force ownership. PM retains registrations and callback targets.
Unregister works during sleep and drops the target and saved configuration; the
resume mask covers its pad. Stop during sleep never
accesses community MMIO. Stop while awake masks owned configured pins. The
mapping and lock lifetime still protect delayed retained callers.

`VoodooGPIO::setWakeEnabledForPin(int,bool)` is appended after the existing
virtual method; the I2C header mirrors that slot order. LunarGPIO is version
0.2.0 with compatible floor 0.2.0 because registration must precede configuration.
The matching I2C consumer requires 0.2.0; the previous 0.1.0 GPIO/I2C pair is kept
as a rollback option, since an old configure-first consumer cannot use this provider.
`BigSurfGPIOWakeCapable` advertises
the narrowly supported provider `\\_SB.GPI5`, pin40. Consumers must decode and
match the saved SAM ACPI resource rather than selecting the first GPIO provider.
Wake requests default false. Only registered configured GPI5 pin40 can opt in
by default. `bigsurf-s0ix=1` also enables power-button pin28 when GPI5 exposes
the firmware's `io-apic-0` GSI14 level-low specifier. Its suspend trigger is a
falling edge. Resume records the raw GPI status and increments the power-button
wake count for a pending pin28 before clearing the status bank. Arming
requires an awake provider. The wake mask is independent of the client's normal
enable request. Disarming while asleep revokes the software request; the resume
mask covers the hardware. Unregister cancels the request. A parent interrupt
while asleep is counted and the parent event source is disabled until resume to
avoid level storms; the suspended community and clients are never accessed.

The evidence is Linux `c03c1a14507dfaf8b856c2608f9ac216021fc222`,
`drivers/pinctrl/intel/pinctrl-intel.c` save/restore and IRQ semantics, plus the
saved Surface DSDT GPI5 topology and SsdtSurf SAM resource. The captured
Surface SSDT16 table is 6018 bytes, SHA-256
`1c7fcbae76bbb649ec20ec3b35960ca17a01b924358d1e72a375b95039f003f3`;
the descriptor starts at offset0x1ff. The raw SsdtSurf GPIO
interrupt descriptor is
`8c2000010001001900030000000017000019002300000028005c5f53422e4750493500`:
local pin0x28, source `\\_SB.GPI5`, interrupt flags0x19 (edge, active-high,
shared-and-wake). The following GpioIo resource uses the same pin; this driver
never changes its output value. The saved SsdtSurf does not fully disassemble
with the available iasl; this is raw descriptor evidence, not an invented ASL
listing. `BigSurfGPIOPlatformWakeQualified` remains false: pin arming does not
implement the missing platform interrupt wake bridge, establish macOS system
wake policy, or prove the parent APIC/ACPI wake route. Parent/consumer PM ordering
and wake IRQ delivery require physical qualification. Do not enable this opt-in
by default: pinned Linux Surface Aggregator also defaults wake disabled because
of spurious firmware events.

Initial zero counters are published for sleep, resume, restored pins, restore
failures, parent interrupts, callbacks and wake observations. Awake and requested
wake-pin count are explicit properties. WakeObservationCount counts parent
observations while suspended and pending armed-pin status on resume; it is not a
system wake success count. RegisterTests uses literal W1C mock registers to
verify the production capture/restore helper and preservation of unrelated bits.
PowerTests is a separately labelled PM ordering model (including unregister,
stop, ownership loss and failed parent/bus/IRQ recovery), not an IOKit runtime
test. Physical suspend/resume, power-removal access safety, pending level IRQs,
repeated cycles and teardown during suspend remain hardware gates.

### Input sampling ABI (0.3.0)

`readInputForPin(int, bool *)` is appended after the 0.2.0 wake slot. It returns
raw electrical RX state only for registered/configured pins on an awake, mapped
provider, with ownership, routing and input-enable checks. Failure leaves the
output unchanged; the method performs no writes. New consumers require 0.3.0;
the provider retains compatibility floor 0.2.0 for older I2C and SAMWake clients. Register tests
exercise RX values and ownership/routing refusal. Runtime PM/IOKit behavior
still needs Surface qualification.

### Bounded Surface touch direct IRQ (0.4.0, not lifecycle-qualified)

`registerSurfaceTouchInterrupt` is appended after the 0.3.0 input slot in both
owned ABI headers. Existing virtual slots and the 0.2.0 compatible floor remain
unchanged. The new I2C consumer requires 0.4.0; rebuild GPIO and I2C together.
Buttons (0.3.0 minimum) and SAMWake (0.2.0 minimum) use unchanged slots and do not
require a new dependency minimum or functional changes.

Generic `setInterruptTypeForPin` still refuses every ACPI-mode pad. The new
atomic registration path accepts only consumer TPL1 / IOName MSHW0584, APIC
controller `io-apic-0` / GSI108, provider `\\_SB.GPI1`, local pin44. It rechecks the
live PAD_OWN, configuration lock, HOSTSW_OWN, PADCFG0/1/2 and REVID. Firmware must
already provide an ACPI-mode, GPIO-input, IOAPIC-only route: no native PMODE,
SCI/SMI/NMI routing, RX disable, or enabled TX buffer. PADCFG1's low byte must be
108. This is a check against one observed tuple, not a claim that the selector
is a globally unique GSI map on arbitrary Intel controllers. The diagnostic
`BigSurfGPIOAPICRoutes` string is never used for binding; its completeness flag
now explicitly reports truncation.

The qualified route requires firmware level RXEVCFG0/RXINV0, IOACPI level/type-valid
flags3, and one matching `_CRS` ExtendedInterrupt resource declaring consumer,
level, active-low GSI108. Kit032 proved that preserving RXINV0 after removing the
direct IOAPIC route asserts an idle-high input and causes repeated resets. The
removed downstream active-low interpretation must instead become GPIO RXINV1.
Takeover clears route bit20 and sets RXINV bit23: observed original normalized
`0x80100100` becomes `0x80800100`. Trigger and pulls remain unchanged; the original
image is retained for restoration. Other polarity/trigger combinations are not
qualified. IOACPI bit1 remains type-valid, never a polarity source.

An immutable original image is separate from the client's PM image. Setup
failure rolls back partial writes. Unregister and awake stop restore the original
pad fields, host bit and individual enable bit, preserving neighbours. Sleeping
unregister drops the callback but keeps the original for restoration before
resume delivery. An outstanding original blocks another registration. All-ones
MMIO/readback failure, PAD_OWN/config-lock loss, HOSTSW_OWN handoff or unexpected
pad changes fail closed; firmware fields are not overwritten to force recovery.
Where the pad is still driver-owned/unlocked, our delivery is masked even if an
unexpected pad change prevents restoration.

`BigSurfGPIOOriginalPADCFG0/1/2`, `OriginalHOSTSWOWN`, `OriginalPADOWN` and
`OriginalPADCFGLOCK` preserve pre-write values (each name has the BigSurfGPIO
prefix). `OriginalSnapshotValid` must be true before interpreting them.
`BigSurfGPIOFirmwareIRQType` is the decoded Linux type. Persistent nub/GPIO
`BigSurfGPIOInterruptRegisterStatus`, `InterruptConfigureAttempted`,
`InterruptConfigureStatus` and `InterruptConfigurePhase` localize setup. Numeric
phases are success0, invalid-route1, capture2, mask3, ownership4, configuration5.
`BigSurfGPIOOriginalRestoreStatus`, `OriginalRestorePending`,
`OriginalRestoreUnresolved`, `OriginalRestoreCount` and the existing restore
failure count expose restoration, including failed rollback. Nub
`BigSurfInterruptTypeStatus`, `RegisterStatus`, `EnableStatus` and
`UnregisterStatus` preserve the actual IOReturn for event-source factory failures.

**Suspended stop remains unqualified:** after PMstop there is no guaranteed
resume callback on which to return an original. Stop never accesses suspended
MMIO; it leaves an explicit unresolved status/failure on the GPIO service and
persistent ACPI provider instead of claiming restoration. Do not treat this as
lifecycle acceptance or unload the pair while suspended. Synchronous MMIO faults
and firmware races between individual register operations cannot be trapped by
these readback checks; physical PM/removal qualification remains required.

RegisterTests executes the production transactions with ignored writes, partial
rollback failure, inaccessible readback, ownership/lock loss, neighbour and raw
snapshot preservation. Its separately labelled lifecycle scheduling model uses
the same transactions for awake teardown, deferred sleep unregister and
unresolved suspended stop; it does not emulate IOKit PM or interrupt dispatch.
