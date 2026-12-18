#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Build and run host-side BigSurfAccel unit suites on macOS with ASan and UBSan."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
ACCEL = ROOT / "kexts/BigSurfAccel"
XE = ROOT / "kexts/BigSurfXe"
TARGETS = (
    "agdc",
    "discovery",
    "drm-adapter",
    "event-machine",
    "machine",
    "presentation",
    "surface-shape",
)


def sanitized_env():
    env = os.environ.copy()
    # Stubbed IOKit test doubles drop refcounts without delete in several suites.
    env["ASAN_OPTIONS"] = ":".join(filter(None, (env.get("ASAN_OPTIONS"), "detect_leaks=0", "halt_on_error=1")))
    env["UBSAN_OPTIONS"] = ":".join(filter(None, (env.get("UBSAN_OPTIONS"), "halt_on_error=1")))
    return env


def extract_body(unit, signature):
    source = (ACCEL / "src" / unit).read_text()
    start = source.index(signature)
    return source[start:source.index("\n}\n", start) + 3]


def inject_methods(tmp, test_name, methods):
    target = tmp / test_name
    target.write_text((ACCEL / "tests" / test_name).read_text().replace("// ACTUAL_METHODS", methods))
    return str(target)


def check_json_suite(name):
    def verify(stdout):
        if f'"suite":"{name}"' not in stdout or '"FAIL":0' not in stdout:
            raise SystemExit(f"{name}: unexpected suite output: {stdout!r}")
    return verify


def check_presentation(stdout):
    cases = (
        "cases: callback-cleanup full-buffer unequal-pitch boundaries completion "
        "endpoint-gate legacy-swap write-fence flip gt-freq"
    )
    if '"FAIL":0' not in stdout or not re.search(r'"PASS":[1-9][0-9]*', stdout) or cases not in stdout:
        raise SystemExit(f"presentation: unexpected suite output: {stdout!r}")


def run_suite(tmp, name, options, sources, env, check=None):
    binary = tmp / name
    print(f"[{name}]", flush=True)
    subprocess.run(
        [
            "xcrun", "clang++", "-std=c++17", "-g",
            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            "-fno-omit-frame-pointer", *options, *sources, "-o", str(binary),
        ],
        cwd=ACCEL,
        check=True,
    )
    result = subprocess.run(
        [str(binary)],
        cwd=tmp,
        env=env,
        capture_output=check is not None,
        text=True,
        check=True,
    )
    if check is not None:
        if result.stdout:
            print(result.stdout, end="")
        check(result.stdout)


def run_target(tmp, target, env):
    strict = ["-Wall", "-Wextra", "-Werror"]
    if target == "agdc":
        run_suite(tmp, target, [*strict, "-I", "tests/agdc-stubs"], ["tests/AGDCTests.cpp"], env,
                  check_json_suite("agdc-association"))
    elif target == "discovery":
        source = (ACCEL / "src/Accelerator.cpp").read_text()
        methods = source[source.index("bool BigSurfAccel::start("):source.index("// The family passes OSDynamicCast")]
        run_suite(tmp, target, [], [inject_methods(tmp, "DiscoveryLifecycleTests.cpp", methods)], env)
    elif target == "drm-adapter":
        run_suite(
            tmp, target,
            [*strict, "-I", "tests/stubs", "-I", str(XE / "glue/core"), "-I", str(XE / "glue/include")],
            ["tests/DrmAdapterTests.cpp", str(XE / "glue/core/DrmClientCore.cpp")],
            env, check_json_suite("accel-drm-adapter"),
        )
    elif target == "event-machine":
        run_suite(tmp, target, [*strict, "-I", "tests/event-stubs"], ["tests/EventMachineTests.cpp"], env,
                  check_json_suite("accel-event-machine"))
    elif target == "machine":
        machines = (ACCEL / "src/Machines.cpp").read_text()
        methods = machines[machines.index("bool BigSurfDisplayMachine::start("):machines.index("// ICL: stop/start")]
        methods += extract_body("Accelerator.cpp", "void BigSurfAccel::populateAccelConfig(")
        methods += extract_body("Accelerator.cpp", "OSObject *BigSurfAccel::createDisplayPipe(")
        run_suite(tmp, target, [], [inject_methods(tmp, "MachineTests.cpp", methods)], env)
    elif target == "presentation":
        run_suite(
            tmp, target,
            [*strict, "-I", "tests/presentation-stubs", "-I", "vendor/wtl"],
            ["tests/PresentationTests.cpp", "src/ScanoutCopy.cpp"],
            env, check_presentation,
        )
    elif target == "surface-shape":
        methods = "\n".join([
            extract_body("Surfaces.cpp", "void BigSurfSurface::shapeSurface("),
            extract_body("Memory.cpp", "uint64_t BigSurfResource::getLevelOffset("),
            extract_body("Memory.cpp", "void BigSurfResource::calculateIOSurfaceDeviceCacheVRAMBytes("),
            extract_body("Accelerator.cpp", "void BigSurfAccel::populateAccelConfig("),
        ])
        run_suite(tmp, target, [*strict, "-I", "src"], [inject_methods(tmp, "SurfaceShapeTests.cpp", methods)], env)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--target", choices=("all", *TARGETS), default="all")
    args = parser.parse_args()
    selected = TARGETS if args.target == "all" else (args.target,)
    env = sanitized_env()
    with tempfile.TemporaryDirectory(prefix="bigsurf-accel-") as directory:
        tmp = Path(directory)
        for target in selected:
            run_target(tmp, target, env)
    print(f"{len(selected)} BigSurfAccel host suites passed.")


if __name__ == "__main__":
    main()
