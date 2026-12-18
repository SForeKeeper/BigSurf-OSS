#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Compile and run BigSurfAMFI, BigSurfBTSkip, and BigSurfField host suites under ASan and UBSan."""

import argparse
import os
from pathlib import Path
import struct
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
AMFI = ROOT / "kexts" / "BigSurfAMFI"
BTSKIP = ROOT / "kexts" / "BigSurfBTSkip"
FIELD = ROOT / "userspace" / "BigSurfField"
STALL = ROOT / "tools" / "stall-recorder"
TARGETS = ("amfi", "btskip", "field")


def make_synthetic_bluetoothd(path: Path) -> Path:
    """Create a minimal fat x86_64 Mach-O fixture matching BTSkipTests' 25G241 assertions."""
    slice_off = 0x4000
    slice_size = 0xF0000
    text_off = 0x1000
    text_addr = 0x100001000
    text_size = slice_size - text_off
    image = bytearray(slice_off + slice_size)

    # Fat header (big-endian): FAT_MAGIC and one page-aligned x86_64 slice at 0x4000.
    struct.pack_into(">II", image, 0, 0xCAFEBABE, 1)
    struct.pack_into(">IIIII", image, 8, 0x01000007, 3, slice_off, slice_size, 12)

    # Thin x86_64 Mach-O header + one LC_SEGMENT_64(__TEXT, __text) covering both sites.
    struct.pack_into("<IIIIIIII", image, slice_off, 0xFEEDFACF, 0x01000007, 3, 2, 1, 72 + 80, 0, 0)
    cmd_off = slice_off + 32
    struct.pack_into(
        "<II16sQQQQIIII",
        image,
        cmd_off,
        0x19,
        72 + 80,
        b"__TEXT",
        0x100000000,
        slice_size,
        0,
        slice_size,
        5,
        5,
        1,
        0,
    )
    sect_off = cmd_off + 72
    struct.pack_into(
        "<16s16sQQIIIIIIII",
        image,
        sect_off,
        b"__text",
        b"__TEXT",
        text_addr,
        text_size,
        text_off,
        4,
        0,
        0,
        0x80000400,
        0,
        0,
        0,
    )

    k_find = bytes((0x81, 0xF6, 0x0A, 0x11, 0x00, 0x00))

    # Site 0 (Found_USB_Dongle): 0xed83a, vendorReg=0 (eax), xor eax, 0x5ac at -10.
    s0 = 0xED83A
    image[s0 - 10 : s0 - 5] = bytes((0x35, 0xAC, 0x05, 0x00, 0x00))
    image[s0 - 2 : s0] = bytes((0x89, 0xCE))
    image[s0 : s0 + 6] = k_find
    image[s0 + 6 : s0 + 10] = bytes((0x09, 0xC6, 0x75, 0x10))

    # Site 1 (GetProductAndVendorID): 0xf2195, vendorReg=2 (edx), xor edx, 0x5ac at -14.
    s1 = 0xF2195
    image[s1 - 14 : s1 - 8] = bytes((0x81, 0xF2, 0xAC, 0x05, 0x00, 0x00))
    image[s1 - 2 : s1] = bytes((0x89, 0xCE))
    image[s1 : s1 + 6] = k_find
    image[s1 + 6 : s1 + 10] = bytes((0x09, 0xD6, 0x75, 0x10))

    path.write_bytes(image)
    return path


def run_suite(tmp: Path, env: dict, cwd: Path, name: str, sources: list, options: list, verdict: str, args=()):
    """Compile one C++17 suite under ASan/UBSan and verify exit status and verdict line."""
    binary = tmp / name
    print(f"Building {name}", flush=True)
    subprocess.run(
        [
            "xcrun",
            "clang++",
            "-std=c++17",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-g",
            "-fsanitize=address,undefined",
            "-fno-sanitize-recover=all",
            "-fno-omit-frame-pointer",
            *options,
            *sources,
            "-o",
            str(binary),
        ],
        cwd=cwd,
        env=env,
        check=True,
    )
    result = subprocess.run([str(binary), *args], cwd=tmp, env=env, capture_output=True, text=True, check=True)
    if result.stdout:
        print(result.stdout, end="", flush=True)
    if verdict not in result.stdout:
        raise SystemExit(f"{name}: missing expected verdict {verdict!r}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--target", choices=("all", *TARGETS), default="all")
    parser.add_argument("--bluetoothd", type=Path, help="optional 25G241 bluetoothd binary for BTSkipTests")
    parser.add_argument(
        "--require-field",
        action="store_true",
        help="fail instead of skipping FieldTests when tools/stall-recorder/stall_core.h is absent",
    )
    args = parser.parse_args()
    selected = TARGETS if args.target == "all" else (args.target,)
    ran = 0

    with tempfile.TemporaryDirectory(prefix="bigsurf-system-") as directory:
        tmp = Path(directory)
        # Strip SDKROOT so kernel SDK settings in the caller env never leak into host clang++.
        env = {k: v for k, v in os.environ.items() if k != "SDKROOT"}
        # macOS lacks LeakSanitizer; halt immediately on ASan/UBSan failures.
        env.update(
            TMPDIR=str(tmp),
            ASAN_OPTIONS="detect_leaks=0:halt_on_error=1",
            UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1",
        )

        if "amfi" in selected:
            run_suite(tmp, env, AMFI, "AMFITests", ["tests/AMFITests.cpp"], [], "AMFITests:")
            ran += 1

        if "btskip" in selected:
            if args.bluetoothd:
                bt_path = args.bluetoothd.resolve()
                if not bt_path.is_file():
                    raise SystemExit(f"bluetoothd binary not found: {bt_path}")
            else:
                bt_path = make_synthetic_bluetoothd(tmp / "bluetoothd-25G241")
            run_suite(tmp, env, BTSKIP, "BTSkipTests", ["tests/BTSkipTests.cpp"], [], "BTSkipTests:", [str(bt_path)])
            ran += 1

        if "field" in selected:
            # WindowTests runs standalone; FieldTests requires stall_core.h from tools/stall-recorder/.
            field_opts = ["-Wno-unused-result", "-I", str(FIELD), "-lz"]
            run_suite(tmp, env, FIELD, "WindowTests", ["tests/WindowTests.cpp"], field_opts, "WindowTests OK")
            ran += 1
            if (STALL / "stall_core.h").is_file():
                run_suite(
                    tmp,
                    env,
                    FIELD,
                    "FieldTests",
                    ["tests/FieldTests.cpp"],
                    [*field_opts, "-I", str(STALL)],
                    "FieldTests OK",
                )
                ran += 1
            elif args.require_field:
                raise SystemExit(f"Missing {STALL / 'stall_core.h'} required for FieldTests")
            else:
                print(f"Skipped FieldTests: {STALL / 'stall_core.h'} is not present yet.", flush=True)

    print(f"{ran} system host suites passed.")


if __name__ == "__main__":
    main()
