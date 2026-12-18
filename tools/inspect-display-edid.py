#!/usr/bin/env python3
"""Summarize EDID base DTDs and DisplayID 2.0 Type VII timings without identities.

Usage: python3 -I tools/inspect-display-edid.py PATH_TO_EDID
This is a scoped timing inspector, not a mode validator or complete EDID decoder.
Unknown extension/block types are reported, never interpreted as absent modes.
Type VII layout and +1 encoding checked against Linux c03c1a14507d,
drivers/gpu/drm/drm_displayid_internal.h and drm_mode_displayid_detailed().
"""

import argparse
import json
from pathlib import Path
import sys


def timing(source, clock, ha, hb, hf, hs, va, vb, vf, vs, interlaced=False):
    if not all(value > 0 for value in (clock, ha, hb, hs, va, vb, vs)):
        raise ValueError("zero clock, dimension, blanking or sync width")
    if hf + hs > hb or vf + vs > vb:
        raise ValueError("sync lies outside blanking interval")
    return {"source": source, "pixel_clock_hz": clock,
            "hactive": ha, "hblank": hb, "hfront_porch": hf, "hsync": hs,
            "vactive": va, "vblank": vb, "vfront_porch": vf, "vsync": vs,
            "interlaced": interlaced,
            "refresh_hz": None if interlaced else round(clock / ((ha + hb) * (va + vb)), 6)}


def inspect(data):
    if len(data) < 128 or len(data) % 128:
        raise ValueError("EDID must contain complete 128-byte blocks")
    if data[:8] != b"\x00\xff\xff\xff\xff\xff\xff\x00":
        raise ValueError("invalid EDID header")
    if data[18] != 1 or data[19] not in (3, 4):
        raise ValueError("only EDID 1.3/1.4 base blocks are supported")
    if len(data) != 128 * (1 + data[126]):
        raise ValueError("EDID extension count does not match file length")
    for index in range(0, len(data), 128):
        if sum(data[index:index + 128]) % 256:
            raise ValueError("bad EDID checksum in block " + str(index // 128))
    modes = []
    skipped = []
    for offset in range(54, 126, 18):
        d = data[offset:offset + 18]
        clock = int.from_bytes(d[:2], "little") * 10000
        if not clock:
            continue
        modes.append(timing(
            "base-dtd@" + str(offset), clock,
            d[2] + ((d[4] >> 4) << 8), d[3] + ((d[4] & 15) << 8),
            d[8] + ((d[11] >> 6) << 8), d[9] + (((d[11] >> 4) & 3) << 8),
            d[5] + ((d[7] >> 4) << 8), d[6] + ((d[7] & 15) << 8),
            (d[10] >> 4) + (((d[11] >> 2) & 3) << 4),
            (d[10] & 15) + ((d[11] & 3) << 4), bool(d[17] & 0x80)))
    for block_index in range(1, len(data) // 128):
        ext = data[block_index * 128:(block_index + 1) * 128]
        if ext[0] != 0x70 or ext[1] != 0x20:
            skipped.append({"extension": block_index, "tag": ext[0], "revision": ext[1]})
            continue
        end = 5 + ext[2]
        if end > 126 or sum(ext[1:end + 1]) % 256:
            raise ValueError("bad DisplayID length or internal checksum")
        offset = 5
        while offset < end:
            if not any(ext[offset:end]):
                break  # Padding, not an empty product identifier block.
            if offset + 3 > end:
                raise ValueError("truncated DisplayID block header")
            tag, rev, size = ext[offset:offset + 3]
            start = offset + 3
            if start + size > end:
                raise ValueError("DisplayID block exceeds payload")
            if tag == 0x22 and rev == 0:
                if not size or size % 20:
                    raise ValueError("invalid Type VII timing block length")
                for pos in range(start, start + size, 20):
                    d = ext[pos:pos + 20]
                    word = lambda n: int.from_bytes(d[n:n + 2], "little")
                    modes.append(timing(
                        f"displayid-type7@{block_index}:{pos}",
                        (int.from_bytes(d[:3], "little") + 1) * 1000,
                        word(4) + 1, word(6) + 1, (word(8) & 0x7fff) + 1, word(10) + 1,
                        word(12) + 1, word(14) + 1, (word(16) & 0x7fff) + 1, word(18) + 1,
                        bool(d[3] & 0x10)))
            else:
                skipped.append({"extension": block_index, "tag": tag, "revision": rev})
            offset = start + size
    return {"schema_version": 1, "timings": modes, "unparsed_blocks": skipped,
            "limitations": ["Not an exhaustive mode list; established/standard timings are not decoded.",
                            "No link capacity, DSC requirement, active mode or backlight method is inferred.",
                            "Interlaced timings have no refresh calculation in this tool."]}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("edid", type=Path)
    args = parser.parse_args()
    try:
        print(json.dumps(inspect(args.edid.read_bytes()), indent=2))
    except (OSError, ValueError) as error:
        parser.exit(1, str(error) + "\n")


if __name__ == "__main__":
    sys.exit(main())
