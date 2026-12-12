#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run synthetic radio probe tests without hardware or firmware."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1] / "diagnostics"

with tempfile.TemporaryDirectory() as tmp:
    for module, source in [("BE201Bluetooth", "core_test.cpp"), ("BE201WiFi", "BootCoreTests.cpp")]:
        binary = Path(tmp) / module
        print(f"Building {module}", flush=True)
        subprocess.run(["xcrun", "clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                        "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g",
                        "-I.", "tests/" + source, "-o", binary], cwd=ROOT / module, check=True)
        subprocess.run([binary], cwd=tmp, check=True)
        print(f"{module} passed")
