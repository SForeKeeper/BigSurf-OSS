#!/usr/bin/env python3
"""IOAcceleratorFamily2 / AGDC subclass ABI: 25G241 contract extractor and kext audit (D3.1, #99).

  extract [--kdk DIR] [--output FILE]
      From the hash-locked 25G241 KDK images, writes for each needed class its superclass, its size
      (from the MetaClass constructor) and every vtable word after the two header words, as a byte
      offset into the `__ZTV` symbol with its symbol and kind (def, private, import, pure, null),
      plus the exports of every library a BigSurfAccel kext may declare.
  audit KEXT [--contract FILE] [--allow FILE] [--library ID ...]
      For each class the kext records with BIGSURF_ACCEL_ABI (kexts/BigSurfAccel/abi/AccelABI.h):
      same vtable word count, every slot inherited, overridden with the same method name and
      parameter list, or a listed trampoline for a private slot; no pure slot left; sizeof(base)
      equal to the contract; and every undefined symbol exported by a declared library. Exit 1 on
      any mismatch.
  generate [--contract FILE] [--output DIR]
      kexts/BigSurfAccel/generated/: BaseOverrides.hpp (Tahoe trampolines over the narrowed private-slot
      list and declarations of every pure slot, for the classes in OURS) and trampolines-25G241.json (D3.2).

Offline only: reads files, runs xcrun nm/otool/lipo and Homebrew llvm 20's llvm-objdump and
llvm-cxxfilt. Run with python3 -I. Mangled names carry no return type; the audit proves slot
placement and linkage, not semantics.
"""
import argparse
import importlib.util
import json
from pathlib import Path
import plistlib
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
_spec = importlib.util.spec_from_file_location('accel_abi_macho', Path(__file__).with_name('accel_abi_macho.py'))
macho = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(macho)

TARGET = 'macOS 26.7.1 25G241 RELEASE_X86_64'
DEFAULT_KDK = ROOT / 'build/kdk-25G241-expanded/KDK.pkg/Payload'
DEFAULT_CONTRACT = ROOT / 'kexts/BigSurfAccel/abi/contract-25G241.json'
DEFAULT_PURE_NAMES = ROOT / 'kexts/BigSurfAccel/abi/pure-names.json'
EXT = 'System/Library/Extensions/'
PLUGINS = EXT + 'System.kext/PlugIns/'

# key: (binary, Info.plist, sha256 of the file as shipped (fat where fat), role)
IMAGES = {
    'IOAcceleratorFamily2': (EXT + 'IOAcceleratorFamily2.kext/Contents/MacOS/IOAcceleratorFamily2',
                             EXT + 'IOAcceleratorFamily2.kext/Contents/Info.plist',
                             '37e563d6cf3626101f30b1727a4f60dec02152dff9c74c0269c30c213a7320c8', 'family'),
    'IOGraphicsFamily': (EXT + 'IOGraphicsFamily.kext/IOGraphicsFamily', EXT + 'IOGraphicsFamily.kext/Info.plist',
                         'edef4d143b6d735fed02353d9831470652e9232cea42d3f117f6ab63c09459b7', 'family'),
    'AppleGraphicsDeviceControl': (
        EXT + 'AppleGraphicsControl.kext/Contents/PlugIns/AppleGraphicsDeviceControl.kext/Contents/MacOS/'
              'AppleGraphicsDeviceControl',
        EXT + 'AppleGraphicsControl.kext/Contents/PlugIns/AppleGraphicsDeviceControl.kext/Contents/Info.plist',
        '263a35cd675dacd89323bdb694f21390d68d6e92c69062a7b1096c6b77582951', 'family'),
    'IOSurface': (EXT + 'IOSurface.kext/Contents/MacOS/IOSurface', EXT + 'IOSurface.kext/Contents/Info.plist',
                  '2ecc4db634e022be75c7f689745b5a430f8c9edd528c1836034be651921d5c3b', 'family'),
    'IOPCIFamily': (EXT + 'IOPCIFamily.kext/Contents/MacOS/IOPCIFamily', EXT + 'IOPCIFamily.kext/Contents/Info.plist',
                    '44c110353037ce88bfd14181c4d52c5a2c0ccd5679b8e941822dd9a825ccef04', 'family'),
    'BSDKernel': (PLUGINS + 'BSDKernel.kext/BSDKernel', PLUGINS + 'BSDKernel.kext/Info.plist',
                  '2b95342fc54561c78f369f992d8d01e93ea5d4657ea187582620da150bdc4db0', 'symbolset'),
    'IOKit': (PLUGINS + 'IOKit.kext/IOKit', PLUGINS + 'IOKit.kext/Info.plist',
              'b4dbd10973c89ddbf0b36cfa493b8feb82b676f739ec285da30561b0acdf0bb4', 'symbolset'),
    'Libkern': (PLUGINS + 'Libkern.kext/Libkern', PLUGINS + 'Libkern.kext/Info.plist',
                'b1a9fa927c03fa3629e422b9b8eabe76d8c94d64948ad9197df95cf4b2059017', 'symbolset'),
    'Mach': (PLUGINS + 'Mach.kext/Mach', PLUGINS + 'Mach.kext/Info.plist',
             '23f64c60a10ec4b471f14297a0c63c3e875cf612d097f7caa8d568d5efa0ce6b', 'symbolset'),
    'Unsupported': (PLUGINS + 'Unsupported.kext/Unsupported', PLUGINS + 'Unsupported.kext/Info.plist',
                    '4e0638678a0920d99b1cde3aed8a511f2d4938305f09c73bfab372acacec315b', 'symbolset'),
    # Not a library: Apple's implementing subclasses name the base classes' pure slots.
    'AppleIntelICLGraphics': (EXT + 'AppleIntelICLGraphics.kext/Contents/MacOS/AppleIntelICLGraphics',
                              EXT + 'AppleIntelICLGraphics.kext/Contents/Info.plist',
                              'ff0327d573c6603b65ebbaa68367208eff9c63fcd0da6cc58a02d3876c6fe710', 'namer'),
}

# Classes a BigSurfAccel subclass may derive from (PLAN §2.2/§2.3); in-image ancestors are added.
CLASSES = {
    'IOAcceleratorFamily2': [
        'IOGraphicsAccelerator2', 'IOAccelLegacyDisplayMachine', 'IOAccelLegacyDisplayPipe',
        'IOAccelLegacySurface', 'IOAccelEventMachineFast2', 'IOAccelTask', 'IOAccelMemoryMap',
        'IOAccelResource2', 'IOAccelSysMemory', 'IOAccelVidMemory', 'IOAccelGLContext2',
        'IOAccel2DContext2', 'IOAccelCLContext2', 'IOAccelVideoContext2', 'IOAccelStatistics2'],
    'IOGraphicsFamily': ['IOAccelerator', 'IOFramebuffer'],
    'AppleGraphicsDeviceControl': ['AppleGraphicsDeviceControl'],
}

LIMITATIONS = [
    'Mangled names carry no return type; slot placement and linkage are proved, not semantics.',
    'A pure slot is named (pure_key) by an AppleIntelICLGraphics subclass that implements it, else by a sibling '
    'contract class implementing the same inherited slot, else by pure-names.json (vendored headers): pure_source.',
    'Valid only for the image hashes recorded here (macOS 26.7.1 25G241).',
]


def fail(message):
    raise SystemExit(f'inspect-accel-abi: {message}')


def locked_images(kdk):
    images = {}
    for key, (binary, info, expected, role) in IMAGES.items():
        path = Path(kdk) / binary
        if not path.is_file():
            fail(f'missing KDK image {path}')
        actual = macho.sha256(path)
        if actual != expected:
            fail(f'{binary}: sha256 {actual} is not the locked 25G241 image {expected}')
        plist = plistlib.loads((Path(kdk) / info).read_bytes())
        images[key] = {'path': binary, 'sha256': actual, 'role': role,
                       'bundle': plist['CFBundleIdentifier'], 'version': plist.get('CFBundleVersion'),
                       'compatible_version': plist.get('OSBundleCompatibleVersion')}
    return images


def class_entry(image, cls):
    meta = image.metaclass(cls)
    if meta['name'] != cls:
        fail(f'{cls}: MetaClass registers the name {meta["name"]!r}')
    symbol = '__ZTV' + macho.mclass(cls)
    return {'super': meta['super'], 'size': meta['size'], 'vtable_symbol': symbol,
            'vtable': image.vtable(symbol)}


def name_pures(classes, namer):
    """pure_key/pure_symbol for pure slots from namer subclasses of the class or of an ancestor
    whose slot at that offset is pure too."""
    subclasses = {}
    for symbol in namer.defined:
        if symbol.startswith('__ZN') and symbol.endswith('9MetaClassC2Ev'):
            body = symbol[4:-len('9MetaClassC2Ev')]
            digits = len(body) - len(body.lstrip('0123456789'))
            cls = body[digits:]
            if digits and int(body[:digits]) == len(cls) and '__ZTV' + body in namer.defined:
                subclasses.setdefault(namer.metaclass(cls)['super'], []).append(cls)
    vtables = {}
    for cls, entry in classes.items():
        for slot in entry['vtable']:
            if slot['kind'] != 'pure':
                continue
            chain, ancestor = [], cls
            while ancestor in classes:
                chain.append(ancestor)
                ancestor = classes[ancestor]['super']
            for ancestor in chain:
                slots = {s['offset']: s for s in classes[ancestor]['vtable']}
                if slots.get(slot['offset'], {}).get('kind') != 'pure':
                    break
                found = None
                for sub in sorted(subclasses.get(ancestor, [])):
                    if sub not in vtables:
                        vtables[sub] = {s['offset']: s for s in namer.vtable('__ZTV' + macho.mclass(sub))}
                    theirs = vtables[sub].get(slot['offset'])
                    if theirs and theirs['kind'] in ('def', 'private'):
                        found = theirs['symbol']
                        break
                if found:
                    slot['pure_symbol'], slot['pure_source'] = found, 'AppleIntelICLGraphics'
                    break
                # A sibling in the contract that derives from the same ancestor and implements the slot.
                for other in sorted(classes):
                    entry_chain, up = [], classes[other]['super']
                    while up in classes:
                        entry_chain.append(up)
                        up = classes[up]['super']
                    theirs = {s['offset']: s for s in classes[other]['vtable']}.get(slot['offset'])
                    if ancestor in entry_chain and theirs and theirs['kind'] in ('def', 'private'):
                        found = theirs['symbol']
                        break
                if found:
                    slot['pure_symbol'], slot['pure_source'] = found, 'sibling'
                    break


def extract(kdk, output, pure_names=DEFAULT_PURE_NAMES):
    images = locked_images(kdk)
    classes, libraries = {}, {}
    with tempfile.TemporaryDirectory() as work:
        loaded = {key: macho.Image(macho.thin(Path(kdk) / IMAGES[key][0], work))
                  for key, info in images.items() if info['role'] != 'symbolset'}
        for key, wanted in CLASSES.items():
            pending = list(wanted)
            while pending:
                cls = pending.pop(0)
                if cls in classes:
                    continue
                entry = class_entry(loaded[key], cls)
                entry['image'] = key
                classes[cls] = entry
                parent = entry['super']
                if f'__ZN{macho.mclass(parent)}9MetaClassC2Ev' in loaded[key].defined:
                    pending.append(parent)
        name_pures(classes, loaded['AppleIntelICLGraphics'])
        for key, info in images.items():
            if info['role'] == 'family':
                names = loaded[key].exports()
            elif info['role'] == 'symbolset':
                names = macho.run(['xcrun', 'nm', '-arch', 'x86_64', '-gj', Path(kdk) / IMAGES[key][0]]).split()
            else:
                continue
            libraries[info['bundle']] = {'image': key, 'version': info['version'],
                                         'compatible_version': info['compatible_version'],
                                         'exports': sorted(set(names))}
    symbols = [s['symbol'] for c in classes.values() for s in c['vtable'] if s['symbol']]
    symbols += [s['pure_symbol'] for c in classes.values() for s in c['vtable'] if s.get('pure_symbol')]
    names = macho.demangle(symbols)
    for entry in classes.values():
        for slot in entry['vtable']:
            if slot['symbol'] and slot['kind'] != 'pure':
                slot['key'] = macho.method_key(slot['symbol'], names[slot['symbol']])
            if slot.get('pure_symbol'):
                slot['pure_key'] = macho.method_key(slot['pure_symbol'], names[slot['pure_symbol']])
    if pure_names and Path(pure_names).is_file():
        table = json.loads(Path(pure_names).read_text())
        for cls, slots in table.items():
            if cls == 'comment':
                continue
            for offset, name in slots.items():
                slot = next((s for s in classes[cls]['vtable'] if s['offset'] == int(offset)), None)
                if slot is None or slot['kind'] != 'pure' or 'pure_key' in slot:
                    fail(f'{pure_names}: {cls}+{offset} is not an unnamed pure slot')
                slot['pure_key'], slot['pure_source'] = name['key'], 'header: ' + name['source']
    for entry in classes.values():
        entry['words'] = len(entry['vtable'])
        entry['counts'] = {kind: sum(1 for s in entry['vtable'] if s['kind'] == kind)
                           for kind in ('def', 'private', 'import', 'pure', 'null')}
    contract = {'schema': 1, 'target': TARGET, 'tool': 'tools/inspect-accel-abi.py',
                'convention': 'offset = byte offset of the word in the __ZTV symbol; words after the two '
                              'header words (offset 16 onward), the trailing null word included',
                'images': images, 'classes': dict(sorted(classes.items())),
                'libraries': dict(sorted(libraries.items())), 'limitations': LIMITATIONS}
    Path(output).parent.mkdir(parents=True, exist_ok=True)
    Path(output).write_text(dump(contract) + '\n')
    return contract


def dump(value, indent=0):
    """JSON with one vtable slot or export name per line (reviewable diffs, ~1.5 MB)."""
    pad = ' ' * indent
    if isinstance(value, dict) and value and any(isinstance(v, (dict, list)) for v in value.values()):
        items = [f'{pad} {json.dumps(k)}: {dump(v, indent + 1).lstrip()}' for k, v in value.items()]
        return pad + '{\n' + ',\n'.join(items) + '\n' + pad + '}'
    if isinstance(value, list) and value and all(isinstance(v, (dict, str)) for v in value):
        return pad + '[\n' + ',\n'.join(f'{pad} {json.dumps(v)}' for v in value) + '\n' + pad + ']'
    return pad + json.dumps(value)


# ---------------------------------------------------------------- audit
#
# The loader (kxld_vtable_patch in xnu, re-implemented by kmutil) treats a child vtable word as:
# defined in the kext -> kept; ___cxa_pure_virtual -> kept; the parent's symbol -> kept; any other
# imported symbol -> replaced by the parent's entry, refused when that entry is a pad slot
# ("Vtable patching failed"). The audit accepts a patched word only when it names the same method
# (method key) as the parent's entry, so a mis-declared signature cannot be patched over silently.

PAD = '_RESERVED'


def load_allow(path):
    if path is None:
        return {'trampolines': {}, 'new_virtuals': {}}
    data = json.loads(Path(path).read_text())
    unknown = set(data) - {'trampolines', 'new_virtuals', 'comment'}
    if unknown:
        fail(f'{path}: unknown keys {sorted(unknown)}')
    return {'trampolines': {c: {int(o): s for o, s in m.items()} for c, m in data.get('trampolines', {}).items()},
            'new_virtuals': {c: set(v) for c, v in data.get('new_virtuals', {}).items()}}


def kext_binary(path):
    """(binary, Info.plist or None) for a .kext bundle or a bare binary."""
    path = Path(path)
    if path.is_dir():
        info = path / 'Contents/Info.plist'
        plist = plistlib.loads(info.read_bytes())
        return path / 'Contents/MacOS' / plist['CFBundleExecutable'], info
    for parent in path.parents:
        if parent.suffix == '.kext' and (parent / 'Contents/Info.plist').is_file():
            return path, parent / 'Contents/Info.plist'
    return path, None


def records(image):
    """{class: {base, base_size, size}} from BIGSURF_ACCEL_ABI records (`_bsabi_<Class>`)."""
    found = {}
    for symbol, (address, _, _, _) in image.defined.items():
        if not symbol.startswith('_bsabi_'):
            continue
        base_size, size = image.word(address), image.word(address + 8)
        if address + 16 not in image.local:
            fail(f'{symbol}: base-name pointer has no local relocation')
        found[symbol[len('_bsabi_'):]] = {'base': image.cstring(image.word(address + 16)),
                                          'base_size': base_size, 'size': size}
    return found


def audit_class(image, cls, record, contract, allow, names, problems):
    base = record['base']
    entry = contract['classes'].get(base)
    note = []

    def bad(message):
        problems.append(f'{cls}: {message}')
    if entry is None:
        bad(f'base {base} is not in the contract')
        return {'base': base}
    if record['base_size'] != entry['size']:
        bad(f'sizeof({base}) is {record["base_size"]} in the kext, {entry["size"]} in the contract')
    meta = image.metaclass(cls)
    if meta['name'] != cls or meta['super'] != base:
        bad(f'MetaClass registers {meta["name"]} : {meta["super"]}, expected {cls} : {base}')
    if meta['size'] != record['size'] or meta['size'] < entry['size']:
        bad(f'MetaClass size {meta["size"]} vs sizeof({cls}) {record["size"]}, base {entry["size"]}')
    ours = image.vtable('__ZTV' + macho.mclass(cls))
    theirs = [s for s in entry['vtable'] if s['kind'] != 'null' or s is not entry['vtable'][-1]]
    if not ours or ours[-1]['kind'] != 'null':
        bad('vtable does not end with a null word')
    else:
        ours = ours[:-1]
    trampolines = allow['trampolines'].get(cls, {})
    for offset in trampolines:
        slot = next((s for s in theirs if s['offset'] == offset), None)
        if slot is None or slot['kind'] != 'private':
            bad(f'listed trampoline at +{offset} is not on a private {base} slot')
    allowed_new = allow['new_virtuals'].get(cls, set())
    for slot in ours[len(theirs):]:
        if slot['symbol'] not in allowed_new:
            bad(f'+{slot["offset"]}: new virtual {names.get(slot["symbol"], slot["symbol"])} not listed')
    if len(ours) < len(theirs):
        bad(f'vtable has {len(ours)} slots before its null word, {base} has {len(theirs)}')
    counts = {'inherited': 0, 'patched': 0, 'overridden': 0, 'trampoline': 0}
    for mine, slot in zip(ours, theirs):
        offset, symbol, kind = slot['offset'], mine['symbol'], mine['kind']
        want = slot.get('pure_key') if slot['kind'] == 'pure' else slot.get('key')
        label = f'+{offset}'
        if kind == 'null' and slot['kind'] == 'null':
            continue
        if slot['kind'] == 'null':
            bad(f'{label}: {names.get(symbol, symbol)} where {base} has a null word')
        elif kind == 'null':
            bad(f'{label}: null word where {base} has {slot.get("key") or "a pure virtual"}')
        elif kind == 'pure':
            bad(f'{label}: pure virtual left unimplemented ({want or "unnamed"})')
        elif kind in ('def', 'private'):
            if offset in trampolines:
                if symbol != trampolines[offset]:
                    bad(f'{label}: {symbol} is not the listed trampoline {trampolines[offset]}')
                counts['trampoline'] += 1
                continue
            key = macho.method_key(symbol, names.get(symbol))
            if slot['symbol'] and PAD in slot['symbol']:
                bad(f'{label}: {key} defined over {base} pad slot {slot["symbol"]}')
            elif want is None and slot['kind'] == 'pure':
                note.append(f'{label}: unnamed pure slot implemented by {key}')
                counts['overridden'] += 1
            elif key != want:
                bad(f'{label}: overrides {want} with {key}')
            else:
                counts['overridden'] += 1
        elif symbol == slot['symbol']:
            if slot['kind'] == 'private':
                bad(f'{label}: inherits private {slot["key"]} ({symbol} is not exported; override or trampoline)')
            counts['inherited'] += 1
        else:
            key = macho.method_key(symbol, names.get(symbol))
            if slot['kind'] == 'pure':
                bad(f'{label}: pure virtual {want or "unnamed"} would be patched from {key}')
            elif PAD in slot['symbol']:
                bad(f'{label}: {key} over {base} pad slot {slot["symbol"]} (Vtable patching failed)')
            elif key != want:
                bad(f'{label}: {key} would be patched to {base} {want}')
            else:
                counts['patched'] += 1
    return {'base': base, 'base_size': record['base_size'], 'size': meta['size'], 'words': len(ours) + 1,
            **counts, 'notes': note}


def audit(kext, contract_path, allow_path=None, libraries=None):
    contract = json.loads(Path(contract_path).read_text())
    if contract.get('target') != TARGET:
        fail(f'{contract_path}: contract target is not {TARGET}')
    allow = load_allow(allow_path)
    binary, info = kext_binary(kext)
    problems = []
    with tempfile.TemporaryDirectory() as work:
        image = macho.Image(macho.thin(binary, work))
        found = records(image)
        if not found:
            problems.append('no BIGSURF_ACCEL_ABI records in the kext')
        symbols = {s['symbol'] for c in found for s in image.vtable('__ZTV' + macho.mclass(c)) if s['symbol']}
        names = macho.demangle(symbols)
        classes = {cls: audit_class(image, cls, rec, contract, allow, names, problems)
                   for cls, rec in sorted(found.items())}
        if libraries is None and info is not None:
            libraries = sorted(plistlib.loads(info.read_bytes()).get('OSBundleLibraries', {}))
            source = 'Info.plist'
        elif libraries is None:
            libraries, source = sorted(contract['libraries']), 'all contract libraries'
        else:
            source = 'command line'
        exports = set()
        for library in libraries:
            if library not in contract['libraries']:
                problems.append(f'declared library {library} is not in the contract')
                continue
            exports.update(contract['libraries'][library]['exports'])
        unresolved = sorted(image.undefined - exports)
        problems += [f'unresolved import {names.get(s) or macho.demangle([s])[s]} ({s})' for s in unresolved]
    return {'kext': str(kext), 'binary': str(binary), 'binary_sha256': macho.sha256(binary),
            'contract_sha256': macho.sha256(contract_path), 'libraries': libraries,
            'libraries_from': source, 'imports': len(image.undefined), 'unresolved': unresolved,
            'classes': classes, 'problems': problems, 'pass': not problems}


# ---------------------------------------------------------------- generate (D3.2)
#
# Our classes (PLAN §3) and their bases. For each, the generator emits from the contract:
#   BIGSURF_TAHOE_FWD_<C>  declarations of one trampoline per private base slot a subclass would
#                          otherwise bind to by name (the narrowed list, below);
#   BIGSURF_PURES_<C>      declarations of every pure slot of the base, by pure_key;
#   BIGSURF_OWN_<C>        declarations of the private slots listed in IMPLEMENTED (D3.3);
#   BIGSURF_TAHOE_FWD_DEFS naked tail jumps through the base's exported vtable. The vtable address is
#                          loaded through the GOT: ld -kext leaves a RIP-relative lea to an undefined
#                          symbol unrelocated (WTL gen_tahoe_fwd.py), GOT slots get relocations.
# Return types are decltype() of the call on the vendored base declaration, so nothing is guessed here;
# a slot the vendored header does not declare fails to compile.
#
# Narrowed list: a private slot is left out when an exported ancestor method has the same method key.
# A subclass that does not redeclare it points at that ancestor symbol, and the loader patches in
# the private parent entry (getWorkLoop, getRetainCount on 25G241).

OURS = {
    'BigSurfAccel': 'IOGraphicsAccelerator2', 'BigSurfDisplayMachine': 'IOAccelLegacyDisplayMachine',
    'BigSurfDisplayPipe': 'IOAccelLegacyDisplayPipe', 'BigSurfSurface': 'IOAccelLegacySurface',
    'BigSurfEventMachine': 'IOAccelEventMachineFast2', 'BigSurfTask': 'IOAccelTask',
    'BigSurfMemoryMap': 'IOAccelMemoryMap', 'BigSurfResource': 'IOAccelResource2',
    'BigSurfSysMemory': 'IOAccelSysMemory', 'BigSurfVidMemory': 'IOAccelVidMemory',
    'BigSurfGLContext': 'IOAccelGLContext2', 'BigSurf2DContext': 'IOAccel2DContext2',
    'BigSurfCLContext': 'IOAccelCLContext2', 'BigSurfVideoContext': 'IOAccelVideoContext2',
    'BigSurfAGDC': 'AppleGraphicsDeviceControl',
    # #1050 GPU usage: the statistics object behind PerformanceStatistics, and the DRM client as the
    # IOAccelSubmitter2 child Activity Monitor adds up per process (an in-image ancestor of the contexts).
    'BigSurfStatistics': 'IOAccelStatistics2', 'IOAccelBigSurfDRMClient': 'IOAccelSubmitter2',
}
# Chains of the IOKit roots the contract does not carry (libkern/IOKit KPI classes).
ROOTS = {'OSObject': ['OSObject'], 'IOService': ['IOService', 'IORegistryEntry', 'OSObject'],
         'IOUserClient': ['IOUserClient', 'IOService', 'IORegistryEntry', 'OSObject']}
DEFAULT_GENERATED = ROOT / 'kexts/BigSurfAccel/generated'
# Private base slots a class of ours implements itself (D3.3), so they are no trampolines; the generator
# declares them in BIGSURF_OWN_<C> instead. IOAccelResource2::pageoff(..., unsigned long long) on 25G241
# only tail-calls this->pageoff(event, b, out) (vtable +464); BigSurfResource does the same.
IMPLEMENTED = {('BigSurfResource', 'pageoff(IOAccelEvent*, bool, bool*, unsigned long long)')}


def ancestors(contract, cls):
    chain, up = [], contract['classes'][cls]['super']
    while up in contract['classes']:
        chain.append(up)
        up = contract['classes'][up]['super']
    if up not in ROOTS:
        fail(f'{cls}: root class {up} has no known chain')
    return chain + ROOTS[up]


def exported_methods(contract):
    """{(class, method key)} for every exported C++ method of the contract libraries."""
    symbols = {s for lib in contract['libraries'].values() for s in lib['exports'] if s.startswith('__ZN')}
    names = macho.demangle(symbols)
    found = set()
    for symbol, text in names.items():
        key = macho.method_key(symbol, text)
        head = text[:len(text) - len(key)] if text.endswith(key) else text.split('(')[0]
        owner = head.rsplit('::', 1)[0] if '::' in head else None
        if key.startswith('~'):
            owner = text.split('::')[0]
        if owner:
            found.add((owner, key))
    return found


def narrowed_private(contract, exported=None, implemented=IMPLEMENTED):
    """[{class, base, offset, key, symbol}] the trampoline table must hold, in class/offset order."""
    exported = exported if exported is not None else exported_methods(contract)
    table = []
    for ours, base in OURS.items():
        chain = ancestors(contract, base)
        for slot in contract['classes'][base]['vtable']:
            if slot['kind'] != 'private':
                continue
            if any((owner, slot['key']) in exported for owner in chain):
                continue
            if (ours, slot['key']) in implemented:
                continue
            table.append({'class': ours, 'base': base, 'offset': slot['offset'], 'key': slot['key'],
                          'symbol': slot['symbol']})
    return table


def split_key(key):
    """'f(A, B<C, D>) const' -> ('f', ['A', 'B<C, D>'], ' const')."""
    open_at = key.index('(')
    depth, close_at = 0, None
    for index in range(open_at, len(key)):
        depth += key[index] in '(<'
        depth -= key[index] in ')>'
        if depth == 0:
            close_at = index
            break
    inner, params, start, depth = key[open_at + 1:close_at], [], 0, 0
    for index, char in enumerate(inner + ','):
        depth += char in '(<'
        depth -= char in ')>'
        if char == ',' and depth == 0:
            if inner[start:index].strip():
                params.append(inner[start:index].strip())
            start = index + 1
    return key[:open_at], params, key[close_at + 1:]


def declaration(base, key, qualifier=None, body=None):
    """`auto f(P a0, ...) q -> decltype(...)`, as an in-class declaration (qualifier None) or an
    out-of-class definition `auto Q::f(...)` followed by body."""
    name, params, quals = split_key(key)
    const = 'const ' if 'const' in quals else ''
    args = ', '.join(f'bsabi::type<{p}> a{i}' for i, p in enumerate(params))
    probe = ', '.join(f'bsabi::value<{p}>()' for p in params)
    ret = f'decltype(bsabi::value<{const}{base} &>().{name}({probe}))'
    head = f'auto {qualifier + "::" if qualifier else ""}{name}({args}){quals} -> {ret}'
    return head + (' override;' if body is None else ' ' + body)


def generate(contract_path=DEFAULT_CONTRACT, output=DEFAULT_GENERATED):
    contract = json.loads(Path(contract_path).read_text())
    table = narrowed_private(contract)
    lines = ['// GENERATED by tools/inspect-accel-abi.py generate from kexts/BigSurfAccel/abi/contract-25G241.json.',
             '// Do not edit; regenerate. 25G241 only (see the contract\'s image hashes).',
             '#pragma once', '',
             'namespace bsabi {',
             'template <class T> T &&value();      // unevaluated operands only',
             'template <class T> using type = T;   // spells any demangled type as a declarator',
             '}', '']
    defs = []
    for ours, base in OURS.items():
        mine = [row for row in table if row['class'] == ours]
        lines.append(f'#define BIGSURF_TAHOE_FWD_{ours} \\')
        lines += [f'    {declaration(base, row["key"])} \\' for row in mine]
        lines.append('    /* {} trampolines over {} */'.format(len(mine), base))
        pures = [s for s in contract['classes'][base]['vtable'] if s['kind'] == 'pure']
        if any('pure_key' not in s for s in pures):
            fail(f'{base}: unnamed pure slot; add it to pure-names.json')
        lines.append(f'#define BIGSURF_PURES_{ours} \\')
        lines += [f'    {declaration(base, s["pure_key"])} \\' for s in pures]
        lines.append('    /* {} pure slots of {} */'.format(len(pures), base))
        own = [s for s in contract['classes'][base]['vtable']
               if s['kind'] == 'private' and (ours, s['key']) in IMPLEMENTED]
        lines.append(f'#define BIGSURF_OWN_{ours} \\')
        lines += [f'    {declaration(base, s["key"])} \\' for s in own]
        lines.append('    /* {} private slots of {} implemented by {} */'.format(len(own), base, ours))
        for row in mine:
            vtable = '__ZTV' + macho.mclass(base)
            asm = (f'{{ __asm__("movq {vtable}@GOTPCREL(%rip), %r11\\n\\tjmpq *{row["offset"]}(%r11)"); }}')
            defs.append(f'__attribute__((naked)) {declaration(base, row["key"], ours, asm)}')
    lines.append('#define BIGSURF_TAHOE_FWD_DEFS \\')
    lines += [f'    {d} \\' for d in defs]
    lines.append(f'    /* {len(defs)} trampolines */')
    output = Path(output)
    output.mkdir(parents=True, exist_ok=True)
    (output / 'BaseOverrides.hpp').write_text('\n'.join(lines) + '\n')
    (output / 'trampolines-25G241.json').write_text(dump({
        'source': 'tools/inspect-accel-abi.py generate', 'contract_sha256': macho.sha256(contract_path),
        'rule': 'private base slots without an exported ancestor method of the same key, less those our class '
                'implements (IMPLEMENTED)', 'implemented': sorted(f'{c} {k}' for c, k in IMPLEMENTED),
        'trampolines': table}) + '\n')
    return table


def summary(contract):
    return {cls: {'super': e['super'], 'size': e['size'], 'words': e['words'], **e['counts'],
                  'unnamed_pure': sum(1 for s in e['vtable'] if s['kind'] == 'pure' and 'pure_key' not in s)}
            for cls, e in contract['classes'].items()}


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest='mode', required=True)
    ex = sub.add_parser('extract')
    ex.add_argument('--kdk', type=Path, default=DEFAULT_KDK)
    ex.add_argument('--output', type=Path, default=DEFAULT_CONTRACT)
    au = sub.add_parser('audit')
    au.add_argument('kext', type=Path, help='.kext bundle or its x86_64 binary')
    au.add_argument('--contract', type=Path, default=DEFAULT_CONTRACT)
    au.add_argument('--allow', type=Path, help='JSON: {"trampolines": {class: {offset: symbol}}, '
                                              '"new_virtuals": {class: [symbol]}}')
    au.add_argument('--library', action='append', help='declared library (default: Info.plist OSBundleLibraries)')
    ge = sub.add_parser('generate')
    ge.add_argument('--contract', type=Path, default=DEFAULT_CONTRACT)
    ge.add_argument('--output', type=Path, default=DEFAULT_GENERATED)
    args = parser.parse_args(argv)
    if args.mode == 'generate':
        table = generate(args.contract, args.output)
        print(json.dumps({'trampolines': len(table), 'output': str(args.output)}))
        return 0
    if args.mode == 'extract':
        contract = extract(args.kdk, args.output)
        print(json.dumps(summary(contract), indent=1))
        return 0
    report = audit(args.kext, args.contract, args.allow, args.library)
    print(json.dumps(report, indent=1))
    for problem in report['problems']:
        print('MISMATCH ' + problem, file=sys.stderr)
    return 0 if report['pass'] else 1


if __name__ == '__main__':
    sys.exit(main())
