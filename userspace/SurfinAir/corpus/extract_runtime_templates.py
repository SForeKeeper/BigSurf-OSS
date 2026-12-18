#!/usr/bin/env python3
"""Read MSL template strings from SkyLight mapped into this collector process.

Does not attach to WindowServer, change OS settings, or execute extracted text.
The private output records image UUID and section hashes for provenance.
"""
import argparse
import ctypes
import hashlib
import json
from pathlib import Path
import platform
import struct
import subprocess

FRAMEWORK = '/System/Library/PrivateFrameworks/SkyLight.framework/Versions/A/SkyLight'
SEGMENT = struct.Struct('<II16sQQQQiiII')
SECTION = struct.Struct('<16s16sQQIIIIIIII')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    if platform.system() != 'Darwin':
        raise RuntimeError('SkyLight extraction requires macOS')
    framework = ctypes.CDLL(FRAMEWORK)  # Keep the loaded image alive while reading its sections.
    dyld = ctypes.CDLL(None)
    dyld._dyld_image_count.restype = ctypes.c_uint32
    dyld._dyld_get_image_name.argtypes = [ctypes.c_uint32]
    dyld._dyld_get_image_name.restype = ctypes.c_char_p
    dyld._dyld_get_image_header.argtypes = [ctypes.c_uint32]
    dyld._dyld_get_image_header.restype = ctypes.c_void_p
    dyld._dyld_get_image_vmaddr_slide.argtypes = [ctypes.c_uint32]
    dyld._dyld_get_image_vmaddr_slide.restype = ctypes.c_int64
    images = [i for i in range(dyld._dyld_image_count())
              if dyld._dyld_get_image_name(i).decode().endswith('/SkyLight')]
    if len(images) != 1:
        raise RuntimeError(f'expected one loaded SkyLight image, found {len(images)}')
    index = images[0]
    header = dyld._dyld_get_image_header(index)
    slide = dyld._dyld_get_image_vmaddr_slide(index)
    magic, _, _, _, ncmds, sizeofcmds, _, _ = struct.unpack('<8I', ctypes.string_at(header, 32))
    if magic != 0xfeedfacf:
        raise RuntimeError('unsupported Mach-O image header')
    commands = ctypes.string_at(header+32, sizeofcmds)
    offset, image_uuid, sections, candidates = 0, None, [], []
    for _ in range(ncmds):
        cmd, size = struct.unpack_from('<II', commands, offset)
        if size < 8 or offset+size > len(commands):
            raise RuntimeError('invalid load-command extent')
        if cmd == 0x1b:  # LC_UUID
            image_uuid = commands[offset+8:offset+24].hex()
        if cmd == 0x19:  # LC_SEGMENT_64
            segment = SEGMENT.unpack_from(commands, offset)
            for s in range(segment[9]):
                section = SECTION.unpack_from(commands, offset+SEGMENT.size+s*SECTION.size)
                name = section[0].rstrip(b'\0').decode()
                if name != '__cstring':
                    continue
                content = ctypes.string_at(section[2]+slide, section[3])
                sections.append({'segment': section[1].rstrip(b'\0').decode(), 'section': name,
                                 'bytes': len(content), 'sha256': hashlib.sha256(content).hexdigest()})
                for value in content.split(b'\0'):
                    if b'fragment ' in value and (b'metal_stdlib' in value or b'namespace metal' in value):
                        candidates.append(value)
        offset += size
    args.output.mkdir(parents=True, exist_ok=False)
    records = []
    for i, value in enumerate(dict.fromkeys(candidates)):
        name = f'skylight-template-{i}.metal'
        (args.output/name).write_bytes(value)
        records.append({'file': name, 'bytes': len(value), 'sha256': hashlib.sha256(value).hexdigest(),
                        'format_holes': value.count(b'%s')})
    report = {'schema': 1, 'method': 'read-only __cstring scan of SkyLight loaded in this collector process',
              'framework': FRAMEWORK, 'image_uuid': image_uuid, 'arch': platform.machine(),
              'os': subprocess.check_output(['sw_vers'], text=True), 'sections': sections, 'templates': records}
    (args.output/'manifest.json').write_text(json.dumps(report, indent=2)+'\n')
    print(json.dumps({'templates': len(records), 'image_uuid': image_uuid,
                      'format_holes': [r['format_holes'] for r in records]}))


if __name__ == '__main__':
    main()
