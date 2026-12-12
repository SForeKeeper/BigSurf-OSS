#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Test surface planning, ordering and synthetic Mach transport on macOS."""
import argparse
import hashlib
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1] / "userspace"
VIDEO = ROOT / "BigSurfVideo"
VA = ROOT / "BigSurfVA/input"
LINK = ["-framework", "IOSurface", "-framework", "CoreFoundation", "-lbsm"]


def va_headers(source, tmp):
    template = (source / "va/va_version.h.in").read_bytes()
    if hashlib.sha256(template).hexdigest() != "bc43db1c59403da2e1ecdd37620469a7c2d8565bfaad9a1064498b8e719a789d":
        raise SystemExit("Unexpected libva version template. Use the checkout in docs/MEDIA.md.")
    version = template.decode()
    for key, value in [("MAJOR_", "1"), ("MINOR_", "24"), ("MICRO_", "0"), ("", "1.24.0")]:
        version = version.replace(f"@VA_API_{key}VERSION@", value)
    (tmp / "va").mkdir()
    (tmp / "va/va_version.h").write_text(version)
    return ["-I", tmp, "-I", source.resolve()]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--libva-source", type=Path, help="also build input tests with pinned libva headers")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as directory:
        tmp = Path(directory)

        def run(folder, test, *flags):
            print(f"Building {test}", flush=True)
            binary = tmp / test
            standard = "gnu17" if folder == VIDEO else "gnu11"
            subprocess.run(["xcrun", "clang", "-std=" + standard, "-mmacosx-version-min=14.4",
                            "-Wall", "-Wextra", "-Werror",
                            "-g", "-O2", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                            "-I.", "tests/" + test + ".c", *flags, "-o", binary], cwd=folder, check=True)
            subprocess.run([binary], cwd=tmp, check=True)

        run(VIDEO, "OrderTests", "vt/bsv_order.c")
        run(VIDEO, "SurfPlanTests", "vt/bsv_surfplan.c", "-framework", "CoreMedia", "-framework",
            "CoreVideo", "-framework", "VideoToolbox", *LINK)
        transport = ["bva_capture_transport.c", "bva_capture_mach.c"]
        run(VA, "CaptureTransportTests", *transport, *LINK)
        if args.libva_source:
            inputs = [*va_headers(args.libva_source, tmp), "bva_input.c", "bva_iosurface.c"]
            run(VA, "InputTests", *inputs, *LINK)
            run(VA, "HevcInputTests", *inputs, "bva_hevc_input.c", *transport, *LINK)
        else:
            print("Skipped VA input tests. Supply --libva-source to enable them.")


if __name__ == "__main__":
    main()
