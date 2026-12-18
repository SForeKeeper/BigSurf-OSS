#!/usr/bin/env python3
"""#595: the Studio Display XDR's display override with `default-resolution` added, so WindowServer's default mode is
the 5K 118.89 Hz mode (kexts/BigSurfXe/glue/display/bsxe_ext_modes.c) instead of 69 Hz.

CoreDisplay 25G241 picks the default mode in IOFBRebuild: among same-size modes it keeps the highest refresh strictly
below a target (0x7ff80535e7dc), which is the third word of `default-resolution` in the display's override and 86.0 Hz
without it (0x7ff80535e001); 5K modes above 119.0 Hz score lowest (0x7ff80535e4a5). The override is the first plist
found in /Library/Displays, /AppleInternal/AppleDisplays/Displays, /System/Library/Displays
(_IODisplayCreateInfoDictionary 0x7ff805371709), so the /Library file must carry every key of the system one.

Input: the system file (binary or XML plist, copied from the Surface), or `plutil -p` of it. Output: an XML plist
with the same keys plus default-resolution = 5120, 2880, 120.0 Hz (big-endian u32, refresh 16.16). Stops when the
input is not the XDR's, already has default-resolution or tinf, or (plutil -p text) shows abbreviated data.

--product <hex>, default ae42: the product ID the override is written for, in its DisplayProductID key and in the
install path this prints. ae40 is the ID a bigsurf-hdr10 head serves the XDR to macOS under (#1028,
drivers/Display/XdrAlias.hpp); macOS looks the override up by the served ID and has no system file for ae40, so
without this file the display loses its scaled sizes and default mode on such a boot. The input is the ae42 system
file either way, and any other product is refused: the file would give the XDR's sizes and policies to whatever
display reports that ID.

  python3 -I tools/xdr-default-resolution.py [--product ae40] <system file or plutil -p text> <output>
The tool prints the install path for the selected product and leaves installation to the caller.
"""
import plistlib
import re
import struct
import sys

VENDOR, PRODUCT = 0x610, 0xae42
# The IDs macOS can see the XDR under: its own, and xdralias::kAlias of drivers/Display/XdrAlias.hpp.
PRODUCTS = (PRODUCT, 0xae40)
DEFAULT_RESOLUTION = struct.pack('>III', 5120, 2880, 120 << 16)


def install_path(product=PRODUCT):
    """Where the override for `product` goes; IODisplay names the file by the ID in lower-case hex."""
    return f'/Library/Displays/Contents/Resources/Overrides/DisplayVendorID-{VENDOR:x}/DisplayProductID-{product:x}'


class Refused(Exception):
    pass


def parse_plutil_p(text):
    """`plutil -p` output to Python values: dicts, arrays, strings, integers, reals, booleans and data."""
    pos = 0

    def skip():
        nonlocal pos
        while pos < len(text) and text[pos].isspace():
            pos += 1

    def value():
        nonlocal pos
        skip()
        if text.startswith('{length', pos):
            end = text.index('}', pos)
            body = text[pos:end + 1]
            pos = end + 1
            m = re.fullmatch(r'\{length = (\d+), bytes = 0x([0-9a-f]*)\}', body)
            if not m:
                raise Refused(f'abbreviated data in the plutil -p text ({body}); copy the file itself')
            data = bytes.fromhex(m.group(2))
            if len(data) != int(m.group(1)):
                raise Refused(f'data length mismatch in {body}')
            return data
        c = text[pos]
        if c == '{':
            pos += 1
            out = {}
            while True:
                skip()
                if text[pos] == '}':
                    pos += 1
                    return out
                m = re.compile(r'"((?:[^"\\]|\\.)*)"\s*=>').match(text, pos)
                if not m:
                    raise Refused(f'cannot read a key at offset {pos}')
                pos = m.end()
                out[m.group(1).encode().decode('unicode_escape')] = value()
        if c == '[':
            pos += 1
            out = []
            while True:
                skip()
                if text[pos] == ']':
                    pos += 1
                    return out
                m = re.compile(r'(\d+)\s*=>').match(text, pos)
                if not m or int(m.group(1)) != len(out):
                    raise Refused(f'cannot read an array index at offset {pos}')
                pos = m.end()
                out.append(value())
        if c == '"':
            m = re.compile(r'"((?:[^"\\]|\\.)*)"').match(text, pos)
            pos = m.end()
            return m.group(1).encode().decode('unicode_escape')
        m = re.compile(r'true|false').match(text, pos)
        if m:
            pos = m.end()
            return m.group(0) == 'true'
        m = re.compile(r'-?\d+\.\d+').match(text, pos)
        if m:
            pos = m.end()
            return float(m.group(0))
        m = re.compile(r'-?\d+').match(text, pos)
        if m:
            pos = m.end()
            return int(m.group(0))
        raise Refused(f'cannot read a value at offset {pos}: {text[pos:pos + 30]!r}')

    result = value()
    skip()
    if pos != len(text):
        raise Refused(f'trailing text at offset {pos}')
    return result


def load(raw):
    if raw.startswith(b'bplist') or raw.lstrip().startswith(b'<?xml') or raw.lstrip().startswith(b'<plist'):
        return plistlib.loads(raw)
    return parse_plutil_p(raw.decode())


def merged(system, product=PRODUCT):
    """The system override with default-resolution added, written for `product`; Refused when it must not be
    generated."""
    if product not in PRODUCTS:
        raise Refused(f'product {product:#x} is not an ID the Studio Display XDR is seen under '
                      f'({", ".join(f"{p:#x}" for p in PRODUCTS)})')
    if not isinstance(system, dict):
        raise Refused('the input is not a dictionary')
    if system.get('DisplayVendorID') != VENDOR or system.get('DisplayProductID') != PRODUCT:
        raise Refused(f'the input is not the Studio Display XDR override (vendor {system.get("DisplayVendorID")}, '
                      f'product {system.get("DisplayProductID")}; want {VENDOR}, {PRODUCT})')
    for key in ('default-resolution', 'tinf'):
        if key in system:
            raise Refused(f'the system override already has {key}: the default-mode analysis '
                          f'(DEFAULT-MODE-notes.md section 3) does not hold for it; stop')
    out = dict(system)
    out['default-resolution'] = DEFAULT_RESOLUTION
    out['DisplayProductID'] = product
    return out


def main(argv):
    args = argv[1:]
    product = PRODUCT
    usage = __doc__.strip().splitlines()[-2].strip()
    if len(args) >= 2 and args[0] == '--product':
        try:
            product = int(args[1], 16)
        except ValueError:
            print(usage, file=sys.stderr)
            return 2
        args = args[2:]
    if len(args) != 2 or args[0].startswith('--'):
        print(usage, file=sys.stderr)
        return 2
    with open(args[0], 'rb') as f:
        raw = f.read()
    try:
        out = merged(load(raw), product)
    except Refused as e:
        print(f'xdr-default-resolution: refused: {e}', file=sys.stderr)
        return 1
    with open(args[1], 'wb') as f:
        plistlib.dump(out, f, fmt=plistlib.FMT_XML, sort_keys=True)
    print(f'wrote {args[1]} ({len(out)} keys, DisplayProductID {product:#x}, default-resolution '
          f'{DEFAULT_RESOLUTION.hex()}); install as {install_path(product)}')
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
