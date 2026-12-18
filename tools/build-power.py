#!/usr/bin/env python3
"""Build the x86_64 BigSurfPower kext with pinned, isolated dependencies.

Requires a toolchain meeting config/toolchain.json (tools/toolchain.py; recorded in
toolchain.json), the pinned source trees in build/package-diag-deps, and tools/preflight-power.py.
Never loads or signs the resulting kext.
"""
import argparse
import hashlib
import importlib.util
import os
import pathlib
import plistlib
import re
import shutil
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
DIAG = ROOT / "kexts" / "BigSurfPower"
LILU = ROOT / "build" / "package-diag-deps" / "Lilu"
SDK = ROOT / "build" / "package-diag-deps" / "MacKernelSDK"
# VirtualSMC 1.3.8 (the version in the boot kits): only VirtualSMCSDK/ headers, extracted from the
# pinned archive; BigSurfPower imports no VirtualSMC symbol (checked after linking).
VSMC = ROOT / "build" / "package-diag-deps" / "VirtualSMC"
DEFAULT_KERNEL = ROOT / "private" / "cpus2-analysis" / "kernel-capture" / "BootKernelExtensions.kc"
LOCKED = {
    ("package-diag-lilu-archive", "Lilu.tar.gz"): "7aac97e65bb61067f14b97a8744f8abfbb761d0345949394c6979fa3ec97ddd9",
    ("package-diag-mksdk-archive", "MacKernelSDK.tar.gz"): "93cfb6658f94b8e71fe2b11cd56d82d94132b9d883d8d8cf7546edde9035402c",
    ("package-diag-virtualsmc-archive", "VirtualSMC.tar.gz"): "791a6221bdb8c2c8a0af3d8998d3fe6285277328357f7c7739f30350b901302e",
}


def load_toolchain():
    """tools/toolchain.py, the shared kext toolchain profile (Repo R2, #828)."""
    spec = importlib.util.spec_from_file_location("bigsurf_toolchain", ROOT / "tools" / "toolchain.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def sha256(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def run(command, *, env=None):
    print("+", " ".join(map(str, command)))
    subprocess.run(list(map(str, command)), check=True, env=env)


# The runtime standby's control path (BigSurfPower.cpp, Standby.hpp, StandbyB2.hpp) runs on the 16 KiB kernel
# stack of the thread that writes kern.bigsurf_power.standby_control. XNU's sysctl frames lie above it; below it
# run BigSurfXe's display commit, entered through callPlatformFunction, and the IOKit service lookups of the
# boundary sample. Its snapshot is 2.6 KiB and its report 7 KiB, so one of them as a local or a temporary in a
# path function takes a large share of that stack: with three such frames the path used 14.9 KiB and the
# sample's lookup overflowed the stack (double fault, 25G241).
# The check is on the sum of every path function's frame, an upper bound for any call chain among them whatever
# the compiler inlines. The functions are picked by name from clang's -fstack-usage listing.
# package_idle runs on a separate sysctl thread. Charge the shared readers/formatter
# to both budgets and keep the two disjoint entry paths out of each other's total.
SHARED_STACK = r"readPackageCounters|readPmcLtr|captureLtr|appendStandby\(|Transport::read\(|pmcRead\("
STACK_PATHS = {
    "standby": re.compile(r"standby|B2Seams|firstService|" + SHARED_STACK, re.IGNORECASE),
    "package idle": re.compile(r"packageIdleSysctl|packageIdleText|" + SHARED_STACK, re.IGNORECASE),
}
STANDBY_STACK_LIMIT = 4096  # bytes


def stack_usage(listing, env):
    """Group compiler-emitted frames by independently bounded entry path.

    A line is `file:line:mangled-name<TAB>bytes<TAB>static|dynamic`; a dynamic frame has no bound and is an error.
    """
    rows = [line.rsplit("\t", 2) for line in listing.read_text().splitlines() if line.strip()]
    mangled = [where.rsplit(":", 1)[1] for where, _, _ in rows]
    names = subprocess.run(["/usr/bin/xcrun", "c++filt"], input="\n".join(mangled) + "\n", text=True,
                           check=True, capture_output=True, env=env).stdout.splitlines()
    if len(names) != len(rows):
        raise SystemExit(f"c++filt returned {len(names)} names for {len(rows)} functions in {listing}")
    frames = {path: [] for path in STACK_PATHS}
    for name, (_, size, kind) in zip(names, rows):
        for path, pattern in STACK_PATHS.items():
            if pattern.search(name):
                if kind != "static":
                    raise SystemExit(f"{path} function has an unbounded stack frame: {name}")
                frames[path].append((int(size), name))
    return frames


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--kernel", type=pathlib.Path, default=DEFAULT_KERNEL,
                        help="preserved exact kernel collection for mandatory preflight")
    parser.add_argument("--kdk-dwarf", type=pathlib.Path,
                        default=ROOT / "build/kdk-25G241-expanded/KDK.pkg/Payload/System/Library/Kernels/kernel.dSYM/Contents/Resources/DWARF/kernel",
                        help="matching RELEASE x86_64 KDK DWARF; mandatory ABI verification")
    parser.add_argument("--developer-dir",
                        help="developer directory, full Xcode or the Command Line Tools (default: xcode-select -p); it must meet config/toolchain.json")
    parser.add_argument("--sdk", default="macosx",
                        help="xcrun SDK name (default: macosx; use macosx26.5 for the macOS 26 floor)")
    parser.add_argument("--output", type=pathlib.Path,
                        default=ROOT / "build" / "power-output")
    args = parser.parse_args()
    args.kernel = args.kernel.resolve()
    args.output = args.output.resolve()

    if not args.kernel.is_file():
        parser.error(f"exact kernel file does not exist: {args.kernel}")
    if not (LILU / "Lilu" / "Headers" / "plugin_start.hpp").is_file():
        parser.error(f"pinned Lilu source is missing: {LILU}")
    if not (VSMC / "VirtualSMCSDK" / "kern_vsmcapi.hpp").is_file():
        parser.error(f"pinned VirtualSMC SDK is missing: {VSMC}")
    libkmod = SDK / "Library" / "x86_64" / "libkmod.a"
    if not libkmod.is_file():
        parser.error(f"pinned MacKernelSDK libkmod is missing: {libkmod}")
    for (archive_dir, archive_name), expected in LOCKED.items():
        archive = ROOT / "downloads" / archive_dir / archive_name
        if not archive.is_file() or sha256(archive) != expected:
            parser.error(f"dependency archive missing or hash mismatch: {archive}")
    source = DIAG / "BigSurfPower.cpp"
    if not source.is_file():
        parser.error(f"plugin source is not available yet: {source}")
    if not (ROOT / "tools" / "preflight-power.py").is_file():
        parser.error("mandatory exact-kernel preflight is not available")
    if args.output.exists():
        parser.error(f"output already exists; choose a new path: {args.output}")

    xcrun = pathlib.Path("/usr/bin/xcrun")
    env, sdkroot, toolchain = load_toolchain().require(parser, args.developer_dir, sdk=args.sdk)

    work = args.output.parent / (args.output.name + ".work")
    if work.exists():
        parser.error(f"work directory already exists: {work}")
    work.mkdir(parents=True)
    run([sys.executable, "-I", ROOT / "tools/verify-power-kdk.py",
         "--kernel", args.kernel, "--dwarf", args.kdk_dwarf,
         "--output", work / "kdk-abi.json"], env=env)
    contract = work / "KernelContract.hpp"
    run([sys.executable, "-I", ROOT / "tools" / "preflight-power.py",
         args.kernel, "--header", contract], env=env)
    if not contract.is_file():
        parser.error("preflight passed without producing KernelContract.hpp")

    executable = xcrun
    sdk_headers = SDK / "Headers"
    lilu_headers = LILU / "Lilu" / "Headers"
    lilu_private = LILU / "Lilu" / "PrivateHeaders"
    lilu_library = LILU / "Lilu" / "Library" / "plugin_start.cpp"
    build_dir = work / "objects"
    build_dir.mkdir()
    module = DIAG / "Module.cpp"
    rtc = DIAG / "RTCWake.cpp"   # #944 H1.3a RTC wake readout service
    trace = DIAG / "ResumeTrace.cpp"   # #965 H1.3b resume trace service
    s0ix = DIAG / "S0ixPlatform.cpp"
    pci = DIAG / "UnboundPci.cpp"
    pmt = DIAG / "PmtRequirements.cpp"
    build_inputs = [source, module, rtc, trace, s0ix, pci, pmt, ROOT / "tools/bigsurf-pin.cpp", pathlib.Path(__file__).resolve(),
                    DIAG / "Info.plist", DIAG / "dependencies.lock",
                    ROOT / "tools/verify-power-kdk.py", ROOT / "tools/preflight-power.py",
                    lilu_library, libkmod, contract]
    build_inputs.extend(path for path in DIAG.rglob("*.hpp")
                        if "tests" not in path.relative_to(DIAG).parts)
    build_inputs.extend((VSMC / "VirtualSMCSDK").iterdir())
    profile = DIAG / "kernel-profile.json"
    if profile.is_file():
        build_inputs.append(profile)
    build_digest = hashlib.sha256()
    for input_path in sorted(set(build_inputs)):
        if input_path.is_file():
            logical_name = "KernelContract.hpp" if input_path == contract else str(input_path.relative_to(ROOT))
            build_digest.update(logical_name.encode("utf-8"))
            build_digest.update(bytes.fromhex(sha256(input_path)))
    build_id = build_digest.hexdigest()[:16]
    common = [str(executable), "clang++", "-target", "x86_64-apple-macos11.0",
              "-isysroot", sdkroot, "-arch", "x86_64", "-std=gnu++14", "-fno-rtti",
              "-mkernel", "-fapple-kext", "-mno-red-zone", "-mcmodel=kernel",
              "-mno-sse", "-mno-sse2", "-mno-mmx", "-msoft-float",
              "-fno-vectorize", "-fno-slp-vectorize", "-O2", "-gline-tables-only",
              "-fvisibility=hidden", "-fno-common",
              "-fno-exceptions", "-fno-builtin", "-fno-asynchronous-unwind-tables",
              "-fno-stack-protector", "-nostdlib", "-Wall", "-Wextra",
              "-Wno-unused-parameter", "-Wno-deprecated-register", "-Wno-unknown-pragmas",
              "-Wno-unknown-warning-option", "-Wno-vla", "-Wno-stdlibcxx-not-found",
              "-DKERNEL", "-D_KERNEL", "-D__APPLE__", "-D__MACH__",
              "-DPRODUCT_NAME=BigSurfPower", "-DMODULE_VERSION=0.1.0",
              f'-DBSP_BUILD_ID="{build_id}"', "-DCAPSTONE_HAS_OSXKERNEL=1",
              "-I", sdk_headers, "-I", LILU / "Lilu", "-I", lilu_private, "-I", VSMC,
              "-I", contract.parent, "-I", DIAG]
    objects = []
    for input_path in (source, rtc, trace, s0ix, pci, pmt, lilu_library, module):
        object_path = build_dir / (input_path.stem + ".o")
        # -fstack-usage writes the frame listing next to the object, as <stem>.su.
        usage = ["-fstack-usage"] if input_path == source else []
        run(common + usage + ["-c", input_path, "-o", object_path], env=env)
        objects.append(object_path)
    for path, frames in stack_usage(build_dir / (source.stem + ".su"), env).items():
        stack_bytes = sum(size for size, _ in frames)
        for size, name in sorted(frames, reverse=True)[:4]:
            print(f"{path} stack frame: {size} {name}")
        print(f"{path} stack: {stack_bytes} bytes in {len(frames)} functions (limit {STANDBY_STACK_LIMIT})")
        if not frames or stack_bytes > STANDBY_STACK_LIMIT:
            parser.error(f"{path} frames total {stack_bytes} bytes, limit {STANDBY_STACK_LIMIT}")

    bundle = work / "BigSurfPower.kext"
    contents = bundle / "Contents"
    macos = contents / "MacOS"
    macos.mkdir(parents=True)
    linked = macos / "BigSurfPower"
    run([str(xcrun), "clang++", "-target", "x86_64-apple-macos11.0", "-arch", "x86_64",
         "-isysroot", sdkroot, "-nostdlib", "-Wl,-kext", "-Wl,-static", "-Wl,-undefined,dynamic_lookup",
         *objects, libkmod, "-o", linked], env=env)
    undefined = subprocess.check_output([str(xcrun), "nm", "-u", str(linked)], text=True, env=env).split()
    if any("VirtualSMC" in name for name in undefined):
        parser.error("BigSurfPower imports VirtualSMC symbols; it must load without VirtualSMC")
    shutil.copy2(DIAG / "Info.plist", contents / "Info.plist")
    with (contents / "Info.plist").open("rb") as stream:
        info = plistlib.load(stream)
    if info.get("CFBundleIdentifier") != "org.bigsurf.BigSurfPower" or info.get("CFBundleVersion") != "0.1.0":
        parser.error("Info.plist bundle identity/version does not match build contract")
    run(["/usr/bin/plutil", "-lint", contents / "Info.plist"], env=env)
    run(["/usr/bin/lipo", linked, "-verify_arch", "x86_64"], env=env)
    run([str(xcrun), "clang++", "-target", "x86_64-apple-macos11.0", "-arch", "x86_64",
         "-isysroot", sdkroot, "-std=c++14", "-O2", "-Wall", "-Wextra",
         ROOT / "tools/bigsurf-pin.cpp", "-o", work / "bigsurf-pin"], env=env)
    load_toolchain().record(work, toolchain)
    work.rename(args.output)
    print(f"Built unsigned, unloaded kext: {args.output / 'BigSurfPower.kext'}")
    print(f"Built user CLI (not executed): {args.output / 'bigsurf-pin'}")
    print(f"Pinned Lilu headers: {lilu_headers}")
    print(f"Pinned MacKernelSDK headers: {sdk_headers}")
    print(f"Pinned VirtualSMC SDK headers: {VSMC / 'VirtualSMCSDK'}")
    print(f"Pinned libkmod: {libkmod}")


if __name__ == "__main__":
    main()
