# Surface touch and pen

The owned `BigSurfI2CHID.kext` integrates a bounded VoodooI2CHID transport port,
a descriptor-driven touchscreen adapter and a pen report bridge. It is an offline
candidate: the real Elan report descriptor, interrupts, gestures, drawing and power
transitions still need Surface qualification. `MSHW0585` remains diagnostic-only.

The transport accepts only `MSHW0584` / Elan 04f3:4374 and opens its I2C nub
exclusively. Reports stay closed until the adapter has parsed the descriptor and
started its endpoints; an unsupported descriptor cannot fall back to generic
absolute touch. It validates bounded descriptors, handles extended report IDs and
16-bit report lengths, and requires an actual interrupt and zero-length reset
reply. It never substitutes polling for missing interrupts. Read/framing failure
closes input and schedules reset. Resume compares both HID and report descriptors
before reopening input; a changed descriptor requires a new attachment. PM-off
invalidates input without a nested I2C transaction. Shutdown drains reset waiters.
`CapturedReportDescriptor` exposes the descriptor, not private input reports.

`BigSurfTouchAdapter` claims the transport's `IOHIDInterface`. Its callback only
copies a bounded report into a 16-entry queue and signals a separate workloop.
Overflow, transport generation changes and teardown discard queued input and
release contacts. Callback admission is closed and drained before freeing the
queue/event sources. Unknown unrelated report IDs are ignored. Malformed relevant
reports release input; a known pen-in-range condition continues suppressing touch
until a valid pen report resolves it. Incomplete hybrid frames expire after 100 ms.
Contacts left down with no report for 100 ms are released, as Linux
`hid-multitouch` does for Win8 digitizers (`MT_QUIRK_STICKY_FINGERS`): the sequence is
cancelled without a click and the next touch is accepted (`TouchStaleReleases`).

The parser accepts bounded short HID items, report IDs, logical ranges, collection
nesting, global push/pop, parallel and hybrid contact frames. It rejects ambiguous
arrays/delimiters and inconsistent lengths. A repeated contact ID in one frame keeps
its first record (`MT_QUIRK_IGNORE_DUPLICATES`, `TouchDuplicateRecords`). A count-zero
packet with a touching record outside a frame is the tail of a lost first packet and
is rejected, so it never reads as an all-up. It uses actual
Contact Count/Scan Time fields, filters Confidence=false, and suppresses touch in
pen proximity. No precision-touchpad mode or feature report is assumed. Complete
accepted frames feed `TouchGestures.hpp`, which arbitrates each sequence before any
irreversible output and then gives it to exactly one emitter until genuine all-up:

| Input | Output |
|---|---|
| One-finger tap | Primary click at the landing point, on release. A quick second tap within about 8 mm snaps to the first so the system counts a double click. |
| One finger moved beyond about 3 mm | Primary down at the landing point, then drag; extra fingers are ignored until all-up. |
| One finger held still for 550 ms | Secondary click (context menu); the later lift does nothing. |
| Two fingers, motionless, lifted within 350 ms | Secondary click at their centre. |
| Hold one finger, tap another | Secondary click at the held finger (press-and-tap). |
| One finger inward from the right edge (about 5 mm band) | The bridge receives two contacts following the finger, which macOS reads as the trackpad's right-edge swipe: Notification Center. |
| One finger upward from the bottom edge | Cursor moves to the bottom edge with no button, so an auto-hidden Dock appears. |
| Two or more fingers moving, or held 180 ms | Cursor anchored at their centre with no button, then the frames go to the trackpad bridge. |

The bridge (`TrackpadTouch.cpp`) forwards those frames to the packaged VoodooInput,
which presents them to the macOS multitouch stack as a trackpad sized like the
274.6 x 183.1 mm panel. The system recognizers then supply two-finger scrolling with
momentum, magnify, rotate, smart zoom and the three/four-finger Mission Control,
App Expose, Spaces and desktop swipes, following the user's Trackpad settings. In the
default `direct-pointer+trackpad-gestures` mode, fewer than two remaining fingers
empty the bridge, so a lone finger never moves the cursor relatively. Optional
`TouchMode=trackpad` instead forwards one-finger frames immediately for relative
movement with system pointer acceleration. The panel has no button, so a still
one-finger tap (within the slop, lifted within 350 ms) clicks whatever the Trackpad
tap-to-click setting: with `Clicking` on macOS clicks the tap itself, otherwise the
bridge presses and releases VoodooInput's physical button on the tap's contact
(`TouchRelativeTaps`, `TouchBridgeTapClicks`, `TouchBridgeSystemTaps`);
a surviving primary finger resumes relative movement after a multi-finger gesture.
It retains multi-finger masks, rails and shell mappings, with no absolute-pointer
anchor or direct-touch keyboard/selection handles. Edge recognition uses the same
about-3-mm movement threshold as the default mode; the absolute-pointer-only
bottom-edge Dock reveal is inactive in trackpad mode. Loss of the primary contact, malformed frames,
transport loss, pen entry and a confidence-suppressed (palm) empty frame cancel the
sequence: buttons are released, the bridge is emptied and nothing rearms before a
complete neutral frame. The native endpoint advertises Generic Desktop / Mouse usage
and a distinct BigSurf identity using local `0xffff:0001` vendor/product IDs, not
Apple or Wacom identity. `DirectTouch.hpp` remains as the earlier single-pointer
policy and is still covered by its host tests. `TouchMode`, `TouchOneFingerDrag` and the `TouchTaps`,
`TouchDrags`, `TouchHolds`, `TouchChordTaps`, `TouchPressTaps`, `TouchGestures`, `TouchEdgeSwipeCount`, `TouchCancels`,
`TouchScrolls`, `TouchFlicks`, `TouchInterrupts` and `TouchWakeTouches` counters are published on the adapter, with
`TouchReleaseVelocity` (micrometres per second at the last scroll lift), `TouchLastTapNs` (uptime of the last
one-finger tap), `TouchDisplayAsleep`, `TouchWranglerState` and `TouchPanelWidthUm`/`TouchPanelHeightUm`.
Slop, double-tap and edge distances are millimetres converted with the descriptor's physical extent
(274 x 183 mm on the Elan panel).

The first touch while the display is asleep only wakes it: the adapter follows the `IODisplayWrangler`
power state through its PM interest messages (`kIOMessageDeviceWillPowerOff`/`kIOMessageDeviceHasPoweredOn`,
state 2 or below is asleep, as `IOPMrootDomain::displayWranglerNotification`), and a sequence that starts
while it is asleep sends one pointer move with no button and nothing else until all-up.

`Elan4374DescriptorFixture.hpp` preserves the exact 1479-byte 04f3:4374 report
descriptor captured on 2026-11-01 (SHA256
`3ecc633ee4a945083687e44e830573745db4d919e63e3d7888fadfa5c556641a`).
Host tests cover its five finger slots in 61-byte report `0x01` and its 23-byte pen
report `0x07`, including repeated tool-center axes and signed tilt. Its unrelated
vendor-page `0xff0b` inputs `0x34`/`0x35`/`0x36` declare 2046/4094/7487 byte values.
These layouts are accounted for without extraction, bounded by the parser's
16-bit bit offsets; they do not expand the 1024-value transducer extraction bound
or the 4096-byte relevant-report limit (including shared-ID vendor suffixes).
This fixes descriptor acceptance, not delivery of oversized vendor reports or
Surface input qualification. No transport or queue buffer is enlarged.

The direct-touch coordinates use the accepted descriptor's normalized 0..32767
range and are dispatched with explicit 0..32767 bounds. macOS scales such a position onto the
display the cursor is on, so with another display online (#688) `bigsurf-pen-session` asks for the
touch pointer (bridge output report 3, `TouchPointerHelperRoute` on the bridge) and the kernel hands
each pointer event to it as bridge report 2; the helper posts it at the built-in display's
`CGDisplayBounds` point (`TouchPlacement.hpp`), with click counts. The route changes only with no
button down. The helper acknowledges each report (report 3 with its sequence); until then later events,
a gesture's scroll among them, wait in order. When the helper closes the bridge or leaves a report
unacknowledged for 100 ms the route falls back to the kernel: a held button is pressed and released at
the cursor through the kernel endpoint, the rest of that press is dropped and held scroll goes out
(`TouchPointerRouteFallbacks`). With the panel alone the kernel dispatches as before. The kernel pen
path (used only while no helper is open) is unchanged and still maps onto the cursor's display.
Readouts: `TouchPointerRoute`, `TouchPointerRouteFallbacks` and `TouchPointerHelperEvents` on the adapter; `TouchLastPoint*`, `TouchLastBounds*`, `TouchLastDisplay*`,
`TouchPointerPosts`/`Presses`/`Dropped`/`Acks`/`AckFailures` and `TouchLastClickCount` in the helper's state file.

What one moved finger does is the `TouchOneFingerDrag` setting (`setProperties`, alone in its
dictionary, administrator or console user; it applies from the next touch). Windows decides one-finger
pan versus drag per control (XAML manipulation modes, CSS `touch-action`); macOS apps declare nothing,
so it is a mode. `pointer` (default, desktop): one finger taps, drags and selects, two fingers scroll.
`scroll` (tablet): one finger moved beyond the slop scrolls. The bridge receives two contacts 8 mm apart
following the finger, so macOS's own two-finger scroll supplies the phases and the momentum from the
release velocity. Press and hold 550 ms, then move, is the primary-button drag (move, select text);
hold and lift is the secondary click. After a lift faster than 100 mm/s (`TouchFlicks`), a one-finger
touch within 1.5 s lands two contacts on the bridge, which stops the momentum, and never clicks
(`TouchInterrupts`); moving on scrolls from there. Extra fingers during a one-finger scroll are ignored
until all-up. Keep "Natural scrolling" on so content follows the fingers. The Windows left-edge widgets swipe has no separate
macOS gesture. The pointer endpoint does not fabricate pressure. Descriptor tilt units are converted to signed 16.16 degrees;
unsupported angular encodings fail closed.

## Touch settings

`BigSurfTouchAdapter` takes each setting through `setProperties` as one string, alone in its
dictionary, from an administrator or the console user; it applies from the next touch and is
published back under the same key (`TouchGestures.hpp` `applySetting`).

| Key | Values (default first) | Effect |
|---|---|---|
| `TouchOneFingerDrag` | `pointer`, `scroll` | One moved finger drags or scrolls (#78). |
| `TouchMode` | `direct-pointer+trackpad-gestures`, `direct-pointer`, `trackpad`, `off` | `direct-pointer`: taps, drags and secondary clicks only, nothing reaches the trackpad bridge; `trackpad`: relative one-finger movement and native tapping, with existing multi-finger settings and no direct-pointer output; `off`: touch ignored, pen unaffected. |
| `TouchEdgeSwipes` | `trackpad`, `none` | Edge swipes on or off. One finger from inside a ~5 mm band, moving inward at least twice as far across the edge as along it: right or left = Notification Center (the left one mirrored; widgets), bottom = Dock reveal, top = Mission Control, or Control Center from its right fifth (user agent; `TouchEdgeSwipeTopRight`), in every shell (#82). |
| `TouchTrackpadGestures` | `all`, `none`, or a list of `zoom`, `rotate`, `multi` | A two-finger component that is off is removed from the pair the bridge sees (it keeps its first spacing or angle); without `multi` no 3+ finger frame reaches macOS (#76). |
| `TouchShellGestures` | `trackpad`, `windows` | `windows`: 3+ finger swipes are read for direction (10 mm) before macOS sees a contact: three up = macOS three-finger up (Mission Control), three or four down = thumb-and-three spread (Show Desktop), three sideways = last app, four sideways = macOS three-finger sideways (Spaces); bottom-right fifth = Control Center; a bottom swipe past 40 mm opens the launcher (#79). |
| `TouchProfile` | `standard`, `accessibility`, `raw` | `accessibility` and `raw` forward every contact, one finger included, to the bridge and produce no click, edge or shell gesture: VoiceOver's Trackpad Commander (#81) or an opt-in app reading `NSTouch` (#78 T22/T23) gets them. |
| `TouchRotation` | `0`, `90`, `180`, `270` | Built-in display rotation, degrees clockwise; contacts, thresholds and the pen (position and tilt) are turned (#82). |

Actions that are not trackpad contacts (last app, launcher, Control Center, Mission Control) go to the user agent
`bigsurf-touch-keyboard` as interest message `iokit_vendor_specific_msg(0x585)` with the action
as argument (`ShellAgent.swift`). The agent also sets `TouchProfile` (VoiceOver on, or a bundle
ID in its `RawTouchApps` preference frontmost, or `org.bigsurf.touch-receiver`, which is always
raw (the receiver is the bundle `BigSurfTouchReceiver.app`, so LaunchServices reports that identifier); `TouchAccessibilityProfile` `off` stops it) and
`TouchRotation` from `CGDisplayRotation` of the built-in display. Counters: `TouchShellGestureCount`,
`TouchShellActions`, `TouchRawSequences`, `TouchIgnored`, `TouchFilteredFrames`.

Rails (#608, T07): once the centre of a two-finger pan leaves the 3 mm slop from where the pair
landed, a movement at least twice as long on one axis as on the other locks the pan to that axis;
the bridge sees the pair's centre held on the rail. Drifting more than 10 mm off the rail breaks
out: the pan is free for the rest of the sequence and keeps the offset it had, so nothing jumps.
Spacing and angle are untouched, so magnify and rotate still work. Counters: `TouchRailLocks`,
`TouchRailBreakouts`.

A finger that lands while one finger drags the pointer moves nothing; `TouchDragExtraContacts`
counts each one that lands (#612). The touch keyboard agent reads it while a selection handle is
dragged and cancels the drag, as a second contact on a Windows gripper does.

The pen pointer hands off to `bigsurf-pen-session` (#391): while a user client holds the pen
bridge open (`PenHelperOpen`) the kernel pointer is out of range, and after it closes the kernel
pointer resumes at the first report with the tip up (`PenPointer.hpp` `PenHandoff`, counter
`PenHandoffs`). LaunchAgent `userspace/BigSurfTouch/org.bigsurf.pen-session.plist` runs
`bigsurf-pen-session --agent`, which asks once for Input Monitoring and Accessibility and waits
for the approval.

Pen settings (#641, `PenSettings.hpp`) come from the preferences domain `org.bigsurf.pen-session`,
which aced writes for BigSurf Ace: `PenPressureCurve` (`soft`, `linear`, `firm`: cubic Bezier
curves on the pressure; `custom` (#957): the Bezier whose inner control points are
`PenPressureCurvePoints`, four numbers x1, y1, x2, y2 in 0..1, linear when they are not),
`PenBarrelButton` (`right-click`, `middle-click`, `eraser`, `none`),
`PenEraser` (`erase`, `undo` = Command-Z per contact, `none`), `PenTilt` and `PenHoverCursor`
(booleans, absent = on). The helper reads them at start and when aced posts
`org.bigsurf.pen-session.settings`, releases the pen if the mapping changed, and writes what it
applied, with stroke, barrel, undo and dropped-hover counters, to
`$(getconf DARWIN_USER_TEMP_DIR)bigsurf-pen-session.state.plist`.

Apps receive the pen the way Wacom's driver delivers it (#805): left/right/other mouse events
with the tablet-point subtype carrying pressure, tilt and the tablet device ID, framed by
tablet proximity events naming the pointer type (pen or eraser) and Wacom's vendor pointer type
(`0x802` general pen, `0x80a` its eraser). The device ID is the kernel bridge's
`IOHITabletPointer` ID with bit 14 set, so it is never 0. A contact's force before the
pressure curve (0..65535) rides in `kCGTabletEventVendor1` (#956) for Ace's Pen pane readout. The kernel digitizer path is not used
for pressure: IOHIDFamily's `dispatchTabletPointerEvent` leaves pressure and tilt unused and
`dispatchTabletProximityEvent` has its tablet data commented out, so a HID digitizer reaches
apps as an absolute pointer with no tablet data (`PenPointer.hpp`). The state file separates the
two deliveries: `PenTabletPoints` and `PenProximityEvents` count the tablet events posted,
`PenPlainMouseEvents` the pen mouse events without the tablet subtype (0), with
`PenLastContactPressure`, `PenLastTiltX`/`Y`, `PenLastPointerType`, `PenLastVendorPointerType`
and `PenTabletDeviceID` read back from the posted events.

## Controlled touch output

`TouchOutput.hpp` tracks submitted primary/secondary/middle button masks and
mutually exclusive touch-scroll/momentum phases. The native endpoint's internal
`emitOutput` accepts bounded, validated operations; `cancelOutput` releases held
buttons at their last submitted position and terminates active scroll/momentum.
Transport loss, malformed input, pen entry, stop and free use this cleanup path.
Repeated cleanup is idempotent. End/cancel phase events are emitted even with zero
delta. Pointer dragging and scrolling cannot be submitted concurrently.

The production-shared axis/phase conversion is host-tested and compile-asserted
against the kernel HID constants. Fixed scroll uses axis1=vertical, axis2=horizontal
with no acceleration. Native momentum has an End option, not a distinct Cancel;
cancelling inertia submits End. The SDK overlay places the verified fixed-scroll
virtual method in the target slot; no private gesture event bytes are invented.

This is a **kernel-internal sink**, not a user-client interface or gesture
recognizer. Current direct touch still submits primary-pointer events only. The
contact/ownership contracts in [ContactProtocol.md](ContactProtocol.md) require a
future broker to validate authority and submit output in one serialization domain.
Native AppKit gesture receipt and live cancellation still require qualification.

## Native pen events

The pen is also delivered natively by the kernel (`PenPointer.hpp`, through
`IOHIDEventService::dispatchDigitizerEventWithTiltOrientation` on the touch endpoint),
with no helper or permission: hover moves the cursor, the tip is the primary button,
barrel plus tip is the secondary button (barrel alone while hovering clicks nothing), and
the eraser end is reported inverted. On the target IOHIDFamily this API's tablet
proximity/pointer calls are stubs, so applications receive an ordinary pointer without
pressure or tilt. Pressure and tilt still need the helper below; running it while the
kernel pen pointer is active would duplicate pen motion, so the two must not run together.

The pen bridge exposes a private, versioned 32-byte vendor HID report consumed by
`bigsurf-pen-session`, a foreground helper in the logged-in user session. It posts
native Quartz proximity events and mouse events with embedded tablet pressure,
independent X/Y tilt, barrel button and eraser identity. Proximity enters before
button-down; releases precede proximity exit. Each edge carries the correct
intermediate button mask. The default cursor path sends one embedded tablet stream,
without duplicate pure tablet points or an extra drag on tip-down. Identical samples
are suppressed; stationary pressure/tilt changes still reach drawing applications.
Kernel tablet/device ID allocators provide IDs; their obsolete dispatch callbacks
are not used. The helper releases its buttons/proximity on stream discontinuity,
device removal, SIGINT and SIGTERM. It permits one instance per user session.
The default mapping prefers the built-in display; `--display ID` selects another.

This is the current compatibility backend for the separate pen path. The pinned
Apple IOHIDFamily source and captured target symbols show that legacy
`IOHIDEventService::dispatchTablet*` helpers discard fields, and the old IOHITablet
callback path is no longer connected by IOHIDSystem. The finger endpoint instead
uses the pinned `IOHIDEventService::dispatchAbsolutePointerEvent` contract. The
Apple reference is `IOHIDFamily/IOHIDEventService.cpp` and
`IOHIDFamily/IOHIDEventService.h` at commit
`777ccd9698845aadf711e32d843c8c9b777431d9` in
`apple-oss-distributions/IOHIDFamily`; the source file was read through GitHub API
and no per-file hash is asserted. The endpoint marks itself built-in before base
publication so HID Resource Management initializes it as allowed; the service also
requires a non-null workloop after `handleStart`, publishes HID properties, and
constructs absolute-pointer events with supplied bounds and button masks. Its start
failure path calls the base stop routine to clean any partially installed timer/gate.
The pen helper uses public
CoreGraphics APIs instead. Its `--self-test` serializes and reads back real Quartz
events, including different X/Y tilts, without posting events or opening HID.
The build also runs `PenAppKitTests.mm`, which feeds the real production event
builder through Quartz serialization and `NSEvent` conversion. It verifies the
fields Wacom's ScribbleDemo reads: pressure, tilt, embedded subtype, device/tool
identity, capability masks and proximity. It exercises tool changes, simultaneous
button transitions, malformed packets and sequence gaps without opening HID or
posting events. This checks application-facing representations, not WindowServer
delivery. Delivery, permissions and drawing applications still need Surface tests.

On the host, `NSEvent.pressure` for these mouse events is quantized to 8 bits; the
embedded CoreGraphics tablet-pressure field retains higher precision. The tests
check both explicitly. Do not infer full-resolution AppKit drawing from a passing
serialization test. Tilt-Y is inverted only at the Quartz boundary, following the
pinned OpenTabletDriver macOS implementation; wire values stay unchanged. Verify
four physical pen-tilt directions on the Elan device before accepting that mapping.

The references are [Wacom's event contract](https://developer-docs.wacom.com/docs/icbt/macos/ns-events/ns-events-basics/),
[official ScribbleDemo](https://github.com/Wacom-Developer/wacom-device-kit-macos-scribble-demo/tree/dedc982fd1efe9409eaef5d2dd6e20e84bd9579d),
and [OpenTabletDriver's macOS output](https://github.com/OpenTabletDriver/OpenTabletDriver/blob/f3927ac11146cb7dd5c3b43277d5d1e33e36f6d6/OpenTabletDriver.Desktop/Interop/Input/MacOSVirtualMouse.cs).
`upstream.json` records the exact consulted files and hashes. No Wacom VID/PID,
private protocol or driver dependency is fabricated; the bridge retains Elan's
identity. These references define event compatibility, not Elan report parsing.

No helper is installed or launched automatically. Finger input is delivered by the
kernel absolute-pointer endpoint and requires no user-space helper or Accessibility
permission. Pen compatibility still uses `bigsurf-pen-session`; on the Surface, run
`bigsurf-pen-session --request-access` in the intended user session, approve Input
Monitoring and Accessibility in System Settings, then run `bigsurf-pen-session`.
The pen helper checks permissions before opening devices or posting events. Ctrl-C
releases its state. No root daemon or privacy-database modification is used. Hard
process termination cannot guarantee delivery of a final pen release.

## Offline build and checks

```sh
python3 -I tools/test-lpss-hid.py
python3 -I tools/build-lpss-hid.py \
  --i2c-binary build/ef-i2c-001/VoodooI2C.kext/Contents/MacOS/VoodooI2C \
  --output build/touch-pen-candidate
```

The build emits `BigSurfI2CHID.kext`, patched `VoodooInput.kext`, the signed x86_64
session helper, import evidence and a hash manifest. It verifies dependency archives
and trees, preserves source snapshots and checks every undefined import against
the captured target kernel collection plus the explicit I2C provider. An isolated
SDK header overlay supplies the actual target declarations for IOHIDDevice slots
16/17; the older pinned header otherwise imports missing reserved symbols. The
same overlay/check is used by the button builder. Nothing is loaded into this Mac.
Reference pins and provenance are in `refs.lock` and `upstream.json`.

`tools/prepare-ef-kit.py` requires the explicit patched VoodooInput, controller and
pen helper for a touch/pen kit, disables automatic local cycles and restricts the
exclusive qualifier to MSHW0585. It orders dependencies, hashes every artifact and
runs ocvalidate. Do not combine the MSHW0584 qualifier with production input.

Surface acceptance must capture the real report descriptor and visibly test direct
pointer screen corners/center, taps, double taps, dragging/release, stable selection
with extra fingers, confidence/palm behavior, pen-in-range suppression, and held-input
release on removal. Qualify the separate native pen pressure, both tilt axes, and
barrel/eraser transitions independently. Inspect `DirectTouchMode` and the
`DirectTouchDowns`, `DirectTouchUps`, `DirectTouchMoves`, and
`DirectTouchForcedReleases` counters, plus IRQ delivery and reset/error counters;
report counts do not substitute for visible click success. Type Cover must remain
working with its packaged VoodooInput artifact. Then use the lane lease and
`tools/surface.py` for an attended local off/on cycle and hibernation H. Wake remains
disabled; no S0ix changes are included.

Staged offline touch/pen kits (for example under `build/ef-wacom-pen-001`) are kept
separate from button counter and input kits.

## Virtual touch device

`BigSurfVirtualTouch` (`VirtualTouch.hpp`, `VirtualTouch.cpp`, `VirtualTouchCore.hpp`) is a
second, independent touch device in `BigSurfI2CHID.kext` matched on `IOResources` under its
own `IOMatchCategory` (#813, #814). It owns a private `IOWorkLoop`, `IOCommandGate`, `Gestures`
recognizer, `BigSurfNativeTouch` endpoint, `BigSurfVirtualPointerBridge` pointer channel, and
`BigSurfTouchBridge` trackpad bridge so remote touch streams (Hecate) never share gesture
arbitration, button ledger state, or the 100 ms sticky-finger timer with the built-in panel's
`BigSurfTouchAdapter`.

`BigSurfVirtualTouchUserClient` (connection type `0`) admits root or the console user, one
open client at a time (`VirtualTouchClientOpen`, `VirtualTouchDisplayID`). Selector `0`
accepts three scalar inputs `{displayID, width, height}` and an in-band `ContactWire` v1
frame (`ContactWire.hpp`). Valid frames feed `Gestures` and update `VirtualTouchContactsDown`,
`VirtualTouchContactsUp`, `VirtualTouchHeld`, `TouchTaps`, `TouchDrags`, `TouchGestures`,
`TouchBridgeFrames`, and `OutputNeutral`. Malformed payloads, invalid extents, replayed
sequences, stale transport generations, and regressed timestamps increment
`VirtualTouchRejected`. Cancelled frames (`FrameCancelled` / `ContactCancelled`), sequence
gaps, `clientClose()`, and client death (`clientDied()`) release held contacts, buttons, and
trackpad fingers cleanly (`VirtualTouchReleases`, `VirtualTouchHeld=0`, `OutputNeutral=1`).

One-finger pointer events of `BigSurfVirtualTouch` travel over `BigSurfVirtualPointerBridge`
(`BigSurfVirtualTouchBridge`, `0xffff:0x0002`) to `bigsurf-pen-session` with the bound
`displayID` in bytes `12..15` of report `2`, and are posted inside that display's
`CGDisplayBounds` (`VirtualTouchLastDisplay`, `VirtualTouchLastBounds*`,
`VirtualTouchLastPoint*`, `VirtualTouchPointerPresses`, `VirtualTouchPointerAckFailures`,
`VirtualTouchPointerDropped`). With no helper connected or after an acknowledgement timeout,
pointer events are dropped and counted in `TouchPointerDropped` while
`TouchPointerRouteFallbacks` stays `0`, never placing a virtual touch on the cursor's
display (#814). `bigsurf-virtual-touch-probe` (`Session/VirtualTouchProbe.cpp`) drives
synthetic tap, drag, two-finger pan/pinch, and held-contact release checks.
