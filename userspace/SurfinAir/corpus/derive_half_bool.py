"""Derive one legacy half-to-bool call from compiler-emitted typed AIR text."""
import re


def derive_half_bool(ir):
    function = re.search(r'(?ms)^define void @half_bits_bool_intrinsic\([^\n]*\{\n.*?^}', ir)
    if function is None:
        raise ValueError('half bool fixture entry missing')
    body = function.group()
    extensions = re.findall(r'(%[\w.]+) = fpext half (%[\w.]+) to float', body)
    if len(extensions) != 1:
        raise ValueError('half bool fixture requires exactly one half extension')
    widened, original = extensions[0]
    old = '@air.convert.u.i1.f.f32(float '+widened+')'
    new = '@air.convert.u.i1.f.f16(half '+original+')'
    if body.count(old) != 1 or '@air.convert.u.i1.f.f16' in ir:
        raise ValueError('half bool fixture conversion shape changed')
    # Leave the now-unused extension intact so numeric SSA IDs remain valid.
    # Metal's own IR reader removes it while emitting the derived AIR module.
    body = body.replace(old, new)
    return ir[:function.start()]+body+ir[function.end():]+'\ndeclare i1 @air.convert.u.i1.f.f16(half)\n'
