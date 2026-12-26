#!/usr/bin/env python3
# Checks the Quad arithmetic of src/backend/quad_runtime.cpp against exact
# rational numbers rounded here to the nearest even: every operation on the
# special values against one another, on random numbers, on neighbours and on
# numbers halfway between two of a narrower type.
#
#   python3 tools/quad-runtime-check.py [seed] [pairs]     (about 20 s; needs clang)

import ctypes
import pathlib
import random
import subprocess
import sys
import tempfile
from fractions import Fraction

ROOT = pathlib.Path(__file__).resolve().parent.parent
FRACTION = (1 << 112) - 1
INFINITY = 0x7FFF << 112
NAN = INFINITY | 1 << 111
SIGN = 1 << 127
ALL = (1 << 128) - 1
OPERATIONS = ("add", "sub", "mul", "div", "rem")
FORMATS = ((52, 11), (23, 8), (10, 5))  # fraction and exponent bits of a Double, a Float and a Half


def callable_from_c():
    """The runtime's functions behind ones that take every 128-bit value by address."""
    runtime = (ROOT / "src/backend/quad_runtime.cpp").read_text().split('R"LLVM(')[1].split(')LLVM"')[0]
    text = "declare i128 @llvm.ctlz.i128(i128, i1)\n" + runtime

    def quads(*names):
        return "".join(f"  %{n}b = load i128, i128* %{n}p\n  %{n} = bitcast i128 %{n}b to fp128\n" for n in names)

    answer = "  %b = bitcast fp128 %r to i128\n  store i128 %b, i128* %rp\n  ret void\n}\n"
    for op in OPERATIONS:
        text += f"define void @q_{op}(i128* %xp, i128* %yp, i128* %rp) {{\n{quads('x', 'y')}"
        text += f"  %r = call fp128 @__azora_quad_{op}(fp128 %x, fp128 %y)\n{answer}"
    text += f"define i32 @q_order(i128* %xp, i128* %yp) {{\n{quads('x', 'y')}"
    text += "  %r = call i32 @__azora_quad_order(fp128 %x, fp128 %y)\n  ret i32 %r\n}\n"
    text += "define void @q_from_double(i64 %x, i128* %rp) {\n  %d = bitcast i64 %x to double\n"
    text += f"  %r = call fp128 @__azora_quad_from_double(double %d)\n{answer}"
    text += f"define i64 @q_to_real(i128* %xp, i32 %f, i32 %e) {{\n{quads('x')}"
    text += "  %r = call i64 @__azora_quad_to_real(fp128 %x, i32 %f, i32 %e)\n  ret i64 %r\n}\n"
    for sign in ("signed", "unsigned"):
        text += f"define void @q_from_{sign}(i128* %xp, i128* %rp) {{\n  %x = load i128, i128* %xp\n"
        text += f"  %r = call fp128 @__azora_quad_from_{sign}(i128 %x)\n{answer}"
        text += f"define void @q_to_{sign}(i128* %xp, i32 %w, i128* %rp) {{\n{quads('x')}"
        text += f"  %r = call i128 @__azora_quad_to_{sign}(fp128 %x, i32 %w)\n  store i128 %r, i128* %rp\n  ret void\n}}\n"
    with tempfile.TemporaryDirectory() as work:
        source, library = pathlib.Path(work, "quad.ll"), pathlib.Path(work, "quad.so")
        source.write_text(text)
        subprocess.run(["clang", "-shared", "-fPIC", "-O2", "-Wno-override-module", str(source), "-o", str(library)], check=True)
        loaded = ctypes.CDLL(str(library))
    loaded.q_to_real.restype = ctypes.c_uint64
    return loaded


class Words(ctypes.Structure):
    _fields_ = [("low", ctypes.c_uint64), ("high", ctypes.c_uint64)]


storage = (ctypes.c_uint64 * 8)()
aligned = ctypes.addressof(storage) + -ctypes.addressof(storage) % 16
X, Y, R = (ctypes.cast(aligned + 16 * i, ctypes.POINTER(Words)) for i in range(3))


def put(place, bits):
    place[0] = Words(bits & (1 << 64) - 1, bits >> 64 & (1 << 64) - 1)


def answer():
    return R[0].high << 64 | R[0].low


def value(bits, fraction=112, exponent=15):
    """What [bits] stand for: a Fraction, ("inf", its sign) or None for NaN."""
    sign = -1 if bits >> (fraction + exponent) & 1 else 1
    field = bits >> fraction & (1 << exponent) - 1
    part = bits & (1 << fraction) - 1
    if field == (1 << exponent) - 1:
        return None if part else ("inf", sign)
    scale = max(field, 1) - ((1 << exponent - 1) - 1) - fraction
    return sign * Fraction(part | (1 << fraction if field else 0)) * Fraction(2) ** scale


def nearest(number, negative, fraction=112, exponent=15):
    """The bits of the value of the format nearest [number], ties to even."""
    top = negative << (fraction + exponent)
    number = abs(number)
    if number == 0:
        return top
    bias = (1 << exponent - 1) - 1
    power = number.numerator.bit_length() - number.denominator.bit_length()
    if Fraction(2) ** power > number:
        power -= 1
    power = max(power, 1 - bias)
    scaled = number / Fraction(2) ** (power - fraction)
    whole = scaled.numerator // scaled.denominator
    rest = scaled - whole
    if rest > Fraction(1, 2) or rest == Fraction(1, 2) and whole & 1:
        whole += 1
    # One rounded up to the next power of two carries into the exponent by itself.
    bits = (power + bias - 1 << fraction) + whole if whole >= 1 << fraction else whole
    return top | min(bits, (1 << exponent) - 1 << fraction)


def expected(op, a, b):
    if op == "sub":
        return expected("add", a, b ^ SIGN if value(b) is not None else b)
    x, y = value(a), value(b)
    if x is None or y is None:
        return NAN
    endless_x, endless_y = isinstance(x, tuple), isinstance(y, tuple)
    sign_x, sign_y = a >> 127, b >> 127
    if op == "add":
        if endless_x and endless_y:
            return a if sign_x == sign_y else NAN
        if endless_x or endless_y:
            return a if endless_x else b
        return nearest(x + y, 1 if x + y < 0 else 0) if x + y != 0 else (sign_x & sign_y) << 127
    if op == "rem":
        if endless_x or y == 0:
            return NAN
        if endless_y:
            return a
        return nearest(abs(x) - abs(x) // abs(y) * abs(y), sign_x)
    sign = sign_x ^ sign_y
    if op == "mul":
        if endless_x or endless_y:
            return NAN if x == 0 or y == 0 else sign << 127 | INFINITY
        return nearest(x * y, sign)
    if endless_x or not endless_y and y == 0:
        return NAN if endless_x and endless_y or x == 0 else sign << 127 | INFINITY
    return sign << 127 if endless_y else nearest(x / y, sign)


def main():
    seed = int(sys.argv[1]) if len(sys.argv) > 1 else 1
    pairs = int(sys.argv[2]) if len(sys.argv) > 2 else 6000
    pick = random.Random(seed)
    runtime = callable_from_c()
    checked = wrong = 0

    def check(what, got, want, *given):
        nonlocal checked, wrong
        checked += 1
        if got != want:
            wrong += 1
            if wrong <= 12:
                print(what, *(hex(g) for g in given), "gave", hex(got), "not", hex(want))

    one = 0x3FFF << 112
    special = [0, 1, 2, FRACTION, FRACTION - 1, 1 << 112, 1 << 112 | 1, INFINITY - 1, INFINITY, NAN, INFINITY | 1]
    special += [one, one | 1, one + (1 << 112), one - (1 << 112), one - 1, one | FRACTION]
    special += [s | SIGN for s in special]

    def number():
        if pick.random() < 0.06:
            return pick.choice(special)
        exponent = pick.choice([pick.randrange(0x7FFF), pick.randrange(0x3FF0, 0x4010), pick.randrange(0x3F80, 0x4080), pick.choice([0, 1, 2, 113, 114, 0x7FFE])])
        few = pick.randrange(1, 112)
        part = pick.choice([pick.getrandbits(112), pick.getrandbits(112) >> few << few, FRACTION - pick.getrandbits(few), pick.getrandbits(few)])
        return pick.getrandbits(1) << 127 | exponent << 112 | part

    def between():
        """A number at, next to or halfway between values of a narrower format."""
        fraction, exponent = pick.choice(FORMATS)
        bias = (1 << exponent - 1) - 1
        half = 1 << 111 - fraction
        part = pick.getrandbits(fraction) << 112 - fraction | pick.choice([0, half, half - 1, half + 1, 1, 2 * half - 1])
        return pick.getrandbits(1) << 127 | pick.randrange(-bias - fraction - 3, bias + 3) + 16383 << 112 | part

    given = [(a, b) for a in special for b in special] + [(number(), number()) for _ in range(pairs)]
    for _ in range(pairs):
        a = number()
        given.append((a, (a + pick.randrange(-2, 3) ^ pick.getrandbits(1) << 127) & ALL))
    for a, b in given:
        put(X, a), put(Y, b)
        for op in OPERATIONS:
            getattr(runtime, "q_" + op)(X, Y, R)
            check(op, answer(), expected(op, a, b), a, b)
        x, y = ((v[1] * Fraction(2) ** 20000 if isinstance(v, tuple) else v) for v in (value(a), value(b)))
        check("order", runtime.q_order(X, Y) & 3, (2 if x is None or y is None else (x > y) - (x < y)) & 3, a, b)

    for a in special + [number() for _ in range(pairs)] + [between() for _ in range(5 * pairs)]:
        put(X, a)
        x = value(a)
        for fraction, exponent in FORMATS:
            endless = (1 << exponent) - 1 << fraction
            want = endless | 1 << fraction - 1 if x is None else a >> 127 << fraction + exponent | endless if isinstance(x, tuple) else nearest(x, a >> 127, fraction, exponent)
            check(f"to a real of {fraction} bits", runtime.q_to_real(X, fraction, exponent), want, a)
        for width in (8, 16, 32, 64, 128):
            for sign, least, most in (("signed", -(1 << width - 1), (1 << width - 1) - 1), ("unsigned", 0, (1 << width) - 1)):
                want = 0 if x is None else (most if x[1] > 0 else least) if isinstance(x, tuple) else max(least, min(most, int(x)))
                getattr(runtime, "q_to_" + sign)(X, width, R)
                check(f"to {sign} {width}", answer(), want & ALL, a)

    for _ in range(3 * pairs):
        n = pick.choice([pick.getrandbits(128), pick.getrandbits(pick.randrange(1, 129)), (1 << 113) + pick.randrange(-4, 5) << pick.randrange(15), ALL - pick.getrandbits(20), SIGN, 0])
        put(X, n)
        runtime.q_from_unsigned(X, R)
        check("from unsigned", answer(), nearest(Fraction(n), 0), n)
        signed = n - (1 << 128) if n >> 127 else n
        runtime.q_from_signed(X, R)
        check("from signed", answer(), nearest(Fraction(signed), 1 if signed < 0 else 0), n)
        d = pick.choice([pick.getrandbits(64), pick.getrandbits(52), 1, 0, 1 << 63, 0x7FF << 52, 0xFFF << 52, 0x7FF << 52 | 1, (1 << 52) - 1, 1 << 52])
        runtime.q_from_double(ctypes.c_uint64(d), R)
        x = value(d, 52, 11)
        check("from a Double", answer(), NAN if x is None else d >> 63 << 127 | INFINITY if isinstance(x, tuple) else nearest(x, d >> 63), d)

    print(f"{checked} checked, {wrong} wrong")
    return 1 if wrong else 0


if __name__ == "__main__":
    sys.exit(main())
