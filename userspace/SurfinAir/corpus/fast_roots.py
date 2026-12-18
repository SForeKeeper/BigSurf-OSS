"""Decimal80 oracles for normal binary32 fast sqrt/rsqrt.

MSL 2026-06-04 table 8.2: rsqrt <=2 ULP; sqrt is x*rsqrt(x).
The sqrt bound propagates that rsqrt interval through one rounded product.
Only positive normal inputs and normal finite outputs enter this profile.
"""
from decimal import Decimal, localcontext
from functools import lru_cache
import math
import struct


def from_bits(bits):
    return struct.unpack('<f', struct.pack('<I', bits))[0]


@lru_cache(maxsize=1)
def grid():
    mantissas = {0, 1, 2, 3, 0x7ffffc, 0x7ffffd, 0x7ffffe, 0x7fffff}
    for anchor in range(0x40000, 0x800000, 0x40000):
        mantissas.update((anchor-1, anchor, anchor+1))
    return tuple(from_bits((exponent << 23) | m)
                 for exponent in range(1, 255) for m in sorted(mantissas))


def indices(width):
    return tuple((i+c*1297) % len(grid()) for i in range(len(grid())) for c in range(width))


def inputs(width):
    values = grid()
    return tuple(values[i] for i in indices(width))


def round_float(value):
    # Select the closest of the nearby float encodings using Decimal distances;
    # binary64 is only a seed, avoiding double-rounding at a binary32 midpoint.
    seed = struct.unpack('<I', struct.pack('<f', float(value)))[0]
    bits = min(range(max(0, seed-1), seed+2),
               key=lambda b: (abs(Decimal.from_float(from_bits(b))-value), b & 1))
    return from_bits(bits)


def ulp(value):
    exponent = math.frexp(float(value))[1]-1
    while value < Decimal(2)**exponent:
        exponent -= 1
    while value >= Decimal(2)**(exponent+1):
        exponent += 1
    return Decimal(2)**max(exponent-23, -149)


@lru_cache(maxsize=2)
def oracle(operation):
    if operation not in ('sqrt', 'rsqrt'):
        raise ValueError('unknown fast root')
    rows = []
    with localcontext() as context:
        context.prec = 80
        for value in grid():
            x = Decimal.from_float(value)
            root = x.sqrt()
            inverse = 1/root
            error = 2*ulp(inverse)
            if operation == 'rsqrt':
                real, low, high = inverse, inverse-error, inverse+error
            else:
                # Rounding is monotonic: rounded interval endpoints bound every
                # admissible rsqrt approximation followed by a rounded product.
                real = root
                low = Decimal.from_float(round_float(x*(inverse-error)))
                high = Decimal.from_float(round_float(x*(inverse+error)))
            rows.append((real, low, high, round_float(real)))
    return tuple(rows)


def compare_fast_roots(case, actual, expected):
    operation = case.get('fast_root_operation')
    width = case.get('fast_root_width')
    allowed = {('rsqrt', 1), ('sqrt', 1), ('sqrt', 2), ('sqrt', 3)}
    if (operation, width) not in allowed or case.get('id') != f'fast-{operation}-normal-v{width}':
        raise ValueError('fast root accuracy requires its declared grid')
    order = indices(width)
    if len(actual) != 4*len(order) or len(expected) != len(actual):
        return False
    rows = oracle(operation)
    for data in (actual, expected):
        for (value,), index in zip(struct.iter_unpack('<f', data), order):
            _, low, high, _ = rows[index]
            if not math.isfinite(value) or not low <= Decimal.from_float(value) <= high:
                return False
    return True
