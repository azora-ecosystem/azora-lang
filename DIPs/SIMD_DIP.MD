# Azora SIMD Vectors - DIP

> Status: **implemented** in `0.1`, `@Experimental`. `std.simd` declares the
> shapes; the compiler types them (`semantic/type_resolver/vectors.cpp`), lowers
> their operations to `__simd_*` intrinsics (`ir/ir_generator/vectors.cpp`) and
> each backend computes them (`backend/interp_vectors.cpp`,
> `backend/llvm_codegen/vectors.cpp`, `backend/wasm_codegen/vectors.cpp`).
> Tests: `tests/runs/simd` (interpreter, native, WebAssembly), `tests/runs/simd-wide`
> (interpreter and native), the `test` blocks of `std/simd.az`
> (`azora test std`), and `tests/cases/codegen/ContainerBorrowExecTest`.

A SIMD vector is several numbers of one type operated on as one value: `a + b`
on two `Float4`s is one instruction where the processor has vector registers
(SSE/AVX on x86, NEON on Arm, SIMD128 in WebAssembly). The interpreter computes
the same lanes one by one, and every target gives the same answer bit for bit.

---

## 1. Why

- **Numeric code the compiler cannot vectorize by itself.** A 4x4 matrix
  product, a particle update or a colour blend is four lanes of one formula.
  LLVM's auto-vectorizer finds some of these and misses most of them, and
  WebAssembly has no auto-vectorizer at all. Code that states its lanes is fast
  on every target.
- **One meaning everywhere.** A vector's sum, minimum and conversions are
  defined here, not by whichever instruction a target happens to have, so a
  program prints the same on the interpreter, natively and in a browser.
- **No new syntax.** A vector is a type from the standard library, built,
  passed and printed like any other value. Operators are the existing ones.

## 2. The shapes

Each shape is its own `bridge pack` in `std.simd`: a type with no Azora body,
which the compiler knows by name (`IrTypes::vectorNamed`). There is no generic
`Vector<T, N>`; the shapes are the ones processors have registers for.

| 128 bits | 256 bits | lane |
|---|---|---|
| `Byte16`, `UByte16` | `Byte32`, `UByte32` | 8-bit integer |
| `Short8`, `UShort8` | `Short16`, `UShort16` | 16-bit integer |
| `Int4`, `UInt4` | `Int8`, `UInt8` | 32-bit integer |
| `Long2`, `ULong2` | `Long4`, `ULong4` | 64-bit integer |
| `Float4` | `Float8` | `Float` |
| `Double2` | `Double4` | `Double` |

A name means the vector only where `std.simd` is imported (`import std.simd::*`
or the shapes by name); elsewhere `Float4` is an ordinary identifier.

A 256-bit vector is one AVX register, or two 128-bit ones where the processor
has nothing wider. WebAssembly's SIMD is 128 bits wide, so a 256-bit vector is
refused when compiling for it: "`Float8` (256 bits) does not compile for it;
write two 128-bit vectors".

## 3. Building a vector and reading its lanes

```azora
import std.simd::*

fin a = Float4(1.0, 2.0, 3.0, 4.0)   // every lane, in order
fin b = Float4(0.5)                  // one value in every lane
fin data: Array<Float> = [9.0, 8.0, 7.0, 6.0, 5.0, 4.0]
fin c = Float4(data, 2)              // data[2], data[3], data[4], data[5]
```

- A lane literal takes the lane's width: `Byte16(1)`, `Double2(0.1, 0.2)`.
- `Double2(values, at)` and `Double2(x, y)` both have two arguments; the first
  one's type says which is meant.
- Lanes are read as `v[i]` or `v.x`, `v.y`, `v.z`, `v.w`. A constant index past
  the last lane is a compile error.
- A lane is written as `v[i] = x` or `v.w = x` where the vector is held in a
  variable, a field or an element: the vector is replaced as a whole.
- `v.store(values, at)` writes the lanes into consecutive elements of an array.
- A vector prints as its lanes: `[1.0, 2.0, 3.0, 4.0]`.

## 4. Operators

| operator | lanes | meaning |
|---|---|---|
| `+ - *` | all | lane by lane |
| `/` | `Float`, `Double` | lane by lane; integer lanes have no vector division |
| `& \| ^ ~` | integers | lane by lane |
| `<< >> >>>` | integers | each lane shifted, `>>>` opening zeros; the count is a lane value or a vector of counts |
| unary `-` | signed and real | refused for unsigned lanes |
| `== !=` | all | every lane compared; the answer is one `Bool` |
| `< <= > >=` | none | refused, naming the mask that compares lane by lane |

- A lane value on either side stands for itself in every lane: `a * 2.0`,
  `1.0 - a`.
- Integer lanes wrap on overflow, as integers do.
- A shift count outside the lane's width panics, as it does for one integer.
- Compound assignment works: `v += w`, `v *= 0.5`.

## 5. Members

| member | answer |
|---|---|
| `sum` | the lanes added together, halves first |
| `abs` | every lane's absolute value |
| `min(rhs)`, `max(rhs)` | per lane: `self` unless `rhs` is smaller (larger) |
| `clamp(low, high)` | every lane held between `low` and `high` |
| `dot(rhs)` | the sum of the lane-wise product, added as `sum` adds |
| `equalMask`, `notEqualMask`, `lessMask`, `lessOrEqualMask`, `greaterMask`, `greaterOrEqualMask` | an integer vector of the same width: every bit set where the comparison holds, zero elsewhere |
| `select(mask, otherwise)` | this vector's lane where the mask's lane is set, `otherwise`'s where it is zero |
| `any`, `all` (integer shapes) | whether some lane, or every lane, is set |
| `sqrt`, `floor`, `ceil`, `trunc` (real shapes) | lane by lane; `sqrt` correctly rounded |

The orders are fixed so a floating-point answer does not depend on the target:

- **`sum` adds halves first.** Lanes `0..<n/2` and `n/2..<n` are added lane by
  lane, then the halves of that, until one lane is left. That is the order a
  vector machine adds in, so the native and WebAssembly code is a few shuffles
  and adds, and the interpreter adds in the same order.
- **`min` and `max` keep `self` on a tie or a NaN.** `a.min(b)` is
  `if b < a then b else a` in every lane. Processors disagree on a NaN operand
  (`minps` answers the second, WebAssembly's `f32x4.min` answers NaN); this
  definition is the one all of them can compute, with a compare and a select.

The mask for a `Float4` is an `Int4`, for a `Double2` a `Long2`, and so on:
same lane count, integer lanes of the same width.

## 6. Conversions

- **`as` converts lane by lane**, to a vector of as many lanes:
  `Int4(1, 2, 3, 4) as Float4`. A real lane converted to an integer lane drops
  the fraction and stops at the lane type's limits; NaN becomes `0`. That is
  the rule for one number too (CAST_DIP §1.1).
- **`as*` reads the same bits** as another type of the same size:
  `Float4 as* Int4`, `Double2 as* Long2`, `Long2 as* Byte16`, or a 128-bit
  vector as another 128-bit vector. CAST_DIP §1.3 has the rules.
- Anything else - a different lane count, `as?` - is refused with a message
  that names both.

## 7. Vectors are values

Every shape derives `Clone` and `Copy`: its lanes are plain numbers, so
assigning a vector copies its lanes, as for a number, and a borrow of one is
never needed to avoid a copy. A generic function bounded `T: Copy` takes a
vector like any number, and a `List<Float4>` returns its elements by copy
(`values[0]`, `values.get(i)`).

In erased generic code a vector is held in a heap cell, as every value wider
than eight bytes is (a `Cent`, a `Quad`): the caller of a function returning
an erased `T` frees the cell, unless the function returns a borrow (`T&|self|`).

## 8. How each target computes them

- **Interpreter.** A vector is its lanes; each operation computes them in
  order with the lane type's arithmetic (`Float` lanes in single precision).
- **LLVM.** A `Float4` is a `<4 x float>`. Arithmetic is one vector
  instruction; the members are shuffles, lane inserts and extracts and LLVM's
  vector intrinsics. A real-to-integer conversion uses
  `llvm.fptosi.sat`/`llvm.fptoui.sat`. A vector in memory is only as aligned as
  its place (an array's elements follow its 8-byte length), so vector loads and
  stores state their alignment.
- **WebAssembly.** A 128-bit vector is a `v128`, and its operations are SIMD128
  instructions; conversions use the saturating truncations. A shift count
  outside the lane width traps.

## 9. Not proposed

- **A generic `Vector<T, N>`.** The shapes are what processors have registers
  for; a generic one would accept shapes no target can compute in one register.
- **Swizzles** (`v.xyzw`, `v.wzyx`): a lane shuffle member can be added
  without syntax when a need is shown.
- **512-bit shapes.** AVX-512 is not on every x86 processor, nor on Arm or in
  WebAssembly.
- **Choosing the processor.** Native code targets the target's baseline
  instruction set (SSE2 on x86-64, NEON on arm64); a build option for a newer
  one (AVX2, say) belongs to the build tooling, not to the language.
