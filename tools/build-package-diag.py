#!/usr/bin/env python3
"""Build the x86_64 PackageMapDiag kext with pinned, isolated dependencies.

Requires a toolchain meeting config/toolchain.json (tools/toolchain.py; recorded in
toolchain.json), the pinned source trees in build/package-diag-deps, and tools/preflight-package-diag.py.
Never loads or signs the resulting kext.
"""
import argparse
import hashlib
import importlib.util
import pathlib
import plistlib
import shutil
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
DIAG = ROOT / "diagnostics" / "PackageMapDiag"
LILU = ROOT / "build" / "package-diag-deps" / "Lilu"
SDK = ROOT / "build" / "package-diag-deps" / "MacKernelSDK"
DEFAULT_KERNEL = ROOT / "private" / "cpus2-analysis" / "kernel-capture" / "BootKernelExtensions.kc"
LOCKED = {
    ("package-diag-lilu-archive", "Lilu.tar.gz"): "7aac97e65bb61067f14b97a8744f8abfbb761d0345949394c6979fa3ec97ddd9",
    ("package-diag-mksdk-archive", "MacKernelSDK.tar.gz"): "93cfb6658f94b8e71fe2b11cd56d82d94132b9d883d8d8cf7546edde9035402c",
}


def load_toolchain():
    """tools/toolchain.py, the shared kext toolchain profile (Repo R2, #828; R5b, #864)."""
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


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--kernel", type=pathlib.Path, default=DEFAULT_KERNEL,
                        help="preserved exact kernel collection for mandatory preflight")
    parser.add_argument("--developer-dir",
                        help="developer directory, full Xcode or the Command Line Tools (default: xcode-select -p); it must meet config/toolchain.json")
    parser.add_argument("--output", type=pathlib.Path,
                        default=ROOT / "build" / "package-diag-output")
    args = parser.parse_args()
    args.kernel = args.kernel.resolve()
    args.output = args.output.resolve()

    if not args.kernel.is_file():
        parser.error(f"exact kernel file does not exist: {args.kernel}")
    if not (LILU / "Lilu" / "Headers" / "plugin_start.hpp").is_file():
        parser.error(f"pinned Lilu source is missing: {LILU}")
    libkmod = SDK / "Library" / "x86_64" / "libkmod.a"
    if not libkmod.is_file():
        parser.error(f"pinned MacKernelSDK libkmod is missing: {libkmod}")
    for (archive_dir, archive_name), expected in LOCKED.items():
        archive = ROOT / "downloads" / archive_dir / archive_name
        if not archive.is_file() or sha256(archive) != expected:
            parser.error(f"dependency archive missing or hash mismatch: {archive}")
    source = DIAG / "PackageMapDiag.cpp"
    if not source.is_file():
        parser.error(f"plugin source is not available yet: {source}")
    if not (ROOT / "tools" / "preflight-package-diag.py").is_file():
        parser.error("mandatory exact-kernel preflight is not available")
    if args.output.exists():
        parser.error(f"output already exists; choose a new path: {args.output}")

    xcrun = pathlib.Path("/usr/bin/xcrun")
    env, sdkroot, toolchain = load_toolchain().require(parser, args.developer_dir)

    work = args.output.parent / (args.output.name + ".work")
    if work.exists():
        parser.error(f"work directory already exists: {work}")
    work.mkdir(parents=True)
    contract = work / "KernelContract.hpp"
    run([sys.executable, "-I", ROOT / "tools" / "preflight-package-diag.py",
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
    build_inputs = [source, module, pathlib.Path(__file__).resolve(),
                    DIAG / "Info.plist", DIAG / "dependencies.lock",
                    lilu_library, libkmod, contract]
    build_inputs.extend(path for path in DIAG.rglob("*.hpp")
                        if "tests" not in path.relative_to(DIAG).parts)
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
              "-DPRODUCT_NAME=PackageMapDiag", "-DMODULE_VERSION=0.1.0",
              f'-DPMD_BUILD_ID="{build_id}"', "-DCAPSTONE_HAS_OSXKERNEL=1",
              "-I", sdk_headers, "-I", LILU / "Lilu", "-I", lilu_private,
              "-I", contract.parent, "-I", DIAG]
    objects = []
    for input_path in (source, lilu_library, module):
        object_path = build_dir / (input_path.stem + ".o")
        run(common + ["-c", input_path, "-o", object_path], env=env)
        objects.append(object_path)

    bundle = work / "PackageMapDiag.kext"
    contents = bundle / "Contents"
    macos = contents / "MacOS"
    macos.mkdir(parents=True)
    linked = macos / "PackageMapDiag"
    run([str(xcrun), "clang++", "-target", "x86_64-apple-macos11.0", "-arch", "x86_64",
         "-isysroot", sdkroot, "-nostdlib", "-Wl,-kext", "-Wl,-static", "-Wl,-undefined,dynamic_lookup",
         *objects, libkmod, "-o", linked], env=env)
    shutil.copy2(DIAG / "Info.plist", contents / "Info.plist")
    with (contents / "Info.plist").open("rb") as stream:
        info = plistlib.load(stream)
    if info.get("CFBundleIdentifier") != "org.bigsurf.PackageMapDiag" or info.get("CFBundleVersion") != "0.1.0":
        parser.error("Info.plist bundle identity/version does not match build contract")
    run(["/usr/bin/plutil", "-lint", contents / "Info.plist"], env=env)
    run(["/usr/bin/lipo", linked, "-verify_arch", "x86_64"], env=env)
    load_toolchain().record(work, toolchain)
    work.rename(args.output)
    print(f"Built unsigned, unloaded kext: {args.output / 'PackageMapDiag.kext'}")
    print(f"Pinned Lilu headers: {lilu_headers}")
    print(f"Pinned MacKernelSDK headers: {sdk_headers}")
    print(f"Pinned libkmod: {libkmod}")


if __name__ == "__main__":
    main()
