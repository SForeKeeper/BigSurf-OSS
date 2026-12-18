"""Precise sin and cos accuracy (#890): MSL table 8.1 on Intel, 4 ulp, against a Decimal reference with an exact
argument reduction.

The inputs cover [-4, 4] on a 1/256 grid, the floats next to n pi/2 for n up to 256, every power of two from 2^-126
to 2^127 with its neighbours, deterministic mantissas at every exponent, and for each exponent from 2^0 to 2^127 the
float whose x 2/pi lies closest to an integer (within 2^-29 at 0x6f79be45). The reduction takes pi to 200 digits, so
r = x - k pi/2 is exact to far below one float ulp of sin r or cos r.
"""
from decimal import Decimal, localcontext
from functools import lru_cache
import math
from pathlib import Path
import runpy
import struct

_FLOAT = runpy.run_path(str(Path(__file__).with_name('fast_roots.py')))
OPERATIONS = ('sin', 'cos')
ULPS = {'sin': 4, 'cos': 4, 'tan': 6}
# Per exponent 2^0..2^127, the float with the smallest |x 2/pi - round(x 2/pi)| (exhaustive search over mantissas).
HARD = (
    0x3fc90fdb, 0x40490fdb, 0x4096cbe4, 0x4116cbe4, 0x4196cbe4, 0x4216cbe4, 0x4296cbe4, 0x437ce5f1,
    0x43fce5f1, 0x447ce5f1, 0x44fce5f1, 0x450be628, 0x458be628, 0x460be628, 0x468be628, 0x474d246f,
    0x47cd246f, 0x484d246f, 0x4882665e, 0x4902665e, 0x4982665e, 0x4a2562ae, 0x4aa562ae, 0x4b2562ae,
    0x4bf3b47b, 0x4c2332e9, 0x4ca332e9, 0x4d2332e9, 0x4d847661, 0x4e13d4a5, 0x4e93d4a5, 0x4f0ffd14,
    0x4fdbd32f, 0x507fd274, 0x50a3e87f, 0x5123e87f, 0x51a3e87f, 0x5223e87f, 0x52a3e87f, 0x5323e87f,
    0x53b146a6, 0x543146a6, 0x54b146a6, 0x553146a6, 0x55b146a6, 0x56787577, 0x56f87577, 0x57787577,
    0x57b82989, 0x58382989, 0x58dc36c9, 0x596e3d69, 0x59f740b9, 0x5a7bc261, 0x5afe0335, 0x5b7f239f,
    0x5bffb3d4, 0x5c07bcd0, 0x5c87bcd0, 0x5d07bcd0, 0x5d87bcd0, 0x5e07bcd0, 0x5e87bcd0, 0x5f07bcd0,
    0x5fe4112c, 0x6064112c, 0x60ab0ce1, 0x617c556b, 0x61d3b126, 0x6253b126, 0x62ec1b4a, 0x636c1b4a,
    0x63e600c1, 0x642e0733, 0x64ae0733, 0x652e0733, 0x65898498, 0x66098498, 0x66898498, 0x67098498,
    0x67898498, 0x68098498, 0x68898498, 0x6946e3bb, 0x69c6e3bb, 0x6a1976f1, 0x6a9976f1, 0x6b1976f1,
    0x6b9976f1, 0x6c55da58, 0x6cd5da58, 0x6d2063c2, 0x6d85a877, 0x6e05a877, 0x6e85a877, 0x6f79be45,
    0x6ff9be45, 0x7079be45, 0x70f9be45, 0x7179be45, 0x71f9be45, 0x723fa09a, 0x72bfa09a, 0x733fa09a,
    0x73e61c18, 0x7452de59, 0x74d2de59, 0x756fa1dc, 0x75949471, 0x76507ce8, 0x76a426eb, 0x77584625,
    0x77d84625, 0x78584625, 0x78a8b883, 0x79407f54, 0x79c07f54, 0x7a105f7f, 0x7afccbab, 0x7b1675c0,
    0x7b9675c0, 0x7c6c3305, 0x7cff01bd, 0x7d7f01bd, 0x7dff01bd, 0x7e7f01bd, 0x7ebdcda0, 0x7f3dcda0,
)


def _float(bits):
    return struct.unpack('<f', struct.pack('<I', bits))[0]


def _bits(value):
    return struct.unpack('<I', struct.pack('<f', value))[0]


@lru_cache(maxsize=1)
def inputs():
    values = {i / 256 for i in range(-4 * 256, 4 * 256 + 1)}
    for n in range(1, 257):
        centre = _bits(n * math.pi / 2)
        values.update(s * _float(centre + k) for k in range(-3, 4) for s in (-1, 1))
    for e in range(-126, 128):
        centre = _bits(2.0 ** e)
        values.update(s * _float(centre + k) for k in (-1, 0, 1) for s in (-1, 1) if centre + k < 0x7f800000)
    state = 0x890
    for e in range(1, 255):
        for _ in range(6):
            state = (state * 1103515245 + 12345) & 0x7fffffff
            values.add((-1 if state & 1 else 1) * _float((e << 23) | (state >> 8 & 0x7fffff)))
    values.update(s * _float(bits) for bits in HARD for s in (-1, 1))
    values.discard(0.0)
    return tuple(sorted(values)) + (0.0, -0.0)


@lru_cache(maxsize=1)
def _half_pi():
    with localcontext() as context:
        context.prec = 210
        def arctan_inverse(n):
            x = Decimal(1) / n; square = x * x; term = total = x; k = 1
            while True:
                term *= -square; k += 2; step = term / k
                if abs(step) < Decimal(10) ** -205:
                    return total
                total += step
        return 8 * arctan_inverse(5) - 2 * arctan_inverse(239)


def reference(value):
    """sin and cos of a float, 80 significant digits."""
    with localcontext() as context:
        context.prec = 210
        x = Decimal.from_float(value)
        half_pi = _half_pi()
        k = (x / half_pi).to_integral_value()
        r = x - k * half_pi
        context.prec = 90
        r = +r; square = r * r
        sine = sterm = r; cosine = cterm = Decimal(1)
        for n in range(1, 100):
            sterm *= -square / Decimal((2 * n) * (2 * n + 1))
            cterm *= -square / Decimal((2 * n - 1) * (2 * n))
            sine += sterm; cosine += cterm
            if max(abs(sterm), abs(cterm)) < Decimal('1e-95'):
                break
        quadrant = int(k % 4)
        return ((sine, cosine, -sine, -cosine)[quadrant], (cosine, -sine, -cosine, sine)[quadrant])


@lru_cache(maxsize=2)
def oracle(operation):
    rows = []
    with localcontext() as context:
        context.prec = 90
        for value in inputs():
            sine, cosine = reference(value)
            real = sine if operation == 'sin' else cosine
            if value == 0:
                real = Decimal(0) if operation == 'sin' else Decimal(1)
            nearest = 0.0 if real == 0 else math.copysign(_FLOAT['round_float'](abs(real)), float(real))
            if operation == 'sin' and value == 0:
                nearest = value
            rows.append((real, ULPS[operation] * _FLOAT['ulp'](abs(real)) if real else Decimal(0), nearest))
    return tuple(rows)


def max_ulp(operation, data):
    """The largest error of an output blob in units of the float ulp at the true value (NaN or inf: None)."""
    worst = 0.0
    with localcontext() as context:
        context.prec = 90
        for (value,), (real, _, _) in zip(struct.iter_unpack('<f', data), oracle(operation)):
            if not math.isfinite(value):
                return None
            if real:
                worst = max(worst, float(abs(Decimal.from_float(value) - real) / _FLOAT['ulp'](abs(real))))
            elif value != 0:
                return None
    return worst


def compare_precise_trig(case, actual, expected):
    operation = case.get('precise_trig_operation')
    if operation not in OPERATIONS or case.get('id') != f'precise-{operation}-domain':
        raise ValueError('precise trigonometry accuracy requires its declared domain case')
    rows = oracle(operation)
    if len(actual) != len(rows) * 4 or len(expected) != len(actual):
        return False
    with localcontext() as context:
        context.prec = 90
        for data in (actual, expected):
            for (value,), (real, limit, nearest) in zip(struct.iter_unpack('<f', data), rows):
                if not math.isfinite(value) or abs(Decimal.from_float(value) - real) > limit:
                    return False
                if real == 0 and _bits(value) != _bits(nearest):   # sin(+-0) keeps the sign
                    return False
    return True
