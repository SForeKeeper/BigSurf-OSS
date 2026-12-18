#!/usr/bin/env python3
"""Send one command to the BigSurfAudio kext: IORegistryEntrySetCFProperties on the BigSurfAudioDriver service with
a one-key dictionary {KEY = VALUE}. Runs on the Surface as root (the driver refuses anyone but an administrator);
tools/surface.py audio-tone and audio-ceiling send this file through root_sh. python3 -I, system libraries only.

usage: surface-audio-command.py KEY true|INTEGER

Prints `audio-command: KEY=VALUE result 0x........ <name>` and exits 0 when the driver returned kIOReturnSuccess,
1 when it refused or failed, 3 when no BigSurfAudioDriver service is registered (no kext, or its boot argument
names no stage), 2 on a usage error. It reads nothing back; the caller reads the driver's report keys with ioreg."""
import ctypes
import sys

SERVICE = b'BigSurfAudioDriver'
# IOKit/IOReturn.h: the results BigSurfAudioDriver::setProperties returns.
RESULTS = {
    0x00000000: 'success',
    0xe00002bc: 'error',
    0xe00002c1: 'not-privileged',
    0xe00002c2: 'bad-argument',
    0xe00002c7: 'unsupported (this stage has no such command)',
    0xe00002ca: 'io-error (the command ran and failed; the stop path has run)',
    0xe00002d5: 'busy (a tone command or a stream is running)',
    0xe00002d8: 'not-ready (the amplifier is not initialised)',
    0xe00002e2: 'not-permitted (refused by the ceiling rules)',
    0xe00002d7: 'offline (no peripheral, or the driver is stopping)',
}
K_CF_STRING_ENCODING_UTF8 = 0x08000100
K_CF_NUMBER_SINT32_TYPE = 3


def main(argv):
    if len(argv) != 3 or not argv[1].startswith('BigSurfAudio'):
        print(__doc__, file=sys.stderr)
        return 2
    key, word = argv[1], argv[2]
    if word != 'true':
        try:
            number = int(word, 0)
        except ValueError:
            print(f'audio-command: {word!r} is neither true nor an integer', file=sys.stderr)
            return 2
        if not 0 <= number <= 0x7fffffff:
            print(f'audio-command: {number} is out of range', file=sys.stderr)
            return 2
    cf = ctypes.CDLL('/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation')
    iokit = ctypes.CDLL('/System/Library/Frameworks/IOKit.framework/IOKit')
    cf.CFStringCreateWithCString.restype = ctypes.c_void_p
    cf.CFStringCreateWithCString.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_uint32]
    cf.CFNumberCreate.restype = ctypes.c_void_p
    cf.CFNumberCreate.argtypes = [ctypes.c_void_p, ctypes.c_long, ctypes.c_void_p]
    cf.CFDictionaryCreate.restype = ctypes.c_void_p
    cf.CFDictionaryCreate.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_long,
                                      ctypes.c_void_p, ctypes.c_void_p]
    cf.CFRelease.argtypes = [ctypes.c_void_p]
    iokit.IOServiceMatching.restype = ctypes.c_void_p
    iokit.IOServiceMatching.argtypes = [ctypes.c_char_p]
    iokit.IOServiceGetMatchingService.restype = ctypes.c_uint32
    iokit.IOServiceGetMatchingService.argtypes = [ctypes.c_uint32, ctypes.c_void_p]
    iokit.IORegistryEntrySetCFProperties.restype = ctypes.c_uint32
    iokit.IORegistryEntrySetCFProperties.argtypes = [ctypes.c_uint32, ctypes.c_void_p]
    iokit.IOObjectRelease.argtypes = [ctypes.c_uint32]

    # IOServiceGetMatchingService consumes the matching dictionary; port 0 is the default main port.
    service = iokit.IOServiceGetMatchingService(0, iokit.IOServiceMatching(SERVICE))
    if not service:
        print(f'audio-command: no {SERVICE.decode()} service (no kext, or bigsurfaudio names no stage)')
        return 3
    cf_key = cf.CFStringCreateWithCString(None, key.encode(), K_CF_STRING_ENCODING_UTF8)
    if word == 'true':
        cf_value, owned = ctypes.c_void_p.in_dll(cf, 'kCFBooleanTrue').value, False
    else:
        raw = ctypes.c_int32(number)
        cf_value, owned = cf.CFNumberCreate(None, K_CF_NUMBER_SINT32_TYPE, ctypes.byref(raw)), True
    keys, values = (ctypes.c_void_p * 1)(cf_key), (ctypes.c_void_p * 1)(cf_value)
    dictionary = cf.CFDictionaryCreate(None, keys, values, 1,
                                       ctypes.addressof(ctypes.c_char.in_dll(cf, 'kCFTypeDictionaryKeyCallBacks')),
                                       ctypes.addressof(ctypes.c_char.in_dll(cf, 'kCFTypeDictionaryValueCallBacks')))
    result = iokit.IORegistryEntrySetCFProperties(service, dictionary)
    cf.CFRelease(dictionary)
    cf.CFRelease(cf_key)
    if owned:
        cf.CFRelease(cf_value)
    iokit.IOObjectRelease(service)
    print(f'audio-command: {key}={word} result {result:#010x} {RESULTS.get(result, "unknown")}')
    return 0 if result == 0 else 1


if __name__ == '__main__':
    sys.exit(main(sys.argv))
