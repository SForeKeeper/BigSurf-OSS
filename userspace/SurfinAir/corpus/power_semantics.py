"""Strict power classifications and exact power-of-two finite witnesses."""
import math
import struct


def pairs(precision):
    rows=[(sign*2.0**e,float(y)) for e in range(-14,16) for sign in (-1,1)
          for y in range(-7,8) if -14<=e*y<=15]
    rows += [(x,y) for x in [0.0,-0.0,math.inf,-math.inf] for y in [-3,-2,-.5,0,.5,2,3]]
    rows += [(math.nan,0),(1,math.nan),(-1,math.inf),(-1,-math.inf),(math.nan,2),(2,math.nan),
             (-2,.5),(-2,-.5),(-.5,.5),(-.5,-.5)]
    rows += [(x,y) for x in [-2,-.5,.5,2] for y in [-math.inf,math.inf]]
    rows += [(-1,y) for y in [-65504,-2047,-1025,-3,0,3,1025,2047,65504]]
    if precision=='float':rows += [(-1,y) for y in [-16777215,16777215,16777216,2.0**100]]
    elif precision!='half':raise ValueError('power precision')
    return tuple(rows)


def restricted_pairs():
    return tuple((2.0**e,y) for e in range(-14,16) for y in [-3,-2.5,-2,-1.5,-1,-.5,0,.5,1,1.5,2,2.5,3]
                 if float(e*y).is_integer() and -14<=e*y<=15)+((0,.5),(0,1),(0,2),(0,3),(1,65504),(1,-65504))


def expected(x,y):
    if y==0 or x==1:return 1.0
    if math.isnan(x) or math.isnan(y):return math.nan
    if math.isinf(y):
        if abs(x)==1:return 1.0
        return math.inf if (abs(x)>1)==(y>0) else 0.0
    integer=float(y).is_integer();odd=integer and int(y)%2!=0
    negative=math.copysign(1,x)<0 and odd
    if x==0:magnitude=0.0 if y>0 else math.inf
    elif math.isinf(x):magnitude=math.inf if y>0 else 0.0
    elif x<0 and not integer:return math.nan
    else:
        mantissa,exponent=math.frexp(abs(x));power=(exponent-1)*y
        if mantissa!=.5 or not float(power).is_integer():raise ValueError('finite witness must be an exact power of two')
        magnitude=math.ldexp(1.0,int(power))
    return math.copysign(magnitude,-1 if negative else 1)


def compare_power(case,actual,reference):
    precision=case.get('power_precision')
    if precision not in ('half','float') or case.get('id')!='strict-power-'+precision:
        raise ValueError('power comparison requires its declared fixture')
    values=pairs(precision)
    if len(actual)!=len(values)*4 or len(reference)!=len(actual):return False
    for data in (actual,reference):
        for (observed,),(x,y) in zip(struct.iter_unpack('<f',data),values):
            result=expected(x,y)
            if math.isnan(result):
                if not math.isnan(observed):return False
            elif result==0 or math.isinf(result) or abs(result)==1 or precision=='half':
                if struct.pack('<f',observed)!=struct.pack('<f',result):return False
            else:
                # MSL table8.1: precise float pow allows sixteen binary32 ULP.
                limit=16*math.ldexp(1.0,math.frexp(abs(result))[1]-1-23)
                if not math.isfinite(observed) or abs(observed-result)>limit:return False
    return True
