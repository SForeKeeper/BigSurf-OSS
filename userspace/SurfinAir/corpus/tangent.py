"""tan accuracy (#869, #890): fast tan on [-pi, pi] and precise tan over the float range against a Decimal80 reference.

MSL table 8.2 implements fast tan as sin(x) * (1.0 / cos(x)) with sin and cos within an absolute 2^-13 on [-pi, pi].
The bound applied to both modes is that error carried through the quotient: with |ds|, |dc| <= e = 2^-13,
|tan - (s + ds) / (c + dc)| <= e (|s| + |c|) / (|c| (|c| - e)), plus two ULP of the result for the division. Where
|c| <= 2e (within about 2^-12 of +-pi/2) the contract bounds nothing and the result only has to be a number (no NaN).
Precise tan (#890) is held to MSL table 8.1's 6 ulp on Intel at every input, including next to the poles, on the same
inputs plus the large-argument set of precise_trig.py; its reference takes precise_trig.py's exact reduction.
"""
from decimal import Decimal, localcontext
from functools import lru_cache
import math
from pathlib import Path
import runpy
import struct

_FLOAT = runpy.run_path(str(Path(__file__).with_name('fast_roots.py')))
_TRIG = runpy.run_path(str(Path(__file__).with_name('fast_transcendentals.py')))
_PRECISE = runpy.run_path(str(Path(__file__).with_name('precise_trig.py')))
MODES = ('fast', 'precise')
E = Decimal(2) ** -13


def _float(bits):
    return struct.unpack('<f', struct.pack('<I', bits))[0]


@lru_cache(maxsize=2)
def inputs(mode='fast'):
    values = {i / 1024 for i in range(-3 * 1024, 3 * 1024 + 1)}
    for centre, spread in ((0x3fc90fdb, 64), (0x3f490fdb, 8), (0x40490fdb, 8)):            # pi/2, pi/4, pi
        values.update(s * _float(centre + k) for k in range(-spread, spread + 1) for s in (-1, 1))
    values.update(s * 2.0 ** -e for e in range(1, 127) for s in (-1, 1))
    if mode == 'precise':
        values.update(_PRECISE['inputs']())
    values.discard(0.0)
    return tuple(sorted(values)) + (0.0, -0.0)


@lru_cache(maxsize=2)
def oracle(mode='fast'):
    rows = []
    with localcontext() as context:
        context.prec = 80
        for value in inputs(mode):
            if mode == 'precise':
                sine, cosine = _PRECISE['reference'](value)
                real = +(sine / cosine) if value else Decimal(0)
                limit = _PRECISE['ULPS']['tan'] * _FLOAT['ulp'](abs(real)) if real else Decimal(0)
                nearest = value if value == 0 else math.copysign(_FLOAT['round_float'](abs(real)), float(real))
                rows.append((real, limit, nearest))
                continue
            sine, cosine = _TRIG['_trig_pair'](abs(value))
            if value < 0 or (value == 0 and math.copysign(1, value) < 0):
                sine = -sine
            real = sine / cosine
            if abs(cosine) <= 2 * E:
                limit = None
            else:
                limit = E * (abs(sine) + abs(cosine)) / (abs(cosine) * (abs(cosine) - E)) + (
                    2 * _FLOAT['ulp'](abs(real)) if real else 0)
            nearest = 0.0 if real == 0 else math.copysign(_FLOAT['round_float'](abs(real)), float(real))
            rows.append((real, limit, nearest))
    return tuple(rows)


def max_ulp(mode, data):
    """The largest error of an output blob in units of the float ulp at the true value (NaN or inf: None)."""
    worst = 0.0
    with localcontext() as context:
        context.prec = 80
        for (value,), (real, _, _) in zip(struct.iter_unpack('<f', data), oracle(mode)):
            if not math.isfinite(value):
                return None
            if real:
                worst = max(worst, float(abs(Decimal.from_float(value) - real) / _FLOAT['ulp'](abs(real))))
    return worst


def compare_tangent(case, actual, expected):
    if case.get('tangent_mode') not in MODES or case.get('id') != f"{case.get('tangent_mode')}-tan-domain":
        raise ValueError('tan accuracy requires its declared domain case')
    mode = case['tangent_mode']
    rows = oracle(mode)
    if len(actual) != len(rows) * 4 or len(expected) != len(actual):
        return False
    with localcontext() as context:
        context.prec = 80
        for data in (actual, expected):
            for (value,), (real, limit, nearest) in zip(struct.iter_unpack('<f', data), rows):
                if math.isnan(value):
                    return False
                if limit is not None and (not math.isfinite(value) or abs(Decimal.from_float(value) - real) > limit):
                    return False
                if mode == 'precise' and real == 0 and struct.pack('<f', value) != struct.pack('<f', nearest):
                    return False   # tan(+-0) keeps the sign
    return True
