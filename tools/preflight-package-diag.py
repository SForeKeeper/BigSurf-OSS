#!/usr/bin/env python3
"""Verify the captured kernel and emit PackageMapDiag's runtime contract.

Usage: preflight-package-diag.py BootKernelExtensions.kc --header OUTPUT/KernelContract.hpp
Only the original collection is accepted, never the disassembler-only header view.
"""
import argparse
import hashlib
import json
from pathlib import Path
import struct
import uuid

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_PROFILE = ROOT / "diagnostics/PackageMapDiag/kernel-profile.json"


class MachO:
    def __init__(self, data):
        self.data = data
        top = self.commands(0)
        entries = []
        for cmd, pos, size in top:
            if cmd == 0x80000035:
                _, offset, name_offset, _ = self.unpack("<QQII", pos + 8)
                if not 32 <= name_offset < size:
                    raise ValueError("invalid fileset entry")
                name = self.bytes(pos + name_offset, size - name_offset).split(b"\0")[0]
                if name == b"com.apple.kernel":
                    entries.append(offset)
        if len(entries) != 1:
            raise ValueError("expected one embedded com.apple.kernel")
        self.commands_kernel = self.commands(entries[0])
        self.segments = []
        self.symbols = {}
        self.uuid = None
        for cmd, pos, size in self.commands_kernel:
            if cmd == 0x1B:
                self.uuid = str(uuid.UUID(bytes=self.bytes(pos + 8, 16))).upper()
            elif cmd == 0x19:
                name, va, vsize, fileoff, fsize = self.unpack("<16sQQQQ", pos + 8)
                self.bytes(fileoff, fsize)
                self.segments.append((va, vsize, fileoff, fsize))
            elif cmd == 2:
                symoff, count, stroff, strsize = self.unpack("<4I", pos + 8)
                strings = self.bytes(stroff, strsize)
                self.bytes(symoff, count * 16)
                for i in range(count):
                    strx, kind, section, desc, value = self.unpack("<IBBHQ", symoff + i * 16)
                    if kind & 0xE0 or (kind & 0x0E) != 0x0E:
                        continue
                    if strx >= len(strings):
                        raise ValueError("invalid symbol string offset")
                    end = strings.find(b"\0", strx)
                    if end < 0:
                        raise ValueError("unterminated symbol name")
                    name = strings[strx:end].decode("ascii")
                    if name in self.symbols and self.symbols[name] != value:
                        raise ValueError(f"ambiguous kernel symbol {name}")
                    self.symbols[name] = value
        if self.uuid is None or not self.symbols:
            raise ValueError("missing embedded UUID or symbols")

    def bytes(self, offset, length):
        if offset < 0 or length < 0 or offset + length > len(self.data):
            raise ValueError("Mach-O field outside file")
        return self.data[offset:offset + length]

    def unpack(self, fmt, offset):
        return struct.unpack(fmt, self.bytes(offset, struct.calcsize(fmt)))

    def commands(self, offset):
        magic, cpu, subtype, kind, count, size, flags, reserved = self.unpack("<8I", offset)
        if magic != 0xFEEDFACF or cpu != 0x01000007:
            raise ValueError("expected x86_64 Mach-O")
        end = offset + 32 + size
        self.bytes(offset + 32, size)
        pos = offset + 32
        result = []
        for _ in range(count):
            cmd, length = self.unpack("<II", pos)
            if length < 8 or pos + length > end:
                raise ValueError("invalid load command size")
            result.append((cmd, pos, length))
            pos += length
        if pos != end:
            raise ValueError("load-command size mismatch")
        return result

    def read_virtual(self, address, length):
        for va, vsize, fileoff, fsize in self.segments:
            if va <= address and address + length <= va + fsize:
                return self.bytes(fileoff + address - va, length)
        raise ValueError(f"virtual address not backed by file: {address:#x}")

    def contains(self, address, length):
        return any(va <= address and address + length <= va + vsize
                   for va, vsize, _, _ in self.segments)


def verify(data, profile):
    if hashlib.sha256(data).hexdigest() != profile["kc_sha256"]:
        raise ValueError("collection SHA-256 does not match the reviewed kernel")
    image = MachO(data)
    if image.uuid != profile["uuid"]:
        raise ValueError("embedded kernel UUID mismatch")
    for spec in profile["symbols"]:
        address = image.symbols.get(spec["name"])
        if address is None or not image.contains(address, spec.get("width", 1)):
            raise ValueError(f"missing/out-of-range symbol {spec['name']}")
        for check in spec.get("checks", []):
            expected = bytes.fromhex(check["bytes"])
            if not 1 <= len(expected) <= 64:
                raise ValueError("instruction check must contain 1..64 bytes")
            if image.read_virtual(address + check["offset"], len(expected)) != expected:
                raise ValueError(f"instruction mismatch: {spec['name']}+{check['offset']:#x}")
    interrupt = image.symbols["_interrupt"]
    package_offset = struct.unpack("<I", image.read_virtual(interrupt + 0x58, 4))[0]
    idle_offset = image.read_virtual(interrupt + 0x5E, 1)[0]
    if (package_offset, idle_offset) != (profile["package_offset"], profile["idle_offset"]):
        raise ValueError("profile field offsets do not match the faulting instructions")
    # Validate the RIP-relative registry references, not just magic offsets.
    for reference in profile["references"]:
        origin = image.symbols[reference["symbol"]] + reference["offset"]
        displacement = struct.unpack("<i", image.read_virtual(origin + reference["disp_offset"], 4))[0]
        if origin + reference["length"] + displacement != image.symbols[reference["target"]]:
            raise ValueError(f"RIP-relative reference mismatch: {reference['symbol']}")
    return image


def header(profile):
    specs = profile["symbols"]
    ids = [spec["id"] for spec in specs]
    if len(set(ids)) != len(ids) or not all(s.isidentifier() and s.isascii() for s in ids):
        raise ValueError("invalid symbol identifiers")
    lines = ["// Generated by tools/preflight-package-diag.py; do not edit.",
             "#pragma once", "#include <stdint.h>", "#include <stddef.h>",
             "namespace contract {",
             f'constexpr char KernelUUID[] = "{profile["uuid"]}";',
             f'constexpr char CollectionSHA256[] = "{profile["kc_sha256"]}";',
             f'constexpr uint32_t PackageOffset = {profile["package_offset"]};',
             f'constexpr uint32_t IdleOffset = {profile["idle_offset"]};',
             "enum Symbol : unsigned { " + ", ".join(ids) + ", SymbolCount };",
             "constexpr const char *SymbolNames[] = {"]
    lines += [f'    "{spec["name"]}",' for spec in specs]
    lines += ["};", "struct Check { Symbol symbol; uint32_t offset; uint8_t length; uint8_t bytes[64]; };",
              "constexpr Check Checks[] = {"]
    for spec in specs:
        for check in spec.get("checks", []):
            values = bytes.fromhex(check["bytes"])
            text = ", ".join(f"0x{b:02x}" for b in values)
            lines.append(f'    {{ {spec["id"]}, {check["offset"]}, {len(values)}, {{ {text} }} }},')
    lines += ["};", "constexpr size_t CheckCount = sizeof(Checks) / sizeof(Checks[0]);", "}", ""]
    return "\n".join(lines)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("kernel", type=Path)
    parser.add_argument("--profile", type=Path, default=DEFAULT_PROFILE)
    parser.add_argument("--header", type=Path)
    args = parser.parse_args()
    try:
        profile = json.loads(args.profile.read_text())
        image = verify(args.kernel.read_bytes(), profile)
        if args.header:
            # A fresh build directory prevents silently reusing a stale contract.
            with args.header.open("x") as output:
                output.write(header(profile))
        print(f"Verified kernel {image.uuid}: {len(profile['symbols'])} symbols; "
              "package pointer +0x15c0, idle field +0x50, CPU slots 64-bit/count 32-bit")
    except (OSError, ValueError, KeyError, struct.error) as error:
        parser.exit(1, f"preflight failed: {error}\n")


if __name__ == "__main__":
    main()
