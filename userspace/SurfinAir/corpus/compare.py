"""Explicit per-case comparisons; exact bytes remain the default."""
from fractions import Fraction
import math
import struct
import runpy
from pathlib import Path
_half_math = runpy.run_path(str(Path(__file__).with_name("half_transcendental.py")))["compare_half_math"]
_fast_roots = runpy.run_path(str(Path(__file__).with_name("fast_roots.py")))["compare_fast_roots"]
_fast_math = runpy.run_path(str(Path(__file__).with_name("fast_transcendentals.py")))["compare_fast_transcendentals"]
_fast_binary = runpy.run_path(str(Path(__file__).with_name("fast_binary.py")))["compare_fast_binary"]
_power = runpy.run_path(str(Path(__file__).with_name("power_semantics.py")))["compare_power"]
_inverse_trig = runpy.run_path(str(Path(__file__).with_name("inverse_trig.py")))["compare_inverse_trig"]
_tangent = runpy.run_path(str(Path(__file__).with_name("tangent.py")))["compare_tangent"]
_precise_trig = runpy.run_path(str(Path(__file__).with_name("precise_trig.py")))["compare_precise_trig"]
def compare(case, actual, expected):
    if actual is None or len(actual) != len(expected):
        return False
    mode = case.get('comparison', 'exact_bytes')
    if mode == 'half_transcendental_accuracy':
        return _half_math(case, actual, expected)
    if mode == 'fast_roots_accuracy':
        return _fast_roots(case, actual, expected)
    if mode == 'fast_transcendental_accuracy':
        return _fast_math(case, actual, expected)
    if mode == 'fast_binary_accuracy':
        return _fast_binary(case, actual, expected)
    if mode == 'inverse_trig_accuracy':
        return _inverse_trig(case, actual, expected)
    if mode == 'tangent_accuracy':
        return _tangent(case, actual, expected)
    if mode == 'precise_trig_accuracy':
        return _precise_trig(case, actual, expected)
    if mode == 'strict_power_semantics':
        return _power(case, actual, expected)
    if mode == 'exact_bytes':
        return actual == expected
    if mode == 'unorm8_float_accuracy':
        # MSL 6.15.1 references 8.7.1.1: byte/255 within 1.5 ULP, with
        # exact zero/one endpoints. This is only the declared float unpack
        # fixture; retain exact comparisons for half unpack and all scenes.
        if case.get('id') != 'unpack-unorm-float' or len(actual) % 16:
            raise ValueError('normalized byte accuracy requires the float unpack fixture')
        for (value,), (reference,) in zip(struct.iter_unpack('<f', actual), struct.iter_unpack('<f', expected)):
            if not math.isfinite(value) or not math.isfinite(reference) or not 0 <= reference <= 1:
                return False
            byte = round(reference * 255)
            exact = Fraction(byte, 255)
            if byte in (0, 255):
                if struct.pack('<f', value) != struct.pack('<f', float(exact)):
                    return False
                continue
            exponent = (struct.unpack('<I', struct.pack('<f', reference))[0] >> 23) & 255
            limit = Fraction(3, 2) * Fraction(2) ** (exponent - 127 - 23)
            if abs(Fraction(reference) - exact) > limit or abs(Fraction(value) - exact) > limit:
                return False
        return True
    if mode != 'rgba8_blend_rounding':
        raise ValueError(f'unknown comparison mode: {mode}')
    # Explicit source-over fixtures allow one RGB quantization step for
    # fixed-point blend factors and attachment rounding. Their opaque-destination
    # alpha oracle stays exact; this mode is not applied to captured scenes.
    if case.get('format') != 'rgba8unorm' or case.get('draw_count', 1) not in (1, 2) or len(actual) % 4:
        raise ValueError('blend rounding comparison requires one/two-draw RGBA8')
    return all(abs(a-b) <= (0 if i % 4 == 3 else 1) for i, (a,b) in enumerate(zip(actual, expected)))
