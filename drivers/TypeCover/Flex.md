# Flex candidate interfaces

The Flex candidate configures standard precision-touchpad features by descriptor
usage. The configuration worker writes Input Mode (3), Surface Switch (1) and
Button Switch (1), grouping fields that share a report, with other bits zero, as
Linux hid-multitouch does by default. It does not read first: the Type Cover never
answers a feature GET over SAM. A failed transport ACK leaves touchpad input
gated; keyboard input remains independent. Missing optional switch usages are
allowed. Unsupported descriptor forms fail closed.

Haptics Intensity (0x0E:0x23, report 0x87, 0..100) and Button Press Threshold
(0x0D:0xB0, report 0x88, 1..3 over 110..190 g) are found by usage, wired and over
Bluetooth LE alike, and left at the firmware's values until a writer (aced, admin or
console user) sets `TouchpadHapticIntensity` or `TouchpadButtonPressThreshold` on
the precision touchpad driver. The value is published back and written on every
configuration pass after the mode and switch reports; a failed setting write never
gates input (`TouchpadSettingWrites`, `TouchpadSettingFailures`,
`TouchpadSettingWriteStatus`). The ranges are published as `...Min`/`...Max`. The
device answers no feature GET, so the published value is the one last written.
Linux writes neither feature (`hid-haptic.c` needs Manual or Auto Trigger, which
the Flex lacks).

The Flex can fall back to mouse mode after an acknowledged write. A non-digitizer
input report with no digitizer report in the last 500 ms re-runs configuration,
at most once a second (`TouchpadModeRetries`, `TouchpadModeRetryReportID`).
A fallback more than 10 s after start also requests a hub re-probe
(`TouchpadReprobeRequests`). If the last write failed, the next input report
retries it at most once a second (`TouchpadFailedConfigurationRetries`).
Before this change, a failed write gated the pad permanently. Reports dropped
while unconfigured are counted in `TouchpadReportsIgnoredUnconfigured`.
`TouchpadConfigurationReason` names the last trigger: start, input-open,
power-on, mouse-fallback or failed-retry. `TouchpadConfigurationRequests`
counts the triggers.

`TouchpadConfigured`, `TouchpadConfigurationStatus` and
`TouchpadConfigurationGeneration` describe the most recent configuration.
`TouchpadFeatureReportID` and `TouchpadFeatureWriteStatus` identify the last
attempted report write.
Configuration runs on a serialized thread call, not SAM's input callback.
Disconnect cancels queued work and invalidates in-flight completion; an already
submitted transport operation may finish. Stop drains the worker before freeing
HID dependencies. A failed setup is retried by a subsequent attach/restore.

Each HID child publishes exact `HIDInputReceived` and `HIDInputAccepted` counts,
with the last report ID, length and time, at most every 250 ms. A report that
arrives after a quiet interval is published immediately.
Accepted means IOHID accepted the packet, not that the precision driver emitted
a gesture. Existing invalid-report and handler-error counters remain separate.

Stall readout (#403/#603, `TouchReadout.hpp`): `MultitouchTouchEvents` keeps the
last 16 touch-downs (first frame with a tip-on contact after one without) and
contact additions, `MultitouchSilenceEvents` the last 8 frames that came more
than 500 ms (under 30 s) after the previous one. Each entry is [uptime ms, kind,
delay ms, next ms, before: touching, bits, buttons, scan time, after: the same,
reports of other IDs between]; both rings are published when an event happens.
`MultitouchNewContactStalls` counts touch-downs and additions whose next frame
took over 500 ms; `MultitouchReportsByID` is [[id, count], ...] of every input
report before filtering; `MultitouchReportsWithoutFrame` counts hybrid first
parts. Detailed historical and live readouts are disabled by default on wired and BLE.
Set the boot argument `bigsurf-touch-diag=1` and reboot to enable them, including
`MultitouchLive` for `tools/TouchView.command`. On Flex, `MultitouchLive` is also available without diagnostics and includes whole-pad force and its maximum at indices 55 and 56. The clock counters
`MultitouchFramesUnder1MS`, `MultitouchDownNextUS`, and
`MultitouchDownNextArrivalUS` remain available without diagnostics.
Per touch, always on and per instance (wired: Transport `Surface Serial Hub`; detached
Flex: the BLE instance, ProductID 3194), from `TouchGestureCounts.hpp` (#372, #403):
`MultitouchTouches3Finger`/`4Finger` (a touch by its largest contact count),
`MultitouchClicks` (button presses), `MultitouchScrolls`, `MultitouchPinches` and
`MultitouchSwipes3Finger`/`4Finger`, published when a touch ends or on a click.
Contact IDs passed to VoodooInput are the hardware IDs; palm state follows
the Confidence value in each report, including lift.

Sensors usage 0020:0494 is carried as whole-pad force in the internal multitouch
event. A single-finger physical press followed by force above the configurable
`TouchpadForceClickThreshold` (1–100 percent, default 20) sends a deep click
through the native MT2 path. The sensor is whole-pad, so multi-contact presses
do not generate deep clicks. No manual haptic trigger is provided.

An optional pairing child uses SAM HID TC 0x15 / TID 2 / IID 9 and requires
045e:0c8f plus vendor FFF4 application collections. It exposes standard IOHID
feature/output forwarding and input routing. It receives no synthetic neutral
reports. Missing descriptors or event registration do not disable normal input.
This exposes the wired control channel only: it neither writes pairing keys
nor implements Bluetooth bonding, reconnect, or wireless input ownership.

The build verifies the original VoodooInput archive/tree, copies it into the
output directory, and applies the checked-in optional-trackpoint patch there.
Surface providers set VoodooInputTrackpointEnabled=false. Other providers retain
the upstream default. The patch and resulting sources are recorded in the build
manifest. This removes the known unnecessary TrackpointDevice subtree; safe
termination of the complete input stack still requires hardware qualification.

Validation: `python3 -I tools/test-typecover.py`, followed by
`python3 -I tools/build-typecover.py --output build/<new-name>`.
Hardware qualification follows issues #34, #52 and #74. Keep Flex attached
before boot for the first test. No offline test establishes physical operation,
Force Touch, Bluetooth support, or safe device power transitions.
