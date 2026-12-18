#!/usr/bin/env python3
"""Rewrite an x2APIC-only MADT with classic Local APIC entries for macOS.

The Surface Pro 11 (Intel) firmware lists its CPUs only as Processor Local
x2APIC (type 9) entries and its NMI only as Local x2APIC NMI (type 10).
macOS expects Processor Local APIC (type 0) and Local APIC NMI (type 4)
entries. Every APIC ID and UID here fits in one byte, so convert them and
copy all other subtables unchanged.

Usage: make-madt.py <raw APIC table> <output .aml>
"""
import struct
import sys

HEADER_LEN = 0x2C


def convert(raw):
    if raw[:4] != b"APIC":
        sys.exit("error: input is not an APIC table")
    length = struct.unpack_from("<I", raw, 4)[0]
    if length != len(raw):
        sys.exit(f"error: table length {length} does not match file size {len(raw)}")

    body = bytearray()
    offset = HEADER_LEN
    while offset < length:
        kind, size = raw[offset], raw[offset + 1]
        entry = raw[offset:offset + size]
        if kind == 9:
            apic_id, flags, uid = struct.unpack_from("<III", entry, 4)
            if apic_id > 0xFE or uid > 0xFE:
                sys.exit(f"error: x2APIC ID {apic_id:#x} or UID {uid:#x} does not fit a Local APIC entry")
            body += struct.pack("<BBBBI", 0, 8, uid, apic_id, flags)
        elif kind == 10:
            flags, uid, lint = struct.unpack_from("<HIB", entry, 2)
            uid = 0xFF if uid == 0xFFFFFFFF else uid
            if uid > 0xFF:
                sys.exit(f"error: x2APIC NMI UID {uid:#x} does not fit a Local APIC NMI entry")
            body += struct.pack("<BBBHB", 4, 6, uid, flags, lint)
        else:
            body += entry
        offset += size

    table = bytearray(raw[:HEADER_LEN]) + body
    struct.pack_into("<I", table, 4, len(table))
    table[9] = 0
    table[9] = (-sum(table)) & 0xFF
    return bytes(table)


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__.strip().splitlines()[-1])
    with open(sys.argv[1], "rb") as source:
        table = convert(source.read())
    with open(sys.argv[2], "wb") as output:
        output.write(table)


if __name__ == "__main__":
    main()
