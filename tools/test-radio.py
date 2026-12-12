#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Build and run radio components against synthetic peers on macOS.

Run as an ordinary user. The temporary workspace lives below HOME because
the profile store checks the permissions of every directory in its path.
A compiler error, sanitizer finding or missing suite verdict fails the run.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
USB = ROOT / "userspace/BigSurfBluetooth/usb"
SERVICE = ROOT / "userspace/BigSurfSupplicant"
UI = ROOT / "userspace/BigSurfWiFiUI"
ABI = ROOT / "kexts/BigSurfWiFi/src"
SANITIZE = ["-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            "-fno-omit-frame-pointer"]
SYSTEM = ["-framework", "SystemConfiguration", "-framework", "CoreFoundation"]
BROKER = ["ControlPolicy", "ServiceConfig", "SecretStore", "ProfileStore",
          "ControlServer", "BrokerExecutor"]


def build(*args):
    subprocess.run(["xcrun", *args], check=True, timeout=300)


def verify(binary, token, fixtures=False):
    args = [binary]
    if fixtures:
        # Runtime adds /case.XXXXXX below this parent. The production root
        # limit leaves room for Darwin's socket path and an interface name.
        path = binary.parent / binary.name[:3]
        if len(os.fsencode(path)) + len("/case.XXXXXX") > 71:
            raise SystemExit("Use a shorter, owner-controlled HOME for the profile fixtures.")
        path.mkdir(mode=0o700)
        args.append(path)
    result = subprocess.run(args, capture_output=True, text=True, timeout=300)
    if result.returncode:
        raise SystemExit(f"{binary.name} failed ({result.returncode})\n{result.stdout}{result.stderr}")
    output = result.stdout
    if token not in output:
        raise SystemExit(f"{binary.name} exited without its verdict")
    print(output.strip(), flush=True)


def bluetooth(out, cc):
    """Use synthetic controller messages and Foundation doubles throughout."""
    flags = [*cc, "-I", USB, "-O1", "-Werror=unguarded-availability-new",
             "-Wshadow", "-Wformat=2", "-Wconversion", "-Wno-sign-conversion"]
    for name in ("Stall", "PenObserve", "FlexGATT", "FlexAttempt",
                 "FlexDeviceSelect", "FlexConnectSession", "SDK"):
        module = "BTUSB" + name
        test = module + "Tests"
        objc = name in ("FlexDeviceSelect", "FlexConnectSession", "SDK")
        suffix = ".m" if objc else ".c"
        units = [USB / "tests" / (test + suffix)]
        opts = ["-fobjc-arc", "-framework", "Foundation"] if objc else [
            "-std=c11", "-Wstrict-prototypes"]
        if name == "SDK":
            opts += ["-framework", "IOUSBHost"]
        else:
            units.append(USB / (module + suffix))
        build(*flags, *opts, *units, "-o", out / test)
        verify(out / test, test + ":")


def service(out, cc):
    """Compile only the driver double and the test listener for XPC suites."""
    shared = ["ServiceConfig", "SecretStore"]
    server = ["-DBS_CONTROL_SERVER_TESTING", *SYSTEM]
    suites = [
        ("ServiceConfig", ["ServiceConfig"], []),
        ("NetworkConfig", ["NetworkConfig", "ServiceConfig"], SYSTEM),
        ("ControlPolicy", [*shared, "ControlPolicy"], []),
        ("ControlServer", [*shared, "ControlPolicy", "ControlServer"], server),
        ("ProfileFormat", ["ServiceConfig"], []),
        ("ProfileStore", [*shared, "ProfileStore"], []),
        ("ServiceRuntime", [*shared, "ProfileStore", "ServiceRuntime"], []),
        ("BrokerExecutor", BROKER, server),
        ("DriverConnection", ["DriverConnection"], ["-Wno-deprecated-declarations",
                              "-framework", "IOKit", "-framework", "CoreFoundation"]),
    ]
    for name, modules, flags in suites:
        test = name + "Tests"
        units = [SERVICE / (unit + ".c") for unit in modules]
        build(*cc, *flags, *units, SERVICE / "tests" / (test + ".c"), "-o", out / test)
        token = test + ": ok" if name in ("ControlServer", "ControlPolicy") else "PASS " + test
        verify(out / test, token, name in ("ProfileStore", "ServiceRuntime", "BrokerExecutor"))


def ui(out, cc, sdk):
    """Test the Swift controller and C broker, then type-check AppKit without launching it."""
    units = [SERVICE / (unit + ".c") for unit in [*BROKER, "ControlClient"]]
    units.append(UI / "tests/BrokerFixture.c")
    objects = []
    for unit in units:
        obj = out / (unit.stem + ".o")
        build(*cc, "-DBS_CONTROL_SERVER_TESTING", "-c", unit, "-o", obj)
        objects.append(obj)
    swift = ["swiftc", "-sdk", sdk, "-swift-version", "5", "-warnings-as-errors",
             "-I", UI / "Bridge", "-Xcc", "-I" + str(ABI)]
    common = sorted((UI / "Sources").glob("*.swift"))
    binary = out / "WiFiUITests"
    build(*swift, "-g", "-sanitize=address", "-I", UI / "tests", *common,
          *sorted((UI / "tests").glob("*.swift")), *objects, *SYSTEM, "-o", binary)
    verify(binary, "PASS WiFiUITests", True)
    build(*swift, "-typecheck", *common, *sorted((UI / "App").glob("*.swift")))
    print("AppKit sources passed type checking", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--target", choices=("all", "bluetooth", "service", "ui"), default="all")
    target = parser.parse_args().target
    if os.geteuid() == 0:
        raise SystemExit("Use an ordinary account for profile fixtures.")
    with tempfile.TemporaryDirectory(prefix=".radio-", dir=Path.home().resolve()) as tmp:
        out = Path(tmp)
        os.environ.update(HOME=tmp, TMPDIR=tmp, CLANG_MODULE_CACHE_PATH=str(out / "modules"),
                          ASAN_OPTIONS="detect_leaks=0:halt_on_error=1",
                          UBSAN_OPTIONS="halt_on_error=1")
        sdk = subprocess.check_output(["xcrun", "--sdk", "macosx", "--show-sdk-path"],
                                      text=True).strip()
        cc = ["clang", "-isysroot", sdk, "-Wall", "-Wextra", "-Werror", *SANITIZE]
        if target in ("all", "bluetooth"):
            bluetooth(out, cc)
        wifi = [*cc, "-std=c11", "-fblocks", "-I", ABI, "-I", SERVICE]
        if target in ("all", "service"):
            service(out, wifi)
        if target in ("all", "ui"):
            ui(out, wifi, sdk)


if __name__ == "__main__":
    main()
