"""Precise fmod (#889): MSL table 8.1, 0 ulp, against an exact rational oracle.

Float operands cover every quotient exponent |x / y| ~ 2^g for g from 0 to 253 (FLT_MAX over FLT_MIN), every sign
combination, exact zero remainders at large quotients, |x| < |y|, signed zeros and infinite divisors. Float operands
and results stay normal: Apple's GPUs flush float subnormals, so a subnormal case would not match natively; the
translator's subnormal results are checked in bigsurf-bsn-tests. Half operands cover every pair of half exponents,
subnormals included (quotients to 2^39). The oracle is x - y trunc(x / y) in Fractions, which is representable in
the operands' format; a zero remainder carries the sign of x. No case yields NaN, so the comparison is exact bytes.
"""
from fractions import Fraction
from functools import lru_cache
import math
import struct

PRECISIONS = ('float', 'half')
# struct formats, mantissa bits, exponent bias, and -log2 of the smallest operand magnitude generated
_FORMAT = {'float': ('<f', '<I', 23, 127, 126), 'half': ('<e', '<H', 10, 15, 24)}


def _value(precision, bits):
    fmt, ifmt = _FORMAT[precision][:2]
    return struct.unpack(fmt, struct.pack(ifmt, bits))[0]


def _round(precision, value):
    """value rounded to the format (ties to even), through the exact double."""
    try:
        return struct.unpack(_FORMAT[precision][0], struct.pack(_FORMAT[precision][0], value))[0]
    except OverflowError:
        return math.copysign(math.inf, value)


@lru_cache(maxsize=2)
def inputs(precision):
    _, _, mbits, bias, low = _FORMAT[precision]
    state = 0x889 if precision == 'float' else 0x88916
    def rand():
        nonlocal state
        state = (state * 1103515245 + 12345) & 0x7fffffff
        return state
    pairs = []
    def add(x, y):
        x, y = _round(precision, x), _round(precision, y)
        if not math.isfinite(x) or y == 0 or math.isnan(y):
            return
        if precision == 'float' and (0 < abs(x) < 2 ** -126 or abs(y) < 2 ** -126 or 0 < abs(remainder(precision, x, y)) < 2 ** -126):
            return
        pairs.append((x, y))
    def mantissa():
        return 1 + (rand() >> 4 & (2 ** mbits - 1)) / 2 ** mbits
    signs = ((1, 1), (-1, 1), (1, -1), (-1, -1))
    if precision == 'float':
        for g in range(0, bias + low + 1):               # quotient exponents 0 .. 253
            first = max(-(bias - 1), g - low)
            for n in range(8):
                ex = first + rand() % (bias - first + 1)
                x = math.ldexp(mantissa(), ex)
                y = math.ldexp(mantissa() if n % 4 else 1.0, ex - g)
                sx, sy = signs[n % 4]
                add(sx * x, sy * y)
    else:
        for ex in range(-(low), bias + 1):              # every half exponent, the subnormal steps included
            for ey in range(-(low), ex + 1):
                sx, sy = signs[rand() % 4]
                add(sx * math.ldexp(mantissa(), ex), sy * math.ldexp(mantissa(), ey))
    for n in range(64):                                  # zero remainders: x = y 2^k
        y = _round(precision, math.ldexp(mantissa(), -(low) + rand() % (bias + low)))
        k = rand() % (2 * bias + low + 2)
        x = math.ldexp(y, k)
        if _round(precision, x) == x and math.isfinite(_round(precision, x)):
            sx, sy = signs[n % 4]
            add(sx * x, sy * y)
    for x, y in ((0.0, 1.0), (-0.0, 1.0), (-0.0, -3.0), (0.0, math.ldexp(1, -low)), (5.5, 2.0), (-5.5, 2.0),
                 (5.5, -2.0), (1.0, 0.1), (0.3, 0.1), (7.0, 7.0), (-7.0, 7.0), (3.0, 7.0), (-3.0, 7.0),
                 (3.0, math.inf), (-3.0, -math.inf), (1.5, -math.inf)):
        add(x, y)
    if len(pairs) % 2:
        pairs.append((1.0, 3.0))
    return tuple(pairs)


def remainder(precision, x, y):
    """The exact fmod in the operands' format."""
    if math.isinf(y):
        return x
    fx, fy = Fraction(x), Fraction(y)
    quotient = fx / fy
    whole = math.floor(quotient) if quotient >= 0 else math.ceil(quotient)
    r = fx - fy * whole
    value = float(r)
    if Fraction(value) != r or _round(precision, value) != value:
        raise ValueError('fmod remainder not representable')
    return math.copysign(abs(value), x) if value == 0 else value


@lru_cache(maxsize=2)
def oracle(precision):
    return tuple(remainder(precision, x, y) for x, y in inputs(precision))
