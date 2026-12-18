# SPDX-License-Identifier: GPL-2.0-or-later
"""Generate OpenCore's paired CNVi patches from the target's firmware dump.

The AppleACPIPlatform 25G241 catalog pass opens unconditional USB scopes before
the DSDT creates their devices. Keep the port bodies in firmware and defer each
scope until its device exists. The two tables share the reset mode through BRMD
so an ESP retained across a firmware update cannot arm a half-patched reset.
"""
from hashlib import sha256
import os
from pathlib import Path


# The Intel 831W firmware fills these DWORD operands at boot. The two Linux
# dumps differ here and in the ACPI checksum. In DSDT order these are FNVS,
# TCNB, IPNB, IGNB, HBNB, GNVS, PNVB and CNVS. The SSDT relocates CNNV.
# OpenCore matches every other byte, including all NameStrings and opcodes.
DSDT = (b'DSDT', b'LNL     ', 0x35e73,
        'a1f1c99eb863d812f233d4502e8466c2a1de541591af076428fb6b821c65e9d1',
        (0x17ca, 0x18be, 0x18d0, 0x18f4, 0x1906, 0x1c3b, 0x2ace, 0x1145e))
CNV = (b'SSDT', b'Cnv_Ssdt', 0x689b,
       '5cf05d6ef0db6519117433a284667b9d7d092f5de99820c27f117f1db473ed80',
       (0x10cf,))
COMMENTS = ('CNVi: guard firmware USB port scopes', 'CNVi: remember the initial Bluetooth GPIO level')


def firmware(directory, spec):
    signature, table_id, length, digest, addresses = spec
    candidates = []
    for path in sorted(directory.glob(signature.decode() + '*')):
        raw = path.read_bytes()
        if raw[:4] == signature and raw[16:24] == table_id:
            candidates.append(raw)
    if len(candidates) != 1:
        raise ValueError(f'{directory}: expected one {table_id!r} {signature!r}, found {len(candidates)}')
    raw, = candidates
    if len(raw) != length or int.from_bytes(raw[4:8], 'little') != length or sum(raw) % 256:
        raise ValueError(f'{table_id!r}: invalid table length or checksum')
    mask = bytearray(b'\xff' * length)
    mask[9] = 0
    for offset in addresses:
        mask[offset:offset + 4] = bytes(4)
    find = bytes(b & m for b, m in zip(raw, mask))
    if sha256(find).hexdigest() != digest:
        raise ValueError(f'{table_id!r}: unrecognized firmware AML')
    return raw, find, bytes(mask)


def pkg_length(body_length):
    for width, limit in ((1, 64), (2, 4096), (3, 1048576)):
        length = body_length + width
        if length < limit:
            if width == 1:
                return bytes([length])
            return bytes([((width - 1) << 6) | (length & 15)]) + (length >> 4).to_bytes(width - 1, 'little')
    raise ValueError('AML package exceeds the supported table size')


def package(opcode, body):
    return bytes([opcode]) + pkg_length(len(body)) + body


def package_bounds(table, offset):
    lead = table[offset + 1]
    extra = lead >> 6
    length = lead if not extra else (lead & 15) | (int.from_bytes(table[offset + 2:offset + 2 + extra], 'little') << 4)
    return offset + 2 + extra, offset + 1 + length


def offset_of(table, term, start=0, end=None):
    end = len(table) if end is None else end
    if table.count(term, start, end) != 1:
        raise ValueError(f'expected one {term!r} in the firmware package')
    return table.index(term, start, end)


def fixed_dsdt(raw):
    # The pinned DSDT nests Device(CNVW) > PowerResource(WRST) > Method(_RST).
    # The Bluetooth sibling also has WRST._RST and its own independent RSTT.
    dev = offset_of(raw, b'\x5b\x82\x45\x22CNVW') + 1
    start, end = package_bounds(raw, dev)
    power = offset_of(raw, b'\x5b\x84\x4e\x11WRST', start, end) + 1
    pstart, pend = package_bounds(raw, power)
    method = offset_of(raw, b'\x14\x4d\x0f_RST\x00', pstart, pend)
    mstart, mend = package_bounds(raw, method)
    mode = offset_of(raw, b'\x08RSTT\x00', start, power) + 1
    gate = b'\x5b\x12RSTT\x00\x93RSTT\x01'
    armed = offset_of(raw, gate, mstart, mend)
    predicate = offset_of(raw, b'\xa0\x13\x93GBTR\x01BTRK\x00', mstart, mend) + 2
    table = bytearray(raw)
    table[mode:mode + 4] = b'BRMD'
    table[armed:armed + len(gate)] = gate.replace(b'RSTT', b'BRMD')
    # If (Store (GBTR (), Local2)) retains the one-bit GPIO value even on
    # strict interpreters. The original low branch left Local2 uninitialized.
    table[predicate:predicate + 6] = b'\x70GBTR\x62'
    return table


def fixed_cnv(raw):
    hub = b'_SB_PC00XHCIRHUB'
    first = offset_of(raw, b'\x10\x45\xb7\\/\x05' + hub + b'HS01')
    offset = first
    ports = bytearray()
    for number in range(1, 7):
        start, end = package_bounds(raw, offset)
        name = f'HS{number:02}'.encode()
        path = b'\\/\x05' + hub + name
        if raw[offset] != 0x10 or not raw.startswith(path, start) or end > len(raw):
            raise ValueError(f'expected the OEM USB scope for {name!r}')
        scope = package(0x10, name + raw[start + len(path):end])
        ports.extend(package(0xa0, b'\x5b\x12' + name + b'\x00' + scope))
        offset = end
    if offset != len(raw):
        raise ValueError('unexpected AML after the last USB port')

    # Within the OEM CNVW scope, both tables together publish RSTT as the
    # original DSM-visible integer. A stock DSDT has no BRMD. A stock SSDT
    # cannot see the fixed DSDT's mode under the old name or set it.
    table = bytearray(raw[:first])
    alias = package(0xa0, b'\x5b\x12BRMD\x00\x06BRMDRSTT')
    # The query keeps the other DSM functions available on a partial match.
    # IDSF starts at 0x23; If (CondRefOf (BRMD)) { IDSF[0] = 0x27 }.
    query = b'\x08IDSF\x11\x05\x0a\x02\x00\x00'
    set_mask = b'\x70\x0a\x27\x88IDSF\x00\x00'
    clear_high_byte = b'\x70\x00\x88IDSF\x01\x00'
    old = query + set_mask + clear_high_byte
    pos = offset_of(table, old)
    table[pos:pos + len(old)] = query[:-2] + b'\x23\x00' + package(0xa0, b'\x5b\x12BRMD\x00' + set_mask)
    # Direct function-2 callers also need the paired mode before a write.
    setter = b'\x70CMDP\\/\x04_SB_PC00CNVWRSTT'
    write = offset_of(table, setter)
    guard = b'\x5b\x12\\/\x04_SB_PC00CNVWRSTT'
    set_mode = offset_of(table, guard + b'\x00\xa0\x33', pos, write)
    table[set_mode:set_mode + len(guard)] = guard[:-4] + b'BRMD'
    table[write + len(setter) - 4:write + len(setter)] = b'BRMD'

    # Adding the alias at the start of Scope(CNVW) grows its two enclosing
    # CRFP/CWFC If packages. Sharing the six USB scopes' RHUB prefix pays for
    # this and the presence guards without moving the end of the firmware table.
    parent_start, parent_end = 36, first
    for prefix in (b'\xa0\x4e\x91\x93CRFP\x01', b'\xa0\x4b\x4c\x93CWFC\x01',
                   b'\x10\x42\x4c\\/\x03_SB_PC00CNVW'):
        parent = offset_of(raw, prefix, parent_start, parent_end)
        parent_start, parent_end = package_bounds(raw, parent)
        table[parent + 1:parent_start] = pkg_length(parent_end - parent_start + len(alias))
    method = offset_of(raw, b'\x14\x41\x39IFUN', parent_start, parent_end)
    table[method:method] = alias
    # AppleACPIPlatform 25G241 defers the entire module-level If package in
    # both catalog passes. Only the later execution phase opens RHUB.
    table.extend(package(0xa0, b'\x01' + package(0x10, b'\\/\x04' + hub + ports)))
    if len(table) > len(raw):
        raise ValueError('CNVi repair exceeds firmware table length')
    return table.ljust(len(raw), b'\xa3')


def _has_valid_patch(entries, spec, comment):
    for entry in entries:
        if (entry.get('Comment') != comment or entry.get('Enabled') is not True
                or entry.get('TableSignature') != spec[0] or entry.get('OemTableId') != spec[1]):
            continue
        blobs = [entry.get(key) for key in ('Find', 'Mask', 'Replace', 'ReplaceMask')]
        if not all(isinstance(blob, bytes) and blob for blob in blobs):
            continue
        length = len(blobs[0])
        if (all(len(blob) == length for blob in blobs[1:])
                and type(entry.get('Limit')) is int and type(entry.get('TableLength')) is int
                and length == entry['Limit'] == entry['TableLength']):
            return True
    return False


def add_reset_patches(entries, directory=None):
    """Validate both captures before replacing the owned entries in an ESP config."""
    if directory is None:
        override = os.environ.get('BIGSURF_ACPI_CAPTURE')
        directory = Path(override) if override else Path(__file__).resolve().parents[1] / 'local/acpi'
    else:
        directory = Path(directory)
    if not directory.is_dir():
        # Clones without the firmware ACPI capture rely on the pulled ESP already
        # carrying both enabled CNVi reset patches.
        if all(_has_valid_patch(entries, spec, comment) for spec, comment in ((CNV, COMMENTS[0]), (DSDT, COMMENTS[1]))):
            return []
        raise FileNotFoundError(
            f'CNVi ACPI tables not found at {directory} and required ACPI.Patch entries are missing from config.plist'
        )
    fixes = []
    for spec, transform, comment in ((CNV, fixed_cnv, COMMENTS[0]), (DSDT, fixed_dsdt, COMMENTS[1])):
        raw, find, mask = firmware(directory, spec)
        new = transform(raw)
        if len(raw) != len(new):
            raise ValueError('OpenCore ACPI patches must preserve table size')
        # A full-table Find has exactly one possible offset. The replacement
        # mask keeps live addresses and all unchanged firmware bytes in place.
        changes = bytes(a ^ b for a, b in zip(raw, new))
        fixes.append({
            'Base': '', 'BaseSkip': 0, 'Comment': comment, 'Count': 1, 'Enabled': True,
            'Find': find, 'Limit': len(raw), 'Mask': mask, 'OemTableId': spec[1],
            'Replace': bytes(b & m for b, m in zip(new, changes)), 'ReplaceMask': changes,
            'Skip': 0, 'TableLength': len(raw), 'TableSignature': spec[0],
        })
    previous = [entry for entry in entries if entry.get('Comment') in COMMENTS]
    if previous == fixes:
        return []
    retained = [entry for entry in entries if entry.get('Comment') not in COMMENTS]
    entries[:] = retained + fixes
    return [f"install ACPI.Patch: {entry['Comment']}" for entry in fixes]
