# Touch and pen policies

Run `python3 -I tools/test-apps.py` from the repository root. See [host requirements](../BigSurfAce/README.md).

The nine Swift suites cover keyboard focus and selection, shell profiles and app classification, gesture bindings and layout reports, pen click and hold recognition, pen mapping and cancellation, action routing, scrolling, panel refresh selection and frame meter arithmetic. The tests use synthetic events and modes, temporary sockets and injected preferences. No pen, browser, accessibility grant or connected device is required.

The files contain the tested portions of the agents. Actual input dispatch needs a macOS session with the relevant accessibility and input permissions, touch driver messages and a paired pen for pen input. Settings synchronization needs Ace. The live HID loop, report capture, display configuration, event taps, script dispatch and agent installation are outside this subset.
