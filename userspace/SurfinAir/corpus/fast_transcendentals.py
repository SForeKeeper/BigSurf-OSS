"""MSL table 8.2 fast math accuracy on declared domains."""
from decimal import Decimal, localcontext
from functools import lru_cache
import math
from pathlib import Path
import runpy
import struct

_FLOAT = runpy.run_path(str(Path(__file__).with_name('fast_roots.py')))


@lru_cache(maxsize=6)
def inputs(operation):
    if operation in ('sin','cos'):
        values={i/8192 for i in range(-3*8192,3*8192+1)}
        values.update(sign*2.0**-power for power in range(14,127) for sign in (-1,1))
        for bits in [0x40490fda,0x40490fd9,0x3fc90fda,0x3fc90fdb,0x3f490fda,0x3f490fdb]:
            x=struct.unpack('<f',struct.pack('<I',bits))[0];values.update((x,-x))
        return tuple(sorted(values))+(-0.0,)
    if operation in ('log','log2'):
        return _FLOAT['grid']()
    if operation=='exp':
        values={i/32 for i in range(-87*32,88*32+1)}
        values.update(sign*2.0**-power for power in range(6,127) for sign in (-1,1))
        return tuple(sorted(values))+(-0.0,)
    if operation=='tanh':
        values={i/256 for i in range(-12*256,12*256+1)}
        values.update(sign*2.0**-power for power in range(1,127) for sign in (-1,1))
        values.update(sign*v for v in (16.0,20.0) for sign in (-1,1))
        return tuple(sorted(values))+(-0.0,)
    raise ValueError('fast transcendental operation')


@lru_cache(maxsize=None)
def _trig_pair(value):
    # Taylor terms at |x| <= pi; 80-digit arithmetic, terms below 1e-85.
    with localcontext() as context:
        context.prec=80
        x=Decimal.from_float(value);square=x*x
        sine=sterm=x;cosine=cterm=Decimal(1)
        for n in range(1,100):
            sterm*=-square/Decimal((2*n)*(2*n+1))
            cterm*=-square/Decimal((2*n-1)*(2*n))
            sine+=sterm;cosine+=cterm
            if max(abs(sterm),abs(cterm))<Decimal('1e-85'):return sine,cosine
    raise ArithmeticError('trig oracle did not converge')


# MSL table 8.2 defines fast tanh by its formula, (t-1)/(t+1) with t = exp(2x), not by an ULP bound. The domain is
# |x| <= 20: Apple's formula returns 0 at x = 44 (the reciprocal of exp(88) flushes) and NaN from 88 up. On it Apple's
# worst absolute error is 2^-22.4 (x = 8.61), 2^-24 near zero; the case allows 2^-21.
TANH_LIMIT=lambda real:Decimal(2)**-21


@lru_cache(maxsize=6)
def oracle(operation):
    rows=[]
    with localcontext() as context:
        context.prec=80
        ln2=Decimal(2).ln()
        for value in inputs(operation):
            x=Decimal.from_float(value)
            if operation in ('sin','cos'):
                sine,cosine=_trig_pair(abs(value))
                real=(-sine if value<0 else sine) if operation=='sin' else cosine
                limit=Decimal(2)**-13
            elif operation=='tanh':
                # tanh = (t-1)/(t+1), t = exp(2x), evaluated without cancellation in 80 digits.
                t=(2*x).exp();real=(t-1)/(t+1)
                limit=TANH_LIMIT(real)
            elif operation=='exp':
                real=x.exp()
                limit=(3+math.floor(abs(2*value)))*_FLOAT['ulp'](real)
            else:
                real=x.ln()
                if operation=='log2':
                    real/=ln2
                    if math.frexp(value)[0]==.5:real=Decimal(math.frexp(value)[1]-1)
                if .5<=value<=2:
                    limit=Decimal(2)**(-21 if operation=='log' else -22)
                else:
                    limit=(3 if operation=='log' else 2)*_FLOAT['ulp'](abs(real))
            rows.append((real,limit,_FLOAT['round_float'](real)))
    return tuple(rows)


def compare_fast_transcendentals(case,actual,expected):
    operation=case.get('fast_transcendental_operation')
    if operation not in ('exp','log','log2','sin','cos','tanh') or case.get('id') not in (
            'fast-'+str(operation)+'-normal-domain','fast-sincos-'+str(operation)+'-normal-domain'):
        raise ValueError('fast math accuracy requires its declared normal domain')
    rows=oracle(operation)
    if len(actual)!=len(rows)*4 or len(expected)!=len(actual):return False
    for data in (actual,expected):
        for (value,),(real,limit,_) in zip(struct.iter_unpack('<f',data),rows):
            if not math.isfinite(value) or abs(Decimal.from_float(value)-real)>limit:return False
    return True
