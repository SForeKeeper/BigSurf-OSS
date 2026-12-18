#!/usr/bin/env python3
"""Build the x86_64 BigSurfSched kext, the bigsurf-sched CLI and the bigsurf-schedd daemon (#116).

Uses the pinned Lilu/MacKernelSDK trees in build/package-diag-deps (the same pins
as tools/build-power.py) and a toolchain meeting config/toolchain.json
(tools/toolchain.py; recorded in toolchain.json). The kernel
contract header comes from tools/preflight-sched.py, which first verifies
kexts/BigSurfSched/kernel-profile.json against the captured 25G241 collection.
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
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
KEXT = ROOT / "kexts" / "BigSurfSched"
USER = ROOT / "userspace" / "BigSurfSched"
CLI = USER / "bigsurf-sched.cpp"
DAEMON = USER / "bigsurf-schedd.cpp"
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
    parser.add_argument("--kernel", type=pathlib.Path,
                        default=ROOT / "private/cpus2-analysis/kernel-capture/BootKernelExtensions.kc",
                        help="captured 25G241 BootKernelExtensions.kc for the profile preflight")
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

    toolchain = load_toolchain()
    env, sdkroot, found = toolchain.require(parser, args.developer_dir)

    sources = [KEXT / name for name in ("BigSurfSched.cpp", "Module.cpp", "Probe.hpp", "ProbeABI.hpp", "KernelABI.hpp",
                                        "Policy.hpp", "Snapshot.hpp", "Trace.hpp", "Guard.hpp", "Hook.hpp", "Control.hpp",
                                        "kernel-profile.json", "Info.plist")]
    sources += [ROOT / "kexts" / "BigSurfPower" / "Link.hpp"]
    sources += [CLI, DAEMON, USER / "Rules.hpp", USER / "KextState.hpp", USER / "Activation.hpp", USER / "rules.default.json", USER / "org.bigsurf.schedd.plist",
                ROOT / "tools" / "preflight-sched.py", pathlib.Path(__file__).resolve()]
    digest = hashlib.sha256()
    for path in sources:
        digest.update(str(path.relative_to(ROOT)).encode() + bytes.fromhex(sha256(path)))
    build_id = digest.hexdigest()[:16]

    work = output.parent / (output.name + ".work")
    if work.exists():
        parser.error(f"work directory already exists: {work}")
    objects_dir = work / "objects"
    objects_dir.mkdir(parents=True)
    run([sys.executable, "-I", ROOT / "tools" / "preflight-sched.py", args.kernel, "--header", work / "KernelContract.hpp"], env=env)
    xcrun = "/usr/bin/xcrun"
    common = [xcrun, "clang++", "-target", "x86_64-apple-macos11.0", "-isysroot", sdkroot, "-arch", "x86_64",
              "-std=gnu++14", "-fno-rtti", "-mkernel", "-fapple-kext", "-mno-red-zone", "-mcmodel=kernel",
              "-mno-sse", "-mno-sse2", "-mno-mmx", "-msoft-float", "-fno-vectorize", "-fno-slp-vectorize",
              "-O2", "-gline-tables-only", "-fvisibility=hidden", "-fno-common", "-fno-exceptions",
              "-fno-builtin", "-fno-asynchronous-unwind-tables", "-fno-stack-protector", "-nostdlib",
              "-Wall", "-Wextra", *toolchain.KEXT_FRAME_FLAGS, "-Wno-unused-parameter", "-Wno-deprecated-register", "-Wno-unknown-pragmas",
              "-Wno-unknown-warning-option", "-Wno-vla", "-Wno-stdlibcxx-not-found",
              "-DKERNEL", "-D_KERNEL", "-D__APPLE__", "-D__MACH__",
              "-DPRODUCT_NAME=BigSurfSched", "-DLILU_CUSTOM_IOKIT_INIT", "-DMODULE_VERSION=0.1.0", f'-DBSS_BUILD_ID="{build_id}"',
              "-I", SDK / "Headers", "-I", LILU / "Lilu", "-I", LILU / "Lilu" / "PrivateHeaders", "-I", KEXT, "-I", work]
    objects = []
    for source in (KEXT / "BigSurfSched.cpp", LILU / "Lilu" / "Library" / "plugin_start.cpp", KEXT / "Module.cpp"):
        target = objects_dir / (source.stem + ".o")
        run(common + ["-c", source, "-o", target], env=env)
        objects.append(target)

    contents = work / "BigSurfSched.kext" / "Contents"
    (contents / "MacOS").mkdir(parents=True)
    binary = contents / "MacOS" / "BigSurfSched"
    run([xcrun, "clang++", "-target", "x86_64-apple-macos11.0", "-arch", "x86_64", "-isysroot", sdkroot,
         "-nostdlib", "-Wl,-kext", "-Wl,-static", "-Wl,-undefined,dynamic_lookup", *objects, libkmod,
         "-o", binary], env=env)
    toolchain.check_kext_imports(binary, env)
    shutil.copy2(KEXT / "Info.plist", contents / "Info.plist")
    with (contents / "Info.plist").open("rb") as stream:
        info = plistlib.load(stream)
    if info.get("CFBundleIdentifier") != "org.bigsurf.BigSurfSched" or info.get("CFBundleVersion") != "0.1.0":
        parser.error("Info.plist identity/version does not match the build")
    run(["/usr/bin/plutil", "-lint", contents / "Info.plist"], env=env)
    run(["/usr/bin/lipo", binary, "-verify_arch", "x86_64"], env=env)

    run([xcrun, "clang++", "-target", "x86_64-apple-macos11.0", "-isysroot", sdkroot, "-arch", "x86_64",
         "-std=c++17", "-O2", "-Wall", "-Wextra", "-Werror", "-I", KEXT, CLI, "-o", work / "bigsurf-sched"], env=env)
    run([xcrun, "clang++", "-target", "x86_64-apple-macos11.0", "-isysroot", sdkroot, "-arch", "x86_64",
         "-std=c++17", "-O2", "-Wall", "-Wextra", "-Werror", "-I", KEXT, "-I", USER, DAEMON,
         "-framework", "CoreFoundation", "-framework", "IOKit", "-framework", "Security", "-framework", "Foundation",
         "-o", work / "bigsurf-schedd"], env=env)
    run(["/usr/bin/plutil", "-lint", USER / "org.bigsurf.schedd.plist"], env=env)
    for name in ("rules.default.json", "org.bigsurf.schedd.plist"):
        shutil.copy2(USER / name, work / name)
    (work / "build-id.txt").write_text(build_id + "\n")
    toolchain.record(work, found)
    work.rename(output)
    print(f"Built unsigned, unloaded kext: {output / 'BigSurfSched.kext'} (build {build_id})")
    print(f"Built CLI and daemon (not executed): {output / 'bigsurf-sched'}, {output / 'bigsurf-schedd'}")


if __name__ == "__main__":
    main()
