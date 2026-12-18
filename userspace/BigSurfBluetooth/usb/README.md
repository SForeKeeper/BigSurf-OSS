# Synthetic USB Bluetooth controller experiment

`bigsurf-btusb` presents a single full-speed USB device through the public
IOUSBHostControllerInterface framework. It is an experimental native Bluetooth
stack bridge. This offline build does not add Surface verification. No hardware execution is part
of the build or host tests.

Build on a Mac with a macOS 26 or newer SDK:

```sh
make -C userspace/BigSurfBluetooth usb OUT="$PWD/build/bigsurf-btusb-build"
```

The output directory must not already exist. This runs the administrator client
host tests, USB core host tests under ASan/UBSan natively and as x86_64
when available, and builds x86_64 macOS 26 binaries. The output also includes
`bigsurf-flex-connect`, ad-hoc signed as `com.apple.BluetoothSettings` with the
private `com.apple.bluetooth.system` entitlement for the private Surface's AMFI-bypass boot. Separate SDK smoke tests
exercise Apple’s actual controller, port, device and endpoint state machines
against an NSObject interrupt sink; they never instantiate a controller interface.
The manifests record the host OS, SDK and framework bundle versions. Run the USB experiment only as
root on the intended test system, under its existing controller security policy:

```sh
python3 -I build/bt-sudo.py /tmp/btusb-dummy.log '/path/on/surface/bigsurf-btusb --dummy --max-seconds 30'
python3 -I build/bt-sudo.py /tmp/btusb-bridge.log '/path/on/surface/bigsurf-btusb --max-seconds 60'
```

Dummy mode exposes a vendor-class test device without opening the Bluetooth
kernel transport. Bridge mode opens, maps and binds BigSurfBluetooth and exposes
a Bluetooth Primary Controller. Defaults are 120 seconds for dummy mode and
600 seconds for bridge mode; `--max-seconds` accepts 1 through 120 in dummy
mode and 1 through 1800 in bridge mode. `--vid HEX` and `--pid HEX` independently override the default IDs. `--service` selects the launchd daemon behaviour described below; `--flex-raw-auto-connect` enables the raw-HCI stale-bond fallback instead of the default helper; `--help` prints usage and exits zero. `--verbose` or `-v` enables trace output. Logs
contain lifecycle and packet metadata, plus the explicitly allowlisted control
parameters described below; sensitive command parameters and pairing secrets are excluded. HCI class
requests accept `bmRequestType` 0x20 and 0x21 with interface index 0. Verbose
control traces record the five setup fields (request type, request, value,
index and length), never the payload.

## Service mode

`--service` runs the bridge as a launchd daemon; the installed job uses it with
`KeepAlive`, started through `install/bigsurf-btusb-launch`, which waits up to
120 s for `AppleUSBUserHCIResources` so the bridge does not bind the transport
before its controller can be created (#602). It has no time limit and cannot be combined with `--max-seconds`.
It implies `--compat-static-random` and logs that once at startup. Every log
line carries an ISO-8601 local-time prefix with milliseconds and the UTC offset.

At startup, an absent or not-yet-Online kext, or a bind returning
`kIOReturnBusy`/`kIOReturnExclusiveAccess`, is retried with a 1 s backoff that
doubles to 30 s, logging each attempt, until the transport is usable or
SIGTERM arrives. While running, a transport `Failed` or `Stopped` record
disconnects the synthetic device, requests power on (selector 3), waits for
Online with the same bounded backoff, rebinds and reconnects the device instead
of exiting. A firmware replacement triggers USB re-enumeration. Fatal
protocol errors still exit non-zero after logging the reason, so launchd can
restart the job. SIGTERM and SIGINT perform the normal clean teardown and exit
zero.

SIGINT, SIGTERM and the time limit disconnect the synthetic device. The core
allows up to three seconds for device destruction, then the wrapper destroys
the host controller before closing the kernel client. Framework callbacks and
core processing use one serial queue; framework interest notifications publish
a scalar exception for that queue to consume. Fatal framework exceptions bypass
the grace period and destroy the controller promptly, as required by the SDK.

The bridge keeps the USB device, configuration and endpoints across retained D3hot.
The kext drains submitted traffic and publishes Suspended before the PCI park.
The bridge then advertises zero HCI command credits using opcode zero (Bluetooth
Core, Vol 4 Part E §4.4). A Read Local Version racing that event gets the
same firmware’s last successful reply when available. Other commands racing
the park request an interval-scoped exit from BigSurfPower. Their USB status
stage can wait up to one second for Online. A failed transfer can be retried
by the host. An already acknowledged command awaiting firmware admission has
the bridge’s five-second recovery deadline.

Bulk OUT descriptors remain posted during D3. After D0 the bridge drains each
descriptor in order as ACL queue slots become available. SCO link handles and
the USB alternate survive. Samples in the microphone FIFO, partially emitted
audio groups and OUT audio due during the park expire. The host setup watchdog
starts a fresh active-time observation at resume.

A destructive firmware restart loses controller configuration and link handles.
The bridge keeps USB enumerated through Prepare and the firmware reload. A host
still in initial setup can use the replacement radio on its existing port. A
host requesting HCI Reset can also initialize it in place. A solitary Reset
interrupted by Prepare is resubmitted within its original deadline. In each
case the bridge forwards the replacement radio’s real Reset reply. For an
already configured host without a Reset request the bridge reprobes USB once
the replacement firmware reports Online. In this case bluetoothd can restart.

The bridge also preserves the USB connection across its own submitted HCI Reset only
for the exact successful packet-ABI sequence: Recovering in generation G,
successful TXComplete with that Reset’s token in G, Online in G+1, then the real
successful HCI Reset Command Complete event in G+1. It pauses incoming ACL data
and new transport submissions during this sequence, flushes stale incoming ACL
and partial ACL data, and never synthesizes the Reset completion. Events already
queued, including partial event transfers, and events recorded before the
Recovering notification remain in FIFO order ahead of the Reset completion.
Event reads continue during Reset. Late old-generation packets after Recovering
are dropped with a verbose header trace. A sequence mismatch or expiry of
the eight-second Reset deadline ends the binding.
The event code, Reset opcode and successful status must match; the controller’s
command-credit byte may vary. The kernel ABI is unchanged.

The descriptors expose SCO alternate settings 0 through 5 (isochronous
MaxPacketSize 0, 9, 17, 25, 33, 49). SCO travels over HCI as transport packet
type 3 in both directions, as Linux btintel_pcie sends it; no vendor command
selects the HCI path. Each isochronous message completes in its own 1 ms frame
(the frame number in its control word against `frame_now`; ASAP messages take
one frame each), and the wrapper ticks every 1 ms while an SCO alternate is
selected. Host bytes on `0x03` are parsed as a stream by header length, as
btusb_recv_isoc does; a complete packet for an SCO handle seen in
Synchronous Connection Complete is queued for the transport ahead of ACL (32
packets, oldest dropped), and a header for an unknown handle discards the rest
of its frame. Controller SCO payload is accepted only for a handle still owned
by a Synchronous Connection Complete event, then buffered for the active handle
(1024 bytes, oldest dropped) and sent on `0x83` as one packet of
3 × MaxPacketSize − 3 bytes per three frames (24/48/72 bytes for alternates
1/2/3), the size a USB controller uses; a frame completes empty while less
than one payload is buffered. An alternate change drops partial data; alternate 0,
Disconnection Complete of the handle, HCI Reset and a generation change drop
its queued packets too.

The bridge observes, but never initiates, HFP. `HCI SCO voice setting` records
Write Voice Setting, and `HCI SCO setup/accept` records legacy and enhanced
synchronous-connection commands; the concise accept line omits the peer address. Voice setting
`0x0060` is CVSD with 16-bit host samples (`BT_VOICE_CVSD_16BIT` in pinned
Linux); the observer does not rewrite it, select a default input, impersonate a
vendor controller or enable mSBC. macOS opens the isochronous interface only
when an audio client opens the published HFP input, then chooses its alternate.
Enhanced setup and accept report the requested air and host format IDs, host
sample widths and data paths. For CVSD with 16-bit linear PCM over HCI these
read `air-tx/rx=2/2 host-in/out=4/4 bits-in/out=16/16 path-in/out=0/0`.

Log lines also include `SCO alternate A -> B`, `SCO link up/down`,
`HCI buffer size acl=len:num sco=len:num`, and every 10 s while they change
`traffic acl tx rx sco tx rx setup accept in-frames underflow in-dropped
out-dropped bad-handle alt links acl-done flushed acl-in-full event-full`.
One SCO handle carries IN audio at a time.

### Opening the headset microphone

Pair the headset and select its microphone in System Settings > Sound > Input.
Voice Memos opens that native input when recording starts. For the audible check,
record about ten seconds of speech, stop and play the recording once.

To distinguish input discovery from stream delivery, the foreground client
can list the microphones published to AVFoundation and open one by UID:

```sh
make -C userspace/BigSurfBluetooth/hfp all test
build/hfp-input/bigsurf-hfp-input list
build/hfp-input/bigsurf-hfp-input open-muted 'UID from list'
```

The USB build also places the signed probe beside the bridge. The Bluetooth
installer copies it to `/Library/Application Support/BigSurf/Bluetooth/bin/`
when supplied. Run it as the logged-in user. Microphone authorization has a
15-second deadline.

`open-muted` temporarily sets the selected headset’s device-wide input mute to
on and input gain to zero. It requires readable main-element input controls and
writable controls for values that must change. It restores the saved settings
after stopping or on error. It checks both controls while capture is running
and requires one second of silent signed PCM within ten seconds. Success prints
the measured mute, gain, frame count and duration. Use Voice Memos separately
for the audible speech check.

Inbound backpressure (as Linux btusb leaves bulk-in and interrupt-in URBs
unsubmitted): when the ACL-in ring (256 packets) or the event ring (256, 8 kept
for bridge-made events) has no room, the drain stops before the next kernel
record and leaves it in the 1 MiB kernel queue. A doorbell that frees room, or
the next tick, resumes it. `acl-in-full` and `event-full` count hold episodes;
`inbound held: <ring> ring full` is logged once per episode. A burst is never a
transport stop; only a kernel queue overflow is.

Transport records are driven by the kernel IODataQueue Mach notification port.
A receive dispatch source consumes wakeups and drains records on the same serial
queue as USB commands. Bounded drain batches reschedule themselves when records
remain, since a nonempty queue need not issue another notification. The 20 ms
timer services deadlines and retries; it does not poll the transport in the
production wrapper. Teardown cancels the receive source and waits for its
cancellation handler before releasing the Mach receive right and kernel client.
Offline Mach tests exercise preexisting and subsequent wakeups and cancellation
without opening an IOKit service.

Offline checks cover the C core with scripted kernel/framework boundaries and
separately exercise the installed SDK state machines. These checks add no hardware evidence; they do not replace the Surface evidence
recorded with the descriptors or establish end-to-end native Bluetooth operation. No Surface
commands are executed by this build workflow.

## Isochronous pipe creation on 25G241

Offline inspection of the matching KDK identifies a kernel boot-argument gate:
`AppleUSBUserHCI-isoch=1`. This is not a controller capability-message field.
The deployment lead must verify the boot argument and test it after reboot;
this build does not change boot arguments, install anything, or contact hardware.
No descriptor or timing workaround is applied for this kernel gate.

Evidence from the **x86_64** slices of the 25G241 KDK Mach-O files (addresses
below are unslid image virtual addresses, not live kernel addresses):

- `AppleUSBUserHCI::start`: at `0x951` takes the address of byte `this+0x5cc`;
  `0x958` loads `"AppleUSBUserHCI-isoch"`; `0x95f` supplies size 1; `0x964`
  calls `PE_parse_boot_argn`.
- `AppleUSBUserHCI::createPipeGated`: `0x2f30` obtains the endpoint type;
  `0x2f35` checks type 1 (isochronous). At `0x2f40` it tests bit 0 of the same
  byte. If clear, `0x2f4a` returns `0xe00002c7` (`kIOReturnUnsupported`) before
  any EndpointCreate. Other transfer types bypass this gate.
- With the gate enabled, the same function checks the frame timestamp and its
  age (1500 ms threshold), requesting ControllerFrameNumber at `0x2fac` if
  necessary. Thus frame reporting matters after the boot-argument gate, and
  the SDK's description of periodic frame requests does not exclude this
  initial creation-time request.
- `AppleUSBHostInterfaceUserClient::GetPipeProperties` calls `copyPipe` at
  `0x4413`. `copyPipe` (`0x3ade`) maps the one-based pipe number to the current
  interface's endpoint descriptor and asks the interface for that address
  (`0x3b55`). `IOUSBHostInterface::copyPipeGated` lazily calls device pipe
  creation (`0x27e39`). A null pipe becomes `0xe0004061` at `0x45a4` in
  GetPipeProperties: `kIOUSBUnknownPipeErr`, not an endpoint transfer stall.
  SetAlternateInterface alone need not create pipes, but GetPipeProperties
  does attempt the lazy creation. The observed failure is therefore not
  explained merely by lazy allocation.

The two fat KDK input binaries are under
`build/kdk-25G241-expanded/KDK.pkg/Payload/System/Library/Extensions/IOUSBHostFamily.kext/Contents/`:

| Binary | SHA-256 |
| --- | --- |
| `PlugIns/AppleUSBUserHCI.kext/Contents/MacOS/AppleUSBUserHCI` | `bd988b881e8a107cab038adac230057656cd784c0c3848235d81a12c2210c1f7` |
| `MacOS/IOUSBHostFamily` | `736a8026a4a9b89a4dd3b51d2b9323aa7a03c3386f0723620b9bdc20ffb6581a` |

These branches explain the reported combination of valid descriptors, successful
SET_INTERFACE, unknown pipe references and no EndpointCreate when the gate is
clear. Offline inspection cannot read the Surface's live gate state or establish
that enabling it is sufficient for bluetoothd to finish initialization.

The existing full-speed descriptors retain isochronous attributes `0x01`,
interval 1, and packet sizes 0/9/17/25/33/49, with no high-bandwidth bits. The
SDK exposes no separate isochronous capability flag. `interruptRateHz` controls
interrupt delivery, not this gate. The frame callback correlates each 1 ms frame
to its starting mach timestamp, as required by enqueueUpdatedFrame's 1% duration
tolerance; no evidence here calls for changing that callback.

Host tests cover creation and successful isochronous completion for both
`0x83` and `0x03` at all six alternate settings in the installed SDK endpoint
state machines, and SCO framing in the C core fake. These tests do not instantiate
AppleUSBUserHCI or prove kernel pipe creation. The next lead-run bounded probe
should check for ControllerFrameNumber and EndpointCreate `0x83`/`0x03` after
verifying the gate is enabled, then repeat the legacy GetPipeProperties checks.

## HCI diagnosis with verbose tracing

`-v` logs outbound command opcode, OGF/OCF and parameter length; inbound event
code and lengths; Command Complete/Status command credits, opcode and status;
LE Meta subevent; and ACL handle/length only. Kernel records include generation,
token and event queue depth. `record no-event-transfer` identifies arrivals
without a valid posted event transfer. Event service lines show offsets,
remaining bytes and ZLP state; hold, split and drop paths carry header-only
context. Event return payloads and ACL payloads are never dumped. Command parameters
use the bounded logging and redaction policy below.

Read Local Version Information (`0x1001`) is tested with the Intel-shaped
Command Complete (parameter length 12, total 14 bytes), including a buffer large
enough for the whole event and smaller buffers requiring multiple pieces.
Adjacent events must remain separate USB transfer units, including when a
NoResponse buffer ends exactly at a short event boundary. Tests also cover
exact-multiple-of-16 termination and repeated Reset followed immediately by
another queued command. These checks do not assign a cause to bluetoothd's
reported STATUS 408/718; the next bounded lead-run trace must correlate received
HCI responses with USB delivery and any logged drop.

## Host-command compatibility

`--compat-scan-filter` is an opt-in diagnostic, off by default. The single
`command_compat_rules` table changes Scanning_Filter_Policy 1 to 0 only for
legacy 0x200b with parameter length 7, or extended 0x2041 with valid 1M/coded
PHY selection and corresponding length 8 or 13. It logs each rewrite always:

```text
HCI compat 0x200b scanning_filter_policy 0x01->0x00
```

**Offset correction:** legacy parameter index 5 is Own_Address_Type, and index
6 is Scanning_Filter_Policy. Extended index 1 is Scanning_Filter_Policy, after
Own_Address_Type and before Scanning_PHYs (five bytes per selected PHY).
These layouts are corroborated by the local pinned Linux `hci_cp_le_set_scan_param`
and `hci_cp_le_set_ext_scan_params` definitions in
`refs/linux/include/net/bluetooth/hci.h` (reading only), and the existing
BTControl.c scan-command construction. No address-type byte is rewritten.

The supplied `00 e0 01 30 00 01 00` trace requests random own address (1) and
accept-all policy (0), so this option intentionally leaves it unchanged. It
cannot test the empty accept-list hypothesis for that exact sequence. Check
whether LE Set Random Address (0x2005) precedes scanning in the next trace;
address initialization is a separate opt-in, `--compat-static-random`, described
below.

The previous always-on 0x200c duplicate-filter rewrite has been removed because
its premise was disproven by the Surface trace. The compatibility table performs no rewrites with the diagnostic off. Replies always come from the real controller,
including error status and command credits. The STATUS 152 advertising warning
still has no rule.

## Bounded command parameter diagnostic

Always-on `HCI params` lines show original host parameters before compatibility
processing, at most 32 bytes. Longer commands include `(truncated plen=N shown=32)`.
Sensitive commands print only `HCI params 0xNNNN plen=N redacted`.

The explicit redaction table covers link keys, PINs, passkeys, OOB replies,
stored link keys, AES/LE encryption keys, LTK replies, P-256/DHKey commands and
resolving-list IRKs. Correct standard opcodes include PIN Reply `0x040d`, OOB
Extended Reply `0x0445`, and resolving-list Add `0x2027`. Unknown command ranges
and vendor layouts are redacted conservatively; this includes newer BIG commands
with Broadcast_Code and DHKey v2. The sole vendor exception is `0xfd3c` with
exactly eight parameters, explicitly requested to diagnose its address layout.
No inbound event return data or ACL payloads are logged.

## Static random address compatibility

macOS enables passive scanning with Own_Address_Type random (`0x200b` parameters
ending in `01 00`) but never sends LE Set Random Address (`0x2005`); Apple's
Broadcom firmware normally supplies one. With no random address configured, the
controller rejects LE Set Scan Enable (`0x200c 01 01`) with Invalid HCI Command
Parameters (`0x12`), so bluetoothd resets and retries forever.

`--compat-static-random` is opt-in and off by default (implied by `--service`).
The address is persistent: the first start draws one LE static random address
from `arc4random_buf` (top two bits `11`, the remaining 46 bits neither all
zero nor all one) and stores it in
`/Library/Application Support/BigSurf/Bluetooth/state/static-random-address`;
every later start reuses it, and only a missing or invalid file is replaced
(see "Persistent state" below). Without a usable state directory the bridge
falls back to a per-start address. It logs the address once, always, as
`HCI compat static random address XX:XX:XX:XX:XX:XX (reused|created|replaced|ephemeral)`
(most-significant byte first). After every completed HCI Reset (after the real Reset Command Complete
is queued for the host) the bridge injects `05 20 06 <6 bytes>` to the
controller before forwarding the host's next command. Its Command Complete is
consumed by the bridge and its status is logged always as
`HCI compat injected 0x2005 status=0x..`. A nonzero status is tolerated and the
bridge continues; a timeout stops the bridge with the existing injection-timeout
error. If the host sends its own `0x2005`, the host's address is logged and wins:
the bridge suppresses the pending injection and does not overwrite it until the
next Reset. Enable it alongside the normal bridge:

```sh
bigsurf-btusb --compat-static-random --max-seconds 60
```

The previous `--compat-random-address` option has been removed: the Surface
trace showed `0xfd3c` carries an LE feature mask (`ff f9 01 3f f9 00 00 00`),
not an address. Keep `--compat-scan-filter` independent and opt-in. No hardware
execution is part of the build workflow.

## Persistent state

In bridge mode the bridge keeps root-only state in
`/Library/Application Support/BigSurf/Bluetooth/state` (created mode 0700 by the
binary; the installer creates the parent). Every path component is opened from
`/` with `O_NOFOLLOW` and must be owned by root and not group/other writable;
the directory and files must be owned by root, mode 0700/0600, single-link,
with no extended ACL allow entry (the checks of
`userspace/BigSurfSupplicant/SecretStore.c`). Writes go through a 0600
temporary and `rename`. An unexpected entry is never replaced. No file holds
key material:

| File | Content |
| --- | --- |
| `static-random-address` | `XX:XX:XX:XX:XX:XX` |
| `controller-address` | the public BD_ADDR from Read BD_ADDR (`0x1009`) |
| `flex-keyboard` | `XX:XX:XX:XX:XX:XX random bonded` or `... stale` |

`bigsurf-bluetooth-uninstall` removes the whole tree, including these files.

## Surface Flex Keyboard: automatic pairing

Design: `docs/flex-keyboard.md`. Code: `BTUSBFlex.c` (HCI and split SMP),
`BTUSBSmp.c` (`c1`, `s1`, the `c1` inverse and the legacy association table,
using CommonCrypto AES-128 ECB), `BTUSBFlexWatch.c` (pairing-channel reports and
the attach decision), `BTUSBFlexHID.m` (IOHIDManager watcher; production
only), `BTUSBStore.c` (persistent state).

**In-process watcher.** In bridge mode, `bigsurf-btusb` matches `045E:0C8F`
("Surface Flex Pairing", published by TypeCoverHID while the Flex is attached)
with IOHIDManager matching and removal callbacks on a private serial queue.
It does not poll. On each attach, after 1 s:

1. It reads feature `0x70`. Without Seamless Pair Capable it stops.
2. It writes feature `0x56` with the controller's public address, as the core
   learned it from bluetoothd's own Read BD_ADDR. Until that is known it waits
   for the core's address notification.
3. It waits up to 20 s for input `0x6E`, which carries the keyboard address,
   its type and HostPairingExists.
4. It decides:
   - **Pair** when HostPairingExists is 0, when there is no `flex-keyboard`
     record (logged as paired by another OS such as Windows), when the record
     names a different keyboard, or when the record is `stale`.
   - **Skip** when the record matches and is `bonded`. Also skip when a pairing
     already ran during this attach, while backing off, or while a pairing is
     in progress.
5. To pair, it draws a TK with `arc4random_buf` and arms the core in process
   (`btusb_flex_arm`, 120 s, Just Works toward bluetoothd). It then writes
   output `0x6F` (address, type, TK) and wipes its copy. If `0x6F` fails, the
   core is disarmed. A removal before `0x6F` wipes the TK.

The TK never crosses a socket or reaches a file or the log. The core wipes it
once the STK is derived, or when the session ends.

**Bond state.** The bridge cannot read bluetoothd's keychain. It writes
`flex-keyboard ... bonded` when a split pairing completes, meaning every
distributed key has passed in both directions. It marks the record `stale`
when bluetoothd's own reconnect encryption on the keyboard's link fails: an
Encryption Change with a nonzero status, or a disconnect with reason
`0x05`/`0x06`/`0x3d` after a `0x2019` and before encryption completes. That is
what happens after Windows re-pairs the keyboard, so the next attach re-pairs.
A later successful reconnect clears `stale`. `sudo pkill -USR1 -x bigsurf-btusb`
marks the record stale and re-runs the exchange if the keyboard is attached.
Use it after "Forget This Device" in System Settings, which the bridge cannot
see.

**Turning it off (#642).** The Bool `FlexAutomaticPairing` in
`/Library/Preferences/org.bigsurf.bluetooth.plist` (any user, any host; absent
or not a Bool is on) is read when the watcher starts and again on the Darwin
notification `org.bigsurf.bluetooth.settings`; Ace's Keyboard pane switch
"Pair the Flex automatically" writes it through aced. Off turns every pair
decision into `skip: automatic pairing is off`; a SIGUSR1 still pairs once,
even across a detach. Turning it on while the keyboard is attached, after this
attach was held back, runs the exchange again at once. The value in use is the
notify state of `org.bigsurf.bluetooth.flex-automatic-pairing`
(`pid << 32 | 2 | on`, 0 once the watcher stops), which aced reads back.

**Rate limits.** At most one pairing per attach. A session that ends in
anything but a bond counts as a failure. After 3 failures, only an attach at
least 10 minutes after the third is considered, and then the count restarts.
These counters live in memory and reset when the service restarts.

**Split SMP** (only on the armed keyboard's handle; everything else is only
logged):

| bluetoothd sends | controller receives | keyboard sends | bluetoothd receives |
| --- | --- | --- | --- |
| Pairing Request | same IO cap, key size and distribution; OOB 1, Bonding\|MITM, no SC/KP/CT2 | Pairing Response (must have OOB 1) | NoInputNoOutput, OOB 0, no MITM, the keyboard's key size and distribution |
| Confirm `c1(TK_b, Mrand_b, ...)` | `c1(TK, Mrand_k, ...)` with the actual initiator address | Confirm | `c1(TK_b, Srand_b, ...)` with the predicted initiator address |
| Random `Mrand_b` (checked against its confirm, trying public, bridge random, host random, local RPA) | `Mrand_k` | Random `Srand_k` (checked) | `Srand_b`, recomputed through the `c1` inverse if bluetoothd's initiator address differed from the prediction |
| `0x2019` LTK = STK_b | LTK = `s1(TK, Srand_k, Mrand_k)`, cut to the key size | Encryption Change, then keys | unchanged |

Each bluetoothd SMP PDU is replaced by exactly one PDU on the same handle, so
Number Of Completed Packets needs no adjustment. The core copies the packet
before changing it. A bridge-detected failure is sent to bluetoothd as a
synthesized inbound Pairing Failed (inbound ACL uses no credits). In place of
bluetoothd's Random, the keyboard gets a Pairing Failed. Wrong-TK and
keyboard-confirm failures are reported to bluetoothd with reason `0x04`. The
keyboard learns of a bridge-side failure only through the disconnect or its own
30 s SMP timeout. The bridge never injects outbound ACL.

A `BTUSB_FLEX_PASSKEY` mode (DisplayOnly with MITM toward bluetoothd, a
bridge-chosen 6-digit passkey) is implemented and tested. The watcher does not
use it. It is the documented fallback if bluetoothd refuses a Just Works bond.

**Own address.** For `0x200d`/`0x2043` toward the keyboard (filter policy 0
with the keyboard as peer, or filter policy 1 while `0x2011` has put the
keyboard on the accept list), a nonzero Own_Address_Type is rewritten to 0
(public) and logged as `flex compat 0x200d own_address_type 0x01->0x00
(keyboard)`. Scanning is not rewritten.

**Connection after a stale bond (#791).** The bridge requires, in order, stored-key
encryption status `0x06`, disconnect reason `0x16`, link down, the wired
`0x70`/`0x56`/`0x6E` exchange, `PAIR_STALE`, and successful output `0x6F`.
It then starts exactly one `bigsurf-flex-connect` process for that arm generation.
On macOS 26 25G241, System Settings' `GameControllerSettingsUI`
`BluetoothManager.connect(to:)` constructs private CoreBluetooth `CBConnection`,
installs pairing handlers, supplies a `CBDevice` with `setPeerDevice:`, and calls
`activateWithCompletion:`. The helper first activates `CBController` and uses
`getDevicesWithFlags:0` to select bluetoothd's existing bonded `CBDevice` from
the default device array by its six-byte address, rather than inventing an identity, then follows that connection
sequence and remains alive until pairing completes or its 12 s deadline expires.
bluetoothd's
`CBDaemonXPCConnection::_entitledAndReturnError:` accepts
`com.apple.bluetooth.system` or `com.apple.bluetooth.internal` only for an
approved signing identity; 25G241's approved hash list contains the CoreBluetooth
hash of `com.apple.BluetoothSettings`. Helper failure starts a 30 s backoff, and
reset, detach, generation change and bridge teardown cancel it without retrying
the same generation.

25G241's `CBDeviceFlagsToString` table identifies bit 18 (`0x40000`) as
`UserConnected`, and `CBDevice.deviceFlags` makes it readable. This is not used as
a disconnect veto: the same binaries expose `DoNotAutoConnect` only as internal
bluetoothd state and as the write-only
`CBCancelPeripheralConnectionOptionDoNotAutoConnectBuiltInServices` cancel option,
with no verified `CBDevice` getter tying the two states together. The process
result contract reserves a distinct user-disconnect skip for a later policy stage;
the helper does not emit it from an unsupported inference.

The bridge itself remains the sole HCI controller owner. By default unrelated
`0x200d`/`0x2043` commands are unchanged. `--flex-raw-auto-connect` is the explicit
fallback: for up to 30 s it preserves the earlier same-length rewrite of an
accept-list connection that excludes the keyboard into a direct connection to
the armed keyboard. Startup and daemon-lifetime counters identify the selected
route, requests, completions, failures, skips, reason `0x16`, bonds and latency.

**Synthetic advertising.** While a pairing is armed, bluetoothd's scan is
enabled (`0x200c`/`0x2042`), the keyboard is not connected and the USB device
is up, the bridge injects every 500 ms an ADV_IND (Flags, Appearance `0x03C1`,
UUID16 `0x1812`) and a SCAN_RSP ("Surface Pro Flex Keyboard"). It uses the
extended form when bluetoothd scans with `0x2042`. These are logged at start
and stop with a count.

**Logs** (always on, `flex ...` lines in `/Library/Logs/BigSurf/bluetooth.log`):

- SMP PDUs on every LE link, as `flex smp DIR handle code`. The fields
  IO/OOB/AuthReq/key size/distribution are shown only for codes `0x01`/`0x02`.
  Only the reason is shown for `0x05`, and only AuthReq for `0x0b`. All other
  codes, including confirm, random, LTK, EDIV/Rand, IRK and CSRK, are logged
  as length only.
- `0x2019`/`0x201a` stay redacted in `HCI params`. Their command buffers are
  wiped after submission.
- The TK, passkey, STK and the keyboard's keys are never logged. Host tests
  scan the logs for every secret in both byte orders.
- Input on the keyboard's link: ATT Handle Value Notifications are counted per
  connection. Silence readouts include the first 20 payload bytes before and
  after the gap, and the following 50 ms burst count.
  `flex keyboard input notifications=N handle=H` appears at most every 5 s
  while the count rises, and `flex keyboard disconnected` carries the total.
- Reconnect after a host Reset (#806): for an active, non-stale bonded
  keyboard handle, a host HCI Disconnect (`0x0406`) with reason `0x13` is
  answered with synthetic Command Status (`status=0x00, ncmd=1`) and held for up
  to `100 ms`. Non-Flex teardown commands (`0x200c`/`0x2042`/`0x200a`/`0x2039`/
  `0x0c1a` disable, `0x200e` cancel, or `0x0406` for other handles) pass while
  held; any other non-duplicate command promotes it ahead immediately. If host
  HCI Reset (`0x0c03`) arrives in-window, the held Disconnect is dropped so the
  Reset ends the link silently and the keyboard re-advertises after its 2 s
  supervision timeout; otherwise the Disconnect is forwarded once, its real
  controller Command Status is consumed (stopping the USB binding on nonzero
  rejection without prior Disconnection Complete, and honoring `ncmd=0` credit
  flow control). Every bluetoothd HCI Reset with a bonded record opens one
  `flex reconnect readout:` sequence: how the link ended (down, held-and-dropped
  Disconnect, a host Disconnect with its reason, or the Reset itself), when
  bluetoothd's first connect that can reach the keyboard was issued, when the
  first advertising report from the keyboard arrived, and when the keyboard
  linked, all in ms after the Reset. A second Reset before the link keeps the
  first one's times. Without a link after 120 s it ends with one
  `no keyboard link` line. Advertising reports reach the bridge only while
  bluetoothd scans.

### Passive connection and GATT readouts

Always-on `flex attempt ID ...` groups distinguish successful USB **submission**
from TX `confirmed` or `failed-uncertain`; a controller status/completion is
separate receipt evidence. Own/peer type fields are labelled `sent_...` and come
from the post-compatibility command, not the original queued host command.
Groups cover create, cancel, status, connection completion, TX outcome and reset.
Advertisements only update counters: there is no per-ad log. `observed_ads=0`
means no matching reports reached the observer, not that the keyboard sent no RF
advertisements. Synthetic host-facing advertisements are not controller evidence.

`visibility_start/seen/last` are the bit flags in `BTUSBFlexAttempt.h`: scan
known/enabled, LE mask known and legacy/directed/extended report visibility,
main event mask known/LE Meta enabled, and controller-may-hide-reports. Masks and
scan state become known only after successful controller replies. Accept-list
attribution uses acknowledged entries, not compatibility's queued counters;
overflow/lost pending correlation stays unknown until a controller reset.
Identity matching uses the recorded/armed identity or the existing proven IRK.

`flex GATT map source=cached-known` on reconnect means this daemon previously
observed mapping evidence for the same identity. `discovery-unobserved` explicitly
leaves Report References unknown, even if the older `keyboard-reports` file has
HID handles. That file contains an address and bare handles, not report IDs/types.
No bluetoothd cached-database schema was established from the captured evidence;
there is no cache import or additional host query.

Map update groups list service/value handle, UUID, Report Reference ID/type,
CCCD, Control Point, Protocol Mode and PPCP (raw 1.25 ms/10 ms units). Names such
as `s0010/v0012:report-id3-input` retain service/value identity; equal report IDs
do not merge handles or imply keyboard/touchpad semantics. `unknown` and
`report-unresolved` mean absent evidence. Silence, per-handle and ATT-write lines
use these bounded names; long per-handle groups split without dropping counters.
Only observed Report characteristics count toward readiness, not a full DB scan.
Same-identity reconnect retains the map; unpair/different identity, observed
Service Changed, changed Database Hash or Database Out Of Sync clears it.
Fixed CID4 ATT reassembly is bounded to MTU 517; EATT is not inferred.

The Slim Pen uses bluetoothd's ordinary BLE pairing and bond store; the bridge
has no pen-specific SMP rewrite. `BTUSBPenObserve.c` is a const-only observer.
It recognizes only a complete or shortened local-name AD field equal to
`Surface Slim Pen 2`, the pairing name documented by Microsoft Support, and logs
bounded `slim pen BLE readout:` lines for named advertisements, connection,
encryption, disconnect and controller reset/reconnect. It assumes no address
prefix, VID/PID or input report. The paired HID descriptor and bounded report
samples are collected by `bigsurf-touch-keyboard`, where the action path lives.

Sources: HOGP v1.0 §§2.5, 4.6, 4.8–4.8.1, 4.9, 4.11
(<https://www.bluetooth.com/wp-content/uploads/Files/Specification/HTML/HOGP_v1.0/out/en/index-en.html>);
pinned Linux `net/bluetooth/l2cap_core.c::l2cap_recv_acldata` for fragmentation,
`include/net/bluetooth/hci.h`/`net/bluetooth/hci_event.c` for HCI layouts and
`net/bluetooth/smp.c` for IRK matching. Production parser/state tests are
`BTUSBFlexGATTTests`, `BTUSBFlexAttemptTests`, and the integrated Flex/core suites.

**`bigsurf-flex-oob status [HOST_ADDRESS]`** (`../flex/FlexOOB.c`, built next to
the bridge) is a manual diagnostic. It reads `0x70`, writes `0x56` and prints
`0x6E`. It never sends a key. Without an argument it uses `controller-address`.

**Unverified on hardware:** everything above. The open questions are listed in
`docs/flex-keyboard.md` ("Implementation status").
