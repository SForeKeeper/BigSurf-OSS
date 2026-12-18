"""Defined float/half storage conversion inputs and exact byte oracles."""
from fractions import Fraction
import math
import struct


def f32(value):
    return struct.unpack('<f', struct.pack('<f', value))[0]


def half(value):
    try:
        return struct.unpack('<e', struct.pack('<e', value))[0]
    except OverflowError:
        return math.copysign(math.inf, value)


def colors(format):
    values=[]
    # Conversion boundaries include half subnormals, normal transition,
    # halfway ties, maximum finite half, overflow and signed zero.
    boundaries=[-0.0,0.0,2**-25,2**-24,3*2**-25,2**-14-2**-25,2**-14,
                1+2**-11,1+3*2**-11,65504,65520,65536,-2**-24,-65504,
                2**-126,2**126,math.inf,-math.inf]
    for i in range(1024):
        for c in range(4):
            byte=(i+c*73)%256
            if format=='rgba8unorm':
                phase=i//256
                value=byte/255 if phase==0 else (byte+(0.25 if c%2==0 else 0.75))/255 if phase==1 else [-2,-0.5,-0.0,0.0,1,1.5,2,math.inf,-math.inf][(i+c)%9]
            elif i<512:
                value=boundaries[(i*7+c*5)%len(boundaries)]
            else:
                exponent=[1,32,64,100,126,127,128,150,200,254][(i+c*3)%10]
                bits=((i+c)&1)<<31 | exponent<<23 | ((i*104729+c*65537)&0x7fffff)
                value=struct.unpack('<f',struct.pack('<I',bits))[0]
            values.append(f32(value))
    return values


def half_rtz(value):
    if math.isinf(value):return value
    rounded=half(value)
    bits=struct.unpack('<H',struct.pack('<e',rounded))[0]
    if abs(rounded)>abs(value):bits-=1
    return struct.unpack('<e',struct.pack('<H',bits))[0]


def texel(format,precision,values,rounding='native'):
    # The captured native profile uses RTZ for float-to-half texture stores.
    # Explicit RTE is independent of that hardware-default profile.
    values=[half(v) if precision=='half' else v for v in values]
    if format=='rgba16float':return struct.pack('<4e',*((half if rounding=='rte' else half_rtz)(v) for v in values))
    if format=='rgba32float':return struct.pack('<4f',*values)
    if format=='rgba8unorm':
        return bytes(0 if v<=0 else 255 if v>=1 else round(Fraction.from_float(v)*255) for v in values)
    raise ValueError('storage format')
