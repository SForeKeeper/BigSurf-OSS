#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Verify BigSurfMetal source digests and run host unit tests on macOS."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
METAL = ROOT / "userspace/BigSurfMetal"
TESTS = METAL / "tests"
PLUGIN = METAL / "plugin"

SANITIZERS = (
    "-g",
    "-O1",
    "-fsanitize=address,undefined",
    "-fno-sanitize-recover=all",
    "-fno-omit-frame-pointer",
)
STRICT_WARNINGS = ("-Wall", "-Wextra", "-Werror")

# Standalone host-runnable C unit tests under userspace/BigSurfMetal/tests/.
# Tuple fields: (source_name, extra_compiler_flags).
C_SUITES = (
    ("BootArgsTests.c", ("-std=gnu17", "-fblocks", "-pthread", *STRICT_WARNINGS)),
    ("FbCacheTests.c", ("-std=gnu17", *STRICT_WARNINGS)),
    ("FencePoolTests.c", ("-std=gnu17", "-pthread", *STRICT_WARNINGS)),
    ("FinishRuleTests.c", ("-std=gnu17", *STRICT_WARNINGS)),
    ("FramePacingTests.c", ("-std=gnu17", *STRICT_WARNINGS)),
    ("GlNativeTests.c", ("-std=gnu17", *STRICT_WARNINGS)),
    ("GpuLinesPoolTests.c", ("-std=gnu17", *STRICT_WARNINGS)),
    ("LiveChannelTests.c", ("-std=gnu17", *STRICT_WARNINGS)),
    ("MemModelTests.c", ("-std=gnu17", *STRICT_WARNINGS)),
    ("NullMaskTests.c", ("-std=gnu17", *STRICT_WARNINGS)),
    ("OptTests.c", ("-std=gnu17", *STRICT_WARNINGS)),
    ("PrecompileTests.c", ("-std=c11", "-pthread", *STRICT_WARNINGS)),
    ("PtNamesTests.c", ("-std=gnu17", *STRICT_WARNINGS)),
    ("RouteFailTests.c", ("-std=gnu17", *STRICT_WARNINGS)),
    ("RouteOverrideTests.c", ("-std=gnu17", *STRICT_WARNINGS)),
    ("RouteStatsTests.c", ("-std=gnu17", *STRICT_WARNINGS)),
    ("SampleSetTests.c", ("-std=gnu17", *STRICT_WARNINGS)),
    ("ShaderRouteTests.c", ("-std=gnu17", "-fblocks", *STRICT_WARNINGS)),
    ("TdrCrumbTests.c", ("-std=gnu11", *STRICT_WARNINGS)),
    ("TexUploadTests.c", ("-std=gnu17", *STRICT_WARNINGS)),
    ("TiledCopyTests.c", ("-std=gnu17", "-pthread", *STRICT_WARNINGS)),
    ("TouchTests.c", ("-std=gnu17", *STRICT_WARNINGS)),
    ("VtDecTests.c", ("-std=gnu17", *STRICT_WARNINGS)),
    ("VtEncTests.c", ("-std=gnu17", *STRICT_WARNINGS)),
    ("VtStubTests.c", ("-std=gnu17", *STRICT_WARNINGS)),
)

# Standalone host-runnable C++17 unit tests under userspace/BigSurfMetal/tests/.
# TexParkTests.cpp includes nvmtl_tex_park.h, which uses C99 compound literals with
# designated initializers; omit -Werror there to match its host build command.
CPP_SUITES = (
    ("BindingMaskTests.cpp", STRICT_WARNINGS),
    ("CapturePolicyTests.cpp", STRICT_WARNINGS),
    ("DescRecycleTests.cpp", STRICT_WARNINGS),
    ("DynStateTests.cpp", STRICT_WARNINGS),
    ("EarlyTests.cpp", STRICT_WARNINGS),
    ("FrameLedgerTests.cpp", STRICT_WARNINGS),
    ("KeySetTests.cpp", STRICT_WARNINGS),
    ("LinkKeyTests.cpp", STRICT_WARNINGS),
    ("Lk1Tests.cpp", STRICT_WARNINGS),
    ("Lk2Tests.cpp", STRICT_WARNINGS),
    ("RecoverTests.cpp", STRICT_WARNINGS),
    ("ResKeepTests.cpp", STRICT_WARNINGS),
    ("SamplerKeyTests.cpp", STRICT_WARNINGS),
    ("SetReuseTests.cpp", STRICT_WARNINGS),
    ("SubmitOrderTests.cpp", STRICT_WARNINGS),
    ("SurfaceKeepTests.cpp", STRICT_WARNINGS),
    ("TexParkTests.cpp", ("-Wall", "-Wextra")),
    ("TraceGateTests.cpp", STRICT_WARNINGS),
)

OBJC_SUITES = (
    ("AirMemoTests.m", ("-fobjc-arc", "-fblocks", *STRICT_WARNINGS, "-framework", "Foundation")),
    ("ExecReclaimTests.m", ("-fobjc-arc", "-fblocks", *STRICT_WARNINGS, "-framework", "Foundation")),
)


def verify_sources():
    """Verify every SHA-256 digest recorded in userspace/BigSurfMetal/sources.json."""
    manifest = json.loads((METAL / "sources.json").read_text())
    files = manifest.get("files")
    if not isinstance(files, dict) or not files:
        raise SystemExit("userspace/BigSurfMetal/sources.json has no file digests")
    for rel, expected in files.items():
        target = METAL / rel
        if not target.is_file() or target.is_symlink():
            raise SystemExit(f"Missing or invalid manifest target: {rel}")
        actual = hashlib.sha256(target.read_bytes()).hexdigest()
        if actual != expected:
            raise SystemExit(f"SHA-256 mismatch for {rel}: expected {expected}, got {actual}")
    print(f"Verified {len(files)} SHA-256 digests in sources.json", flush=True)


def sanitized_env(tmpdir):
    """Return a clean test environment with ASan/UBSan halt-on-error enabled."""
    env = os.environ.copy()
    env["TMPDIR"] = str(tmpdir)
    for key in ("ASAN_OPTIONS", "UBSAN_OPTIONS"):
        env[key] = ":".join(filter(None, (env.get(key), "halt_on_error=1")))
    return env


def build_binary(tmp, env, name, compiler, flags, source):
    """Compile one test source with sanitizers and return the binary path."""
    binary = tmp / name
    print(f"[{name}]", flush=True)
    subprocess.run(
        [compiler, *flags, *SANITIZERS, str(source), "-o", str(binary)],
        cwd=METAL,
        check=True,
        env=env,
    )
    return binary


def run_precompile_extra(binary, tmp, env):
    """Exercise PrecompileTests argument and Seatbelt sandbox modes."""
    work = (tmp / "precompile-work").resolve()
    work.mkdir()
    subprocess.run([str(binary), str(work)], cwd=tmp, check=True, env=env)

    # Nesting sandbox-exec fails when the test runner itself executes inside Seatbelt.
    probe = subprocess.run(
        ["/usr/bin/sandbox-exec", "-p", "(version 1)(allow default)", "/usr/bin/true"],
        capture_output=True,
        text=True,
    )
    if probe.returncode != 0:
        print("Skipped PrecompileTests sandbox-exec cases (outer sandbox forbids nesting)", flush=True)
        return

    boxed = (tmp / "precompile-boxed").resolve()
    boxed.mkdir()
    (boxed / "store-spool").mkdir()
    (boxed / "alt-spool").mkdir()
    profile_boxed = f'(version 1)(allow default)(deny file-write-create (subpath "{boxed / "store-spool"}"))'
    subprocess.run(
        ["/usr/bin/sandbox-exec", "-p", profile_boxed, str(binary), str(boxed), "sandboxed"],
        cwd=tmp,
        check=True,
        env=env,
    )

    both = (tmp / "precompile-both").resolve()
    both.mkdir()
    for folder in ("store-spool", "alt-spool", "own-spool", "own-refused"):
        (both / folder).mkdir()
    denies = "".join(
        f'(deny file-write-create (subpath "{both / folder}"))'
        for folder in ("store-spool", "alt-spool", "own-refused")
    )
    subprocess.run(
        ["/usr/bin/sandbox-exec", "-p", f"(version 1)(allow default){denies}", str(binary), str(both), "sandboxed-both"],
        cwd=tmp,
        check=True,
        env=env,
    )


def run_nocopy_deallocator(tmp, env):
    """Splice production NoCopy buffer methods into NoCopyDeallocatorTests.m and run it."""
    contract = (PLUGIN / "NVMTLDevice_contract.m").read_text()
    constructor = contract[contract.index("- (id)newBufferWithBytesNoCopy:") : contract.index("\n- (id)newBufferWithDescriptor:")]

    objects = (PLUGIN / "NVMTLObjects.m").read_text()
    standin_start = objects.index("- (instancetype)initStandinWithDevice:(id)device bytesNoCopy:")
    standin_method = objects[standin_start : objects.index("\n- (NSUInteger)allocatedSize", standin_start)]
    purge_start = objects.index("- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)s {")
    purge_method = objects[purge_start : objects.index("\n- (void)addDebugMarker:", purge_start)]
    dealloc_start = objects.index("- (void)dealloc {", standin_start)
    dealloc = objects[dealloc_start : objects.index("\n- (MTLStorageMode)storageMode", dealloc_start)]
    body_start = objects.index("- (MTLStorageMode)storageMode {", dealloc_start)
    buffer_methods = objects[body_start : objects.index("\n- (NSString *)label", body_start)]
    sync_start = objects.index("static void nvmtl_buffer_sync_in(BigSurfMTLBuffer *b)\n{")
    sync_funcs = objects[sync_start : objects.index("\n\n// Apple's Metal Performance HUD", sync_start)]

    evsync = (PLUGIN / "NVMTLEventSync.m").read_text()
    copies_start = evsync.index("static NSArray<BigSurfMTLBuffer *> *nvmtl_submission_copies(")
    submission_copies = evsync[copies_start : evsync.index("\n// The resources of a part going early", copies_start)]

    header = (PLUGIN / "NVMTLObjects.h").read_text()
    ivars = re.search(r"@interface BigSurfMTLBuffer : NSObject <MTLBuffer> (\{.*?\}) @end", header, re.S).group(1)
    extensions = "\n".join(re.findall(r"@interface BigSurfMTLBuffer \(\).*?@end", header, re.S))
    settle = header[header.index("#include <sched.h>") : header.index("\n@interface BigSurfMTLTexture")]
    purge_helper = header[
        header.index("static inline MTLPurgeableState nvmtl_purge(") : header.index("\nstatic inline kern_return_t nvmtl_owner_check")
    ]

    fixture = (TESTS / "NoCopyDeallocatorTests.m").read_text()
    replacements = (
        ("BUFFER_IVARS", ivars),
        ("BUFFER_EXTENSIONS", extensions),
        ("HEADER_HELPERS", settle + "\n" + purge_helper),
        ("SYNC_FUNCTIONS", sync_funcs),
        ("SUBMISSION_COPIES", submission_copies),
        ("STANDIN_METHOD", standin_method),
        ("PURGE_METHOD", purge_method),
        ("DEALLOC", dealloc),
        ("BUFFER_METHODS", buffer_methods),
        ("CONSTRUCTOR", constructor),
    )
    for marker, production in replacements:
        token = "// " + marker
        if token not in fixture:
            raise SystemExit(f"Missing marker {token} in NoCopyDeallocatorTests.m")
        fixture = fixture.replace(token, production)

    src = tmp / "NoCopyDeallocatorTests.m"
    src.write_text(fixture)
    flags = (
        "-mmacosx-version-min=14.4",
        "-fobjc-arc",
        "-fblocks",
        *STRICT_WARNINGS,
        "-framework",
        "Foundation",
        "-framework",
        "Metal",
    )
    binary = build_binary(tmp, env, "NoCopyDeallocatorTests", "xcrun", ("clang", *flags), src)
    subprocess.run([str(binary)], cwd=tmp, check=True, env=env)


def run_readback_failure(tmp, env):
    """Splice nvmtl_vk_image_read_rect_impl into ReadbackFailureTests.cpp and run it."""
    source = (PLUGIN / "nvmtl_vk.c").read_text()
    method = source[
        source.index("static int nvmtl_vk_image_read_rect_impl(") : source.index("\nstatic void img_to(", source.index("int nvmtl_vk_image_read("))
    ]
    fixture = (TESTS / "ReadbackFailureTests.cpp").read_text()
    if "// ACTUAL_METHOD" not in fixture:
        raise SystemExit("Missing marker // ACTUAL_METHOD in ReadbackFailureTests.cpp")
    src = tmp / "ReadbackFailureTests.cpp"
    src.write_text(fixture.replace("// ACTUAL_METHOD", method))
    binary = build_binary(tmp, env, "ReadbackFailureTests", "xcrun", ("clang++", "-std=c++17", "-I", str(PLUGIN)), src)
    subprocess.run([str(binary)], cwd=tmp, check=True, env=env)


def run_vulkan_tests(tmp, env, vulkan_include):
    """Compile and run tests that require external <vulkan/vulkan_core.h> headers."""
    ran = 0
    inc = str(vulkan_include.resolve())
    for name in ("FeedbackUsageTests.c", "RpDepsTests.c"):
        stem = Path(name).stem
        binary = build_binary(tmp, env, stem, "xcrun", ("clang", "-std=gnu17", *STRICT_WARNINGS, "-I", inc), TESTS / name)
        subprocess.run([str(binary)], cwd=tmp, check=True, env=env)
        ran += 1

    # ColourLayoutTests.m and ParkAttachmentTests.m include NVMTLDevice.m, which also needs BigSurfVideo headers.
    if not (ROOT / "userspace/BigSurfVideo/vt/bsv_dec_vt.h").is_file():
        print("Skipped ColourLayoutTests/ParkAttachmentTests (BigSurfVideo VT headers absent)", flush=True)
        return ran
    flags = (
        "-fobjc-arc",
        "-Wno-protocol",
        "-Wno-incomplete-implementation",
        '-DNVMTL_AL_SALT="host"',
        "-I",
        inc,
        "-framework",
        "Foundation",
        "-framework",
        "Metal",
        "-framework",
        "IOSurface",
        "-framework",
        "IOKit",
        "-framework",
        "CoreFoundation",
    )
    for name in ("ColourLayoutTests.m", "ParkAttachmentTests.m"):
        stem = Path(name).stem
        binary = build_binary(tmp, env, stem, "xcrun", ("clang", *flags), TESTS / name)
        subprocess.run([str(binary)], cwd=tmp, check=True, env=env)
        ran += 1
    return ran


def run_unit_suites(vulkan_include):
    """Compile and execute all host-runnable Metal unit suites."""
    ran = 0
    with tempfile.TemporaryDirectory(prefix="bigsurf-metal-") as directory:
        tmp = Path(directory)
        env = sanitized_env(tmp)

        for name, flags in C_SUITES:
            stem = Path(name).stem
            binary = build_binary(tmp, env, stem, "xcrun", ("clang", *flags), TESTS / name)
            if stem == "PrecompileTests":
                run_precompile_extra(binary, tmp, env)
            elif stem == "RouteOverrideTests":
                files = tmp / "route-override-files"
                files.mkdir()
                subprocess.run([str(binary), str(files)], cwd=tmp, check=True, env=env)
            else:
                subprocess.run([str(binary)], cwd=tmp, check=True, env=env)
            ran += 1

        for name, flags in CPP_SUITES:
            stem = Path(name).stem
            binary = build_binary(tmp, env, stem, "xcrun", ("clang++", "-std=c++17", *flags), TESTS / name)
            subprocess.run([str(binary)], cwd=tmp, check=True, env=env)
            ran += 1

        for name, flags in OBJC_SUITES:
            stem = Path(name).stem
            binary = build_binary(tmp, env, stem, "xcrun", ("clang", *flags), TESTS / name)
            subprocess.run([str(binary)], cwd=tmp, check=True, env=env)
            ran += 1

        run_nocopy_deallocator(tmp, env)
        ran += 1
        run_readback_failure(tmp, env)
        ran += 1

        if vulkan_include:
            ran += run_vulkan_tests(tmp, env, vulkan_include)
        else:
            print("Skipped Vulkan-header Metal tests. Supply --vulkan-include to enable them.", flush=True)

    print(f"{ran} Metal host unit suites passed.", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--target", choices=("all", "sources", "unit"), default="all")
    parser.add_argument("--vulkan-include", type=Path, help="also build tests requiring <vulkan/vulkan_core.h>")
    args = parser.parse_args()
    if args.target in ("all", "sources"):
        verify_sources()
    if args.target in ("all", "unit"):
        run_unit_suites(args.vulkan_include)


if __name__ == "__main__":
    main()
