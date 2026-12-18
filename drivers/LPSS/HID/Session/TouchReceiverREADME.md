# AppKit Touch Receiver

`TouchReceiver.mm` is an owned, foreground AppKit receiver for manually checking events that actually arrive at its own focused window. It does not create or post input events, install a global event tap, use Accessibility/Input Monitoring, request privacy permissions, or implement system-wide gesture injection. It is a host test harness, not a production kext/session component. AppKit gesture callbacks and NSTouch receipt are observed independently; the latter is not evidence that desktop direct-touch routing exists. Future app-specific IPC would be a separate integration path, not native AppKit touch delivery.

## Build

`tools/build-lpss-hid.py` builds `BigSurfTouchReceiver.app` (`Contents/Info.plist` from `TouchReceiver-Info.plist`, `Contents/MacOS/bigsurf-touch-receiver`, x86_64), signs it ad hoc as a bundle with identifier `org.bigsurf.touch-receiver` and designated requirement `identifier "org.bigsurf.touch-receiver"`, checks `codesign --verify --strict --deep`, records every bundle file's hash in the build manifest, and runs a separately host-compiled `--self-test`. It does not launch a window. It is a bundle because LaunchServices gives a running process a bundle identifier only from a bundle; the touch agent selects the raw touch profile while `org.bigsurf.touch-receiver` is frontmost (#78). `tools/provision.py --touch-receiver-entry build/<touch-shell>/BigSurfTouchReceiver.app` prints its manifest entry; it installs to `/Library/Application Support/BigSurf/Apps/BigSurfTouchReceiver.app`.

For a standalone build from the repository root, use a temporary location outside the owned source tree:

```sh
xcrun --sdk macosx clang++ -std=c++17 -fobjc-arc -target x86_64-apple-macos11 \
  drivers/LPSS/HID/Session/TouchReceiver.mm \
  -framework AppKit -framework Foundation -framework CoreGraphics \
  -o /tmp/BigSurf-TouchReceiver
```

Run the bounded logger/state self-test without constructing an NSApplication or window:

```sh
/tmp/BigSurf-TouchReceiver --self-test
```

The self-test writes one record through the production JSONL logger into a temporary stream, parses it, and exercises the production direct-plus-indirect touch mask, mouse-only button/click guard, and direct-versus-indirect coordinate selector. It emits a PASS line on stderr and makes no claim about end-to-end AppKit event delivery.

## Live manual run

Launch the installed bundle through LaunchServices in the console user's GUI session. No UI is launched by the build or self-test. Pass arguments after `--args`; `-n` starts a new instance so they are not dropped when one is already running. To save a run, pass an explicit new output location you own; creation uses exclusive, no-follow, owner-only file permissions, and an existing path is rejected rather than truncated. Without `--output`, records go to stdout, which `open` does not show.

```sh
open -n "/Library/Application Support/BigSurf/Apps/BigSurfTouchReceiver.app" --args --output /tmp/touch-receiver.jsonl
```

Over ssh as root, run it as the console user: `launchctl asuser 501 sudo -u <user> open -n ... --args --output PATH`. `lsappinfo info -only bundleid org.bigsurf.touch-receiver` then reports the bundle identifier. Close it with `tools/surface-gui.py close-window org.bigsurf.touch-receiver` (the window's close button; the receiver logs `window_closed` and exits after the press returns) or quit it by name, never with a key sent to the frontmost app.

The window has a real `NSScrollView` around a larger content view, visible tap/double-tap and drag targets at the initial scroll position, and a canvas whose drawing responds to received AppKit magnify and rotate callbacks. The drag target can be moved with bounded visible feedback. Touch markers are rendered solely from received `NSTouch` objects. Direct-touch positions use view coordinates (current and previous); indirect positions use normalized device coordinates. Identity tokens are process-local and tracked by identity equality, not exposed pointer addresses. The receiver asks AppKit to allow both `NSTouchTypeMaskDirect` and `NSTouchTypeMaskIndirect` where that API is available; this setting does not establish that external desktop direct-touch input is routed to this window. Press Escape or close the window to quit.

Each JSONL record contains a wall-clock timestamp, sequence, event type and local location. AppKit input records also include `NSEvent.timestamp`; event phase is included for scroll, magnify, rotate and swipe. Button/click fields are read only for mouse event types and set to zero otherwise. Scroll records include precise-delta availability, delta, phase and momentum phase. Gesture records include magnification, rotation or swipe deltas. Touch records include a process-local identity token, direct/indirect/unknown classification, phase, coordinates with an explicit coordinate-space tag (previous coordinates only for direct touches), and a truncation flag. Identity storage is capped at 16; an untracked identity is explicitly marked `identity_known=false`, not guessed. The stream is capped at 100,000 records plus one final `logger_limit` record; touch arrays are capped at 16 contacts per event and individual JSON records at 8 KiB. Missing `--output` arguments are rejected. No typed text or key events are recorded. The only key handling is Escape to quit.

## Pen

Pointer records carry what a pen-capable app reads (#805): `subtype` (`tablet_point`,
`tablet_proximity`, `touch` or `mouse`), `pressure`, and for tablet points `tablet_pressure`,
`tilt_x`, `tilt_y`, `device_id`, `absolute_x`/`absolute_y`, `tablet_buttons` and the
`pointer_type` of the last proximity. `tablet_proximity` records carry `pointer_type` (`pen`,
`eraser`), `entering`, `vendor_pointer_type`, `device_id` and `capability_mask`; barrel
middle-clicks arrive as `other_mouse_*`. The window draws the strokes it receives: a tablet
stroke in the label colour with its width following pressure (1 to 12 pt, `ink_width` in the
record), a plain mouse stroke as a thin grey line, and the eraser end removes the strokes it
touches (`ink: erase`, `ink_erased`). Delete clears the ink.

## What to check

Expected records include `mouse_down`/`mouse_up` and click counts for taps, `mouse_dragged` for a pointer drag, `scroll_wheel` with phase/delta fields for scrolling, and `magnify`/`rotate`/`swipe` when AppKit delivers those native callbacks. When AppKit supplies touches, expect `touch_began`, `touch_moved`, `touch_ended` or `touch_cancelled` records with contact metadata. Delivery depends on the host OS, device, app focus, and native event routing; absence is a result, not grounds to synthesize events.

Negative checks during a pinch or rotation trial: there should be no unrelated `mouse_down`, `mouse_up`, or `mouse_dragged` records attributable to that gesture. Inspect `mouse_moved` as well; do not count cursor activity outside the receiver window or events unrelated to the gesture as receiver output. Do not infer successful desktop direct-touch delivery from indirect touch events, or infer absence of duplicate output outside this process from this receiver alone. This utility observes and logs; it does not enforce those negative checks or establish system-wide isolation.
