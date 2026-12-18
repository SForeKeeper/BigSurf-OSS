#!/usr/bin/env python3
"""Clone an EFI and add only the approved PackageMapDiag kext entry."""
import argparse
import hashlib
import json
import pathlib
import plistlib
import shutil
import subprocess
import struct

BUNDLE_ID = "org.bigsurf.PackageMapDiag"
BUNDLE_NAME = "PackageMapDiag.kext"
CONFIG_REL = pathlib.Path("OC") / "config.plist"
BUNDLE_REL = pathlib.Path("OC") / "Kexts" / BUNDLE_NAME
REQUIRED_KPIS = {"as.vit9696.Lilu", "com.apple.kpi.bsd", "com.apple.kpi.iokit",
                 "com.apple.kpi.libkern", "com.apple.kpi.mach"}


def sha256(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def files(root):
    result = {}
    for path in sorted(root.rglob("*")):
        if path.is_file():
            result[path.relative_to(root).as_posix()] = sha256(path)
    return result


def fail(message):
    raise SystemExit(f"error: {message}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--baseline-efi", required=True, type=pathlib.Path,
                        help="read-only source EFI directory")
    parser.add_argument("--built-kext", required=True, type=pathlib.Path,
                        help="built PackageMapDiag.kext directory")
    parser.add_argument("--output", required=True, type=pathlib.Path,
                        help="new output directory (must not exist)")
    parser.add_argument("--ocvalidate", required=True, type=pathlib.Path,
                        help="matching OpenCore ocvalidate executable")
    args = parser.parse_args()

    baseline = args.baseline_efi.resolve()
    built = args.built_kext.resolve()
    output = args.output.resolve()
    validator = args.ocvalidate.resolve()
    if not baseline.is_dir():
        parser.error(f"baseline EFI is not a directory: {baseline}")
    if not built.is_dir() or built.name != BUNDLE_NAME:
        parser.error(f"built kext must be named {BUNDLE_NAME}: {built}")
    if not validator.is_file() or not validator.stat().st_mode & 0o111:
        parser.error(f"ocvalidate executable not found or not executable: {validator}")
    if output.exists():
        parser.error(f"output directory must not exist: {output}")
    if output.is_relative_to(baseline) or output.is_relative_to(built):
        parser.error("output must not be inside either input directory")
    for root in (baseline, built):
        if any(path.is_symlink() for path in root.rglob("*")):
            parser.error("symlinks in an input tree are not permitted for EFI cloning")
    if (baseline / CONFIG_REL).is_file() is False:
        parser.error(f"baseline config missing: {baseline / CONFIG_REL}")
    if (baseline / BUNDLE_REL).exists():
        parser.error("baseline already contains PackageMapDiag.kext")

    info_path = built / "Contents" / "Info.plist"
    executable = built / "Contents" / "MacOS" / "PackageMapDiag"
    try:
        with info_path.open("rb") as source:
            info = plistlib.load(source)
    except (OSError, plistlib.InvalidFileException) as exc:
        parser.error(f"cannot read built kext Info.plist: {exc}")
    if info.get("CFBundleIdentifier") != BUNDLE_ID:
        parser.error("built kext bundle identifier is not approved")
    if info.get("CFBundleExecutable") != "PackageMapDiag" or info.get("CFBundleVersion") != "0.1.0":
        parser.error("built kext executable/version metadata is invalid")
    if not executable.is_file():
        parser.error("built kext executable is missing")
    with executable.open("rb") as source:
        header = source.read(32)
    if len(header) != 32:
        parser.error("built executable has no Mach-O header")
    magic, cpu, subtype, kind, *_ = struct.unpack("<8I", header)
    if (magic, cpu, kind) != (0xFEEDFACF, 0x01000007, 11):
        parser.error("built executable must be a thin x86_64 MH_KEXT_BUNDLE")
    libraries = info.get("OSBundleLibraries")
    if not isinstance(libraries, dict) or not REQUIRED_KPIS.issubset(libraries):
        parser.error("built kext is missing required Lilu/KPI dependencies")
    if libraries.get("as.vit9696.Lilu") != "1.7.2":
        parser.error("built kext does not require Lilu 1.7.2")

    config_path = baseline / CONFIG_REL
    try:
        with config_path.open("rb") as source:
            original_config = plistlib.load(source)
    except (OSError, plistlib.InvalidFileException) as exc:
        parser.error(f"cannot read baseline config: {exc}")
    kernel = original_config.get("Kernel")
    entries = kernel.get("Add") if isinstance(kernel, dict) else None
    if not isinstance(entries, list):
        parser.error("baseline Kernel.Add is not an array")
    for entry in entries:
        if isinstance(entry, dict) and (entry.get("BundlePath") == BUNDLE_NAME or entry.get("BundlePath", "").endswith("/" + BUNDLE_NAME)):
            parser.error("baseline already has a PackageMapDiag Kernel.Add entry")
        if isinstance(entry, dict) and entry.get("BundlePath") == str(BUNDLE_REL.relative_to("OC")):
            parser.error("baseline already has the diagnostic bundle path")
    lilu_index = next((index for index, entry in enumerate(entries)
                       if isinstance(entry, dict) and entry.get("BundlePath") == "Lilu.kext"), None)
    if lilu_index is None or not entries[lilu_index].get("Enabled"):
        parser.error("baseline Kernel.Add has no enabled Lilu.kext entry")

    entry = {
        "Arch": "x86_64",
        "BundlePath": BUNDLE_NAME,
        "Comment": "PackageMapDiag temporary panic diagnostics",
        "Enabled": True,
        "ExecutablePath": "Contents/MacOS/PackageMapDiag",
        "MaxKernel": "25.6.99",
        "MinKernel": "25.6.0",
        "PlistPath": "Contents/Info.plist",
    }
    expected_config = plistlib.loads(plistlib.dumps(original_config))
    expected_config["Kernel"]["Add"].insert(lilu_index + 1, entry)

    output.mkdir(parents=False)
    efi_out = output / "EFI"
    shutil.copytree(baseline, efi_out, symlinks=True)
    shutil.copytree(built, efi_out / BUNDLE_REL)
    with (efi_out / CONFIG_REL).open("wb") as destination:
        plistlib.dump(expected_config, destination, sort_keys=False)

    # Verify the serialized config adds exactly the intended Kernel.Add entry.
    with (efi_out / CONFIG_REL).open("rb") as source:
        staged_config = plistlib.load(source)
    staged_without_entry = plistlib.loads(plistlib.dumps(staged_config))
    staged_add = staged_without_entry["Kernel"]["Add"]
    matches = [i for i, value in enumerate(staged_add) if value == entry]
    if len(matches) != 1:
        fail("staged config does not contain exactly one diagnostic entry")
    staged_add.pop(matches[0])
    if staged_without_entry != original_config:
        fail("staged config has changes outside the diagnostic Kernel.Add entry")
    if staged_config["Kernel"]["Add"][lilu_index + 1] != entry:
        fail("diagnostic entry is not immediately after Lilu")

    before = files(baseline)
    after = files(efi_out)
    expected_added = {f"{BUNDLE_REL.as_posix()}/{name}" for name in files(built)}
    changed = sorted(path for path in before.keys() & after.keys() if before[path] != after[path])
    added = sorted(after.keys() - before.keys())
    removed = sorted(before.keys() - after.keys())
    if changed != [CONFIG_REL.as_posix()] or set(added) != expected_added or removed:
        fail("EFI file diff is outside the diagnostic bundle and config allowlist")

    result = subprocess.run([str(validator), str(efi_out / CONFIG_REL)],
                            capture_output=True, text=True)
    validation_log = output / "ocvalidate.log"
    validation_log.write_text(result.stdout + result.stderr)
    if result.returncode:
        fail(f"ocvalidate rejected staged config; preserved diagnostic output at {validation_log}")

    manifest = {
        "format": 1,
        "baseline_efi": str(baseline),
        "baseline_config_sha256": before[CONFIG_REL.as_posix()],
        "staged_config_sha256": after[CONFIG_REL.as_posix()],
        "rollback_baseline": str(baseline),
        "allowlist": ["add EFI/OC/Kexts/PackageMapDiag.kext/", "insert one Kernel.Add entry after Lilu.kext"],
        "changed_files": changed,
        "added_files": added,
        "removed_files": removed,
        "baseline_file_sha256": before,
        "staged_file_sha256": after,
        "ocvalidate": str(validator),
        "ocvalidate_result": "passed",
    }
    (output / "manifest.json").write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n")
    print(f"Prepared validated EFI at {efi_out}")
    print(f"Allowlisted diff and rollback manifest: {output / 'manifest.json'}")


if __name__ == "__main__":
    main()
