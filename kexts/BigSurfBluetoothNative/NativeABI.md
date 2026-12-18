# Native ACIPC adapter: exact target and limits

The adapter targets only x86_64 macOS build **25G241**, kernel
`xnu-12377.161.15.700.19~2/RELEASE_X86_64` (Darwin 25.6.0). `targetBuild()` reads
exported libkern version values and the version string in probe/start before any
Apple-native child service is constructed. No `osversion` private global is assumed available. The
backend requires the exact target's `com.apple.kpi.private` 25.6.0 dependency for
`thread_call_cancel_wait`; replacing this drain with a nonwaiting cancellation
would violate teardown ownership.

The adapter is packaged separately as `BigSurfBluetoothNative.kext`; the backend
can load without AppleConvergedPCI. Use `bigsurfbt=1 bigsurfbt-native=1` to request
the optional adapter. Both hardware loading
and this opt-in remain unperformed during authoring. The native declarations
must be requalified before any other build is supported.

## Evidence inputs

The source declarations derive from exact binary inspection, not old SDK
Bluetooth transport headers:

- KDK `AppleConvergedPCI`, x86 UUID
  `C4D9B260-6B76-3EA2-AC1C-EDE5E76D5100`.
- `AppleConvergedTransport.dylib`, x86 UUID
  `C0045AFF-F7EF-3F41-9AE8-36DC39683C76`.
- `bluetoothd`, x86 UUID `DF103126-69A3-3374-BB5E-5030753C2BA2`.
- `ACIPCBTLib.dylib`, exact cache extraction and hashes in
  `build/be201-userspace-25G241/manifest.json`.

The interface declarations, control slots, vtable offsets and disassemblies
were recovered from the 25G241 KDK binaries listed above.

Native Interface is an actual exported IOService subclass, size 0xd0, with a
0x88 IOService prefix and opaque 0x48-byte tail. Seventeen virtual entries begin
at vptr+0x850. Its four default helper methods panic; the project overrides all
of them safely. The project's compatible userclient does not construct Apple's
opaque memory-command objects; unsupported kernel transfer APIs return genuine
unsupported results.

Native Control is an actual exported IOService subclass, size 0x2d0, opaque tail
0x248. Its 78 added vtable entries occupy 0x850..0xab8. `NativeControlBase.hpp`
preserves opaque entries by private, address-only asm-labeled declarations of
the exact native exported symbols. These are **not callable C++ prototypes**.
No method body with an invented return type is provided. The verified pure
`createDeviceFunction(bool,unsigned)` slot is explicitly overridden. All eleven
stateful native callbacks in the inherited IOService prefix are overridden and
use qualified IOService behavior. Native Control init/start/free/power machinery
never operates on the uninitialized opaque tail. Real Apple metaclasses and
constructors/destructors are imported, not redefined.

Candidate layout validation verified all 78
Control tail entries, size assertions, and all eleven callback detours against
the exact KDK. The final production classes still require their own emitted
vtable/import validation after compilation; a candidate layout pass is not a
production or hardware pass.

## Implemented native userspace contract

ACIPCBTLib matches the real `AppleConvergedIPCInterface` metaclass plus
`ACIPCInterfaceProtocol`. The project therefore publishes real subclasses for
`hci`, `acl`, `sco`, and `rom`; registry-name impersonation is not used. Automatic
Apple kernel personalities are rejected because they may invoke opaque native
hardware internals. The compatible own userclient enforces native entitlement
`com.apple.driver.AppleConvergedIPC.user-access`, type 0 and the recovered eight
selectors:

| Selector | Operation | Scalar input | Structure direction |
| --- | --- | --- | --- |
| 0 | open | one zero option | none |
| 1 | close | none | none |
| 2 | write | address, length for async; zeroes for sync | variable input for sync |
| 3 | read | address, capacity for async; zeroes for sync | variable output for sync |
| 4 | send image | native shape | explicitly unsupported |
| 5 | read register | native shape | explicitly unsupported |
| 6 | abort channel | direction 0=in, 1=out | none |
| 7 | start channel | direction 0=in, 1=out | none |

Async methods copy the three populated async-reference fields into zeroed
8-slot storage and retain their userclient. User read memory is pinned writable
in its owning task; write input is copied before return. Completion sends actual
status and one 64-bit byte count, then releases the async port reference once.
Rejected requests leave reference cleanup to the original dispatch, matching the
native failure path. Accepted requests complete or cancel once.

Reads remain pending until a complete packet arrives or their channel closes.
There are 32 pending reads and 32 buffered packets per protocol (the daemon
creates runtime transports with a 32-buffer receive pool).
Undersized reads fail explicitly without consuming or truncating the packet.
Synchronous requests have a bounded five-second wait. Writes have a bounded
64-entry software FIFO feeding real DMA slots, with actual hardware completion
and a five-second pre-submission deadline. NoResources/Busy is retried rather
than passed off as successful transmission. A producer's canceled DMA descriptor
stays hardware-owned until its true completion; only its notification owner is
removed early.

`hci` carries raw HCI command/event bytes, `acl` raw ACL, and `sco` raw SCO. There
is no H4 prefix on these native pipes. This is proven by daemon buffer assembly
at 0x1000b9e69 and Write at 0x1000b9ec3 and by unchanged library task forwarding.
The backend separately supports standard ISO, but **native ISO is not claimed**:
the daemon's internal type 0xf3 uses its SCO handle with an unqualified format.
Such writes are rejected rather than guessed or silently sent as SCO.

`rom` is discoverable so a foreign image request fails explicitly. All SendImage
requests and Broadcom register reads are rejected; no Apple/Broadcom image is
sent to Intel. The backend already boots the pinned Intel images itself.

The real Control class is published for `IOGeneralInterest` registration. Actual
transport-down conditions emit message 0xe3ff8100 with a 24-byte LinkDown record
(type 39 and actual error). Timesync registration needs no userclient; no
0xe3ff8102 timestamp message is emitted without genuine Intel clock correlation.
The control userclient separately requires
`com.apple.driver.AppleConvergedIPCControl.user-access`, matching the exact KDK
`AppleConvergedIPCControlUserClient::initWithTask` entitlement load at 0x18f5d
and true-value comparison at 0x18f8a. The packet entitlement does not authorize
control access. Control log/knob/foreign hardware commands are explicitly unsupported.

The backend's ordinary retained suspend is distinguished from full power-off by
the state/error pair: Suspending or Suspended with success retains native reads
and sends no LinkDown error. Full power-off uses Suspended with an aborted status;
faults use Failed. Those paths cancel requests and report the real error. D0
publishes the new generation before forwarding packets; old unissued writes are
cancelled. These software semantics still require actual daemon sleep/wake tests.

## Readiness is not interoperability

- `NativeABIAvailable`: native class services were published after Intel firmware
  boot and binding of the persistent backend.
- `NativeConsumerOpened`: an entitled native consumer opened at least one pipe.
- `NativeAdapterBound`: HCI, ACL and SCO pipes currently have native consumers
  while the backend is online.
- `DesktopBluetoothReady`: remains false pending actual system-stack qualification.

A successful metaclass lookup or completed native userclient operation is not
proof that MobileBluetooth accepts Intel. BlueTool/daemon firmware and vendor
startup assumptions remain an owner-present validation gate. Existing ROMBoot
configuration is prior evidence, not a patch performed by this source. No
manufacturer/version response, vendor completion, firmware image result or
successful clock correlation is fabricated to pass that gate. Native Skywalk
channels are not advertised: this adapter implements the independently recovered
ordinary ACIPC userclient path. Native daemon transport-selection tolerance must
also be verified.

## Static daemon selection evidence (25G241 x86_64)

The signed x86_64 slices, inspected with `codesign -d --arch x86_64
--entitlements :-`, establish that bluetoothd has both packet and control
entitlements. BlueTool has the packet entitlement but not the control
entitlement. The daemon also lists Apple's packet/control userclient classes
and `IOUserClient` in its sandbox exceptions. This does not establish that the
sandbox accepts the project's subclasses; an actual open must still be tested.

Transport descriptor IDs and `bt-transport-override` values are different
namespaces. The environment selector at 0x1001d11e6 searches descriptor names
from table 0x100aae770. Its `PCIE` descriptor (0x100b1a0c0, ID 7) opens the
ordinary ACIPC implementation at 0x1000ba7f8. That implementation creates HCI,
ACL and SCO interfaces with library protocol IDs 2, 3 and 4. `PCIESW` is a
different descriptor (0x100b1a210, ID 8), opening Skywalk at 0x1000badfe.

In contrast, the numeric override jump table at 0x1001d1acc maps **7 to
Skywalk**, 8 to the SRS path and 9 to Apple PCIe. None of its 12 entries selects
the ordinary `PCIE` descriptor. The board/registry fallback can return numeric
7, including the unknown-board path at 0x10014c92c. Publishing ordinary ACIPC
interfaces therefore does not establish default daemon attachment. The
`BT_HCI_TRANSPORT=PCIE` environment branch is static evidence of an alternate
selector, not a qualified deployment instruction; no launchd environment,
boot argument or daemon configuration was changed to exercise it.

The environment branch bypasses the external-dongle chipset-selection logic
at 0x1001d17f2..0x1001d189d. It does not itself establish that all later chipset
state is generic or Intel-compatible. `BT_CHIP` is not a discovered generic
override: its comparison at 0x100393fcd recognizes `ACI BT` and constructs
chipset 2000, while the final hardware-model fallback at 0x1003947c5 constructs
chipset 1. These model values must not be confused with controller manufacturer
IDs or assumed to be suitable for Intel.

The startup sequence has conditional vendor commands. For example,
`initVSCmdReadVerboseConfigVersionInfo` at 0x100170304 skips the Broadcom request
when the OI chipset value is zero; its callback at 0x100171aba fails the sequence
on an error. The existing ROMBoot flag bypasses one firmware-info stage at
0x100171ccb, not every vendor operation. No complete Intel-compatible native
startup sequence has yet been demonstrated.

Evidence is tied to bluetoothd SHA-256
`f98fa41aefa35fc4d26006dc6917cd9c3b9355e38fc31436512414274032284c`
and the UUID above. Reproducible local excerpts, decoded descriptor/override
tables and x86 entitlement files are recorded under
`build/be201-bt-native-route-001/`. The next native acceptance test must record
the actual selected transport, successful entitled opens, genuine HCI Reset
and Read Local Version responses, and any first failing vendor opcode before
pairing or audio can be claimed.
