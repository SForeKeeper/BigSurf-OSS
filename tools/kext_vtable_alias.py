#!/usr/bin/env python3
"""Find vtable symbols OpenCore's kext linker repoints for every class in a kext (#288).

OcAppleKernelLib links an injected kext in this order (Link.c): undefined symbols are solved
by name (:1779), vtables are patched (:1810), then relocations are applied from the symbol
values (:1822, :1870, :1890).  The vtable patch (Vtables.c InternalPatchVtableSymbol, :263)
differs from kxld: where a child slot names an external symbol other than the parent's slot
(steps 1-5, :284-:354) it overwrites the *symbol's* value with the parent's address (step 6,
:373) instead of re-pointing that one relocation.  Every other relocation in the kext that
names the symbol follows: other classes' vtable slots and direct calls alike.

The usual trigger is an SDK header that lacks an override the running parent has (MacKernelSDK's
IOHIDDevice.h lacks IOHIDDevice::willTerminate, didTerminate, configureReport, updateReport), so
an IOHIDDevice subclass names IOService::didTerminate and OpenCore points that symbol at
IOHIDDevice::didTerminate for the IOService subclasses in the same kext too.

This module simulates both linkers over the kext's own vtables and the parents' vtables from the
KDK (kernel and dependency kexts) and reports:
  aliased   a symbol OpenCore overwrote that is not an SDK pad slot (_RESERVED...): a header
            mismatch; the build guard fails on any
  wrong     every relocation that ends up somewhere kxld (per-slot patching) would not send it;
            a vtable slot of a class outside the patched parent's tree, or a direct call
  padslot   overwritten pad-slot symbols (the parent filled a slot the SDK declares reserved):
            OpenCore's designed binary-compatibility path, reported only

usage: kext_vtable_alias.py [--kdk PAYLOAD] [--provider KEXT_OR_BINARY]... [--allow-unknown-parent] KEXT...
"""
import argparse
import bisect
import plistlib
import re
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_KDK = ROOT / 'build/kdk-25G241-expanded/KDK.pkg/Payload'
HEADER = 0x10            # offset-to-top and RTTI words before the first slot
PURE = '___cxa_pure_virtual'
RELOC = re.compile(r'^([0-9a-f]{8,16}) +(True|False) +(.+?) +(True|False) +(\S+) +(True|False) +(\S+)$')


def tool(*args):
    return subprocess.run(args, check=True, capture_output=True, text=True).stdout


class Image:
    """Symbols, external relocations and data of one x86_64 Mach-O (thinned when fat)."""

    def __init__(self, path, tmp):
        path = Path(path)
        if 'Non-fat' not in tool('/usr/bin/lipo', '-info', str(path)):
            thin = Path(tmp) / ('%d-%s' % (len(list(Path(tmp).iterdir())), path.name))
            tool('/usr/bin/lipo', '-thin', 'x86_64', str(path), '-output', str(thin))
            path = thin
        self.path = path
        self.data = path.read_bytes()
        magic, _, _, _, ncmds = struct.unpack_from('<IiiII', self.data, 0)
        if magic != 0xfeedfacf:
            raise ValueError('not a 64-bit Mach-O: %s' % path)
        self.segments = []
        off = 32
        for _ in range(ncmds):
            cmd, size = struct.unpack_from('<II', self.data, off)
            if cmd == 0x19:
                self.segments.append(struct.unpack_from('<QQQQ', self.data, off + 24))
            off += size
        self.names = {}      # address -> [defined names]
        self.address = {}    # defined name -> address
        for line in tool('/usr/bin/nm', '-n', str(path)).splitlines():
            m = re.match(r'^([0-9a-f]{16}) ([A-Za-z]) (\S+)$', line)
            if m and m.group(2) not in 'Uu':
                a = int(m.group(1), 16)
                self.names.setdefault(a, []).append(m.group(3))
                self.address[m.group(3)] = a
        self.ordered = sorted(self.names)
        self.extern = {}     # address -> symbol of an external relocation
        section = None
        for line in tool('/usr/bin/otool', '-rv', str(path)).splitlines():
            if line.startswith('External'):
                section = 'ext'
            elif line.startswith('Local'):
                section = 'loc'
            m = RELOC.match(line)
            if m and section == 'ext' and m.group(4) == 'True':
                self.extern[int(m.group(1), 16)] = m.group(7)

    def word(self, address):
        for vmaddr, vmsize, fileoff, filesize in self.segments:
            if vmaddr <= address < vmaddr + min(vmsize, filesize):
                return struct.unpack_from('<Q', self.data, fileoff + address - vmaddr)[0]
        return None

    def cxx_name(self, address):
        # Where a pad slot and the method that filled it share an address (the kernel's
        # OSMetaClassBase::_RESERVEDOSMetaClassBase3 and ::Dispatch), name the method: kexts whose
        # MetaClass vtables name Dispatch link, which step 4 (:320) would refuse against the pad name.
        names = sorted((n for n in self.names.get(address, []) if n.startswith('__Z')), key=lambda n: '_RESERVED' in n)
        return names[0] if names else None

    def vtable(self, cls):
        """[(kind, name)]: 'U' external relocation, 'L' locally defined; ends at a 0 word without relocation."""
        return self.vtable_at(vtable_symbol(cls))

    def vtable_at(self, symbol):
        start = self.address.get(symbol)
        if start is None:
            return None
        i = bisect.bisect_right(self.ordered, start)
        end = self.ordered[i] if i < len(self.ordered) else start + 0x4000
        out, a = [], start + HEADER
        while a < end:
            if a in self.extern:
                out.append(('U', self.extern[a]))
            else:
                value = self.word(a)
                if not value:
                    break
                out.append(('L', self.cxx_name(value) or hex(value)))
            a += 8
        return out

    def classes(self):
        """{class: superclass} from OSMetaClass superClass pointers (simple class names only)."""
        out = {}
        for name, a in self.address.items():
            m = re.match(r'^__ZN(\d+)(\w+?)10superClassE$', name)
            if not m or len(m.group(2)) != int(m.group(1)):
                continue
            target = self.extern.get(a)
            if target is None:
                target = next((n for n in self.names.get(self.word(a), []) if n.endswith('10gMetaClassE')), None)
            sm = re.match(r'^__ZN(\d+)(\w+?)10gMetaClassE$', target or '')
            out[m.group(2)] = sm.group(2) if sm and len(sm.group(2)) == int(sm.group(1)) else None
        return out


def vtable_symbol(key):
    """'Foo' -> __ZTV3Foo; 'Foo::MetaClass' -> __ZTVN3Foo9MetaClassE (OpenCore patches both, Vtables.c:873)."""
    if key.endswith('::MetaClass'):
        cls = key[:-len('::MetaClass')]
        return '__ZTVN%d%s9MetaClassE' % (len(cls), cls)
    return '__ZTV%d%s' % (len(key), key)


def bundle_binary(path):
    path = Path(path)
    if path.suffix != '.kext':
        return path, None
    info = plistlib.loads((path / 'Contents/Info.plist').read_bytes())
    return path / 'Contents/MacOS' / info['CFBundleExecutable'], info


class Runtime:
    """Parent vtables: the KDK kernel, then dependency kexts found by bundle identifier."""

    def __init__(self, kdk, providers, tmp):
        self.tmp = tmp
        self.images = [Image(Path(kdk) / 'System/Library/Kernels/kernel', tmp)]
        self.bundles = {}
        roots = [Path(kdk) / 'System/Library/Extensions']
        for root in roots:
            for plist in root.rglob('Contents/Info.plist'):
                try:
                    info = plistlib.loads(plist.read_bytes())
                except Exception:
                    continue
                exe = plist.parent / 'MacOS' / info.get('CFBundleExecutable', '')
                if info.get('CFBundleIdentifier') and exe.is_file():
                    self.bundles.setdefault(info['CFBundleIdentifier'], exe)
        self.extra = []
        for provider in providers:
            binary, info = bundle_binary(provider)
            if info and info.get('CFBundleIdentifier'):
                self.bundles[info['CFBundleIdentifier']] = binary
            else:
                self.extra.append(binary)
        self.loaded = {}
        self.cache = {}

    def image(self, binary):
        if binary not in self.loaded:
            self.loaded[binary] = Image(binary, self.tmp)
        return self.loaded[binary]

    def for_kext(self, libraries):
        images = list(self.images) + [self.image(b) for b in self.extra]
        for identifier in libraries or ():
            binary = self.bundles.get(identifier)
            if binary is not None:
                images.append(self.image(binary))
        return images


def pad(name):
    return '_RESERVED' in name


def analyse(binary, libraries, runtime):
    """Simulate OpenCore and kxld vtable patching for one kext binary; return a report dict."""
    image = Image(binary, runtime.tmp)
    parents = image.classes()
    images = runtime.for_kext(libraries)

    def runtime_vtable(cls):
        for img in images:
            table = img.vtable(cls)
            if table:
                return [name for _, name in table]
        return None

    def depth(cls):
        d = 0
        while cls in parents:
            cls, d = parents[cls], d + 1
        return d

    value = {}           # OpenCore: external symbol -> function it now resolves to
    overwritten = {}     # symbol -> (target, class, slot) of the last overwrite
    oc, kx = {}, {}      # class -> [(name, resolved)] entries as each linker records them
    errors, unknown = [], []
    order = []
    for cls in sorted(parents, key=depth):
        order += [(cls, parents[cls]), (cls + '::MetaClass', 'OSMetaClass')]
    for cls, parent in order:
        table = image.vtable(cls)
        if not table or parent is None:
            continue
        if parent in parents:
            p_oc, p_kx = oc.get(parent), kx.get(parent)
        else:
            names = runtime_vtable(parent)
            p_oc = p_kx = names and [(n, n) for n in names]
        if not p_oc:
            unknown.append('%s (parent of %s)' % (parent, cls))
            continue
        prefix = '__ZN%d%s' % (len(cls), cls) if '::' not in cls else None
        oc[cls], kx[cls] = [], []
        for slot, (kind, name) in enumerate(table):
            if slot >= len(p_oc):
                break
            if kind == 'L':
                oc[cls].append((name, name))
                kx[cls].append((name, name))
                continue
            for model, parent_table, out in (('oc', p_oc, oc[cls]), ('kx', p_kx, kx[cls])):
                parent_name, parent_target = parent_table[slot]
                current = value.get(name, name) if model == 'oc' else name
                if (parent_name is None or name == PURE or name == parent_name):
                    out.append((name, current))
                    continue
                if pad(parent_name):
                    if model == 'oc':
                        errors.append('%s slot +0x%x names %s over parent pad slot %s: OpenCore refuses the link'
                                      % (cls, HEADER + 8 * slot, name, parent_name))
                    out.append((name, current))
                    continue
                if prefix and name.startswith(prefix) and name not in image.address:
                    if model == 'oc':
                        errors.append('%s declares %s without defining it: OpenCore refuses the link' % (cls, name))
                    out.append((name, current))
                    continue
                if model == 'oc':
                    value[name] = parent_target
                    overwritten[name] = (parent_target, cls, slot)
                    out.append((name, parent_target))
                else:
                    out.append((parent_name, parent_target))   # kxld repoints this one relocation

    # Where every external relocation of an overwritten symbol lands under each linker.
    slot_of = {}
    for cls in oc:
        start = image.address[vtable_symbol(cls)] + HEADER
        for slot in range(len(oc[cls])):
            slot_of[start + 8 * slot] = (cls, slot)
    wrong = {}
    for address, symbol in sorted(image.extern.items()):
        if symbol not in overwritten:
            continue
        got = value[symbol]
        if address in slot_of:
            cls, slot = slot_of[address]
            want = kx[cls][slot][1]
            where = '%s+0x%x' % (cls, HEADER + 8 * slot)
        else:
            want = symbol
            owner = image.cxx_name(image.ordered[bisect.bisect_right(image.ordered, address) - 1]) \
                if image.ordered and address >= image.ordered[0] else None
            where = 'reference at 0x%x (%s)' % (address, owner or '?')
        if got != want:
            wrong.setdefault(symbol, []).append('%s wants %s' % (where, want))
    return {
        'binary': str(binary),
        'aliased': {s: overwritten[s] for s in overwritten if not pad(s)},
        'padslot': {s: overwritten[s] for s in overwritten if pad(s)},
        'wrong': wrong,
        'errors': errors,
        'unknown': unknown,
    }


def describe(label, report):
    lines = []
    for kind in ('aliased', 'padslot'):
        for symbol, (target, cls, slot) in sorted(report[kind].items()):
            victims = report['wrong'].get(symbol, [])
            lines.append('%s: %s %s -> %s (by %s slot +0x%x)%s' % (
                label, kind, symbol, target, cls, HEADER + 8 * slot, ' DANGEROUS' if victims else ''))
            lines.extend('    wrong: ' + v for v in victims)
    lines.extend('%s: error: %s' % (label, e) for e in report['errors'])
    lines.extend('%s: unknown parent %s' % (label, u) for u in report['unknown'])
    return lines


def failed(report, allow_unknown=False):
    return bool(report['aliased'] or report['wrong'] or report['errors'] or (report['unknown'] and not allow_unknown))


def check(kexts, kdk=DEFAULT_KDK, providers=(), allow_unknown=False, out=print):
    """Guard entry for builders: True when no kext has an aliased symbol; prints the findings."""
    ok = True
    with tempfile.TemporaryDirectory() as tmp:
        runtime = Runtime(kdk, providers, tmp)
        siblings = [p for p in kexts if Path(p).suffix == '.kext']
        for kext in kexts:
            binary, info = bundle_binary(kext)
            # Kexts built together may depend on each other (TypeCoverHID on VoodooInput).
            for other in siblings:
                b, i = bundle_binary(other)
                if i and i.get('CFBundleIdentifier'):
                    runtime.bundles[i['CFBundleIdentifier']] = b
            libraries = list((info or {}).get('OSBundleLibraries', {}))
            report = analyse(binary, libraries, runtime)
            label = Path(kext).name
            for line in describe(label, report):
                out(line)
            bad = failed(report, allow_unknown)
            out('%s: %d aliased, %d dangerous, %d pad-slot%s' % (
                label, len(report['aliased']), len(report['wrong']), len(report['padslot']),
                ' FAIL' if bad else ''))
            ok = ok and not bad
    return ok


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--kdk', type=Path, default=DEFAULT_KDK, help='KDK payload root (System/Library/...)')
    parser.add_argument('--provider', action='append', default=[], help='extra dependency kext or binary')
    parser.add_argument('--allow-unknown-parent', action='store_true')
    parser.add_argument('kexts', nargs='+')
    args = parser.parse_args()
    return 0 if check(args.kexts, args.kdk, args.provider, args.allow_unknown_parent) else 1


if __name__ == '__main__':
    sys.exit(main())
