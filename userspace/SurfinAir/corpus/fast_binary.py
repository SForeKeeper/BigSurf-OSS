"""Decimal80 interval oracles for MSL table 8.2 composed fast functions.

Finite nonzero atan2 inputs and positive pow/powr bases only. Bounds propagate
specified division/log2/atan/exp2 errors and rounded arithmetic; no fitted epsilon.
"""
from decimal import Decimal, localcontext
from functools import lru_cache
import math
from pathlib import Path
import runpy
import struct

_helpers=runpy.run_path(str(Path(__file__).with_name('fast_roots.py')))
def round_float(x):
    value=_helpers['round_float'](abs(x))
    return -value if x.is_signed() else value
def ulp(x):
    return _helpers['ulp'](abs(x)) if x else Decimal(2)**-149

def rounded(x):
    return Decimal.from_float(round_float(x))

def atan_series(x):
    term=total=x;square=x*x
    for n in range(1,200):
        term*=-square
        add=term/(2*n+1);total+=add
        if abs(add)<Decimal('1e-85'):return total
    raise ArithmeticError('atan oracle did not converge')

@lru_cache(maxsize=1)
def pi():
    with localcontext() as ctx:
        ctx.prec=80
        return 16*atan_series(Decimal(1)/5)-4*atan_series(Decimal(1)/239)

def atan(x):
    if x<0:return -atan(-x)
    if x>1:return pi()/2-atan(1/x)
    factor=1
    while x>Decimal('0.125'):
        x=x/(1+(1+x*x).sqrt());factor*=2
    return factor*atan_series(x)

@lru_cache(maxsize=2)
def pairs(operation):
    if operation=='atan2':
        magnitudes=[2.0**e for e in range(-20,21,4)]+[0.75,1.25,1.5]
        anchor=struct.unpack('<I',struct.pack('<f',math.sqrt(2)-1))[0]
        magnitudes += [struct.unpack('<f',struct.pack('<I',bits))[0] for bits in
                       [anchor-1,anchor,anchor+1,0x3f7fffff,0x3f800001]]
        return tuple((sy*y,sx*x) for y in magnitudes for x in magnitudes for sy in [-1,1] for sx in [-1,1])
    if operation in ('pow','powr'):
        bases=sorted({m*2.0**e for e in range(-16,17,4) for m in [1,1.0000001192092896,1.5,1.9999998807907104]}|{0.9999999403953552})
        return tuple((x,y/4) for x in bases for y in range(-16,17))
    raise ValueError('fast binary operation')

def indices(operation,width):
    size=len(pairs(operation))
    return tuple((i+c*137)%size for i in range(size) for c in range(width))

@lru_cache(maxsize=3)
def oracle(operation):
    rows=[]
    with localcontext() as ctx:
        ctx.prec=80;ln2=Decimal(2).ln();pi_float=rounded(pi())
        for left,right in pairs(operation):
            x=Decimal.from_float(left);y=Decimal.from_float(right)
            if operation=='atan2':
                ratio=x/y;error=Decimal('2.5')*ulp(ratio)
                low=atan(ratio-error);high=atan(ratio+error)
                error=5*max(ulp(low),ulp(high));low-=error;high+=error
                real=atan(ratio)
                if y<0:
                    correction=pi_float if x>0 else -pi_float
                    low=rounded(low+correction);high=rounded(high+correction)
                    real+=pi() if x>0 else -pi()
                # Bound error relative to the mathematical result, including
                # the rounded M_PI_F correction; a more accurate result also passes.
                error=max(abs(real-low),abs(high-real))
                low=real-error;high=real+error
            else:
                log=x.ln()/ln2
                error=Decimal(2)**-22 if Decimal('0.5')<=x<=2 else 2*ulp(log)
                low,high=sorted((rounded(y*(log-error)),rounded(y*(log+error))))
                allowance=3+int(2*max(abs(low),abs(high)))
                low=(low*ln2).exp();high=(high*ln2).exp()
                error=allowance*max(ulp(low),ulp(high));low-=error;high+=error
                real=(y*x.ln()).exp()
            rows.append((real,low,high,round_float(real)))
    return tuple(rows)

def compare_fast_binary(case,actual,expected):
    operation=case.get('fast_binary_operation');width=case.get('fast_binary_width')
    if (operation,width) not in {('atan2',1),('pow',1),('pow',3),('powr',1),('powr',4)} or case.get('id')!=f'fast-{operation}-normal-v{width}':
        raise ValueError('fast binary comparison requires its declared domain')
    rows=oracle(operation);order=indices(operation,width)
    if len(actual)!=len(order)*4 or len(expected)!=len(actual):return False
    for data in (actual,expected):
        for (value,),index in zip(struct.iter_unpack('<f',data),order):
            _,low,high,_=rows[index]
            if not math.isfinite(value) or not low<=Decimal.from_float(value)<=high:return False
    return True
