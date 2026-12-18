#!/usr/bin/env python3
"""Build the x86_64 BigSurfThunderbolt kext (#966).

The driver of Lunar Lake's Thunderbolt NHI that asks the controller's firmware
connection manager to build its tunnels when the boot firmware built none (see
kexts/BigSurfThunderbolt). Uses the pinned MacKernelSDK tree in
build/package-diag-deps (same pin as tools/build-btskip.py) and a toolchain
meeting config/toolchain.json (tools/toolchain.py; recorded in toolchain.json).
Never loads, signs or installs anything. Run with python3 -I.
"""
import argparse
import hashlib
import importlib.util
import os
import pathlib
import plistlib
import shutil
import subprocess

ROOT = pathlib.Path(__file__).resolve().parent.parent
KEXT = ROOT / "kexts" / "BigSurfThunderbolt"
SDK = ROOT / "build" / "package-diag-deps" / "MacKernelSDK"
LOCKED = {
    ("package-diag-mksdk-archive", "MacKernelSDK.tar.gz"): "93cfb6658f94b8e71fe2b11cd56d82d94132b9d883d8d8cf7546edde9035402c",
}


def load_toolchain():
    """tools/toolchain.py, the shared kext toolchain profile (Repo R2, #828)."""
    spec = importlib.util.spec_from_file_location("bigsurf_toolchain", ROOT / "tools" / "toolchain.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def sha256(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def run(command, *, env):
    print("+", " ".join(map(str, command)))
    subprocess.run(list(map(str, command)), check=True, env=env)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--developer-dir",
                        help="developer directory, full Xcode or the Command Line Tools (default: xcode-select -p); it must meet config/toolchain.json")
    parser.add_argument("--output", type=pathlib.Path, required=True, help="new output directory")
    args = parser.parse_args()
    output = args.output.resolve()
    if output.exists():
        parser.error(f"output already exists: {output}")
    libkmod = SDK / "Library" / "x86_64" / "libkmod.a"
    if not (SDK / "Headers" / "IOKit" / "pci" / "IOPCIDevice.h").is_file() or not libkmod.is_file():
        parser.error("the pinned MacKernelSDK tree is missing in build/package-diag-deps")
    for (folder, name), expected in LOCKED.items():
        archive = ROOT / "downloads" / folder / name
        if not archive.is_file() or sha256(archive) != expected:
            parser.error(f"dependency archive missing or hash mismatch: {archive}")

    toolchain = load_toolchain()
    env, sdkroot, found = toolchain.require(parser, args.developer_dir)

    sources = [KEXT / "BigSurfThunderbolt.cpp", KEXT / "ConnectTopology.hpp", KEXT / "AmlField.hpp", KEXT / "Module.cpp",
               KEXT / "FirmwareCm.hpp", KEXT / "FirmwareCmAcpi.hpp", KEXT / "FirmwareCmTrial.hpp", KEXT / "Info.plist",
               ROOT / "kexts" / "BigSurfPower" / "StandbyPeer.hpp",  # the standby edge BigSurfPower calls with
               pathlib.Path(__file__).resolve()]
    # Native CM operations compile into the service translation unit. The
    # device build ID identifies the code that programmed the tunnel.
    sources.extend(sorted(KEXT.glob("Native*.hpp")))
    sources.extend(sorted(KEXT.glob("Native*.inc")))
    sources.extend(sorted((KEXT / "wire").glob("*.h")))
    digest = hashlib.sha256()
    for path in sources:
        digest.update(str(path.relative_to(ROOT)).encode() + bytes.fromhex(sha256(path)))
    build_id = digest.hexdigest()[:16]

    work = output.parent / (output.name + ".work")
    if work.exists():
        parser.error(f"work directory already exists: {work}")
    objects_dir = work / "objects"
    objects_dir.mkdir(parents=True)
    xcrun = "/usr/bin/xcrun"
    common = [xcrun, "clang++", "-target", "x86_64-apple-macos11.0", "-isysroot", sdkroot, "-arch", "x86_64",
              "-std=gnu++14", "-fno-rtti", "-mkernel", "-fapple-kext", "-mno-red-zone", "-mcmodel=kernel",
              "-mno-sse", "-mno-sse2", "-mno-mmx", "-msoft-float", "-fno-vectorize", "-fno-slp-vectorize",
              "-O2", "-gline-tables-only", "-fvisibility=hidden", "-fno-common", "-fno-exceptions",
              "-fno-builtin", "-fno-asynchronous-unwind-tables", "-fno-stack-protector", "-nostdlib",
              "-Wall", "-Wextra", *toolchain.KEXT_FRAME_FLAGS, "-Wno-unused-parameter", "-Wno-deprecated-register", "-Wno-unknown-pragmas",
              "-Wno-unknown-warning-option", "-Wno-vla", "-Wno-stdlibcxx-not-found",
              "-DKERNEL", "-D_KERNEL", "-D__APPLE__", "-D__MACH__",
              "-DPRODUCT_NAME=BigSurfThunderbolt", "-DMODULE_VERSION=0.1.0",
              "-I", SDK / "Headers", "-I", KEXT]
    objects = []
    for source in (KEXT / "BigSurfThunderbolt.cpp", KEXT / "Module.cpp"):
        target = objects_dir / (source.stem + ".o")
        run(common + ["-c", source, "-o", target], env=env)
        objects.append(target)

    contents = work / "BigSurfThunderbolt.kext" / "Contents"
    (contents / "MacOS").mkdir(parents=True)
    binary = contents / "MacOS" / "BigSurfThunderbolt"
    run([xcrun, "clang++", "-target", "x86_64-apple-macos11.0", "-arch", "x86_64", "-isysroot", sdkroot,
         "-nostdlib", "-Wl,-kext", "-Wl,-static", "-Wl,-undefined,dynamic_lookup", *objects, libkmod,
         "-o", binary], env=env)
    toolchain.check_kext_imports(binary, env)
    shutil.copy2(KEXT / "Info.plist", contents / "Info.plist")
    with (contents / "Info.plist").open("rb") as stream:
        info = plistlib.load(stream)
    if info.get("CFBundleIdentifier") != "org.bigsurf.BigSurfThunderbolt" or info.get("CFBundleVersion") != "0.1.0":
        parser.error("Info.plist identity/version does not match the build")
    run(["/usr/bin/plutil", "-lint", contents / "Info.plist"], env=env)
    run(["/usr/bin/lipo", binary, "-verify_arch", "x86_64"], env=env)

    (work / "build-id.txt").write_text(build_id + "\n")
    toolchain.record(work, found)
    work.rename(output)
    print(f"Built unsigned, unloaded kext: {output / 'BigSurfThunderbolt.kext'} (build {build_id})")


if __name__ == "__main__":
    main()
