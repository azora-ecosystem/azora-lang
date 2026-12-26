// Quad arithmetic for the native target: IEEE binary128, rounded to nearest with ties to even, in integer operations alone. Few
// processors have the instructions, and a compiler otherwise calls functions of a runtime library not every system comes with.
// tools/quad-runtime-check.py checks it against exact numbers.
#pragma once

#include <string>

namespace azora {
namespace QuadRuntime {

/**
 * The functions, as LLVM text (`fp128` is a Quad):
 *   __azora_quad_add, _sub, _mul, _div, _rem  (fp128, fp128) -> fp128, the remainder with the sign of the first
 *   __azora_quad_order                        (fp128, fp128) -> i32: -1, 0 or 1, and 2 when either is NaN
 *   __azora_quad_from_double                  (double) -> fp128
 *   __azora_quad_from_signed, _from_unsigned  (i128) -> fp128
 *   __azora_quad_to_real                      (fp128, i32 fraction bits, i32 exponent bits) -> i64, that format's bits
 *   __azora_quad_to_signed, _to_unsigned      (fp128, i32 width) -> i128: truncated, saturated to the width, NaN being 0
 */
extern const char* const llvm;

/** What the module declares for them. */
inline const char* const llvmDeclaration = "declare i128 @llvm.ctlz.i128(i128, i1)";

}  // namespace QuadRuntime
}  // namespace azora
