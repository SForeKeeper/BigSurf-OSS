#!/usr/bin/env python3
"""Verify one scratch block on mounted NVMe media beneath a CM-mapped PCI root.

Save the JSON from 'check' off the tested volume. After eject and physical
removal, 'retired' looks up the same registry IDs in the same boot.
"""
import argparse
import fcntl
import hashlib
import json
import os
import plistlib
import re
import secrets
import subprocess
import sys


def plist(*command):
    return plistlib.loads(subprocess.check_output(command))


def walk(nodes):
    for node in nodes:
        yield node
        yield from walk(node.get("IORegistryEntryChildren", ()))


def physical_disk(volume):
    # An APFS volume's parent is a synthesized container. Its physical
    # store identifies the namespace that the NVMe controller publishes.
    if volume.get("FilesystemType") == "apfs":
        stores = volume.get("APFSPhysicalStores", [])
        if len(stores) != 1:
            raise ValueError("the scratch volume must have one physical store")
        volume = plist("/usr/sbin/diskutil", "info", "-plist", stores[0]["APFSPhysicalStore"])
    return volume["DeviceIdentifier"] if volume["WholeDisk"] else volume["ParentWholeDisk"]


def nvme_services(nodes, root_id, disk):
    roots = [n for n in nodes if n["IORegistryEntryID"] == root_id and n["IOObjectClass"] == "IOPCIDevice"]
    # Each CM reports the root nub it retained at start. ACPI entry names
    # and PCI bridge names can differ for the same TRP.
    for cm in nodes:
        if cm["IOObjectClass"] != "BigSurfThunderbolt":
            continue
        inventory = cm.get("cm-tunnels", {})
        if not inventory.get("inventory-valid"):
            continue
        if any(isinstance(t, dict) and t.get("protocol") == "PCIe" and
               t.get("source-route") == 0 and t.get("endpoints-enabled") and
               t.get("trp-registry-id") == root_id for t in inventory.values()):
            break
    else:
        raise ValueError("no enabled root PCIe tunnel maps to the selected TRP")
    for endpoint in walk(roots):
        if (endpoint["IOObjectClass"] != "IOPCIDevice" or
                endpoint.get("class-code") != (0x010802).to_bytes(4, "little")):
            continue
        for driver in endpoint.get("IORegistryEntryChildren", ()):
            if driver["IOObjectClass"] != "IONVMeController":
                continue
            for media in walk([driver]):
                if media["IOObjectClass"] == "IOMedia" and media.get("Whole") and media.get("BSD Name") == disk:
                    return [n["IORegistryEntryID"] for n in (endpoint, driver, media)]
    raise ValueError(f"{disk} is missing from the NVMe controller subtree of TRP {root_id:#x}")


def scratch_block(directory):
    # Pin the verified mount with a directory descriptor. A forced unmount
    # must never redirect the write or cleanup into the underlying directory.
    name = ".bigsurf-nvme-" + secrets.token_hex(12)
    fd = os.open(name, os.O_RDWR | os.O_CREAT | os.O_EXCL, 0o600, dir_fd=directory)
    try:
        os.unlink(name, dir_fd=directory)
        data = bytes(range(256)) * 16
        fcntl.fcntl(fd, fcntl.F_NOCACHE, 1)
        if os.write(fd, data) != len(data):
            raise OSError("short scratch write")
        fcntl.fcntl(fd, fcntl.F_FULLFSYNC)
        readback = os.pread(fd, len(data), 0)
        if readback != data:
            raise ValueError("4096-byte scratch readback differs")
        return hashlib.sha256(readback).hexdigest()
    finally:
        os.close(fd)


def check(root_id, mount):
    mount = os.path.realpath(mount)
    directory = os.open(mount, os.O_RDONLY | os.O_DIRECTORY)
    try:
        volume = plist("/usr/sbin/diskutil", "info", "-plist", mount)
        if volume.get("MountPoint") != mount or os.fstat(directory).st_dev != os.stat(volume["DeviceNode"]).st_rdev:
            raise ValueError("specify the mount point of the writable scratch volume")
        disk = physical_disk(volume)
        nodes = list(walk(plist("/usr/sbin/ioreg", "-a", "-r", "-c", "IOPCIDevice")))
        endpoint, driver, media = nvme_services(nodes, root_id, disk)
        return {"trp": root_id, "endpoint": endpoint, "controller": driver, "media": media,
                "whole_disk": disk, "volume": volume["DeviceIdentifier"], "sha256": scratch_block(directory)}
    finally:
        os.close(directory)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    check_args = commands.add_parser("check", help="write and read one 4096-byte scratch file")
    check_args.add_argument("trp", type=lambda s: int(s, 0), help="trp-registry-id from cm-tunnels")
    check_args.add_argument("mount", help="mount point on the external namespace")
    commands.add_parser("retired", help="check the IDs recorded before eject").add_argument("reading")
    args = parser.parse_args()
    boot = subprocess.check_output(["/usr/sbin/sysctl", "-n", "kern.bootsessionuuid"], text=True).strip()
    if args.command == "check":
        print(json.dumps(dict(check(args.trp, args.mount), boot=boot)))
    else:
        with open(args.reading) as report:
            before = json.load(report)
        # Look across IOService: an orphaned controller or media object can
        # outlive its original PCI subtree. The plain tree lists IDs only
        # with class and lifecycle metadata, without reading device properties.
        tree = subprocess.check_output(["/usr/sbin/ioreg", "-p", "IOService", "-w", "0"])
        ids = {int(i, 16) for i in re.findall(rb"<class [^,\n]+, id (0x[0-9a-fA-F]+),", tree)}
        if before["boot"] != boot or before["trp"] not in ids:
            raise ValueError("the recorded boot and TRP are required for the unplug check")
        for key in ("endpoint", "controller", "media"):
            if before[key] in ids:
                raise ValueError(f"the recorded {key} is still published")
        print("NVMe endpoint, controller and whole media retired")


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, KeyError, subprocess.CalledProcessError) as error:
        sys.exit(str(error))
