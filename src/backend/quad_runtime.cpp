// Quad arithmetic in LLVM text (see quad_runtime.h).
#include "backend/quad_runtime.h"

namespace azora {
namespace QuadRuntime {

const char* const llvm = R"LLVM(; A Quad's magnitude is the low 127 bits of its representation: 15 of exponent, biased by 16383, above 112 of fraction.
; Significands are worked on with three bits below the fraction - the last of them set when anything nonzero was lost - so the
; leading one of a number is at bit 115.

; %v shifted right, its last bit set when a one was shifted out
define i128 @__azora_quad_shift(i128 %v, i32 %by) {
entry:
  %far = icmp ugt i32 %by, 127
  br i1 %far, label %gone, label %near
gone:
  %any = icmp ne i128 %v, 0
  %some = zext i1 %any to i128
  ret i128 %some
near:
  %places = zext i32 %by to i128
  %kept = lshr i128 %v, %places
  %back = shl i128 %kept, %places
  %lost = icmp ne i128 %back, %v
  %last = zext i1 %lost to i128
  %shifted = or i128 %kept, %last
  ret i128 %shifted
}

; the Quad nearest %sig * 2^(%exp - 16383 - 115), for a %sig that is not zero, with the sign bit of %sign
define fp128 @__azora_quad_round(i128 %sign, i32 %exp, i128 %sig) {
entry:
  %zeros = call i128 @llvm.ctlz.i128(i128 %sig, i1 true)
  %above = trunc i128 %zeros to i32
  %move = sub i32 12, %above
  %e = add i32 %exp, %move
  %small = icmp slt i32 %e, 1
  %short = sub i32 1, %e
  %more = select i1 %small, i32 %short, i32 0
  %right = add i32 %move, %more
  %isleft = icmp slt i32 %right, 0
  br i1 %isleft, label %up, label %down
up:
  %left = sub i32 0, %right
  %places = zext i32 %left to i128
  %raised = shl i128 %sig, %places
  br label %placed
down:
  %lowered = call i128 @__azora_quad_shift(i128 %sig, i32 %right)
  br label %placed
placed:
  %s = phi i128 [ %raised, %up ], [ %lowered, %down ]
  %below = and i128 %s, 7
  %whole = lshr i128 %s, 3
  %odd = and i128 %whole, 1
  %tie = or i128 %below, %odd
  %away = icmp ugt i128 %tie, 4
  %one = zext i1 %away to i128
  %rounded = add i128 %whole, %one
  %before = sub i32 %e, 1
  %field = select i1 %small, i32 0, i32 %before
  %wide = zext i32 %field to i128
  %high = shl i128 %wide, 112
  %bits = add i128 %high, %rounded
  %over = icmp sgt i32 %e, 32766
  %number = select i1 %over, i128 170135991163610696904058773219554885632, i128 %bits
  %signed = or i128 %number, %sign
  %result = bitcast i128 %signed to fp128
  ret fp128 %result
}

; the exponent and the significand of a finite number, its leading one at bit 112 however small it is; zero has none
define { i32, i128 } @__azora_quad_parts(i128 %magnitude) {
entry:
  %field = lshr i128 %magnitude, 112
  %e = trunc i128 %field to i32
  %fraction = and i128 %magnitude, 5192296858534827628530496329220095
  %tiny = icmp eq i32 %e, 0
  br i1 %tiny, label %small, label %normal
normal:
  %full = or i128 %fraction, 5192296858534827628530496329220096
  %n0 = insertvalue { i32, i128 } undef, i32 %e, 0
  %n1 = insertvalue { i32, i128 } %n0, i128 %full, 1
  ret { i32, i128 } %n1
small:
  %none = icmp eq i128 %fraction, 0
  br i1 %none, label %zero, label %raise
zero:
  ret { i32, i128 } zeroinitializer
raise:
  %zeros = call i128 @llvm.ctlz.i128(i128 %fraction, i1 true)
  %places = sub i128 %zeros, 15
  %raised = shl i128 %fraction, %places
  %by = trunc i128 %places to i32
  %lower = sub i32 1, %by
  %s0 = insertvalue { i32, i128 } undef, i32 %lower, 0
  %s1 = insertvalue { i32, i128 } %s0, i128 %raised, 1
  ret { i32, i128 } %s1
}

define fp128 @__azora_quad_add(fp128 %x, fp128 %y) {
entry:
  %a = bitcast fp128 %x to i128
  %b = bitcast fp128 %y to i128
  %am = and i128 %a, 170141183460469231731687303715884105727
  %bm = and i128 %b, 170141183460469231731687303715884105727
  %anan = icmp ugt i128 %am, 170135991163610696904058773219554885632
  %bnan = icmp ugt i128 %bm, 170135991163610696904058773219554885632
  %nan = or i1 %anan, %bnan
  br i1 %nan, label %invalid, label %numbers
invalid:
  %notanumber = bitcast i128 170138587312039964317873038467719495680 to fp128
  ret fp128 %notanumber
numbers:
  %swap = icmp ult i128 %am, %bm
  %p = select i1 %swap, i128 %b, i128 %a
  %pm = select i1 %swap, i128 %bm, i128 %am
  %qm = select i1 %swap, i128 %am, i128 %bm
  %signs = xor i128 %a, %b
  %unlike = icmp slt i128 %signs, 0
  %sign = and i128 %p, -170141183460469231731687303715884105728
  %endless = icmp eq i128 %pm, 170135991163610696904058773219554885632
  br i1 %endless, label %infinite, label %finite
infinite:
  %both = icmp eq i128 %qm, 170135991163610696904058773219554885632
  %cancels = and i1 %both, %unlike
  %most = select i1 %cancels, i128 170138587312039964317873038467719495680, i128 %p
  %limit = bitcast i128 %most to fp128
  ret fp128 %limit
finite:
  %pfield = lshr i128 %pm, 112
  %pf = trunc i128 %pfield to i32
  %pn = icmp ne i32 %pf, 0
  %pe = select i1 %pn, i32 %pf, i32 1
  %pone = select i1 %pn, i128 5192296858534827628530496329220096, i128 0
  %pfraction = and i128 %pm, 5192296858534827628530496329220095
  %ps = or i128 %pfraction, %pone
  %qfield = lshr i128 %qm, 112
  %qf = trunc i128 %qfield to i32
  %qn = icmp ne i32 %qf, 0
  %qe = select i1 %qn, i32 %qf, i32 1
  %qone = select i1 %qn, i128 5192296858534827628530496329220096, i128 0
  %qfraction = and i128 %qm, 5192296858534827628530496329220095
  %qs = or i128 %qfraction, %qone
  %pw = shl i128 %ps, 3
  %qw = shl i128 %qs, 3
  %gap = sub i32 %pe, %qe
  %aligned = call i128 @__azora_quad_shift(i128 %qw, i32 %gap)
  %more = add i128 %pw, %aligned
  %less = sub i128 %pw, %aligned
  %sum = select i1 %unlike, i128 %less, i128 %more
  %none = icmp eq i128 %sum, 0
  br i1 %none, label %zero, label %some
zero:
  %zsign = select i1 %unlike, i128 0, i128 %sign
  %nothing = bitcast i128 %zsign to fp128
  ret fp128 %nothing
some:
  %result = call fp128 @__azora_quad_round(i128 %sign, i32 %pe, i128 %sum)
  ret fp128 %result
}

define fp128 @__azora_quad_sub(fp128 %x, fp128 %y) {
entry:
  %b = bitcast fp128 %y to i128
  %turned = xor i128 %b, -170141183460469231731687303715884105728
  %minus = bitcast i128 %turned to fp128
  %result = call fp128 @__azora_quad_add(fp128 %x, fp128 %minus)
  ret fp128 %result
}

define fp128 @__azora_quad_mul(fp128 %x, fp128 %y) {
entry:
  %a = bitcast fp128 %x to i128
  %b = bitcast fp128 %y to i128
  %am = and i128 %a, 170141183460469231731687303715884105727
  %bm = and i128 %b, 170141183460469231731687303715884105727
  %signs = xor i128 %a, %b
  %sign = and i128 %signs, -170141183460469231731687303715884105728
  %anan = icmp ugt i128 %am, 170135991163610696904058773219554885632
  %bnan = icmp ugt i128 %bm, 170135991163610696904058773219554885632
  %nan = or i1 %anan, %bnan
  %ainf = icmp eq i128 %am, 170135991163610696904058773219554885632
  %binf = icmp eq i128 %bm, 170135991163610696904058773219554885632
  %inf = or i1 %ainf, %binf
  %azero = icmp eq i128 %am, 0
  %bzero = icmp eq i128 %bm, 0
  %zero = or i1 %azero, %bzero
  %unknown = and i1 %inf, %zero
  %bad = or i1 %nan, %unknown
  br i1 %bad, label %invalid, label %numbers
invalid:
  %notanumber = bitcast i128 170138587312039964317873038467719495680 to fp128
  ret fp128 %notanumber
numbers:
  %special = or i1 %inf, %zero
  br i1 %special, label %extreme, label %finite
extreme:
  %end = select i1 %inf, i128 170135991163610696904058773219554885632, i128 0
  %signedend = or i128 %end, %sign
  %limit = bitcast i128 %signedend to fp128
  ret fp128 %limit
finite:
  %ap = call { i32, i128 } @__azora_quad_parts(i128 %am)
  %bp = call { i32, i128 } @__azora_quad_parts(i128 %bm)
  %ae = extractvalue { i32, i128 } %ap, 0
  %as = extractvalue { i32, i128 } %ap, 1
  %be = extractvalue { i32, i128 } %bp, 0
  %bs = extractvalue { i32, i128 } %bp, 1
  %al = and i128 %as, 18446744073709551615
  %ah = lshr i128 %as, 64
  %bl = and i128 %bs, 18446744073709551615
  %bh = lshr i128 %bs, 64
  %ll = mul i128 %al, %bl
  %lh = mul i128 %al, %bh
  %hl = mul i128 %ah, %bl
  %hh = mul i128 %ah, %bh
  %mid = add i128 %lh, %hl
  %midlow = shl i128 %mid, 64
  %midhigh = lshr i128 %mid, 64
  %low = add i128 %ll, %midlow
  %carries = icmp ult i128 %low, %ll
  %carry = zext i1 %carries to i128
  %high0 = add i128 %hh, %midhigh
  %high = add i128 %high0, %carry
  ; the product has its leading one at bit 224 or 225: all but 109 bits of it are kept
  %top = shl i128 %high, 19
  %rest = lshr i128 %low, 109
  %kept = or i128 %top, %rest
  %tail = and i128 %low, 649037107316853453566312041152511
  %lost = icmp ne i128 %tail, 0
  %last = zext i1 %lost to i128
  %sig = or i128 %kept, %last
  %es = add i32 %ae, %be
  %e = sub i32 %es, 16383
  %result = call fp128 @__azora_quad_round(i128 %sign, i32 %e, i128 %sig)
  ret fp128 %result
}

define fp128 @__azora_quad_div(fp128 %x, fp128 %y) {
entry:
  %a = bitcast fp128 %x to i128
  %b = bitcast fp128 %y to i128
  %am = and i128 %a, 170141183460469231731687303715884105727
  %bm = and i128 %b, 170141183460469231731687303715884105727
  %signs = xor i128 %a, %b
  %sign = and i128 %signs, -170141183460469231731687303715884105728
  %anan = icmp ugt i128 %am, 170135991163610696904058773219554885632
  %bnan = icmp ugt i128 %bm, 170135991163610696904058773219554885632
  %nan = or i1 %anan, %bnan
  %ainf = icmp eq i128 %am, 170135991163610696904058773219554885632
  %binf = icmp eq i128 %bm, 170135991163610696904058773219554885632
  %infs = and i1 %ainf, %binf
  %azero = icmp eq i128 %am, 0
  %bzero = icmp eq i128 %bm, 0
  %zeros = and i1 %azero, %bzero
  %unknown = or i1 %infs, %zeros
  %bad = or i1 %nan, %unknown
  br i1 %bad, label %invalid, label %numbers
invalid:
  %notanumber = bitcast i128 170138587312039964317873038467719495680 to fp128
  ret fp128 %notanumber
numbers:
  %grows = or i1 %ainf, %bzero
  %shrinks = or i1 %azero, %binf
  %special = or i1 %grows, %shrinks
  br i1 %special, label %extreme, label %finite
extreme:
  %end = select i1 %grows, i128 170135991163610696904058773219554885632, i128 0
  %signedend = or i128 %end, %sign
  %limit = bitcast i128 %signedend to fp128
  ret fp128 %limit
finite:
  %ap = call { i32, i128 } @__azora_quad_parts(i128 %am)
  %bp = call { i32, i128 } @__azora_quad_parts(i128 %bm)
  %ae = extractvalue { i32, i128 } %ap, 0
  %as = extractvalue { i32, i128 } %ap, 1
  %be = extractvalue { i32, i128 } %bp, 0
  %bs = extractvalue { i32, i128 } %bp, 1
  %less = icmp ult i128 %as, %bs
  %twice = shl i128 %as, 1
  %first = select i1 %less, i128 %twice, i128 %as
  %down = zext i1 %less to i32
  %es = sub i32 %ae, %be
  %eb = add i32 %es, 16383
  %e = sub i32 %eb, %down
  br label %digits
digits:
  %i = phi i32 [ 0, %finite ], [ %next, %digits ]
  %q = phi i128 [ 0, %finite ], [ %qnext, %digits ]
  %r = phi i128 [ %first, %finite ], [ %rnext, %digits ]
  %qs = shl i128 %q, 1
  %fits = icmp uge i128 %r, %bs
  %taken = sub i128 %r, %bs
  %left = select i1 %fits, i128 %taken, i128 %r
  %digit = zext i1 %fits to i128
  %qnext = or i128 %qs, %digit
  %rnext = shl i128 %left, 1
  %next = add i32 %i, 1
  %again = icmp ult i32 %next, 116
  br i1 %again, label %digits, label %done
done:
  %lost = icmp ne i128 %rnext, 0
  %last = zext i1 %lost to i128
  %sig = or i128 %qnext, %last
  %result = call fp128 @__azora_quad_round(i128 %sign, i32 %e, i128 %sig)
  ret fp128 %result
}

define fp128 @__azora_quad_rem(fp128 %x, fp128 %y) {
entry:
  %a = bitcast fp128 %x to i128
  %b = bitcast fp128 %y to i128
  %am = and i128 %a, 170141183460469231731687303715884105727
  %bm = and i128 %b, 170141183460469231731687303715884105727
  %sign = and i128 %a, -170141183460469231731687303715884105728
  %anone = icmp uge i128 %am, 170135991163610696904058773219554885632
  %bnan = icmp ugt i128 %bm, 170135991163610696904058773219554885632
  %bzero = icmp eq i128 %bm, 0
  %bnone = or i1 %bnan, %bzero
  %bad = or i1 %anone, %bnone
  br i1 %bad, label %invalid, label %numbers
invalid:
  %notanumber = bitcast i128 170138587312039964317873038467719495680 to fp128
  ret fp128 %notanumber
numbers:
  %within = icmp ult i128 %am, %bm
  br i1 %within, label %itself, label %finite
itself:
  ret fp128 %x
finite:
  %ap = call { i32, i128 } @__azora_quad_parts(i128 %am)
  %bp = call { i32, i128 } @__azora_quad_parts(i128 %bm)
  %ae = extractvalue { i32, i128 } %ap, 0
  %as = extractvalue { i32, i128 } %ap, 1
  %be = extractvalue { i32, i128 } %bp, 0
  %bs = extractvalue { i32, i128 } %bp, 1
  br label %step
step:
  %e = phi i32 [ %ae, %finite ], [ %enext, %lower ]
  %r = phi i128 [ %as, %finite ], [ %rnext, %lower ]
  %fits = icmp uge i128 %r, %bs
  %taken = sub i128 %r, %bs
  %left = select i1 %fits, i128 %taken, i128 %r
  %last = icmp eq i32 %e, %be
  br i1 %last, label %done, label %lower
lower:
  %rnext = shl i128 %left, 1
  %enext = sub i32 %e, 1
  br label %step
done:
  %none = icmp eq i128 %left, 0
  br i1 %none, label %zero, label %some
zero:
  %nothing = bitcast i128 %sign to fp128
  ret fp128 %nothing
some:
  %sig = shl i128 %left, 3
  %result = call fp128 @__azora_quad_round(i128 %sign, i32 %be, i128 %sig)
  ret fp128 %result
}

define i32 @__azora_quad_order(fp128 %x, fp128 %y) {
entry:
  %a = bitcast fp128 %x to i128
  %b = bitcast fp128 %y to i128
  %am = and i128 %a, 170141183460469231731687303715884105727
  %bm = and i128 %b, 170141183460469231731687303715884105727
  %anan = icmp ugt i128 %am, 170135991163610696904058773219554885632
  %bnan = icmp ugt i128 %bm, 170135991163610696904058773219554885632
  %nan = or i1 %anan, %bnan
  %aneg = icmp slt i128 %a, 0
  %bneg = icmp slt i128 %b, 0
  %aminus = sub i128 0, %am
  %bminus = sub i128 0, %bm
  %av = select i1 %aneg, i128 %aminus, i128 %am
  %bv = select i1 %bneg, i128 %bminus, i128 %bm
  %less = icmp slt i128 %av, %bv
  %more = icmp sgt i128 %av, %bv
  %plus = zext i1 %more to i32
  %order = select i1 %less, i32 -1, i32 %plus
  %result = select i1 %nan, i32 2, i32 %order
  ret i32 %result
}

define fp128 @__azora_quad_from_double(double %x) {
entry:
  %a = bitcast double %x to i64
  %m = and i64 %a, 9223372036854775807
  %s = and i64 %a, -9223372036854775808
  %swide = zext i64 %s to i128
  %sign = shl i128 %swide, 64
  %none = icmp eq i64 %m, 0
  br i1 %none, label %zero, label %some
zero:
  %nothing = bitcast i128 %sign to fp128
  ret fp128 %nothing
some:
  %nan = icmp ugt i64 %m, 9218868437227405312
  %inf = icmp eq i64 %m, 9218868437227405312
  %special = or i1 %nan, %inf
  br i1 %special, label %extreme, label %finite
extreme:
  %signedinf = or i128 %sign, 170135991163610696904058773219554885632
  %end = select i1 %nan, i128 170138587312039964317873038467719495680, i128 %signedinf
  %limit = bitcast i128 %end to fp128
  ret fp128 %limit
finite:
  %f = lshr i64 %m, 52
  %field = trunc i64 %f to i32
  %normal = icmp ne i32 %field, 0
  %fraction = and i64 %m, 4503599627370495
  %one = select i1 %normal, i64 4503599627370496, i64 0
  %sig = or i64 %fraction, %one
  %e = select i1 %normal, i32 %field, i32 1
  %wide = zext i64 %sig to i128
  %placed = shl i128 %wide, 63
  %biased = add i32 %e, 15360
  %result = call fp128 @__azora_quad_round(i128 %sign, i32 %biased, i128 %placed)
  ret fp128 %result
}

define fp128 @__azora_quad_from_unsigned(i128 %v) {
entry:
  %none = icmp eq i128 %v, 0
  br i1 %none, label %zero, label %some
zero:
  ret fp128 zeroinitializer
some:
  %result = call fp128 @__azora_quad_round(i128 0, i32 16498, i128 %v)
  ret fp128 %result
}

define fp128 @__azora_quad_from_signed(i128 %v) {
entry:
  %none = icmp eq i128 %v, 0
  br i1 %none, label %zero, label %some
zero:
  ret fp128 zeroinitializer
some:
  %sign = and i128 %v, -170141183460469231731687303715884105728
  %negative = icmp slt i128 %v, 0
  %minus = sub i128 0, %v
  %magnitude = select i1 %negative, i128 %minus, i128 %v
  %result = call fp128 @__azora_quad_round(i128 %sign, i32 16498, i128 %magnitude)
  ret fp128 %result
}

define i64 @__azora_quad_to_real(fp128 %x, i32 %fraction, i32 %exponent) {
entry:
  %a = bitcast fp128 %x to i128
  %m = and i128 %a, 170141183460469231731687303715884105727
  %s = lshr i128 %a, 127
  %s64 = trunc i128 %s to i64
  %f64 = zext i32 %fraction to i64
  %e64 = zext i32 %exponent to i64
  %signat = add i64 %f64, %e64
  %sign = shl i64 %s64, %signat
  %powers = shl i64 1, %e64
  %most = sub i64 %powers, 1
  %infinity = shl i64 %most, %f64
  %nan = icmp ugt i128 %m, 170135991163610696904058773219554885632
  br i1 %nan, label %invalid, label %number
invalid:
  %under = sub i64 %f64, 1
  %quiet = shl i64 1, %under
  %notanumber = or i64 %infinity, %quiet
  ret i64 %notanumber
number:
  %bias = lshr i64 %most, 1
  %field = lshr i128 %m, 112
  %normal = icmp ne i128 %field, 0
  %qe = trunc i128 %field to i64
  %unbiased = sub i64 %qe, 16383
  %e = add i64 %unbiased, %bias
  %over = icmp sge i64 %e, %most
  br i1 %over, label %endless, label %finite
endless:
  %limit = or i64 %infinity, %sign
  ret i64 %limit
finite:
  %qfraction = and i128 %m, 5192296858534827628530496329220095
  %one = select i1 %normal, i128 5192296858534827628530496329220096, i128 0
  %sig = or i128 %qfraction, %one
  %small = icmp slt i64 %e, 1
  %short = sub i64 1, %e
  %more = select i1 %small, i64 %short, i64 0
  %extra = sub i64 109, %f64
  %places64 = add i64 %extra, %more
  %places = trunc i64 %places64 to i32
  %shifted = call i128 @__azora_quad_shift(i128 %sig, i32 %places)
  %t = trunc i128 %shifted to i64
  %below = and i64 %t, 7
  %whole = lshr i64 %t, 3
  %odd = and i64 %whole, 1
  %tie = or i64 %below, %odd
  %away = icmp ugt i64 %tie, 4
  %up = zext i1 %away to i64
  %rounded = add i64 %whole, %up
  %before = sub i64 %e, 1
  %efield = select i1 %small, i64 0, i64 %before
  %high = shl i64 %efield, %f64
  %bits = add i64 %high, %rounded
  %result = or i64 %bits, %sign
  ret i64 %result
}

; the whole part of %x without its sign, all ones when that is 2^128 or more, 0 for NaN
define i128 @__azora_quad_whole(fp128 %x) {
entry:
  %a = bitcast fp128 %x to i128
  %m = and i128 %a, 170141183460469231731687303715884105727
  %nan = icmp ugt i128 %m, 170135991163610696904058773219554885632
  %field = lshr i128 %m, 112
  %under = icmp ult i128 %field, 16383
  %none = or i1 %nan, %under
  br i1 %none, label %zero, label %some
zero:
  ret i128 0
some:
  %over = icmp ugt i128 %field, 16510
  br i1 %over, label %most, label %within
most:
  ret i128 -1
within:
  %fraction = and i128 %m, 5192296858534827628530496329220095
  %sig = or i128 %fraction, 5192296858534827628530496329220096
  %fits = icmp ult i128 %field, 16495
  br i1 %fits, label %down, label %up
down:
  %drop = sub i128 16495, %field
  %cut = lshr i128 %sig, %drop
  ret i128 %cut
up:
  %places = sub i128 %field, 16495
  %raised = shl i128 %sig, %places
  ret i128 %raised
}

define i128 @__azora_quad_to_unsigned(fp128 %x, i32 %width) {
entry:
  %a = bitcast fp128 %x to i128
  %negative = icmp slt i128 %a, 0
  %whole = call i128 @__azora_quad_whole(fp128 %x)
  %w = zext i32 %width to i128
  %spare = sub i128 128, %w
  %most = lshr i128 -1, %spare
  %over = icmp ugt i128 %whole, %most
  %held = select i1 %over, i128 %most, i128 %whole
  %result = select i1 %negative, i128 0, i128 %held
  ret i128 %result
}

define i128 @__azora_quad_to_signed(fp128 %x, i32 %width) {
entry:
  %a = bitcast fp128 %x to i128
  %negative = icmp slt i128 %a, 0
  %whole = call i128 @__azora_quad_whole(fp128 %x)
  %w = zext i32 %width to i128
  %spare = sub i128 129, %w
  %highest = lshr i128 -1, %spare
  %past = zext i1 %negative to i128
  %most = add i128 %highest, %past
  %over = icmp ugt i128 %whole, %most
  %held = select i1 %over, i128 %most, i128 %whole
  %minus = sub i128 0, %held
  %result = select i1 %negative, i128 %minus, i128 %held
  ret i128 %result
}

)LLVM";

}  // namespace QuadRuntime
}  // namespace azora
