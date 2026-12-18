#!/usr/bin/env python3
"""A display override with `scale-resolutions` set, so Displays settings can offer scaled HiDPI sizes ("Larger Text"
to "More Space") for a panel besides the 2x size of its native mode (#1043).

Input: the display's override plist (binary or XML), for the built-in panel the tracked
config/display-overrides/DisplayVendorID-<hex>/DisplayProductID-<hex>, which tools/provision.py installs under
/Library/Displays/Contents/Resources/Overrides. Output: an XML plist with the same keys and `scale-resolutions`
replaced by one entry per --width. The vendor and product come from the input, which carries the IDs read on the
device (`ioreg -l -w0 | grep -E 'DisplayVendorID|DisplayProductID'`).

The override alone changes nothing on a framebuffer without the `IOFBScalerInfo` property: CoreDisplay
IOFBBuildModeList (25G241) reads that property into the connection and skips the whole block that calls
IOFBInstallScaledResolution when it is absent (0x7ff8053616ae). WindowServer reads the file when it builds the
display's mode list, so a changed file takes effect at the next boot.

  python3 -I tools/display-scale-resolutions.py <override plist> <output> --native WxH --width W [--width W ...]
"""
import argparse
import plistlib
import struct
import sys

# Third word of an entry, as IOGraphics names it: kScaleInstallAlways (IOGraphicsLib.c).
#
# An entry has no fourth word. CoreDisplay ORs a fourth word into the installed mode's display-mode flags, and
# Apple's overrides use it only as kDisplayModeValidForMirroringFlag (0x00200000, IOGraphicsTypes.h) for sizes meant
# for a mirror set. SkyLight (25G241) leaves a mode with that flag out of CGDisplayCopyAllDisplayModes while the
# display is not mirrored, so a size written with it is installed on the framebuffer and still cannot be chosen.
# Apple's override for a built-in Retina panel (DisplayVendorID-610/DisplayProductID-a02e, 2880x1800) writes its
# everyday scaled sizes as these three words (#1043).
SCALE_INSTALL_ALWAYS = 0x00000001


class Refused(Exception):
    pass


def entry(native, width):
    """One 12-byte big-endian entry for the HiDPI size `width` points wide: the 2x backing size (twice the width,
    and the height that keeps the native aspect, rounded to a whole point first), then kScaleInstallAlways."""
    native_w, native_h = native
    height = round(width * native_h / native_w)
    return struct.pack('>III', 2 * width, 2 * height, SCALE_INSTALL_ALWAYS)


def merged(override, native, widths):
    """The override with scale-resolutions set to the entries for `widths` (points), smallest first."""
    if not isinstance(override, dict):
        raise Refused('the input is not a dictionary')
    for key in ('DisplayVendorID', 'DisplayProductID'):
        # The install path is DisplayVendorID-<hex>/DisplayProductID-<hex>; a file without the IDs matches no display.
        if not isinstance(override.get(key), int):
            raise Refused(f'the input has no integer {key}')
    if not widths:
        raise Refused('no --width given')
    for width in widths:
        # The native mode already gives its own 2x size (1440x960 on a 2880x1920 panel) with no entry.
        if 2 * width == native[0]:
            raise Refused(f'{width} is the 2x size of the native mode and needs no entry')
        if width <= 0:
            raise Refused(f'width {width} is not positive')
    out = dict(override)
    out['scale-resolutions'] = [entry(native, w) for w in sorted(set(widths))]
    return out


def size(text):
    w, _, h = text.partition('x')
    return int(w), int(h)


def main(argv):
    p = argparse.ArgumentParser(prog='display-scale-resolutions')
    p.add_argument('override')
    p.add_argument('output')
    p.add_argument('--native', type=size, required=True, metavar='WxH', help='the panel in pixels, e.g. 2880x1920')
    p.add_argument('--width', type=int, action='append', default=[], metavar='W',
                   help='a HiDPI size to offer, as its width in points, e.g. 1680')
    args = p.parse_args(argv[1:])
    with open(args.override, 'rb') as f:
        override = plistlib.load(f)
    try:
        out = merged(override, args.native, args.width)
    except Refused as e:
        print(f'display-scale-resolutions: refused: {e}', file=sys.stderr)
        return 1
    with open(args.output, 'wb') as f:
        plistlib.dump(out, f, fmt=plistlib.FMT_XML, sort_keys=True)
    print(f'wrote {args.output}: ' + ' '.join(e.hex() for e in out['scale-resolutions'])
          + f"; install as /Library/Displays/Contents/Resources/Overrides/DisplayVendorID-{out['DisplayVendorID']:x}"
          f"/DisplayProductID-{out['DisplayProductID']:x}")
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
