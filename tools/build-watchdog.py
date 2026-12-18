#!/usr/bin/env python3
"""Build the x86_64 BigSurfWatchdog kext and the bigsurf-heartbeat daemon (#113; #728 capture collection).

Uses the pinned Lilu/MacKernelSDK trees in build/package-diag-deps (the same pins
as tools/build-power.py) and a toolchain meeting config/toolchain.json
(tools/toolchain.py; recorded in toolchain.json). Never loads, signs or installs anything. Run with python3 -I.
"""
import argparse
import hashlib
import importlib.util
import os
import pathlib
import plistlib
import shutil
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
KEXT = ROOT / "kexts" / "BigSurfWatchdog"
DAEMON = ROOT / "userspace" / "BigSurfWatchdog"
LILU = ROOT / "build" / "package-diag-deps" / "Lilu"
SDK = ROOT / "build" / "package-diag-deps" / "MacKernelSDK"
LOCKED = {
    ("package-diag-lilu-archive", "Lilu.tar.gz"): "7aac97e65bb61067f14b97a8744f8abfbb761d0345949394c6979fa3ec97ddd9",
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
    if not (LILU / "Lilu" / "Headers" / "plugin_start.hpp").is_file() or not libkmod.is_file():
        parser.error("pinned Lilu/MacKernelSDK trees are missing in build/package-diag-deps")
    for (folder, name), expected in LOCKED.items():
        archive = ROOT / "downloads" / folder / name
        if not archive.is_file() or sha256(archive) != expected:
            parser.error(f"dependency archive missing or hash mismatch: {archive}")

    env, sdkroot, toolchain = load_toolchain().require(parser, args.developer_dir)

    sources = [KEXT / "BigSurfWatchdog.cpp", KEXT / "Module.cpp", KEXT / "Watchdog.hpp", KEXT / "PvProbe.hpp", KEXT / "VmOwner.hpp", KEXT / "EfiMap.hpp", KEXT / "Info.plist",
               ROOT / "kexts" / "BigSurfPower" / "Link.hpp",
               DAEMON / "bigsurf-heartbeat.c", DAEMON / "tdr_spool.h",
               DAEMON / "org.bigsurf.heartbeat.plist", pathlib.Path(__file__).resolve()]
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
              "-Wall", "-Wextra", "-Wno-unused-parameter", "-Wno-deprecated-register", "-Wno-unknown-pragmas",
              "-Wno-unknown-warning-option", "-Wno-vla", "-Wno-stdlibcxx-not-found",
              "-DKERNEL", "-D_KERNEL", "-D__APPLE__", "-D__MACH__",
              "-DPRODUCT_NAME=BigSurfWatchdog", "-DLILU_CUSTOM_IOKIT_INIT", "-DMODULE_VERSION=0.1.0", f'-DBSW_BUILD_ID="{build_id}"',
              "-I", SDK / "Headers", "-I", LILU / "Lilu", "-I", LILU / "Lilu" / "PrivateHeaders", "-I", KEXT,
              "-I", ROOT / "kexts" / "BigSurfPower"]
    objects = []
    for source in (KEXT / "BigSurfWatchdog.cpp", LILU / "Lilu" / "Library" / "plugin_start.cpp", KEXT / "Module.cpp"):
        target = objects_dir / (source.stem + ".o")
        run(common + ["-c", source, "-o", target], env=env)
        objects.append(target)

    contents = work / "BigSurfWatchdog.kext" / "Contents"
    (contents / "MacOS").mkdir(parents=True)
    binary = contents / "MacOS" / "BigSurfWatchdog"
    run([xcrun, "clang++", "-target", "x86_64-apple-macos11.0", "-arch", "x86_64", "-isysroot", sdkroot,
         "-nostdlib", "-Wl,-kext", "-Wl,-static", "-Wl,-undefined,dynamic_lookup", *objects, libkmod,
         "-o", binary], env=env)
    shutil.copy2(KEXT / "Info.plist", contents / "Info.plist")
    with (contents / "Info.plist").open("rb") as stream:
        info = plistlib.load(stream)
    if info.get("CFBundleIdentifier") != "org.bigsurf.BigSurfWatchdog" or info.get("CFBundleVersion") != "0.1.0":
        parser.error("Info.plist identity/version does not match the build")
    run(["/usr/bin/plutil", "-lint", contents / "Info.plist"], env=env)
    run(["/usr/bin/lipo", binary, "-verify_arch", "x86_64"], env=env)

    daemon = work / "bigsurf-heartbeat"
    run([xcrun, "clang", "-target", "x86_64-apple-macos11.0", "-isysroot", sdkroot, "-arch", "x86_64",
         "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", DAEMON / "bigsurf-heartbeat.c", "-o", daemon], env=env)
    shutil.copy2(DAEMON / "org.bigsurf.heartbeat.plist", work / "org.bigsurf.heartbeat.plist")
    run(["/usr/bin/plutil", "-lint", work / "org.bigsurf.heartbeat.plist"], env=env)
    (work / "build-id.txt").write_text(build_id + "\n")
    load_toolchain().record(work, toolchain)
    work.rename(output)
    print(f"Built unsigned, unloaded kext: {output / 'BigSurfWatchdog.kext'} (build {build_id})")
    print(f"Built daemon (not executed): {output / 'bigsurf-heartbeat'}")


if __name__ == "__main__":
    main()
