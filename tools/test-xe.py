#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Discover and run host-runnable BigSurfXe C/C++ suites from suites.json."""

import argparse
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
KEXT = ROOT / "kexts" / "BigSurfXe"
REFS = ROOT / "refs"
TESTS_DIR = KEXT / "tests"
SANITIZERS = ("address,undefined", "thread")


def resolve_source(source, suite_dir):
    """Resolve a suite source under kexts/BigSurfXe or suite_dir, refusing refs/ and escapes."""
    refs = REFS.resolve()
    root = ROOT.resolve()
    for base in (KEXT, suite_dir):
        path = (base / source).resolve()
        if path.is_file():
            if root not in path.parents:
                raise SystemExit(f"Source escapes repository root: {source}")
            if refs == path or refs in path.parents:
                raise SystemExit(f"Refusing to compile from refs/: {source}")
            return path
    raise SystemExit(f"Source not found: {source} (in {suite_dir})")


def compile_and_run(group, suite_dir, suite, work_dir, env):
    """Compile one suites.json entry under its requested sanitizer and check exit + JSON FAIL count."""
    name = suite.get("name") if isinstance(suite, dict) else None
    sources_spec = suite.get("sources") if isinstance(suite, dict) else None
    flags_spec = suite.get("flags", []) if isinstance(suite, dict) else None
    sanitize = suite.get("sanitize", "address,undefined") if isinstance(suite, dict) else None
    if (
        not isinstance(name, str)
        or not isinstance(sources_spec, list)
        or not sources_spec
        or not isinstance(flags_spec, list)
        or sanitize not in SANITIZERS
    ):
        raise SystemExit(f"Malformed suite entry in {suite_dir / 'suites.json'}: {suite!r}")

    flags = [str(f) for f in flags_spec]
    sources = [resolve_source(str(s), suite_dir) for s in sources_spec]
    label = re.sub(r"[^A-Za-z0-9_.-]", "_", f"{group}-{name}")
    san_flags = [f"-fsanitize={sanitize}", "-fno-sanitize-recover=all"]
    # Put baseline warning flags before suite flags so suite-specific -Wno-* overrides work.
    base_flags = ["-Wall", "-Wextra", "-Werror", "-g", *san_flags]

    print(f"[{group}/{name}] ({sanitize})", flush=True)
    objects = []
    for idx, src in enumerate(sources):
        if src.suffix == ".c":
            compiler = "clang"
            std = [] if any(f.startswith("-std=") for f in flags) else ["-std=gnu11"]
        else:
            compiler = "clang++"
            std = [] if any(f.startswith("-std=") for f in flags) else ["-std=c++17"]
        obj = work_dir / f"{label}.{idx}.o"
        # Compile from ROOT because suite flags use repo-relative -I paths (-Ikexts/BigSurfXe/...).
        subprocess.run(
            ["xcrun", compiler, *std, *base_flags, *flags, "-c", str(src), "-o", str(obj)],
            cwd=ROOT,
            env=env,
            check=True,
        )
        objects.append(obj)

    binary = work_dir / label
    subprocess.run(["xcrun", "clang++", *san_flags, *objects, "-o", str(binary)], cwd=ROOT, env=env, check=True)

    run = subprocess.run([str(binary)], cwd=ROOT, env=env, capture_output=True, text=True)
    if run.stdout:
        print(run.stdout, end="" if run.stdout.endswith("\n") else "\n", flush=True)
    if run.returncode != 0:
        if run.stderr:
            print(run.stderr, end="" if run.stderr.endswith("\n") else "\n", flush=True)
        raise SystemExit(f"Suite {group}/{name} exited with {run.returncode}")
    try:
        counts = json.loads(run.stdout)
    except ValueError:
        counts = None
    if isinstance(counts, dict) and counts.get("FAIL", 0) != 0:
        if run.stderr:
            print(run.stderr, end="" if run.stderr.endswith("\n") else "\n", flush=True)
        raise SystemExit(f"Suite {group}/{name} reported FAIL={counts.get('FAIL')}")


def discover_suites(filters):
    """Load suites from kexts/BigSurfXe/tests/*/suites.json, filtered by group or suite name if given."""
    files = sorted(TESTS_DIR.glob("*/suites.json"))
    if not files:
        raise SystemExit(f"No suites.json files found under {TESTS_DIR}")
    wanted = set(filters or ())
    matched_filters = set()
    entries = []
    for suites_json in files:
        group = suites_json.parent.name
        data = json.loads(suites_json.read_text())
        if not isinstance(data, list):
            raise SystemExit(f"Expected JSON list in {suites_json}")
        for suite in data:
            name = suite.get("name") if isinstance(suite, dict) else None
            full = f"{group}/{name}"
            if wanted and not ({group, name, full} & wanted):
                continue
            matched_filters.update({group, name, full} & wanted)
            entries.append((group, suites_json.parent, suite))
    unknown = sorted(wanted - matched_filters)
    if unknown:
        raise SystemExit(f"Unknown suite filter(s): {', '.join(unknown)}")
    if not entries:
        raise SystemExit("No matching suites found")
    return entries


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--suite",
        nargs="*",
        help="optional group (e.g. core), suite name, or group/suite filters (default: all)",
    )
    args = parser.parse_args()
    entries = discover_suites(args.suite)

    with tempfile.TemporaryDirectory(prefix="bigsurf-xe-") as tmp:
        # Strip SDKROOT so kernel SDK settings in the caller env never leak into host clang invocations.
        env = {k: v for k, v in os.environ.items() if k != "SDKROOT"}
        # macOS lacks LeakSanitizer; halt immediately on ASan/UBSan/TSan diagnostics.
        env.update(
            TMPDIR=tmp,
            ASAN_OPTIONS="detect_leaks=0:halt_on_error=1",
            UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1",
            TSAN_OPTIONS="halt_on_error=1",
            BSXE_TESTS_DIR=str(TESTS_DIR),
        )
        work_dir = Path(tmp)
        for group, suite_dir, suite in entries:
            compile_and_run(group, suite_dir, suite, work_dir, env)

    print(f"{len(entries)} BigSurfXe host suites passed.")


if __name__ == "__main__":
    main()
