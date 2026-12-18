#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""#47/#45 xe internal I7 (run R0): turn DisplayEarly's
BigSurfEvidence* properties into the inputs of predict_panel.py.

Run: python3 -I kexts/BigSurfXe/tests/kms/panel/r0_inputs.py --ioreg R0/display-early.plist --out R0/inputs
where display-early.plist is `ioreg -a -l -w0 -r -c BigSurfDisplayEarly` from the Surface (read as data with
plistlib only). Writes opregion.bin, vbt.bin, dpcd.bin (a DPCD image from address 0, using the legacy R0
capture ranges laid out at their addresses; only when DPCD was read), registers.txt, and args.txt: the
predict_panel.py arguments --vbt, --dpcd, --regs (CDCLK_CTL, CDCLK PLL enable, squash, SKL_DSSM) and --fw-mn
(DATA_M1, DATA_N1, LINK_M1, LINK_N1 masked to bits 23:0, TU = DATA_M1 bits 30:25 plus one, as intel_get_m_n reads
them).
"""
import argparse
import plistlib
import sys
from pathlib import Path

# Legacy R0 DPCD capture ranges, in capture order.
DPCD_RANGES = [(0x000, 16), (0x010, 16), (0x02e, 1), (0x060, 16), (0x070, 2), (0x090, 1), (0x0b0, 2),
               (0x340, 4), (0x400, 12), (0x700, 4), (0x202, 4), (0x600, 1)]
CDCLK_WORDS = (0x46000, 0x46070, 0x46008, 0x51004)
TU_MASK, TU_SHIFT, MN_MASK = 0x7e000000, 25, 0x00ffffff  # TU_SIZE_MASK, DATA_LINK_M_N_MASK


def find_early(node):
    if isinstance(node, dict):
        if 'BigSurfEvidenceFirmware' in node:
            return node
        node = node.get('IORegistryEntryChildren', [])
    if isinstance(node, list):
        for child in node:
            found = find_early(child)
            if found is not None:
                return found
    return None


def registers(text):
    words = {}
    for token in text.split():
        if '=' in token and token.startswith('0x'):
            offset, value = token.split('=', 1)
            words[int(offset, 16)] = int(value, 16)
    return words


def dpcd_image(blob, ranges):
    image, at = bytearray(0x800), 0
    for address, size in DPCD_RANGES[:ranges]:
        image[address:address + size] = blob[at:at + size]
        at += size
    return bytes(image)


def main(argv):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--ioreg', required=True, type=Path)
    ap.add_argument('--out', required=True, type=Path)
    a = ap.parse_args(argv)
    early = find_early(plistlib.loads(a.ioreg.read_bytes()))
    if early is None:
        print('no BigSurfEvidenceFirmware property under BigSurfDisplayEarly', file=sys.stderr)
        return 1
    a.out.mkdir(parents=True, exist_ok=True)
    args = []
    for key, name in (('BigSurfEvidenceOpRegion', 'opregion.bin'), ('BigSurfEvidenceVbt', 'vbt.bin')):
        if isinstance(early.get(key), bytes):
            (a.out / name).write_bytes(early[key])
    if (a.out / 'vbt.bin').exists():
        args += ['--vbt', str(a.out / 'vbt.bin')]
    result = str(early.get('BigSurfEvidenceDpcdResult', ''))
    blob = early.get('BigSurfEvidenceDpcd')
    if isinstance(blob, bytes) and blob:
        ranges, total = 0, 0
        for _, size in DPCD_RANGES:
            if total + size > len(blob):
                break
            total += size
            ranges += 1
        (a.out / 'dpcd.bin').write_bytes(dpcd_image(blob, ranges))
        args += ['--dpcd', str(a.out / 'dpcd.bin')]
    words = registers(str(early.get('BigSurfEvidenceRegisters', '')))
    (a.out / 'registers.txt').write_text(''.join(f'0x{o:05x}=0x{v:08x}\n' for o, v in sorted(words.items())))
    if all(o in words for o in CDCLK_WORDS):
        args += ['--regs', ','.join(f'0x{o:x}=0x{words[o]:x}' for o in CDCLK_WORDS)]
    # Pipe A (DisplayEarly reads the inherited pipe; the Surface's is A): DATA_M1/N1, LINK_M1/N1.
    mn = [words.get(o) for o in (0x60030, 0x60034, 0x60040, 0x60044)]
    if None not in mn:
        tu = ((mn[0] & TU_MASK) >> TU_SHIFT) + 1
        args += ['--fw-mn', ','.join(str(w & MN_MASK) for w in mn) + f',{tu}']
    (a.out / 'args.txt').write_text(' '.join(args) + '\n')
    print(f'firmware: {early.get("BigSurfEvidenceFirmware", "")}')
    print(f'asls: 0x{int(early.get("BigSurfEvidenceAsls", 0)):x}  dpcd: {result or "absent"}  registers: {len(words)}')
    print('predict_panel.py arguments:', ' '.join(args))
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
