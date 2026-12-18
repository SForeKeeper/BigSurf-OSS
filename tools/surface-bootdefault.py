#!/usr/bin/env python3
"""OpenCore's default boot entry (OCBt0080) in a form that survives USB port moves. Run with python3 -I.

  build <old> [--out FILE]   the short form of a saved load option: the same attributes, description
                             and optional data, the device path from its HD node on (the hardware
                             nodes before it dropped), FilePathListLength corrected. Prints hex,
                             sha256 and the decoded path, and with --out writes the hex for
                             tools/surface-bootdefault.ps1 -Write.
  decode <hex|file>          decode a load option.

<old> is a file holding an `nvram NAME` line (NAME<TAB>value, other bytes as %xx) or one line of hex.

OpenCore expands such a value: OcFixAppleBootDevicePath cannot locate its first node, so
AddBootEntryFromBootOption takes the "short-form (prefix)" branch (BootEntryManagement.c 1441-1458),
and OcGetNextLoadOptionDevicePath -> BmExpandPartitionDevicePath (OcDevicePathLib/ExpandDevicePath.c)
finds the block device whose HD node has the same GPT signature and partition number, wherever
the disk is attached.
"""

import argparse
import hashlib
from pathlib import Path
import re
import struct
import sys
import uuid

BOOT_EFI = '\\System\\Library\\CoreServices\\boot.efi'
APFS_VENDOR = uuid.UUID('BE74FCF7-0B7C-49F3-9147-01F4042E6842')


class Refusal(Exception):
    pass


def read_value(text):
    """Bytes of an `nvram` line or of one line of hex."""
    text = text.strip()
    if re.fullmatch(r'(?:[0-9a-fA-F]{2})+', text):
        return bytes.fromhex(text)
    if '\t' not in text:
        raise Refusal('input is neither hex nor an `nvram NAME` line')
    value = text.split('\t', 1)[1]
    out, i = bytearray(), 0
    while i < len(value):
        if value[i] == '%' and re.fullmatch(r'[0-9a-fA-F]{2}', value[i + 1:i + 3]):
            out.append(int(value[i + 1:i + 3], 16))
            i += 3
        else:
            out += value[i].encode('latin-1')
            i += 1
    return bytes(out)


def parse(blob):
    """(attributes, description bytes incl. NUL, [(type, subtype, node bytes)], optional data)
    of an EFI_LOAD_OPTION; the node list ends with the End node."""
    if len(blob) < 6:
        raise Refusal('load option shorter than its header')
    attributes, length = struct.unpack_from('<IH', blob, 0)
    i = 6
    while True:
        if i + 2 > len(blob):
            raise Refusal('description is not terminated')
        if blob[i:i + 2] == b'\0\0':
            break
        i += 2
    description = blob[6:i + 2]
    start, end = i + 2, i + 2 + length
    if end > len(blob):
        raise Refusal('FilePathListLength runs past the value')
    nodes, j = [], start
    while True:
        if j + 4 > end:
            raise Refusal('device path has no End node within FilePathListLength')
        kind, sub, size = struct.unpack_from('<BBH', blob, j)
        if size < 4 or j + size > end:
            raise Refusal(f'node at {j} has bad length {size}')
        nodes.append((kind, sub, blob[j:j + size]))
        j += size
        if (kind, sub) == (0x7f, 0xff):
            break
    if j != end:
        raise Refusal('device path holds more than one instance')
    return attributes, description, nodes, blob[end:]


def node_text(kind, sub, node):
    body = node[4:]
    if (kind, sub) == (2, 1):
        hid, uid = struct.unpack_from('<II', body)
        if hid == 0x0a0341d0:
            return f'PciRoot(0x{uid:X})'
        return f'Acpi(0x{hid:08X},0x{uid:X})'
    if (kind, sub) == (1, 1):
        return f'Pci(0x{body[1]:X},0x{body[0]:X})'
    if (kind, sub) == (3, 5):
        return f'USB(0x{body[0]:X},0x{body[1]:X})'
    if (kind, sub) == (3, 0x17) or (kind, sub, len(node)) == (3, 0x16, 16):
        # NVM Express Namespace; 0x16 with this length is Apple's subtype for it (surface.py hardware_nodes)
        namespace = struct.unpack_from('<I', body)[0]
        return f'NVMe(0x{namespace:X},' + '-'.join(f'{b:02X}' for b in reversed(body[4:12])) + ')'
    if (kind, sub) == (4, 1):
        number, first, size = struct.unpack_from('<IQQ', body)
        signature, mbr_type, sig_type = body[20:36], body[36], body[37]
        if (mbr_type, sig_type) == (2, 2):
            return f'HD({number},GPT,{str(uuid.UUID(bytes_le=signature)).upper()},0x{first:X},0x{size:X})'
        return f'HD({number},{mbr_type},{sig_type},{signature.hex()},0x{first:X},0x{size:X})'
    if (kind, sub) == (4, 3):
        vendor = uuid.UUID(bytes_le=body[:16])
        return f'VenMedia({str(vendor).upper()},{body[16:].hex().upper()})'
    if (kind, sub) == (4, 4):
        return body.decode('utf-16le').rstrip('\0')
    if (kind, sub) == (0x7f, 0xff):
        return 'End'
    return f'Path({kind},{sub},{body.hex().upper()})'


def decode(blob):
    attributes, description, nodes, optional = parse(blob)
    path = '/'.join(node_text(*n) for n in nodes[:-1])
    return (f'attributes=0x{attributes:X} description={description[:-2].decode("utf-16le")!r} '
            f'FilePathListLength={sum(len(n[2]) for n in nodes)} path={path} optional={optional.hex() or "none"}')


def hd_guid(node):
    return uuid.UUID(bytes_le=node[24:40])


def file_path(nodes):
    return ''.join(node_text(*n) for n in nodes if (n[0], n[1]) == (4, 4))


def short_form(blob):
    """The same load option with the device path cut to start at its HD node."""
    attributes, description, nodes, optional = parse(blob)
    hd = [i for i, n in enumerate(nodes) if (n[0], n[1]) == (4, 1)]
    if len(hd) != 1:
        raise Refusal(f'device path has {len(hd)} HD nodes, not one')
    node = nodes[hd[0]][2]
    if len(node) != 42 or (node[40], node[41]) != (2, 2):
        raise Refusal('HD node is not a GPT partition with a GUID signature')
    tail = nodes[hd[0]:]
    if any(k != 4 for k, _, _ in tail[1:-1]):
        raise Refusal('a non-media node follows the HD node')
    if not file_path(tail).endswith(BOOT_EFI):
        raise Refusal(f'file path {file_path(tail)!r} does not end in {BOOT_EFI}')
    path = b''.join(n[2] for n in tail)
    return struct.pack('<IH', attributes, len(path)) + description + path + optional


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest='command', required=True)
    b = sub.add_parser('build')
    b.add_argument('old', type=Path)
    b.add_argument('--out', type=Path)
    d = sub.add_parser('decode')
    d.add_argument('value')
    args = parser.parse_args(argv)
    try:
        if args.command == 'decode':
            source = Path(args.value)
            text = source.read_text() if source.is_file() else args.value
            print(decode(read_value(text)))
            return 0
        old = read_value(args.old.read_text())
        new = short_form(old)
        print(f'old sha256={hashlib.sha256(old).hexdigest()} {decode(old)}')
        print(f'new sha256={hashlib.sha256(new).hexdigest()} {decode(new)}')
        print(new.hex())
        if args.out:
            args.out.write_text(new.hex())
            print(f'wrote {args.out}')
        return 0
    except Refusal as error:
        print(f'refused: {error}', file=sys.stderr)
        return 1


if __name__ == '__main__':
    sys.exit(main())
