#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Test surface planning, ordering, VT stub fallback, and synthetic Mach transport on macOS."""
import argparse
import hashlib
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1] / "userspace"
VIDEO = ROOT / "BigSurfVideo"
VA_ROOT = ROOT / "BigSurfVA"
VA = VA_ROOT / "input"
LINK = ["-framework", "IOSurface", "-framework", "CoreFoundation", "-lbsm"]
VT_FRAMEWORKS = [
    "-framework", "CoreFoundation",
    "-framework", "CoreMedia",
    "-framework", "CoreVideo",
    "-framework", "VideoToolbox",
    "-framework", "IOSurface",
]
COMMON_FLAGS = [
    "-mmacosx-version-min=14.4",
    "-Wall",
    "-Wextra",
    "-Werror",
    "-g",
    "-O2",
    "-fsanitize=address,undefined",
    "-fno-sanitize-recover=all",
]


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


def shadow_cache_header(media_driver, tmp):
    """Extract patched iHD surface lifecycle functions into shadow_cache_production.inc."""
    util_path = media_driver / "media_softlet/linux/common/ddi/media_libva_util_next.cpp"
    iface_path = media_driver / "media_softlet/linux/common/ddi/media_libva_interface_next.cpp"
    if not util_path.is_file() or not iface_path.is_file():
        raise SystemExit(f"Expected media-driver sources under {media_driver}")
    source = util_path.read_text()
    interface = iface_path.read_text()
    if "BigSurfKeepHwShadow(" not in source or "MapBuffer2LockFlags(" not in interface:
        raise SystemExit(f"{media_driver} lacks BigSurfVA patches (0005/0008); pass a patched media-driver tree.")
    names = [
        "BigSurfKeepHwShadow", "FreeSurface", "FreeBuffer", "LockSurface",
        "LockSurfaceInternal", "UnlockSurface", "CreateShadowResource", "SwizzleSurfaceByHW",
    ]
    functions = []
    for name in names:
        token = ("static bool " if name == "BigSurfKeepHwShadow" else "MediaLibvaUtilNext::") + name + "("
        start = source.index(token)
        start = source.rfind("\n", 0, start) + 1
        end = source.index("\n}", start) + 2
        functions.append(source[start:end])
    start = interface.index("uint32_t MediaLibvaInterfaceNext::MapBuffer2LockFlags(")
    functions.append(interface[start:interface.index("\n}", start) + 2])
    inc_dir = tmp / "shadow-inc"
    inc_dir.mkdir()
    (inc_dir / "shadow_cache_production.inc").write_text("\n\n".join(functions) + "\n")
    return inc_dir


def run_vtstub(tmp):
    """Build libbsvstub.dylib and exercise session/factory decline fallback via VideoToolbox."""
    print("Building vtstub_test", flush=True)
    stub = tmp / "libbsvstub.dylib"
    binary = tmp / "vtstub_test"
    subprocess.run(
        ["xcrun", "clang", "-std=gnu17", *COMMON_FLAGS, "-dynamiclib",
         "-install_name", "@rpath/libbsvstub.dylib", "-I.", "vt/bsv_stub.c", *VT_FRAMEWORKS, "-o", stub],
        cwd=VIDEO,
        check=True,
    )
    subprocess.run(
        ["xcrun", "clang", "-std=gnu17", *COMMON_FLAGS, "-I.", "tests/vtstub_test.c", *VT_FRAMEWORKS, "-o", binary],
        cwd=VIDEO,
        check=True,
    )
    for mode in ("session", "factory"):
        subprocess.run([binary, stub, mode], cwd=tmp, check=True)


def run_shadow_cache(media_driver, tmp):
    """Compile and run BigSurfVA ShadowCacheTests against patched media-driver sources."""
    print("Building ShadowCacheTests", flush=True)
    inc_dir = shadow_cache_header(media_driver, tmp)
    binary = tmp / "ShadowCacheTests"
    subprocess.run(
        ["xcrun", "clang++", "-std=c++17", *COMMON_FLAGS, "-Wno-unused-parameter",
         "-I", inc_dir, "tests/ShadowCacheTests.cpp", "-o", binary],
        cwd=VA_ROOT,
        check=True,
    )
    subprocess.run([binary], cwd=tmp, check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--libva-source", type=Path, help="also build input tests with pinned libva headers")
    parser.add_argument("--media-driver", type=Path, help="also build ShadowCacheTests against patched media-driver source")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as directory:
        tmp = Path(directory)

        def run(folder, test, *flags):
            print(f"Building {test}", flush=True)
            binary = tmp / test
            standard = "gnu17" if folder == VIDEO else "gnu11"
            subprocess.run(["xcrun", "clang", "-std=" + standard, *COMMON_FLAGS,
                            "-I.", "tests/" + test + ".c", *flags, "-o", binary], cwd=folder, check=True)
            subprocess.run([binary], cwd=tmp, check=True)

        run(VIDEO, "OrderTests", "vt/bsv_order.c")
        run(VIDEO, "SurfPlanTests", "vt/bsv_surfplan.c", "-framework", "CoreMedia", "-framework",
            "CoreVideo", "-framework", "VideoToolbox", *LINK)
        run_vtstub(tmp)
        transport = ["bva_capture_transport.c", "bva_capture_mach.c"]
        run(VA, "CaptureTransportTests", *transport, *LINK)
        if args.libva_source:
            inputs = [*va_headers(args.libva_source, tmp), "bva_input.c", "bva_iosurface.c"]
            run(VA, "InputTests", *inputs, *LINK)
            run(VA, "HevcInputTests", *inputs, "bva_hevc_input.c", *transport, *LINK)
        else:
            print("Skipped VA input tests. Supply --libva-source to enable them.")
        if args.media_driver:
            run_shadow_cache(args.media_driver, tmp)
        else:
            print("Skipped ShadowCacheTests. Supply --media-driver to enable it.")
        print("Skipped FFmpeg/libva/GmmLib tests (vtdec_test, vtenc_test, Ffmpeg*Tests, Nv12OffsetTests require external headers/builds).")


if __name__ == "__main__":
    main()
