#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run the Swift host suites with the selected Apple developer tools."""

import os
import platform
import subprocess
import tempfile
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
ACE = ROOT / "userspace/BigSurfAce"
TOUCH = ROOT / "userspace/BigSurfTouch"
CHROME = ROOT / "tools/chrome-gpu-launcher"
TOUCH_TESTS = {
    "KeyboardPolicy": "KeyboardPolicy",
    "ShellPolicy": "ShellPolicy",
    "BindingPolicy": "ShellPolicy BindingPolicy SystemLayout",
    "PenButtonPolicy": "PenButtonPolicy",
    "PenButtonAgent": "PenButtonPolicy PenButtonAgent",
    "PenButtonActionChannel": "ShellPolicy BindingPolicy SystemLayout PenButtonPolicy PenButtonActionChannel",
    "ScrollPolicy": "ScrollDirection",
    "PanelRefresh": "PanelRefresh",
    "FrameMeter": "FrameMeterCore",
}


def run_suites(work):
    home = work / "home"
    home.mkdir(mode=0o700)
    env = dict(PATH="/usr/bin:/bin:/usr/sbin:/sbin", HOME=str(home),
               CFFIXED_USER_HOME=str(home), TMPDIR=str(work),
               ASAN_OPTIONS="detect_leaks=0:halt_on_error=1")
    if "DEVELOPER_DIR" in os.environ:
        env["DEVELOPER_DIR"] = os.environ["DEVELOPER_DIR"]
    sdk = subprocess.check_output(
        ["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True, env=env
    ).strip()
    target = platform.machine() + "-apple-macos26.0"
    print(f"Swift host tests on {target} with {sdk}", flush=True)

    def suite(name, sources, frameworks=(), flags=(), args=()):
        binary = work / name
        command = ["xcrun", "swiftc", "-sdk", sdk, "-target", target,
                   "-swift-version", "5", "-module-cache-path", work / "modules",
                   "-j", "4", "-g", "-sanitize=address", *flags, *sources]
        for framework in frameworks:
            command.extend(["-framework", framework])
        print(name, flush=True)
        subprocess.run([*command, "-o", binary], check=True, env=env, cwd=work)
        result = subprocess.run([binary, *args], env=env, cwd=work, timeout=600,
                                stdout=subprocess.PIPE, text=True)
        print(result.stdout, end="", flush=True)
        result.check_returncode()
        if not (result.stdout.startswith("PASS") or result.stdout.rstrip().endswith("checks passed")):
            raise SystemExit(f"{name} did not report a pass")

    fixtures = work / "fx"
    fixtures.mkdir(mode=0o700)
    shared = sorted((ACE / "Shared").glob("*.swift"))
    daemon_lib = sorted(p for p in (ACE / "Daemon").glob("*.swift") if p.name != "main.swift")
    app_model = [
        ACE / "App" / name for name in (
            "AppModel.swift", "DisplayTestModel.swift", "GestureModel.swift",
            "FieldMarkModel.swift", "PaneLayout.swift", "ControlModels.swift",
            "KeyMapModel.swift", "ActionCatalogue.swift", "PenModel.swift",
            "QuickPanel.swift", "SystemControls.swift", "HecateControls.swift",
            "HecateControlsLive.swift", "TelemetryHistoryModel.swift",
            "TileCatalog.swift", "ZoneTouch.swift", "ControllerModel.swift",
        )
    ]
    for module, implementation, tests, frameworks in [
        ("Daemon", daemon_lib, "daemon", ["IOKit", "SystemConfiguration"]),
        ("App", app_model, "app", ["SwiftUI", "AppKit", "AVFoundation", "WidgetKit", "IOKit"]),
    ]:
        cases = sorted((ACE / "tests" / tests).glob("*.swift"))
        suite(f"Ace{module}Tests", shared + implementation + cases,
              frameworks, ["-warnings-as-errors"], [fixtures] if module == "Daemon" else [])
    widget_sources = [file for file in shared if file.name != "Client.swift"]
    widget_sources.extend(
        p for p in sorted((ACE / "Widgets").rglob("*.swift")) if p.name != "WidgetBundleMain.swift"
    )
    suite("AceWidgetTests", widget_sources, ["WidgetKit", "SwiftUI", "AppIntents"],
          ["-warnings-as-errors", "-parse-as-library"])

    for name, units in TOUCH_TESTS.items():
        files = [TOUCH / f"{unit}.swift" for unit in units.split()]
        files.append(TOUCH / "tests" / f"{name}Tests.swift")
        frameworks = ["AppKit", "IOKit"] if name == "PenButtonAgent" else []
        suite(f"{name}Tests", files, frameworks, ["-parse-as-library"])
    suite("ChromeDecisionTests", [CHROME / "Decision.swift", CHROME / "tests/main.swift"],
          flags=["-warnings-as-errors", "-O"])


if __name__ == "__main__":
    if platform.system() != "Darwin" or os.geteuid() == 0:
        raise SystemExit("Run as an ordinary macOS user")
    # Keep the longest AF_UNIX fixture path below Darwin's sun_path limit.
    with tempfile.TemporaryDirectory(prefix="bs-apps-", dir="/tmp") as directory:
        run_suites(Path(directory))
