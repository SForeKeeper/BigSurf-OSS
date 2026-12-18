#!/usr/bin/env python3
"""Assemble the experimental OpenCore EFI for the Surface Pro 11 (Intel).

Reads the pinned archives in downloads/, the SSDT sources in acpi/, and the
platform inventory, then writes private/<name>/EFI and runs the
matching ocvalidate. The SMBIOS identity (model, serial, MLB, UUID, ROM) comes from
private/smbios.plist, which tools/bigsurf.py bootstrap extracts from the live ESP, and
stays out of Git; it is the one source for every kit. The model is that file's
SystemProductName: there is no default model. --identity FILE builds from another
identity file instead (an archived one under private/identity/), --model checks that the
file is that model. Laptop models (MacBook*) get the #903 FADT profile patch. Only
--new-identity --model MODEL mints one with macserial, for a machine that has never had
one: a new identity is a different Mac to Apple's services. A running machine moves to a
new identity with tools/identity.py (mint, kit, seed-state), not with this script; after
the switch the old file is archived under private/identity/retired/ and the new one
copied to private/smbios.plist (Platform ID4).

Usage: build-efi.py [--identity FILE] [--model MODEL] <name>     e.g. build-efi.py efi-001
       build-efi.py --new-identity --model MODEL <name>
       build-efi.py patch-opencore <in OpenCore.efi> <out OpenCore.efi>
"""
import argparse
import hashlib
import os
import plistlib
import re
import runpy
import secrets
import shutil
import subprocess
import sys
import uuid
import zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DOWNLOADS = os.path.join(ROOT, "downloads")
BUILD = os.path.join(ROOT, "build", "efi-inputs")
PRIVATE = os.path.join(ROOT, "private")
RAW_MADT = os.path.join(PRIVATE, "surface-01", "acpi", "APIC")
SMBIOS = os.path.join(PRIVATE, "smbios.plist")

OPENCORE_ZIP = "OpenCore-1.0.8-DEBUG.zip"
KEXT_ZIPS = {"Lilu": "Lilu-1.7.2-RELEASE.zip", "VirtualSMC": "VirtualSMC-1.3.8-RELEASE.zip", "NVMeFix": "NVMeFix-1.1.3-RELEASE.zip"}
IDENTITY_KEYS = ("SystemProductName", "SystemSerialNumber", "MLB", "SystemUUID", "ROM")
SSDTS = ["SSDT-PLUG-ALT", "SSDT-RTC0", "SSDT-EC-USBX", "SSDT-XHCI-PORTS"]
DRIVERS = ["OpenRuntime.efi", "HfsPlus.efi", "Ext4Dxe.efi", "OpenLinuxBoot.efi", "ResetNvramEntry.efi"]
# Matches the accepted baseline: no -v (verbose console writes trigger the #36
# TLB-flush stall) and all 8 CPUs.
BOOT_ARGS = "keepsyms=1 debug=0x100 -lilubetaall -vsmcbeta"
# Without a GPU driver the firmware framebuffer is software-rendered; the owner
# chose 1024x768 (#43: no 3:2 mode below 2880x1920, which is too slow).
RESOLUTION = "1024x768"

# #676: OcShrinkMemoryMap (Library/OcMemoryLib/MemoryMap.c, RebuildAppleMemoryMap) ends with
#   if (HasEntriesToRemove) { *MemoryMapSize += DescriptorSize; }
# Its loop already counts every kept descriptor up to PrevDesc, so when the last descriptors of
# the sorted map were joined into PrevDesc this adds the slot after PrevDesc: the first joined
# descriptor, left in place. XNU gets that stale descriptor after the merged one and builds a
# second boot memory region inside the first (Surface: 13 pages at 0x140000000 inside
# 0x104400000-0x87f7fffff), and those pages are handed out twice. The fix drops that line. In
# 1.0.8 DEBUG X64 the function is inlined into OcGetMemoryMap; the line is the `add %rsi,(%r13)`
# at 0x6a941 (file offset = RVA), behind `test %dil,%dil; jne` (dil = last descriptor kept).
OPENCORE_STOCK_SHA256 = "11ba0b763d765fb82187214d1fa2ee5a9330f851461c12e34d532b7b91097875"
OPENCORE_676_SHA256 = "264bea17d8afb3b491346685bbf91b621023642190635a88fe113d0a6f0fcfc8"
OPENCORE_676_AT = 0x6a93c
OPENCORE_676_OLD = bytes.fromhex("40 84 ff 75 04 49 01 75 00 48 8b 03")
OPENCORE_676_NEW = bytes.fromhex("40 84 ff 75 04 0f 1f 40 00 48 8b 03")  # nopl 0(%rax)

# #903: AppleACPIPlatformExpert::start copies the FADT Preferred_PM_Profile (byte 45) to IODeviceTree:/
# system-type, and on Intel IOKit's IOPSPowerSourceSupported(..., "Battery Power") is true only when that reads 2
# (Mobile); System Settings' systemsettingsagent writes the result to current_state powersource.battery, which picks
# the Battery page over Energy. The Surface firmware reports 8 (Tablet). Laptop models get one ACPI patch that
# rewrites only that byte: the Find covers bytes 0-45 and the Mask keeps only the "FACP" signature and the profile
# byte, Limit 46 allows the match at offset 0 only, and ReplaceMask writes byte 45 alone. OpenCore recalculates the
# table checksum after a patch (OcAcpiLib AcpiApplyPatch, AcpiRefreshTableChecksum). ACPI changes apply to every OS
# OpenCore starts, so Windows from the OpenCore picker sees profile 2 as well; from the firmware's own Windows Boot
# Manager entry it sees the firmware's 8.
PM_PROFILE_OFFSET = 45
PM_PROFILE_TABLET = 8
PM_PROFILE_MOBILE = 2


def laptop(model):
    return model.startswith("MacBook")


def pm_profile_patch():
    """The ACPI.Patch entry that turns FADT Preferred_PM_Profile 8 (Tablet) into 2 (Mobile)."""
    size = PM_PROFILE_OFFSET + 1
    find, mask, replace, replace_mask = (bytearray(size) for _ in range(4))
    find[0:4], mask[0:4] = b"FACP", b"\xff" * 4
    find[PM_PROFILE_OFFSET], mask[PM_PROFILE_OFFSET] = PM_PROFILE_TABLET, 0xFF
    replace[PM_PROFILE_OFFSET], replace_mask[PM_PROFILE_OFFSET] = PM_PROFILE_MOBILE, 0xFF
    return {
        "Base": "", "BaseSkip": 0,
        "Comment": "#903 FADT Preferred_PM_Profile 8 (Tablet) -> 2 (Mobile): IODeviceTree system-type 2, Battery page",
        "Count": 1, "Enabled": True, "Find": bytes(find), "Limit": size, "Mask": bytes(mask),
        "OemTableId": bytes(8), "Replace": bytes(replace), "ReplaceMask": bytes(replace_mask), "Skip": 0,
        "TableLength": 0, "TableSignature": b"FACP",
    }


def fix_opencore_676(data):
    """OpenCore.efi with the #676 fix; the input must be the stock 1.0.8 DEBUG X64 build or
    already fixed."""
    digest = hashlib.sha256(data).hexdigest()
    if digest == OPENCORE_676_SHA256:
        return data
    if digest != OPENCORE_STOCK_SHA256:
        sys.exit(f"error: OpenCore.efi {digest} is not the 1.0.8 DEBUG X64 build the #676 fix is made for")
    end = OPENCORE_676_AT + len(OPENCORE_676_OLD)
    if data[OPENCORE_676_AT:end] != OPENCORE_676_OLD:
        sys.exit("error: OpenCore.efi does not hold the expected OcShrinkMemoryMap tail")
    fixed = data[:OPENCORE_676_AT] + OPENCORE_676_NEW + data[end:]
    if hashlib.sha256(fixed).hexdigest() != OPENCORE_676_SHA256:
        sys.exit("error: fixed OpenCore.efi has an unexpected hash")
    return fixed


def run(*command):
    return subprocess.run(command, check=True, capture_output=True, text=True).stdout


def unpack():
    shutil.rmtree(BUILD, ignore_errors=True)
    for name in [OPENCORE_ZIP, *KEXT_ZIPS.values()]:
        with zipfile.ZipFile(os.path.join(DOWNLOADS, name)) as archive:
            archive.extractall(os.path.join(BUILD, name[:-4]))
    return os.path.join(BUILD, OPENCORE_ZIP[:-4])


def mint(opencore, model):
    """A new identity of MODEL in private/smbios.plist (mode 0600)."""
    macserial = os.path.join(opencore, "Utilities", "macserial", "macserial")
    os.chmod(macserial, 0o755)
    serial, mlb = run(macserial, "--model", model, "--num", "1").split("|")
    identity = {
        "SystemProductName": model,
        "SystemSerialNumber": serial.strip(),
        "MLB": mlb.strip(),
        "SystemUUID": str(uuid.uuid4()).upper(),
        # Locally administered unicast address, so it cannot collide with a vendor MAC.
        "ROM": bytes([0x02]) + secrets.token_bytes(5),
    }
    with open(SMBIOS, "wb") as output:
        plistlib.dump(identity, output)
    os.chmod(SMBIOS, 0o600)
    return identity


def load_identity(path, model=None):
    """The identity in PATH; its SystemProductName is the kit's model. MODEL, when given, must be that model."""
    try:
        with open(path, "rb") as source:
            identity = plistlib.load(source)
    except (OSError, plistlib.InvalidFileException, ValueError) as error:
        sys.exit(f"error: {path} is not a readable identity plist ({type(error).__name__})")
    missing = [key for key in IDENTITY_KEYS if not isinstance(identity, dict) or key not in identity]
    if missing:
        sys.exit(f"error: {path} lacks {', '.join(missing)}")
    have = identity["SystemProductName"]
    if model and have != model:
        sys.exit(f"error: {path} is a {have} identity, not {model}; tools/identity.py mints and switches one")
    return {key: identity[key] for key in IDENTITY_KEYS}


def entry(path, comment):
    return {"Comment": comment, "Enabled": True, "Path": path}


def kext(name):
    return {
        "Arch": "x86_64", "BundlePath": f"{name}.kext", "Comment": name, "Enabled": True,
        "ExecutablePath": f"Contents/MacOS/{name}", "MaxKernel": "", "MinKernel": "",
        "PlistPath": "Contents/Info.plist",
    }


def configure(config, identity):
    acpi = config["ACPI"]
    acpi["Add"] = [entry(f"{name}.aml", name) for name in SSDTS]
    acpi["Add"].append(entry("APIC.aml", "MADT with Local APIC entries (tools/make-madt.py)"))
    acpi["Delete"] = [{
        "All": False, "Comment": "Replace firmware x2APIC-only MADT", "Enabled": True,
        "OemTableId": bytes(8), "TableLength": 0, "TableSignature": b"APIC",
    }]
    acpi["Patch"] = [pm_profile_patch()] if laptop(identity["SystemProductName"]) else []

    booter = config["Booter"]
    booter["MmioWhitelist"] = []
    booter["Patch"] = []
    booter["Quirks"].update({
        "AvoidRuntimeDefrag": True, "DevirtualiseMmio": True, "EnableSafeModeSlide": True,
        "EnableWriteUnprotector": False, "ProtectUefiServices": True, "ProvideCustomSlide": True,
        "RebuildAppleMemoryMap": True, "SetupVirtualMap": True, "SyncRuntimePermissions": True,
        "ResizeAppleGpuBars": -1,
    })

    config["DeviceProperties"] = {"Add": {}, "Delete": {}}

    kernel = config["Kernel"]
    kernel["Add"] = [kext(name) for name in KEXT_ZIPS]
    kernel["Block"] = []
    kernel["Force"] = []
    kernel["Patch"] = [{
        "Arch": "x86_64", "Base": "_xcpm_bootstrap", "Count": 1, "Enabled": True,
        "Comment": "Disable XCPM: treat every CPU model as unsupported (xcpm_mode=0), 25G241",
        "Find": bytes.fromhex("4183fc690f87e8000000"), "Replace": bytes.fromhex("4183fc6990e9e8000000"),
        "Identifier": "kernel", "Limit": 0, "Mask": b"", "ReplaceMask": b"",
        "MinKernel": "25.6.0", "MaxKernel": "25.6.99", "Skip": 0,
    }]
    # Lunar Lake (family 6, model 0xBD) is unknown to macOS; present Comet Lake (0xA0655) as for Alder Lake.
    kernel["Emulate"].update({
        "Cpuid1Data": bytes.fromhex("55060A00000000000000000000000000"),
        "Cpuid1Mask": bytes.fromhex("FFFFFFFF000000000000000000000000"),
        "DummyPowerManagement": False,
    })
    kernel["Quirks"].update({
        "AppleCpuPmCfgLock": False, "AppleXcpmCfgLock": True, "DisableIoMapper": True,
        "DisableLinkeditJettison": True, "PanicNoKextDump": True, "PowerTimeoutKernelPanic": True,
        "ProvideCurrentCpuInfo": True, "XhciPortLimit": False, "CustomSMBIOSGuid": True,
    })

    misc = config["Misc"]
    misc["Boot"].update({"HideAuxiliary": False, "PickerMode": "Builtin", "ShowPicker": True, "Timeout": 5})
    misc["Debug"].update({
        "AppleDebug": False, "ApplePanic": True, "DisableWatchDog": True,
        "DisplayLevel": 2147483650, "SysReport": False, "Target": 65,
    })
    misc["Security"].update({
        "AllowSetDefault": True, "ExposeSensitiveData": 6, "ScanPolicy": 0,
        "SecureBootModel": "Disabled", "Vault": "Optional",
    })
    misc["Entries"] = []
    misc["Tools"] = [{
        "Arguments": "", "Auxiliary": False, "Comment": "UEFI shell", "Enabled": True,
        "Flavour": "OpenShell:UEFIShell:Shell", "FullNvramAccess": False, "Name": "UEFI Shell",
        "Path": "OpenShell.efi", "RealPath": False, "TextMode": False,
    }]

    apple = config["NVRAM"]["Add"]["7C436110-AB2A-4BBB-A880-FE41995C9F82"]
    apple["boot-args"] = BOOT_ARGS
    # SIP 0x27f: the csrutil-disable set 0x7f plus CSR_ALLOW_UNAPPROVED_KEXTS (0x200), so a rebuilt AuxKC
    # kext (stage-auxkc.py) loads without a Privacy & Security approval per CDHash. Cost: any kext loads
    # without consent. Undo: 0x7f (7f000000). Listed in Delete so OpenCore writes it on every boot.
    apple["csr-active-config"] = (0x27F).to_bytes(4, "little")
    # Sample.plist ships Russian; delete the stored value too, or the old one is kept.
    apple["prev-lang:kbd"] = b"en-US:0"
    deleted = config["NVRAM"]["Delete"]["7C436110-AB2A-4BBB-A880-FE41995C9F82"]
    deleted.append("prev-lang:kbd")
    deleted.append("csr-active-config")
    # Keep a boot-args value set from macOS or Linux; BOOT_ARGS applies only when none is stored.
    deleted.remove("boot-args")
    config["NVRAM"]["WriteFlash"] = True

    platform = config["PlatformInfo"]
    platform["Automatic"] = True
    platform["Generic"].update(identity)
    platform["Generic"]["SpoofVendor"] = True
    platform.update({"UpdateDataHub": True, "UpdateNVRAM": True, "UpdateSMBIOS": True, "UpdateSMBIOSMode": "Custom"})

    uefi = config["UEFI"]
    uefi["Drivers"] = [
        {"Arguments": "", "Comment": name, "Enabled": True, "HideVerbose": False, "LoadEarly": False, "Path": name}
        for name in DRIVERS
    ]
    uefi["Output"]["ProvideConsoleGop"] = True
    uefi["Output"]["Resolution"] = RESOLUTION
    uefi["Quirks"].update({"RequestBootVarRouting": True, "ReleaseUsbOwnership": False})


def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    if argv[:1] == ["patch-opencore"]:
        patch = argparse.ArgumentParser(prog="build-efi.py patch-opencore",
                                        description="Apply the #676 fix to a stock OpenCore 1.0.8 DEBUG OpenCore.efi.")
        patch.add_argument("input", help="stock OpenCore.efi")
        patch.add_argument("output", help="fixed OpenCore.efi to write")
        args = patch.parse_args(argv[1:])
        with open(args.input, "rb") as stream:
            fixed = fix_opencore_676(stream.read())
        with open(args.output, "wb") as stream:
            stream.write(fixed)
        print(f"{args.output}: sha256 {OPENCORE_676_SHA256}")
        return
    parser = argparse.ArgumentParser(prog="build-efi.py", description=__doc__.split("\n\n")[0],
                                     epilog="build-efi.py patch-opencore IN OUT applies the #676 fix to one file.")
    parser.add_argument("name", help="new directory under private/ for this EFI, e.g. efi-001")
    parser.add_argument("--identity", metavar="FILE",
                        help="identity plist to build from instead of private/smbios.plist")
    parser.add_argument("--new-identity", action="store_true",
                        help="mint a new SMBIOS identity with macserial when private/smbios.plist is absent")
    parser.add_argument("--model", help="with --new-identity, the SMBIOS model to mint (required); otherwise a "
                                        "check that the identity file is this model (the model is the file's)")
    args = parser.parse_args(argv)
    if not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9._-]*", args.name):
        parser.error(f"name must be one plain directory name: {args.name!r}")
    target = os.path.join(PRIVATE, args.name)
    if os.path.exists(target):
        sys.exit(f"error: {target} already exists; choose a new name for each experiment")
    source = args.identity or SMBIOS
    identity = None
    if args.new_identity:
        if args.identity:
            parser.error("--new-identity mints into private/smbios.plist and takes no --identity")
        if os.path.exists(SMBIOS):
            sys.exit(f"error: {SMBIOS} exists; --new-identity only mints one where there is none")
        if not args.model:
            parser.error("--new-identity needs --model: there is no default model")
    elif not os.path.exists(source):
        sys.exit(f"error: {source} is missing. On the Surface, tools/bigsurf.py bootstrap extracts the identity "
                 "from the live ESP; pass --new-identity --model MODEL only to mint a new one (a different Mac to "
                 "Apple)")
    else:
        identity = load_identity(source, args.model)
    model = identity["SystemProductName"] if identity else args.model
    print(f"identity: {model} {'minted into ' + SMBIOS if identity is None else 'from ' + source}; ACPI.Patch: "
          f"CNVi reset{' and FADT profile 8 -> 2 (laptop model)' if laptop(model) else ''}")

    cnvi_patches = []
    try:
        runpy.run_path(os.path.join(ROOT, "acpi", "cnvi.py"))["add_reset_patches"](cnvi_patches)
    except (OSError, ValueError) as error:
        sys.exit(f"error: CNVi reset firmware: {error}")
    opencore = unpack()
    if identity is None:
        identity = mint(opencore, args.model)
    efi = os.path.join(target, "EFI")
    oc = os.path.join(efi, "OC")
    shutil.copytree(os.path.join(opencore, "X64", "EFI", "BOOT"), os.path.join(efi, "BOOT"))
    for folder in ["ACPI", "Drivers", "Kexts", "Tools"]:
        os.makedirs(os.path.join(oc, folder))
    with open(os.path.join(opencore, "X64", "EFI", "OC", "OpenCore.efi"), "rb") as stream:
        stock = stream.read()
    with open(os.path.join(oc, "OpenCore.efi"), "wb") as stream:
        stream.write(fix_opencore_676(stock))
    for name in DRIVERS:
        # Drivers not shipped with OpenCore, such as Apple's HfsPlus.efi, come from downloads/.
        source = os.path.join(opencore, "X64", "EFI", "OC", "Drivers", name)
        if not os.path.exists(source):
            source = os.path.join(DOWNLOADS, name)
        shutil.copy2(source, os.path.join(oc, "Drivers"))
    shutil.copy2(os.path.join(opencore, "X64", "EFI", "OC", "Tools", "OpenShell.efi"), os.path.join(oc, "Tools"))
    for name, archive in KEXT_ZIPS.items():
        bundle = os.path.join(BUILD, archive[:-4], f"{name}.kext")
        if not os.path.isdir(bundle):
            bundle = os.path.join(BUILD, archive[:-4], "Kexts", f"{name}.kext")
        shutil.copytree(bundle, os.path.join(oc, "Kexts", f"{name}.kext"))

    for name in SSDTS:
        run("iasl", "-p", os.path.join(oc, "ACPI", name), os.path.join(ROOT, "acpi", f"{name}.dsl"))
    run(sys.executable, "-I", os.path.join(ROOT, "tools", "make-madt.py"), RAW_MADT, os.path.join(oc, "ACPI", "APIC.aml"))

    with open(os.path.join(opencore, "Docs", "Sample.plist"), "rb") as source:
        config = plistlib.load(source)
    configure(config, identity)
    config["ACPI"]["Patch"].extend(cnvi_patches)
    config_path = os.path.join(oc, "config.plist")
    with open(config_path, "wb") as output:
        plistlib.dump(config, output)

    ocvalidate = os.path.join(opencore, "Utilities", "ocvalidate", "ocvalidate")
    os.chmod(ocvalidate, 0o755)
    result = subprocess.run([ocvalidate, config_path], capture_output=True, text=True)
    print(result.stdout.strip())
    if result.returncode != 0:
        sys.exit("error: ocvalidate reported problems")
    print(f"EFI written to {efi}")


if __name__ == "__main__":
    main()
