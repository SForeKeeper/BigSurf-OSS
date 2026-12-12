# Ace host tests

From the repository root, run `python3 -I tools/test-apps.py` as an ordinary user on macOS 26 or later with Python 3.9+ and Xcode or Command Line Tools with a macOS 26+ SDK. The runner builds native Swift executables with AddressSanitizer in a temporary directory and runs Ace, [touch and pen](../BigSurfTouch/README.md) and [Chrome decision](../../tools/chrome-gpu-launcher/README.md) tests. Run on a development Mac without a running Ace session. Widget tests use a temporary container and post a local Darwin notification.

| Suite | Coverage |
| --- | --- |
| Daemon | Settings schema and storage, driver handlers against doubles, gesture bindings, power and status policies, anonymous XPC and local socket clients |
| App | Setting changes, quick controls, gesture and pen editors, controller mapping, display choices, telemetry and widget snapshots against a fake daemon |
| Widgets | Timeline, intent commands, snapshot persistence and standby behavior |

The daemon suite also reads the Mac's processor ticks through Mach. Power settings use test writers and stand-in executables. Recorder and bridge tests use fixtures.

These are host-testable source subsets. An interactive app would require the Ace XPC service, matching BigSurf drivers and user agents for the controls in use, and an entitled widget app group in place of `EXAMPLE123.org.bigsurf.ace`. Field recording and Hecate require separate services. The export omits those services, deployment entry points, signing inputs and application bundles.
