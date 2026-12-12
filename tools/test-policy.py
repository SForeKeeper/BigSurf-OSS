#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Build and run in-memory BigSurf policy and package diagnostic tests."""

import argparse
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SUITES = {
    "power": [
        f"kexts/BigSurfPower/tests/{name}Tests.cpp"
        for name in ("Policy", "Engine", "Idle", "Pinning", "PmtRequirements", "SMC", "Telemetry")
    ],
    "sched": [
        "kexts/BigSurfSched/tests/PolicyTests.cpp",
        "userspace/BigSurfSched/tests/StandaloneRulesTests.cpp",
    ],
    "package-diag": [
        "diagnostics/PackageMapDiag/tests/SnapshotCoreTests.cpp",
        "diagnostics/PackageMapDiag/tests/PublicationTests.cpp",
    ],
}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("component", nargs="?", choices=SUITES, help="default: run all components")
    component = parser.parse_args().component
    sources = SUITES[component] if component else sum(SUITES.values(), [])
    with tempfile.TemporaryDirectory(prefix="bigsurf-policy-") as work:
        for index, source in enumerate(sources):
            sanitizer = "thread" if source.endswith("/PublicationTests.cpp") else "address,undefined"
            print(f"{source} [{sanitizer}]", flush=True)
            binary = Path(work) / f"suite-{index}"
            args = [
                "clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-pthread",
                "-fno-omit-frame-pointer", "-fno-sanitize-recover=all", f"-fsanitize={sanitizer}",
            ]
            if source.startswith("userspace/"):
                args.extend(["-I", str(ROOT / "kexts/BigSurfSched")])
            subprocess.run([*args, str(ROOT / source), "-o", str(binary)], cwd=work, check=True)
            subprocess.run([str(binary)], cwd=work, check=True)
    print(f"{len(sources)} policy and diagnostic host suites passed.")


if __name__ == "__main__":
    main()
