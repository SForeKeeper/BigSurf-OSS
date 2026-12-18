"""Mach-O reading helpers for tools/inspect-accel-abi.py (x86_64 kexts, classic relocations).

Symbols come from `nm -m`, relocations from `otool -rv`, disassembly from Homebrew llvm 20's
llvm-objdump and demangling from its llvm-cxxfilt; struct is used only for the header, the
segment map and reading data words. A fat input is thinned to its x86_64 slice with lipo first.

Resolution rules (25G241 KDK): a pointer word is named by the
external relocation at its address (an imported symbol, `___cxa_pure_virtual` included), or, when a
local relocation sits there, by the defined symbol at the stored address; a word with neither is
null when zero and an error otherwise. Chained fixups are refused.
"""
import hashlib
import os
from pathlib import Path
import re
import struct
import subprocess

LLVM = Path(os.environ.get('BIGSURF_LLVM', '/opt/homebrew/opt/llvm@20/bin'))
DEVELOPER_DIR = '/Applications/Xcode.app/Contents/Developer'
PURE = '___cxa_pure_virtual'
OSMETACLASS_CTOR = '__ZN11OSMetaClassC2EPKcPKS_j'
LC_SEGMENT_64, LC_DYLD_CHAINED_FIXUPS = 0x19, 0x80000034


def tool_env():
    env = dict(os.environ)
    if Path(DEVELOPER_DIR).is_dir():
        env.setdefault('DEVELOPER_DIR', DEVELOPER_DIR)
    env.pop('SDKROOT', None)
    return env


def run(argv, input=None):
    return subprocess.run([str(a) for a in argv], env=tool_env(), check=True, capture_output=True,
                          text=True, input=input, timeout=600).stdout


def sha256(path):
    hasher = hashlib.sha256()
    with Path(path).open('rb') as stream:
        for block in iter(lambda: stream.read(1 << 20), b''):
            hasher.update(block)
    return hasher.hexdigest()


def thin(path, workdir):
    """The x86_64 Mach-O for `path`: itself when thin, else a lipo slice under workdir."""
    archs = run(['xcrun', 'lipo', '-archs', path]).split()
    if 'x86_64' not in archs:
        raise ValueError(f'{path}: no x86_64 slice ({" ".join(archs)})')
    if archs == ['x86_64']:
        return Path(path)
    out = Path(workdir) / (Path(path).name + '.x86_64')
    run(['xcrun', 'lipo', path, '-thin', 'x86_64', '-output', out])
    return out


def mclass(name):
    """Itanium source-name of a (non-nested) class: '13IOAccelerator'."""
    return f'{len(name)}{name}'


def demangle(names):
    names = sorted(set(names))
    if not names:
        return {}
    out = run([LLVM / 'llvm-cxxfilt', '-n'], input='\n'.join(n[1:] if n.startswith('__Z') else n
                                                              for n in names) + '\n')
    return dict(zip(names, out.splitlines()))


def method_key(symbol, demangled):
    """A slot's identity with its class qualifier removed: 'start(IOService*)', '~D0', '~D1'.

    D1 (complete) and D2 (base) destructors compare equal; D0 (deleting) is its own key."""
    match = re.search(r'D([012])Ev$', symbol)
    text = demangled or symbol
    depth, paren = 0, None
    for index, char in enumerate(text):
        if char == '<':
            depth += 1
        elif char == '>':
            depth -= 1
        elif char == '(' and depth == 0 and not text[:index].endswith('operator'):
            paren = index
            break
    if paren is None:
        return text
    head, params = text[:paren], text[paren:]
    method = head.rsplit('::', 1)[-1]
    if match and method.startswith('~'):
        return '~D0' if match[1] == '0' else '~D1'
    return method + params


class Image:
    """One thin x86_64 MH_KEXT_BUNDLE (a linked kext) and its symbol and relocation tables."""

    def __init__(self, path):
        self.path = Path(path)
        self.data = self.path.read_bytes()
        magic, cpu, _, kind, count, size, _, _ = struct.unpack_from('<8I', self.data)
        if magic != 0xfeedfacf or cpu != 0x01000007:
            raise ValueError(f'{path}: not a thin x86_64 Mach-O')
        if kind != 11:
            raise ValueError(f'{path}: not a kext bundle (filetype {kind})')
        self.segments, self.sections = [], []
        position = 32
        for _ in range(count):
            command, length = struct.unpack_from('<2I', self.data, position)
            if command == LC_DYLD_CHAINED_FIXUPS:
                raise ValueError(f'{path}: chained fixups are not supported')
            if command == LC_SEGMENT_64:
                name = self.data[position + 8:position + 24].rstrip(b'\0').decode()
                vm, vmsize, offset, filesize, _, _, nsects, _ = struct.unpack_from(
                    '<4Q4I', self.data, position + 24)
                self.segments.append((name, vm, vmsize, offset, filesize))
                for s in range(nsects):
                    base = position + 72 + s * 80
                    sect = self.data[base:base + 16].rstrip(b'\0').decode()
                    addr, sz = struct.unpack_from('<2Q', self.data, base + 32)
                    self.sections.append((name, sect, addr, sz))
            position += length
        if position != 32 + size:
            raise ValueError(f'{path}: load-command size mismatch')
        if not self.segments or self.segments[0][1] != 0:
            raise ValueError(f'{path}: first segment not at address 0 (relocation base ambiguous)')
        self._symbols()
        self._relocations()

    # ---------------------------------------------------------------- tables
    def _symbols(self):
        self.defined, self.undefined, self.by_address = {}, set(), {}
        pattern = re.compile(r'^([0-9a-f]{16}) \((\w+),(\w+)\) (.*?)(external|non-external)'
                             r'(?: \(was a private external\))? (\S+)')
        for line in run(['xcrun', 'nm', '-m', self.path]).splitlines():
            if '(undefined)' in line:
                match = re.search(r'\(undefined\)(?: \[lazy bound\])?(?: weak)? external (\S+)', line)
                if match:
                    self.undefined.add(match[1])
                continue
            match = pattern.match(line)
            if not match:
                continue
            address = int(match[1], 16)
            scope = 'external' if match[5] == 'external' and 'private external' not in match[4] else 'local'
            self.defined[match[6]] = (address, match[2], match[3], scope)
            self.by_address.setdefault(address, []).append(match[6])
        self._starts = sorted({(v[0], v[1], v[2]) for v in self.defined.values()})

    def _relocations(self):
        self.external, self.local = {}, set()
        target = None
        for line in run(['xcrun', 'otool', '-rv', self.path]).splitlines():
            if line.startswith('External relocation'):
                target = self.external
                continue
            if line.startswith('Local relocation'):
                target = self.local
                continue
            match = re.match(r'^([0-9a-f]{8}) (True|False) +(\?\( ?\d\)|\w+) +(True|False) +(\w+) +(True|False) +(\S+)',
                             line)
            if not match or target is None:
                continue
            address = int(match[1], 16)
            if target is self.external:
                if match[4] != 'True' or match[6] != 'False':
                    raise ValueError(f'{self.path}: unexpected entry in external relocations: {line}')
                self.external[address] = match[7]
            else:
                self.local.add(address)

    # ---------------------------------------------------------------- data
    def read(self, address, length):
        for _, vm, vmsize, offset, filesize in self.segments:
            if vm <= address and address + length <= vm + filesize:
                return self.data[offset + address - vm:offset + address - vm + length]
        raise ValueError(f'{self.path}: address {address:#x} not file-backed')

    def word(self, address):
        return struct.unpack('<Q', self.read(address, 8))[0]

    def cstring(self, address):
        for _, vm, _, offset, filesize in self.segments:
            if vm <= address < vm + filesize:
                start = offset + address - vm
                return self.data[start:self.data.index(b'\0', start)].decode()
        raise ValueError(f'{self.path}: string address {address:#x} not file-backed')

    def name_at(self, address):
        """The preferred defined symbol at address: external first, then D1/C1 over D2/C2 aliases."""
        names = self.by_address.get(address, [])
        if not names:
            return None
        return sorted(names, key=lambda n: (self.defined[n][3] != 'external',
                                            bool(re.search(r'[CD]2E', n)), n))[0]

    def span(self, symbol):
        """Bytes from symbol to the next higher symbol of its section, or to the section end."""
        address, segment, section, _ = self.defined[symbol]
        later = [a for a, seg, sect in self._starts if seg == segment and sect == section and a > address]
        end = [addr + size for seg, sect, addr, size in self.sections
               if seg == segment and sect == section and addr <= address < addr + size]
        if len(end) != 1:
            raise ValueError(f'{symbol}: section of the symbol not found')
        return min(later + end) - address

    def pointer(self, address):
        """(symbol, kind) of the pointer word at address; kind in def|private|import|pure|null."""
        if address in self.external:
            name = self.external[address]
            if name == PURE:
                return name, 'pure'
            if name in self.defined:     # kexts bind even their own exports through external relocations
                return name, 'def' if self.defined[name][3] == 'external' else 'private'
            return name, 'import'
        value = self.word(address)
        if address in self.local:
            name = self.name_at(value)
            if name is None:
                raise ValueError(f'{self.path}: local relocation at {address:#x} -> {value:#x} has no symbol')
            return name, 'def' if self.defined[name][3] == 'external' else 'private'
        if value == 0:
            return None, 'null'
        raise ValueError(f'{self.path}: unrelocated non-zero word at {address:#x}')

    def vtable(self, symbol):
        """Every word after the two header words, as {offset, symbol, kind}; offset is bytes into symbol."""
        address = self.defined[symbol][0]
        size = self.span(symbol)
        if size % 8 or size < 24:
            raise ValueError(f'{symbol}: span {size} is not a vtable')
        slots = []
        for offset in range(16, size, 8):
            name, kind = self.pointer(address + offset)
            slots.append({'offset': offset, 'symbol': name, 'kind': kind})
        return slots

    def exports(self):
        return sorted(n for n, v in self.defined.items() if v[3] == 'external')

    # ---------------------------------------------------------------- code
    def disassemble(self, symbol):
        """[(address, mnemonic, operands, comment_target or None)] for one function."""
        text = run([LLVM / 'llvm-objdump', '-d', '--no-show-raw-insn', '--print-imm-hex',
                    f'--disassemble-symbols={symbol}', self.path])
        rows = []
        for line in text.splitlines():
            match = re.match(r'^\s*([0-9a-f]+):\s+(\S+)\s*([^#]*?)\s*(?:##\s*(0x[0-9a-f]+)?.*)?$', line)
            if match and not line.rstrip().endswith('>:'):
                rows.append((int(match[1], 16), match[2], match[3],
                             int(match[4], 16) if match[4] else None))
        if not rows:
            raise ValueError(f'{self.path}: no code for {symbol}')
        return rows

    def reference(self, rows, index):
        """The symbol an instruction refers to: an external relocation inside its bytes, else for a
        rip-relative movq the slot word, else the defined symbol at a rip-relative target."""
        address = rows[index][0]
        end = rows[index + 1][0] if index + 1 < len(rows) else address + 16
        for spot in range(address, end):
            if spot in self.external:
                return self.external[spot]
        target = rows[index][3]
        if target is None:
            return None
        if rows[index][1] == 'movq' and '(%rip)' in rows[index][2]:
            return self.pointer(target)[0]
        return self.name_at(target)

    def metaclass(self, cls):
        """{name, super, size} from cls::MetaClass::MetaClass(): the OSMetaClass(name, super, size) call."""
        symbol = next((s for s in (f'__ZN{mclass(cls)}9MetaClassC2Ev', f'__ZN{mclass(cls)}9MetaClassC1Ev')
                       if s in self.defined), None)
        if symbol is None:
            raise ValueError(f'{self.path}: no MetaClass constructor for {cls}')
        rows = self.disassemble(symbol)
        registers = {}
        for index, (_, mnemonic, operands, target) in enumerate(rows):
            if mnemonic == 'callq':
                if self.reference(rows, index) == OSMETACLASS_CTOR:
                    break
                registers.clear()
                continue
            match = re.fullmatch(r'(.+), %(rsi|rdx|ecx|rcx)', operands.strip())
            if not match:
                continue
            source, register = match[1], match[2]
            if mnemonic in ('movl', 'movq') and source.startswith('$'):
                registers[register] = int(source[1:], 16)
            elif mnemonic in ('leaq', 'movq') and '(%rip)' in source:
                registers[register] = (index, mnemonic)
        else:
            raise ValueError(f'{symbol}: no OSMetaClass::OSMetaClass call')
        size = registers.get('ecx', registers.get('rcx'))
        name_load, super_load = registers.get('rsi'), registers.get('rdx')
        if not isinstance(size, int) or not isinstance(name_load, tuple) or not isinstance(super_load, tuple):
            raise ValueError(f'{symbol}: unexpected MetaClass constructor shape')
        name = self.cstring(rows[name_load[0]][3])
        meta = self.reference(rows, super_load[0])
        match = re.fullmatch(r'__ZN(\d+)(\w+)10gMetaClassE', meta or '')
        if not match or len(match[2]) != int(match[1]):
            raise ValueError(f'{symbol}: superclass reference {meta!r} is not a gMetaClass')
        return {'name': name, 'super': match[2], 'size': size}
