#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Compile and run standalone host tests for userspace/BigSurfXe on macOS."""

import argparse
import json
import os
from pathlib import Path
import platform
import re
import subprocess
import tempfile

XE_ROOT = Path(__file__).resolve().parents[1] / "userspace/BigSurfXe"
LOCK = XE_ROOT / "sources.lock"

WARNINGS = [
    "-Wall", "-Wextra", "-Werror", "-Wshadow", "-Wformat=2",
    "-Wconversion", "-Wno-sign-conversion", "-Wstrict-prototypes",
    "-Werror=unguarded-availability-new",
]
SHIM_WARNINGS = [w for w in WARNINGS if w != "-Werror=unguarded-availability-new"]
C_FLAGS = ["-std=c17", *WARNINGS]
SANITIZE = [
    "-g", "-O1", "-fsanitize=address,undefined",
    "-fno-sanitize-recover=all", "-fno-omit-frame-pointer",
]
FRAMEWORKS = ["-framework", "IOKit", "-framework", "CoreFoundation"]

TOOL_SOURCES = [
    "xetool/bsxe_xe.c",
    "xetool/bsxe_json.c",
    "xetool/io_fd.c",
    "xetool/io_iokit.c",
]
FAKE_SOURCES = ["fake/fake_xe.c", "fake/io_fake.c"]
LIVE_COUNTERS = (
    "opens-live", "umaps-live", "umap-bytes-live", "xe-files-live",
    "bo-live", "bo-bytes-live", "vm-live", "execq-live", "syncobj-live",
)

# LP64 sizes and field offsets expected from Linux 6.14 xe_drm.h, drm.h, and bsxe_drm_uapi.h.
ABI_SIZES = {
    "drm_version": 64, "drm_gem_close": 8, "drm_get_cap": 16,
    "drm_prime_handle": 12, "drm_pciinfo": 16, "drm_syncobj_create": 8,
    "drm_syncobj_destroy": 8, "drm_syncobj_handle": 16, "drm_syncobj_wait": 40,
    "drm_syncobj_array": 16, "drm_syncobj_eventfd": 24,
    "drm_xe_device_query": 40, "drm_xe_engine_class_instance": 8,
    "drm_xe_engine": 32, "drm_xe_query_engines": 8, "drm_xe_mem_region": 88,
    "drm_xe_gt": 96, "drm_xe_gem_create": 56, "drm_xe_gem_mmap_offset": 40,
    "drm_xe_vm_create": 32, "drm_xe_vm_destroy": 24, "drm_xe_vm_bind_op": 80,
    "drm_xe_vm_bind": 136, "drm_xe_exec_queue_create": 48,
    "drm_xe_exec_queue_destroy": 24, "drm_xe_sync": 48, "drm_xe_exec": 56,
    "drm_xe_wait_user_fence": 72, "drm_xe_observation_param": 32,
    "nmx_drm_mmap": 32, "nmx_drm_munmap": 16, "nmx_drm_sysfs_get": 4168,
    "drm_xe_vm_bind.bind": 24, "drm_xe_vm_bind.num_syncs": 108,
    "drm_xe_vm_bind_op.addr": 32, "drm_xe_sync.addr": 16,
    "drm_xe_exec.address": 24, "drm_xe_wait_user_fence.timeout": 40,
    "drm_version.name": 24, "drm_pciinfo.vendor_id": 6,
}

# Pinned CPU/analytic reference digests for vk/bsxe_vk_oracle.c.
VK_GOLDEN = {
    "coh": "6baa50de313d45f921767472ceace6cbd2c42eeb21fed0dc9df522f105690c42",
    "big": "e87e1319ff5a7be294bda1b11554ad3ca2880f71f34ed995a42d07b19273ccdb",
    "big_sum": "0x9e417d9d",
    "render": "4c61662778d0697b9b3978e256e9ae7511c24b5e2b538ecac49c9aa7f19243e2",
}


def macos_min():
    """Return the locked macOS deployment target from sources.lock."""
    for line in LOCK.read_text().splitlines():
        fields = line.split("\t")
        if fields[:2] == ["target", "macos-min"]:
            return fields[2]
    raise RuntimeError(f"{LOCK} lacks a target macos-min row")


def rosetta_available():
    """Return True on Apple Silicon when Rosetta can run x86_64 binaries."""
    return (
        platform.machine() == "arm64"
        and subprocess.run(["arch", "-x86_64", "/usr/bin/true"], capture_output=True).returncode == 0
    )


def host_env(tmp):
    """Build a sanitized environment with ASan/UBSan halt-on-error settings."""
    env = dict(
        os.environ,
        TMPDIR=str(tmp),
        # LeakSanitizer is unsupported on macOS Apple clang ASan.
        ASAN_OPTIONS="detect_leaks=0:halt_on_error=1:abort_on_error=1",
        UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1",
    )
    xcode = Path("/Applications/Xcode.app/Contents/Developer")
    if "DEVELOPER_DIR" not in env and xcode.is_dir():
        env["DEVELOPER_DIR"] = str(xcode)
    return env


def compile_c(sources, output, *, flags=C_FLAGS, extra=(), link=(), env=None):
    """Compile and link C sources inside XE_ROOT."""
    cmd = ["xcrun", "clang", *flags, *extra, *sources, *link, "-o", str(output)]
    subprocess.run(cmd, cwd=XE_ROOT, env=env, check=True)
    return output


def run_json_unit(name, sources, tmp, env, *, flags=C_FLAGS, extra=(), link=(), min_pass=1):
    """Compile and run a {"PASS": n, "FAIL": m} C test binary under ASan/UBSan."""
    print(f"Building {name}", flush=True)
    binary = compile_c(sources, tmp / name, flags=flags, extra=[*SANITIZE, *extra], link=link, env=env)
    result = subprocess.run([str(binary)], cwd=tmp, env=env, text=True, capture_output=True)
    if result.returncode != 0:
        raise AssertionError(f"{name} exited {result.returncode}:\n{result.stdout}{result.stderr}")
    try:
        counts = json.loads(result.stdout.strip().splitlines()[-1])
    except (IndexError, ValueError) as exc:
        raise AssertionError(f"{name} did not emit JSON counts: {result.stdout!r}") from exc
    if counts.get("FAIL") != 0 or counts.get("PASS", 0) < min_pass:
        raise AssertionError(f"{name} unexpected counts {counts} (want FAIL=0, PASS>={min_pass})")
    print(f"  {name}: PASS={counts['PASS']} FAIL={counts['FAIL']}", flush=True)


def run_tool(binary, argv, env, prefix=()):
    """Execute bsxe-xe or bsxe-xe-fake and parse its single-line JSON output."""
    result = subprocess.run(
        [*prefix, str(binary), *argv],
        text=True,
        capture_output=True,
        env=env,
        timeout=60,
    )
    lines = result.stdout.splitlines()
    if len(lines) != 1:
        raise AssertionError(f"{argv}: expected one JSON line, got {result.stdout!r} {result.stderr!r}")
    return result.returncode, json.loads(lines[0]), result.stderr


def assert_live_equal(record, label):
    """Verify every *-live fake/kernel counter matches before open and before close."""
    before, after = record.get("stats_before"), record.get("stats_after")
    if before is None or after is None:
        raise AssertionError(f"{label}: missing stats_before/stats_after in {record}")
    for key in LIVE_COUNTERS:
        if before.get(key) != after.get(key):
            raise AssertionError(f"{label}: {key} leaked ({before.get(key)} -> {after.get(key)})")


def run_xetool_checks(tmp, env):
    """Exercise production bsxe-xe checks and bsxe-xe-fake smoke/refusal/fault scenarios."""
    print("Building bsxe-xe and bsxe-xe-fake", flush=True)
    prod = compile_c(TOOL_SOURCES, tmp / "bsxe-xe", extra=["-O2"], link=FRAMEWORKS, env=env)
    fake = compile_c(
        TOOL_SOURCES + FAKE_SOURCES,
        tmp / "bsxe-xe-fake",
        extra=[*SANITIZE, "-DBSXE_WITH_FAKE"],
        link=FRAMEWORKS,
        env=env,
    )

    imports = subprocess.check_output(["xcrun", "nm", "-u", str(prod)], text=True, env=env)
    if any("fake" in line for line in imports.splitlines()):
        raise AssertionError("production bsxe-xe imports a fake symbol")
    code, rec, _ = run_tool(prod, ["--fake", "", "query"], env)
    if (code, rec.get("reason")) != (2, "unknown global option"):
        raise AssertionError(f"production --fake mismatch: {(code, rec)}")
    code, rec, _ = run_tool(prod, ["--device", str(tmp / "no-such-node"), "query"], env)
    if (code, rec.get("failed_op"), rec.get("errno")) != (3, "open", 2):
        raise AssertionError(f"production missing-node mismatch: {(code, rec)}")

    code, rec, _ = run_tool(fake, ["--fake", "", "query"], env)
    if code != 0:
        raise AssertionError(f"fake query failed: {rec}")
    assert_live_equal(rec, "query")
    if [e["name"] for e in rec["engines"]] != ["rcs0", "bcs0", "ccs0", "vcs0", "vcs1", "vecs0"]:
        raise AssertionError(f"unexpected engines: {rec['engines']}")
    if rec["pci"] != {"bdf": "0000:00:02.0", "id": "8086:64a0", "subsystem": "1414:0093", "revision": 4}:
        raise AssertionError(f"unexpected pci info: {rec['pci']}")
    if rec["version"]["name"] != "xe" or rec["config"]["rev_and_device_id"] != "0x464a0":
        raise AssertionError(f"unexpected version/config: {rec}")
    if [g["type"] for g in rec["gts"]] != ["main", "media"] or rec["mem_regions"][0]["class"] != "sysmem":
        raise AssertionError(f"unexpected gt/mem_regions: {rec}")
    if rec.get("hwconfig_size") != 768:
        raise AssertionError(f"unexpected hwconfig_size: {rec.get('hwconfig_size')}")

    expected_refusals = {
        "vm-bind-userptr": 0, "vm-bind-prefetch": 102, "vm-create-fault-mode": 102,
        "observation": 13, "prime-handle-to-fd": 102, "prime-fd-to-handle": 102,
        "syncobj-handle-to-fd": 102, "syncobj-eventfd": 102, "sysfs-get": 25,
        "sysfs-put": 25, "oversized": 25, "direction-flipped": 25,
        "size-plus-8": 25, "unknown-xe": 25, "unknown-n": 25,
    }
    code, rec, _ = run_tool(fake, ["--fake", "", "refusals"], env)
    if code != 0:
        raise AssertionError(f"fake refusals failed: {rec}")
    assert_live_equal(rec, "refusals")
    got_errnos = {c["name"]: c["errno"] for c in rec["cases"]}
    if got_errnos != expected_refusals or rec.get("matched") != 15 or rec.get("total") != 15:
        raise AssertionError(f"refusals mismatch: {rec}")
    if rec["stats_after"]["ioctl-refused"] - rec["stats_before"]["ioctl-refused"] != 12:
        raise AssertionError(f"unexpected ioctl-refused delta: {rec}")

    scenarios = [
        ("store-ccs0-wc", ["--fake", "", "store", "--engine", "ccs0", "--caching", "wc"], 0,
         {"result": "pass", "gt": 0, "mismatches": 0, "fence": "syncobj", "sdi": "dword", "leak": False, "cleanup_errors": 0}, True),
        ("store-ufence-repeat", ["--fake", "", "store", "--engine", "rcs0", "--caching", "wb", "--fence", "ufence", "--repeat", "3"], 0,
         {"result": "pass", "runs": 3, "mismatches": 0, "fence": "ufence", "leak": False}, True),
        ("store-qword", ["--fake", "", "store", "--engine", "bcs0", "--caching", "wb", "--sdi", "qword"], 0,
         {"result": "pass", "sdi": "qword", "mismatches": 0}, True),
        ("store-media-gt", ["--fake", "", "store", "--engine", "vcs1", "--caching", "wc"], 0,
         {"result": "pass", "gt": 1}, True),
        ("store-unlisted-engine", ["--fake", "", "store", "--engine", "ccs1", "--caching", "wc"], 3,
         {"result": "setup", "failed_op": "DEVICE_QUERY"}, True),
        ("store-all", ["--fake", "", "store-all"], 0,
         {"result": "pass", "passed": 12, "total": 12, "leak": False}, True),
        ("store-all-filtered", ["--fake", "engines=ccs0+vecs1", "store-all", "--fence", "ufence"], 0,
         {"result": "pass", "passed": 4, "total": 4}, True),
        ("timeout-1ms", ["--fake", "", "timeout", "--ms", "1"], 0,
         {"result": "pass", "timeout_ms": 1, "elapsed_us": 1000}, True),
        ("erestart-absolute", ["--fake", "erestart-at=1", "timeout", "--fence", "ufence"], 0,
         {"result": "pass", "deadline": "absolute", "wait_errno": 101, "elapsed_us": 100000}, True),
        ("erestart-relative", ["--fake", "erestart-at=1,restart-ms=90", "timeout", "--fence", "ufence", "--relative"], 5,
         {"result": "wrong-data", "deadline": "relative", "wait_errno": 101, "elapsed_us": 190000, "reason": "deadline-overrun"}, True),
        ("pressure", ["--fake", "", "pressure", "--mib", "9", "--rounds", "3"], 0,
         {"result": "pass", "rounds_done": 3, "mib": 9, "leak": False}, True),
        ("pressure-gem-budget", ["--fake", "mem-mib=6", "pressure", "--mib", "9", "--rounds", "1"], 3,
         {"result": "setup", "failed_op": "GEM_CREATE", "errno": 28, "leak": False}, True),
        ("enomem-at-7", ["--fake", "enomem-at=7", "store", "--engine", "ccs0", "--caching", "wc"], 3,
         {"result": "setup", "failed_op": "SYNCOBJ_CREATE", "errno": 12, "cleanup_errors": 0}, True),
        ("efault-at-3", ["--fake", "efault-at=3", "store", "--engine", "ccs0", "--caching", "wc"], 3,
         {"result": "setup", "failed_op": "VM_BIND", "errno": 14}, True),
        ("etime-at-2", ["--fake", "etime-at=2", "store", "--engine", "ccs0", "--caching", "wc"], 4,
         {"result": "timeout", "failed_op": "EXEC wait", "errno": 101}, True),
        ("caller32", ["--fake", "caller32", "query"], 3,
         {"result": "setup", "failed_op": "open", "errno": 22}, False),
        ("corrupt-at-5", ["--fake", "corrupt-at=5", "store", "--engine", "ccs0", "--caching", "wb"], 5,
         {"result": "wrong-data", "mismatches": 1, "first_bad_index": 4, "first_bad_value": "0xb5e40005", "first_bad_expected": "0xb5e40004"}, True),
        ("mutate-opcode", ["--fake", "", "store", "--engine", "ccs0", "--caching", "wc", "--mutate", "opcode"], 4,
         {"result": "timeout", "failed_op": "EXEC wait", "leak": False}, True),
        ("mutate-value", ["--fake", "", "store", "--engine", "ccs0", "--caching", "wc", "--mutate", "value"], 5,
         {"result": "wrong-data", "mismatches": 1, "first_bad_index": 7}, True),
        ("mutate-addr", ["--fake", "", "store", "--engine", "ccs0", "--caching", "wc", "--mutate", "addr"], 5,
         {"result": "wrong-data", "first_bad_index": 0, "first_bad_value": "0x5a5a5a5a"}, True),
        ("mutate-leak", ["--fake", "", "store", "--engine", "ccs0", "--caching", "wc", "--mutate", "leak"], 5,
         {"result": "wrong-data", "failed_op": "leak", "leak": True, "reason": "bo-live"}, False),
        ("usage-empty", ["--fake", ""], 2, {"result": "usage", "reason": "no command"}, False),
        ("usage-unknown", ["--fake", "", "frobnicate"], 2, {"result": "usage"}, False),
        ("usage-bad-spec", ["--fake", "bogus", "query"], 2, {"result": "usage", "reason": "bad fake option 'bogus'"}, False),
        ("usage-rel-syncobj", ["--fake", "", "timeout", "--relative"], 2, {"result": "usage"}, False),
    ]
    for label, argv, want_exit, expect, check_live in scenarios:
        code, rec, _ = run_tool(fake, argv, env)
        if code != want_exit or rec.get("exit") != want_exit:
            raise AssertionError(f"{label}: exit {code}/{rec.get('exit')}, want {want_exit}: {rec}")
        for key, val in expect.items():
            if rec.get(key) != val:
                raise AssertionError(f"{label}: {key}={rec.get(key)!r}, want {val!r}: {rec}")
        if check_live:
            assert_live_equal(rec, label)

    if rosetta_available():
        min_os = macos_min()
        fake_x86 = compile_c(
            TOOL_SOURCES + FAKE_SOURCES,
            tmp / "bsxe-xe-fake-x86_64",
            extra=["-target", f"x86_64-apple-macos{min_os}", *SANITIZE, "-DBSXE_WITH_FAKE"],
            link=FRAMEWORKS,
            env=env,
        )
        for argv, want_exit in (
            (["--fake", "", "store", "--engine", "ccs0", "--caching", "wc"], 0),
            (["--fake", "", "refusals"], 0),
            (["--fake", "", "timeout", "--fence", "ufence"], 0),
            (["--fake", "", "store", "--engine", "rcs0", "--caching", "wb", "--mutate", "addr"], 5),
        ):
            code, rec, _ = run_tool(fake_x86, argv, env, prefix=("arch", "-x86_64"))
            if code != want_exit:
                raise AssertionError(f"x86_64 {argv}: exit {code}, want {want_exit}: {rec}")
    print(f"  bsxe-xe-fake: {len(scenarios) + 2} scenarios passed", flush=True)


def expected_bsd_cmds(wanted_cmds):
    """Compute BSD-encoded ioctl command words from the userspace/BigSurfXe/include headers."""
    headers = "\n".join(
        re.sub(r"/\*.*?\*/|//[^\n]*", " ", (XE_ROOT / rel).read_text(), flags=re.S)
        for rel in ("include/uapi/drm/drm.h", "include/uapi/drm/xe_drm.h", "include/bsxe_drm_uapi.h")
    )
    numbers = {"DRM_COMMAND_BASE": 0x40}
    numbers.update({
        m.group(1): int(m.group(2), 16)
        for m in re.finditer(r"^#define (DRM_XE_\w+)\s+(0x[0-9a-fA-F]+)$", headers, flags=re.M)
    })
    pattern = re.compile(
        r"^#define (\w+)\s+(DRM_IO\w*|_IO\w*)\s*\(\s*([^,)]+?)\s*(?:,\s*([^,)]+?)\s*)?"
        r"(?:,\s*struct (\w+)\s*)?\)",
        flags=re.M,
    )
    dirs = {"IO": 0x20000000, "IOR": 0x40000000, "IOW": 0x80000000, "IOWR": 0xC0000000}
    out = {}
    for m in pattern.finditer(headers):
        name, macro = m.group(1), m.group(2)
        if name not in wanted_cmds:
            continue
        kind = macro.replace("DRM_", "").lstrip("_")
        if macro.startswith("DRM_"):
            group, nr_text, struct = ord("d"), m.group(3), m.group(4)
        else:
            group, nr_text, struct = ord(m.group(3).strip("'")), m.group(4), m.group(5)
        if struct and struct.startswith("struct "):
            struct = struct[len("struct "):]
        nr = sum(numbers[t.strip()] if t.strip() in numbers else int(t, 16) for t in nr_text.split("+"))
        size = ABI_SIZES[struct] if struct else 0
        out[name] = dirs[kind] | (size & 0x1FFF) << 16 | group << 8 | nr
    if len(out) != len(wanted_cmds):
        missing = sorted(set(wanted_cmds) - set(out))
        raise AssertionError(f"header parser missed ABI commands: {missing}")
    return out


def run_abi_probe(tmp, env):
    """Verify uAPI struct sizes, field offsets, BSD command encodings, and cross-arch agreement."""
    print("Building abi_probe", flush=True)
    min_os = macos_min()
    runs = [(platform.machine(), f"{platform.machine()}-apple-macos{min_os}", ())]
    if rosetta_available():
        runs.append(("x86_64", f"x86_64-apple-macos{min_os}", ("arch", "-x86_64")))

    tables = {}
    for arch, target, prefix in runs:
        binary = compile_c(
            ["tests/abi_probe.c"],
            tmp / f"abi_probe-{arch}",
            extra=["-target", target, "-O0"],
            env=env,
        )
        out = subprocess.check_output([*prefix, str(binary)], text=True, env=env)
        tables[arch] = json.loads(out)

    want_cmds = expected_bsd_cmds(tables[runs[0][0]]["cmds"])
    for arch, table in tables.items():
        if table["sizes"] != ABI_SIZES:
            raise AssertionError(f"abi_probe ({arch}) sizes mismatch: {table['sizes']}")
        for name, word in table["cmds"].items():
            if want_cmds.get(name) != word:
                raise AssertionError(f"abi_probe ({arch}) {name}={word:#x}, expected {want_cmds.get(name)}")
    if len(tables) > 1:
        arches = list(tables.values())
        if arches[0]["sizes"] != arches[1]["sizes"] or arches[0]["cmds"] != arches[1]["cmds"]:
            raise AssertionError("abi_probe differs between architectures")
    print(f"  abi_probe: {', '.join(tables)} matched ({len(ABI_SIZES)} sizes/offsets, {len(tables[runs[0][0]]['cmds'])} ioctls)", flush=True)


def run_headless_tests(tmp, env):
    """Exercise bundle/headless.c against tests/headless-stubs IOKit doubles."""
    print("Building HeadlessTests", flush=True)
    # Match tools/tests/test_accel_headless.py flags so stubbed IOKit prototypes stay clean.
    binary = compile_c(
        ["bundle/headless.c", "tests/HeadlessTests.c"],
        tmp / "HeadlessTests",
        flags=["-std=c17", "-Wall", "-Wextra", "-Werror"],
        extra=[*SANITIZE, "-I", str(XE_ROOT / "tests/headless-stubs")],
        env=env,
    )
    for scenario in range(9):
        result = subprocess.run([str(binary), str(scenario)], cwd=tmp, env=env, text=True, capture_output=True)
        if result.returncode != 0:
            raise AssertionError(f"HeadlessTests scenario {scenario} exited {result.returncode}: {result.stderr}")
        if scenario == 0:
            want = {"provider": "BigSurfAccel", "config": "ab" * 64, "query_size": 128}
            if json.loads(result.stdout) != want:
                raise AssertionError(f"HeadlessTests scenario 0 mismatch: {result.stdout!r}")
        elif result.stdout != "":
            raise AssertionError(f"HeadlessTests scenario {scenario} unexpected stdout: {result.stdout!r}")
    print("  HeadlessTests: 9 scenarios passed", flush=True)


def find_vulkan_include(explicit):
    """Return an include directory with vulkan/vulkan_core.h, or None if unavailable."""
    if explicit is not None:
        inc = explicit.resolve()
        if not (inc / "vulkan/vulkan_core.h").is_file():
            raise SystemExit(f"{inc} does not contain vulkan/vulkan_core.h")
        return inc
    sdk = os.environ.get("VULKAN_SDK")
    if sdk:
        inc = Path(sdk) / "include"
        if (inc / "vulkan/vulkan_core.h").is_file():
            return inc
    return None


def run_vk_tests(tmp, env, vulkan_include):
    """Compile-check vk oracles and optionally run bsxe-vk against its mock ICD."""
    print("Checking vk/bsxe_vk_oracle.c and vk/bsxe_sha256.c", flush=True)
    for rel in ("vk/bsxe_vk_oracle.c", "vk/bsxe_sha256.c"):
        obj = tmp / f"{Path(rel).stem}.o"
        subprocess.run(
            ["xcrun", "clang", *C_FLAGS, *SANITIZE, "-c", rel, "-o", str(obj)],
            cwd=XE_ROOT,
            env=env,
            check=True,
        )

    vk_inc = find_vulkan_include(vulkan_include)
    if vk_inc is None:
        print("Skipped bsxe-vk mock ICD tests (require external <vulkan/vulkan_core.h>; pass --vulkan-include DIR to enable).")
        return

    print(f"Building bsxe-vk and mock ICD against {vk_inc}", flush=True)
    vk_sources = ["vk/bsxe_vk.c", "vk/bsxe_vk_oracle.c", "vk/bsxe_sha256.c"]
    vk_bin = compile_c(vk_sources, tmp / "bsxe-vk", extra=[*SANITIZE, "-I", str(vk_inc)], env=env)
    icd_lib = compile_c(
        ["vk/mock/mock_icd.c"],
        tmp / "libbsxe_vk_mock_icd.dylib",
        extra=[*SANITIZE, "-dynamiclib", "-fvisibility=hidden",
               "-Wl,-install_name,@rpath/libbsxe_vk_mock_icd.dylib", "-I", str(vk_inc)],
        env=env,
    )
    manifest = tmp / "mock_icd.json"
    manifest.write_text(json.dumps({
        "file_format_version": "1.0.1",
        "ICD": {"library_path": f"./{icd_lib.name}", "api_version": "1.2.0"},
    }) + "\n")

    oracle_dir = tmp / "oracle"
    oracle_dir.mkdir()
    res = subprocess.run([str(vk_bin), "--oracle", str(oracle_dir)], env=env, text=True, capture_output=True)
    if res.returncode != 0:
        raise AssertionError(f"bsxe-vk --oracle failed: {res.stderr}")
    oracle = json.loads(res.stdout.splitlines()[0])
    if (oracle["coh"]["sha256"], oracle["big"]["sha256"], oracle["big"]["sum"], oracle["render"]["sha256"]) != (
        VK_GOLDEN["coh"], VK_GOLDEN["big"], VK_GOLDEN["big_sum"], VK_GOLDEN["render"]
    ):
        raise AssertionError(f"bsxe-vk --oracle golden mismatch: {oracle}")

    def invoke(args, mock=None):
        run_env = {k: v for k, v in env.items() if k not in ("BSXE_VK_MOCK", "BSXE_VK_ICD")}
        if mock:
            run_env["BSXE_VK_MOCK"] = mock
        out = subprocess.run(
            [str(vk_bin), "--icd", str(manifest), *args],
            env=run_env,
            text=True,
            capture_output=True,
            timeout=180,
        )
        records = [json.loads(line) for line in out.stdout.splitlines()]
        return out.returncode, {r["test"]: r for r in records}, out.stderr

    rc, tests, stderr = invoke(["info", "all"])
    if rc != 0 or not all(tests[k]["pass"] for k in ("info", "coh", "big", "render")):
        raise AssertionError(f"bsxe-vk mock ICD run failed: rc={rc} {tests} {stderr}")
    for marker in ("live-device-objects=0", "live-instance=0 live-device-objects=0", "missing-host-barrier=0 misuse=0"):
        if marker not in stderr:
            raise AssertionError(f"bsxe-vk mock ICD teardown missing {marker!r}: {stderr}")

    for args, mock, want_rc in (
        (["all"], "noop", 3),
        (["--no-check", "all"], "noop", 0),
        (["coh"], "stale=2:17", 3),
        (["big"], "bigflip=12345", 3),
        (["render"], "pixel=10:20", 3),
        (["big", "render"], "timeout", 4),
        (["all"], "lost", 4),
        (["coh"], "nodevice", 5),
    ):
        rc, _, err = invoke(args, mock=mock)
        if rc != want_rc:
            raise AssertionError(f"bsxe-vk {args} mock={mock}: rc={rc}, want {want_rc} ({err})")
    print("  bsxe-vk: oracle and mock ICD tests passed", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--target",
        choices=("all", "fake-xe", "iokit", "fd", "shim", "xetool", "abi", "headless", "vk"),
        default="all",
    )
    parser.add_argument(
        "--vulkan-include",
        type=Path,
        help="directory containing vulkan/vulkan_core.h to also build and run bsxe-vk mock ICD tests",
    )
    args = parser.parse_args()

    def want(name):
        return args.target in ("all", name)

    with tempfile.TemporaryDirectory(prefix="bigsurf-xe-userland-") as directory:
        tmp = Path(directory)
        env = host_env(tmp)
        if want("fake-xe"):
            run_json_unit("fake_xe_tests", ["tests/fake_xe_tests.c", "fake/fake_xe.c"], tmp, env)
        if want("iokit"):
            run_json_unit("io_iokit_tests", ["xetool/io_iokit_tests.c"], tmp, env, link=FRAMEWORKS, min_pass=33)
        if want("fd"):
            run_json_unit("io_fd_tests", ["xetool/io_fd_tests.c"], tmp, env, link=FRAMEWORKS, min_pass=123)
        if want("shim"):
            run_json_unit(
                "xe_shim_tests",
                ["shim/tests/xe_shim_tests.c", "shim/xe_noop_drm_shim.c", "fake/fake_xe.c"],
                tmp,
                env,
                flags=["-std=c17", *SHIM_WARNINGS],
            )
        if want("xetool"):
            run_xetool_checks(tmp, env)
        if want("abi"):
            run_abi_probe(tmp, env)
        if want("headless"):
            run_headless_tests(tmp, env)
        if want("vk"):
            run_vk_tests(tmp, env, args.vulkan_include)


if __name__ == "__main__":
    main()
