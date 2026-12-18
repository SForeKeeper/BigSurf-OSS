#!/usr/bin/env python3
"""Dump the static Name objects of chosen ACPI devices from an iasl decompile (.dsl)
into the object stream tests/RealDsdtCheck.cpp reads. Local-only input for the
Audio A0 real-table comparison; the DSDT itself stays outside the tracked tree.

Usage: python3 -I dsl_objects.py DSDT.dsl OUT DEVICE_PATH...
DEVICE_PATH is a dotted absolute path such as _SB.PC00.HDAS.IDA.SNDW.

Stream: per device 'D' u16 len path, then per Name 'N' 4 bytes name + value, then 'E'.
Value: 'I' u64 | 'S' u32 len bytes | 'B' u32 len bytes | 'P' u32 count values."""
import re
import struct
import sys
import uuid


def strip(line):
    line = re.sub(r'/\*.*?\*/', '', line)
    out, quoted = [], False
    for i, c in enumerate(line):
        if c == '"':
            quoted = not quoted
        if not quoted and line.startswith('//', i):
            break
        out.append(c)
    return ''.join(out)


def tokens(text):
    return re.findall(r'"[^"]*"|0x[0-9A-Fa-f]+|\d+|[A-Za-z_][A-Za-z_0-9]*|[(){},]', text)


class Parser:
    def __init__(self, toks):
        self.t, self.i = toks, 0

    def peek(self):
        return self.t[self.i] if self.i < len(self.t) else None

    def take(self, want=None):
        tok = self.t[self.i]
        if want is not None and tok != want:
            raise ValueError(f'expected {want!r}, got {tok!r} at {self.i}')
        self.i += 1
        return tok

    def value(self):
        tok = self.take()
        if tok.startswith('"'):
            return ('S', tok[1:-1].encode())
        if tok.startswith('0x') or tok.isdigit():
            return ('I', int(tok, 0))
        if tok in ('Zero', 'One', 'Ones'):
            return ('I', {'Zero': 0, 'One': 1, 'Ones': (1 << 64) - 1}[tok])
        if tok == 'ToUUID':
            self.take('(')
            text = self.take()[1:-1]
            self.take(')')
            return ('B', uuid.UUID(text).bytes_le)
        if tok == 'Package':
            self.take('(')
            self.take()
            self.take(')')
            return ('P', self.items())
        if tok == 'Buffer':
            self.take('(')
            size = int(self.take(), 0)
            self.take(')')
            data = bytes(v for _, v in self.items())
            if len(data) > size:
                raise ValueError('buffer initializer longer than its size')
            return ('B', data + bytes(size - len(data)))
        raise ValueError(f'unsupported token {tok!r}')

    def items(self):
        self.take('{')
        out = []
        while self.peek() != '}':
            out.append(self.value())
            if self.peek() == ',':
                self.take(',')
        self.take('}')
        return out


def objects(lines, wanted):
    """{device path: [(name, value)]} for the direct Name children of each wanted device."""
    found = {w: [] for w in wanted}
    stack = []          # (path or None, depth at which the block opened)
    depth, pending, i = 0, None, 0
    while i < len(lines):
        line = strip(lines[i]).strip()
        m = re.match(r'(Scope|Device)\s*\(\\?([A-Za-z_0-9.^]+)\)', line)
        if m:
            name = m.group(2)
            parent = next((p for p, _ in reversed(stack) if p is not None), '')
            pending = name if m.group(1) == 'Scope' and name.startswith('_SB') else \
                (parent + '.' + name if parent else name)
        elif re.match(r'(Method|If|Else|ElseIf|While|Field|IndexField|PowerResource|ThermalZone|Processor)\b', line):
            pending = False
        if line == '{':
            stack.append((pending if pending else None, depth))
            depth += 1
            pending = None
        elif line.startswith('}'):
            depth -= 1
            stack.pop()
        elif line.startswith('Name (') and stack and stack[-1][0] in found:
            text, j = line, i
            while text.count('(') != text.count(')') or text.count('{') != text.count('}'):
                j += 1
                text += ' ' + strip(lines[j]).strip()
            p = Parser(tokens(text))
            p.take('Name')
            p.take('(')
            name = p.take()
            p.take(',')
            found[stack[-1][0]].append((name, p.value()))
            i = j
        i += 1
    return found


def emit(value, out):
    kind, v = value
    out.append(kind.encode())
    if kind == 'I':
        out.append(struct.pack('<Q', v))
    elif kind in 'SB':
        out.append(struct.pack('<I', len(v)) + v)
    else:
        out.append(struct.pack('<I', len(v)))
        for e in v:
            emit(e, out)


def main():
    src, dst, wanted = sys.argv[1], sys.argv[2], sys.argv[3:]
    found = objects(open(src, encoding='latin-1').read().split('\n'), wanted)
    out = []
    for path in wanted:
        if not found[path]:
            sys.exit(f'no Name objects found under {path}')
        out.append(b'D' + struct.pack('<H', len(path)) + path.encode())
        for name, value in found[path]:
            out.append(b'N' + name.encode().ljust(4, b'_')[:4])
            emit(value, out)
        out.append(b'E')
        print(path, len(found[path]), 'objects')
    open(dst, 'wb').write(b''.join(out))


if __name__ == '__main__':
    main()
