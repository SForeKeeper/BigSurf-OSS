"""Inverse trigonometry accuracy (#105 N4): acos, asin and atan, fast and precise, against a Decimal80 reference.

Contract applied (MSL table 8.1 precise, table 8.2 fast): acos and asin within 4 ulp (precise) and 5 ulp (fast) on
[-1, 1], the fast asin domain excluding |x| < 2^-125; atan within 5 ulp in both modes. A zero result must be exact.
"""
from decimal import Decimal, localcontext
from functools import lru_cache
import math
from pathlib import Path
import runpy
import struct

_BINARY = runpy.run_path(str(Path(__file__).with_name('fast_binary.py')))
_FLOAT = runpy.run_path(str(Path(__file__).with_name('fast_roots.py')))
OPERATIONS = ('acos', 'asin', 'atan')
LIMITS = {('fast', 'acos'): 5, ('fast', 'asin'): 5, ('fast', 'atan'): 5,
          ('precise', 'acos'): 4, ('precise', 'asin'): 4, ('precise', 'atan'): 5}


def _float(bits):
    return struct.unpack('<f', struct.pack('<I', bits))[0]


@lru_cache(maxsize=6)
def inputs(mode, operation):
    values = {i / 4096 for i in range(-4096, 4097)}
    one = 0x3f800000
    values.update(s * _float(one - k) for k in range(1, 65) for s in (-1, 1))            # just inside +-1
    half = 0x3f000000
    values.update(s * _float(half + k) for k in range(-32, 33) for s in (-1, 1))         # around +-0.5
    low = 124 if not (mode == 'fast' and operation == 'asin') else 125
    values.update(s * 2.0 ** -e for e in range(1, low) for s in (-1, 1))
    if operation == 'atan':
        values.update(s * 2.0 ** e for e in range(1, 64) for s in (-1, 1))
        values.update(i / 64 for i in range(-1024, 1025))
    values.discard(0.0)
    return tuple(sorted(values)) + (0.0, -0.0)


def _reference(operation, x):
    if operation == 'atan':
        return _BINARY['atan'](x)
    if x == 1:
        root = Decimal(0)
    else:
        root = _BINARY['atan'](x / (1 - x * x).sqrt())                                   # asin x
    if operation == 'asin':
        return root if x != 1 else _BINARY['pi']() / 2
    return _BINARY['pi']() / 2 - (root if x != 1 else _BINARY['pi']() / 2)


@lru_cache(maxsize=6)
def oracle(mode, operation):
    rows = []
    with localcontext() as context:
        context.prec = 80
        for value in inputs(mode, operation):
            x = Decimal.from_float(value)
            if abs(x) == 1 and operation != 'atan':
                real = (_BINARY['pi']() / 2) * (1 if x > 0 else -1) if operation == 'asin' else (Decimal(0) if x > 0 else _BINARY['pi']())
            else:
                real = _reference(operation, x)
            limit = 0 if real == 0 else LIMITS[(mode, operation)] * _FLOAT['ulp'](abs(real))
            nearest = 0.0 if real == 0 else math.copysign(_FLOAT['round_float'](abs(real)), float(real))
            rows.append((real, limit, nearest))
    return tuple(rows)


def compare_inverse_trig(case, actual, expected):
    mode, operation = case.get('inverse_trig_mode'), case.get('inverse_trig_operation')
    if (mode, operation) not in LIMITS or case.get('id') != f'{mode}-{operation}-domain':
        raise ValueError('inverse trigonometry accuracy requires its declared domain case')
    rows = oracle(mode, operation)
    if len(actual) != len(rows) * 4 or len(expected) != len(actual):
        return False
    with localcontext() as context:
        context.prec = 80
        for data in (actual, expected):
            for (value,), (real, limit, _) in zip(struct.iter_unpack('<f', data), rows):
                if not math.isfinite(value) or abs(Decimal.from_float(value) - real) > limit:
                    return False
    return True
