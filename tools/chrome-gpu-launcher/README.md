# Chrome launch decisions

Run `python3 -I tools/test-apps.py` from the repository root on a [macOS development host](../../userspace/BigSurfAce/README.md).

`Decision.swift` classifies process-list text and chooses whether to start the browser, activate an existing instance or ask the user to quit first. The suite checks eleven process lists and the argument vector using strings only. It does not inspect running processes or start a browser.

The original launch arguments disable Chrome's GPU sandbox. The executable wrapper and app bundle are omitted. No browser, profile, graphics driver or Surface is required.
