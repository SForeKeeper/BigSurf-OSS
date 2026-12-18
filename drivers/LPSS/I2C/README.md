# Lunar Lake I2C offline candidate

Owned-source integration for issue #55. Upstream VoodooI2C source is copied from
`6be653a2d2234ac1f7464ebf12716314975c3920`; the unchanged VoodooGPIO ABI
headers are copied from `44fc744d26b3e4971d6d8f0027d75c25e1388637`.
Their licenses accompany the source. No reference-tree scripts or code are run.

The only PCI personality matches Intel `0xa8508086` (`I2C4@19,0`, the `TPL1`
`MSHW0584` HID bus on Surface Pro 11 Intel), leaving the clientless `0xa8788086`
(`I2C0@15,0`), `0xa87b8086` (`I2C3@15,3`) and `0xa8518086` (`I2C5@19,1`)
controllers in power-on LPSS reset and childless in `gIOServicePlane` for
`BigSurfPower`'s `UnboundPci` `PCI_D3hot` management (#1041). It supplies the
100 MHz input clock, 42 ns SDA hold, 171 ns SDA fall and 208 ns SCL fall.
ACPI SSCN/FMCN timing overrides retain upstream precedence. Derived SS high/low
counts are 414/490 and FS counts 74/150; hold is 4 cycles before the existing
DesignWare receive-hold workaround. The candidate preserves D0 setup, restores
BAR remap before LPSS reset release on start/resume, validates the mapped BAR
covers private registers, and avoids register access after resume-map failure.
Linux intel-lpss-pci assigns these IDs ehl_i2c_info (100 MHz, bxt timing node);
its LPSS remap/reset sequences informed this integration. No UART personality,
DMA engine, or speculative fractional clock-divider programming is added.

GPIO interrupt descriptors retain a bounded, NUL-terminated canonical absolute
ACPI ResourceSource string. Each NameSeg has trailing underscore padding removed
before constructing the matching dictionary, so `_SB_` and `_SB` resolve to the
same provider identity. Invalid or truncated descriptors are ignored safely.
The child nub is attached and retained by the controller before its GPIO provider
exists. In start it installs an exact `BigSurfACPIResourceSource` property
notification, rather than blocking or timing out. It publishes to satellite
matching only after the compatible VoodooGPIO provider is available. The same
callback handles providers published before installation and arbitrarily later.
There is no first-controller fallback. Stop removes the notifier (IOKit guarantees
synchronization with callbacks) before releasing its retained GPIO provider. Interrupt registration first claims the provider's exclusive handler slot, then
configures that owned pin. Failed registration never configures the pad; failed
configuration unregisters the handler and returns the configuration error.
Absent GPIO leaves the nub unpublished, rather than dropping the device forever.
The provider dependency is `org.bigsurf.LunarGPIO` version `0.4.0`; its base ABI
implementation is supplied by the sibling GPIO candidate, never linked twice.

Reproduce from the repository root:

```
python3 -I tools/test-lpss-i2c.py --evidence /tmp/bigsurf-i2c-build/test-evidence.json
python3 -I tools/build-lpss-i2c.py --deps build/typecover-deps --output /tmp/bigsurf-i2c-build
```

The build directly compiles nine owned translation units and links an x86_64
kernel executable including kmod metadata, using the specified MacKernelSDK.
It rejects existing output directories and verifies the MacKernelSDK archive
against `drivers/TypeCover/dependencies.json` and every extracted member against
the archive using the existing owned `build/validation.py`. It records the archive
pin, dependency file hashes, source/tool hashes, compiler identity, binary/plist
hashes, and verifies the same inputs after compilation. It checks x86_64 Mach-O
architecture, plist syntax, concrete CF metadata and embedded kmod identity.
It emits the kext and a SHA-256 input/binary manifest. Existing upstream warnings
remain (signed conversions, macro definitions and anonymous C++ struct linkage).
Focused tests compile the actual parser, identity predicate and timing helpers
with AddressSanitizer/UndefinedBehaviorSanitizer. They cover independent timing
literals and rounding, valid GPIO descriptors, every truncated prefix, invalid
pin/source offsets, missing terminators, invalid/relative sources, small resource
framing, multiple provider identities, absent identity, prefix mismatch, padded NameSeg
equivalence and canonicalization buffer overflow.
Notification wiring is checked structurally; tests do not emulate IOKit dispatch.

Hardware gates remain: kext dependency resolution/loading, actual PCI/BAR and
clock behavior, ACPI source spelling, GPIO interrupt delivery, satellite transfers,
suspend/resume and provider removal. No physical Type Cover test, installation,
signing, deployment or end-to-end hardware claim is made by this offline build.


Offline PM recovery now keeps bus readiness false until the physical controller
is mapped, LPSS remap/reset is restored and the DesignWare component ID reads
back correctly. PCI mappings must cover the private remap bank through0x847.
The bus driver masks/stops IRQ delivery before disable; on resume it checks the
parent, restores timing/FIFO/CON with the core disabled, then registers/enables
IRQ delivery. Failed map/readback/init/IRQ setup does not mark the bus awake and
can retry on a later PM-on notification. IRQ enable failure unregisters the IRQ.
BigSurfLPSSReady, BigSurfLPSSResumeFailed and zero-initialized LPSS/bus PM counts
expose attempts and failures; bus LastResumeIOReturn preserves failure status.
ACPI controller optional _PS methods are handled separately from actual method
execution failures. This follows pinned Linux intel-lpss and DesignWare PM
ordering; host source checks and the GPIO PowerTests ordering model are not
proof of IOKit parent ordering or real hardware recovery. Validate mapping,
readback, repeated real power transitions, interrupt delivery and failure
recovery on the Surface before declaring PM supported.

### Explicit Surface touch direct-IRQ integration (GPIO ABI 0.4.0)

The APIC >=48 workaround is not a generic discovery mechanism. Only TPL1 with
hardware ID MSHW0584, `io-apic-0` GSI108 and a valid declared edge/level type is
mapped to the known `\\_SB.GPI1` / local pin44 tuple. Other large APIC interrupts
are not automatically taken over. Notifications use the same exact resource-source
property dictionary as normal GPIO resources; the nub never searches the
`BigSurfGPIOAPICRoutes` diagnostic string or selects an arbitrary first controller.

At IRQ registration the appended typed provider API independently verifies the
consumer and CURRENT raw pad metadata, exclusively claims the pin and applies the
bounded transition with readback/rollback. It accepts only a firmware GPIO input,
IOAPIC-only routing, ACPI-mode HOSTSW_OWN, PAD_OWN host ownership, an unlocked pad,
selector108, level RXEVCFG0 and original RXINV0. The nub separately validates the
real `_CRS` ExtendedInterrupt as one consumer/level/active-low GSI108 resource,
independently of DSM preference. Its downstream inversion becomes GPIO RXINV1;
raw RXINV alone was incorrect on kit032 and caused idle resets. IOACPI flags bit1
is type-valid, not active-low. `BigSurfTouchCRSRaw`, `BigSurfTouchCRSValid`,
`BigSurfACPIExtendedInterruptFlags`, `BigSurfAPICFlags` and original/installed pad
register evidence persist on the nub.
`gpioIRQ` is published only after validated configuration succeeds.

IOInterruptEventSource asks for edge/level before registering. The nub returns the
declared type for this route, then registration verifies it against firmware before
any takeover writes. `BigSurfInterruptTypeStatus`, `RegisterStatus`, `EnableStatus`
and `UnregisterStatus` retain the exact IOReturn; the GPIO API also records separate
exclusive-claim/configuration/rollback evidence on nub and GPIO. GPIO teardown keeps
an immutable original independent of PM state, including deferred restoration after
sleeping unregister. Nub stop unregisters an owned GPIO IRQ before releasing its
provider, and repeated unregister cannot revoke somebody else's registration.

Rebuild GPIO and I2C as a pair; source/build metadata require provider0.4.0. Appended
slots preserve older Buttons0.3.0 and SAMWake0.2.0 clients without changing their
minima. The GPIO README documents transaction evidence, rejected states and the
explicitly unresolved suspended-stop limitation. No host test establishes IOKit
lifecycle, firmware concurrency or physical sleep/removal safety.
