"""Independent Decimal oracles for the declared normal-result half math sweeps."""
from decimal import Decimal, localcontext
from functools import lru_cache
import math
import struct


def inputs(operation):
    if operation in ('log', 'log2'):
        bits = range(0x0400, 0x7c00)  # Every positive normal half encoding.
    elif operation == 'exp':
        bits = [b for b in range(65536)
                if -9 <= struct.unpack('<e', struct.pack('<H', b))[0] <= 11]
    else:
        raise ValueError('unknown half transcendental operation')
    return tuple(struct.unpack('<e', struct.pack('<H', b))[0] for b in bits)


@lru_cache(maxsize=3)
def oracle(operation):
    with localcontext() as context:
        context.prec = 80
        ln2 = Decimal(2).ln()
        rows = []
        for value in inputs(operation):
            x = Decimal.from_float(value)
            real = x.exp() if operation == 'exp' else x.ln()
            if operation == 'log2':
                real /= ln2
            # Known exact powers avoid uncertainty from dividing rounded logs.
            if operation == 'log2' and math.frexp(value)[0] == .5:
                real = Decimal(math.frexp(value)[1]-1)
            rounded = struct.unpack('<e', struct.pack('<e', float(real)))[0]
            if real:
                exponent = math.frexp(float(abs(real)))[1]-1
                while abs(real) < Decimal(2)**exponent:
                    exponent -= 1
                while abs(real) >= Decimal(2)**(exponent+1):
                    exponent += 1
                ulp = Decimal(2)**max(exponent-10, -24)
            else:
                ulp = Decimal(2)**-24
            rows.append((real, ulp, rounded))
        return tuple(rows)


def compare_half_math(case, actual, expected):
    operation = case.get('half_math_operation')
    if case.get('id') != 'half-'+str(operation)+'-normal-domain':
        raise ValueError('half math accuracy requires its declared sweep')
    rows = oracle(operation)
    if len(actual) != len(rows)*4 or len(expected) != len(actual):
        return False
    # Both the portable output and reference must satisfy the independent oracle.
    # This is conformance against one oracle, not exact native-byte agreement.
    for data in (actual, expected):
        for (value,), (real, ulp, _) in zip(struct.iter_unpack('<f', data), rows):
            if not math.isfinite(value):
                return False
            try:
                half = struct.unpack('<e', struct.pack('<e', value))[0]
            except OverflowError:
                return False
            if value != half or abs(Decimal.from_float(value)-real) > ulp:
                return False
            if real in (Decimal(0), Decimal(1)) and value != float(real):
                return False
            if real == 0 and math.copysign(1.0, value) < 0:
                return False
    return True
