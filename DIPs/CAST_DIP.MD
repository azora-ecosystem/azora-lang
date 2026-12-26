# Azora Casts and Conversions - DIP

> Status: **partly implemented** in `0.0.5`. §2 describes what the compiler does
> today; §4 onward is proposed. The number rules of §1.1 and §1.3 are
> implemented in `0.1`, the same on the interpreter, LLVM and WebAssembly
> (`tests/runs/reals`).
> Companion to `OPERATOR_OVERLOADING_DIP.MD` (which owns the operator specs).
> Supersedes `TYPE_DIP.MD` §9.

Azora has five ways to turn a value of one type into a value of another. That is
not four too many - they answer genuinely different questions - but until now
nothing wrote down which question each answers, and two of them were the same
mechanism spelled twice.

The rule this document exists to state:

> A **cast** is about representation. A **conversion** is about meaning.
> A cast never takes ownership and never allocates; a conversion may do both.

---

## 1. The spellings

| spelling        | kind       | may allocate | may consume | fails how         |
|-----------------|------------|--------------|-------------|-------------------|
| `value as T`    | cast       | no           | no          | compile error     |
| `value as? T`   | cast       | no           | no          | `null` at runtime |
| `value as* T`   | cast       | no           | no          | compile error     |
| `value.into<T>` | conversion | yes          | yes         | it does not       |
| `T::from(v)`    | conversion | yes          | yes         | it does not       |
| `value.tryInto` | conversion | yes          | yes         | with its `?! E`   |
| `T::tryFrom(v)` | conversion | yes          | yes         | with its `?! E`   |

The first three are operators, governed by the `Cast` / `CheckedCast` /
`BitCast` specs (§4). The last four are `std.core`'s `Into`, `From`, `TryInto`
and `TryFrom`.

### 1.1 `as` - static conversion

Representational and total. A numeric widening, an enum to its name, a pack to a
layout-compatible one. A compile error when the compiler cannot see how the two
representations relate.

```azora
fin n: Long = small as Long
fin s: String = Weekday.Monday as String
```

Between numbers (`0.1`):

- An integer to a wider one keeps its value; to a narrower one it keeps the low
  bits (`300 as Byte` is `44`, `-1 as UByte` is `255`).
- A real to an integer drops the fraction and stops at the integer type's
  limits; NaN becomes `0` (`1.0e20 as Int` is `2147483647`, `-3.9 as UInt` is
  `0`). No target's raw conversion instruction agrees with another's on these
  values, so each computes this rule: LLVM's saturating conversions, the
  saturating truncations of WebAssembly, and the interpreter's own.
- A `Float` widens to a `Double` exactly; a `Double` narrows to the nearest
  `Float`.
- A SIMD vector converts lane by lane, by the same rules, to a vector of as
  many lanes (SIMD_DIP §6).

An optional has no value to convert when it is null, so `as` refuses one: `x as
Int` on an `x: Int?` asks for `if x != null`, `x ?? 0` or `x.require()` first.
From an optional to an optional it converts the value there is and keeps null:
`x as Long?`.

### 1.2 `as?` - checked conversion

The same question asked of a value whose dynamic type is not known statically.
Yields `T?`: the value when it really is a `T`, `null` when it is not.

```azora
fin maybe: Circle? = shape as? Circle
```

`x as? T` holds a value exactly where `x is T` is true, and never converts one:
an `Int` is not a `Long`, so `300 as? Long` is `null` where `300 as Long` is
`300`. What it finds is lent, as by a function that answers a `T&?`: the pack
behind `shape` stays its owner's, `maybe` may not outlive it, and keeping it
takes a copy. A number, a text or an enum's case is a value of its own.

Nothing in an `Any` says what it holds once compiled. A function that asks one
it was given is told by each call, and a `fin a: Any = …` remembers what it was
given; an `Any` read out of a field or a list is asked by `azora run` alone, and
the compiled targets refuse it.

`as?` is **not** `as` with a null check bolted on. A type may be convertible one
way and not the other, which is why §4 keeps them separate specs.

A valued enum (`enum Key: Int { W(87) }`, ENUMS_DIP §6) is found from its value
this way: `raw as? Key` is the case whose value is `raw`, or `null`. A plain
`as` to such an enum is refused, since a value may name no case, and an enum
case is not a number (`Key.W as Int` is refused; its value is `Key.W.value`).

### 1.3 `as*` - bit reinterpretation

The bits, read as another type. `T.sizeOf == U.sizeOf` is required and checked
at the lowering site. This is the one that can be wrong in ways the type system
cannot catch, and it reads like it.

```azora
fin bits: ULong = value as* ULong
```

Between numbers, `Char` and SIMD vectors the sizes are checked where the cast
is written (`0.1`), and the bits are read, never converted:

- An integer to an integer of the same size keeps the bits (`-1 as* UInt` is
  `4294967295`); integers of different sizes are refused.
- A `Float` and a 32-bit integer, a `Double` and a 64-bit integer, and a SIMD
  vector and any number or vector of its size read each other's bits
  (`1.0 as* Int` on a `Float` is `1065353216`, `Float4 as* Int4`).
- A `Char` reads only as a 32-bit integer: a code point is not a real number's
  bits.
- `Cent` and `UCent` read only as integers of their size. `Half` and `Quad`
  are refused: not every target holds them in a register whose bits the others
  can mirror.

### 1.4 `.into<T>` - semantic conversion

Ownership-aware and free to allocate. This is where a *domain* conversion goes:
`Celsius` into `Fahrenheit`, `Path` into `String`, a builder into the thing it
builds. It may consume the receiver.

Declared by implementing `Into<T>` (`std/core.az`):

```azora
spec Into<T> {
    prop<T> &.into: T
    inline prop to${T.typeName}: T = into<T>
}

impl Into<String> for Label {
    prop &.into: String = "Label(" + self.value + ")"
}

label.into<String>  // the target type selects the implementation
label.toString      // the alias
```

The member is a `prop`, so no parentheses. The `inline prop` gives it the
call-site name callers already write - `.toString` for `Into<String>`, `.toInt`
for `Into<Int>` - while the member keeps its own canonical name.

### 1.5 `T::from(v)` - canonical construction

The direction `Into` cannot express. `From` *builds* a value rather than
consuming one, so there is no `self` and its member is a **static**:

```azora
spec From<T> {
    func from(value: T): Self
}

impl From<String> for Username {
    func from(value: String): Self {
        return Username(value: take value)
    }
}

fin username: Username = Username::from(take text)
```

`From` carries no alias: `Type::from` is already the name callers write, so
there is none to generate. The implementation member has no receiver;
`::` belongs to the use site, not to the `impl` target.

### 1.6 `v.tryInto` and `T::tryFrom(v)` - conversions that may fail

`Into` and `From` always succeed. A parse, a narrowing or a lookup may not, and
says with what it fails in the second argument (`std/core.az`):

```azora
spec TryInto<T, E> {
    prop<T> &.tryInto: T ?! E
    inline prop tryTo${T.typeName}: T ?! E = tryInto<T>
}

spec TryFrom<T, E> {
    func tryFrom(value: T): Self ?! E
}

error LabelError { NotANumber }

impl TryInto<Int, LabelError> for Label {
    prop &.tryInto: Int ?! LabelError = if self.value == "one" then 1 else .NotANumber
}

fin number = label.tryToInt catch 0
fin same = try label.tryInto         // the caller fails with LabelError
```

The failure is `?!`'s, handled like any other (ERROR_HANDLING_DIP §8): there is
no `Result` to unwrap. Neither spec is derived from the other, nor from `Into`
and `From`, for the reason §5 gives.

---

## 2. What the compiler does today

Accurate as of `0.0.5`, because the rest of this document is a delta against it.

- **The three operators exist and dispatch.** `Expr.Cast` carries a `CastKind`
  (`STATIC`, `DYNAMIC`, `REINTERPRET`; `frontend/parser_exprs.cpp`). Lowering asks the
  operand's type for its `Cast`, `CheckedCast` or `BitCast` (`ir/ir_generator/operators.cpp`),
  and **each form asks only its own member**, so the three never stand in for
  one another. A `DYNAMIC` cast with no overload falls back to `__dynCast`,
  the runtime type test.
- **`as?` widens the result** to `T?` in the resolver (`type_resolver/expressions.cpp`),
  and again at lowering when the operator did not say.
- **`cast` / `dyncast` / `bitcast` are gone.** Three `bridge func`s that
  duplicated the operators - the file's own header called them sugar for
  `as` / `as?` / `as*` - with no callers anywhere in the tree. `std/cast.az` and
  `rewriteCastIntrinsic` were deleted in `0.0.5`. The
  operators are not sugar for a function.
- **`Into`, `From`, `TryInto` and `TryFrom` are as §1.4 to §1.6 describe**: the
  first of each pair a generic `prop` with an `inline prop` alias, the second a
  receiver-less (static) `func`. A type can implement each for several values of
  `T`. With both `From<Int>` and `From<String>`, `Port::from(80)` selects the
  first and `Port::from("http")` the second. The same rule applies to `tryFrom`.
  Write `port.into<Int>` or `port.toInt` to select a result, and
  `port.tryInto<Int>` or `port.tryToInt` for a fallible conversion. A plain
  `.into` or `.tryInto` needs a single target, which a typed view already supplies.
  The error type alone does not distinguish two conversions.

---

## 3. The defect: two declaration forms for one operator

`TYPE_DIP.MD:133` documents the operator's target as a parameter of the
*operator*:

```azora
impl Celsius {
    oper as<U> &. = Fahrenheit(self.degrees * 1.8 + 32.0)
}
```

while the parser implemented a second, unrelated form:

```azora
impl as Fahrenheit for Celsius { self& -> … }
```

Both are refused now, each with the spec's implementation to write instead.
Neither was checkable: in the first the body must be correct for
*every* `U` while naming exactly one of them, and `oper as<U>` can never be a
bound; the second was a bespoke declaration with a bespoke receiver syntax that
resembled nothing else in the language.

---

## 4. Proposal: the three cast specs

Per `OPERATOR_OVERLOADING_DIP.MD` §12.1's rule - *group when only the symbol
differs, split when the promise differs*:

```azora
/** Converts to `To`. Total: it cannot fail. */
@Since("0.1")
spec Cast<To> {
    prop &.castValue: To
}

/** Converts to `To` when the value permits it, and answers null when not. */
@Since("0.1")
spec CheckedCast<To> {
    prop &.castValue: To?
}

/** Reinterprets the bits as a `To`. Sizes must match; checked at lowering. */
@Since("0.1")
spec BitCast<To> {
    prop &.castValue: To
}
```

Three specs because there are three promises: `as` is total, `as?` can fail,
`as*` is bit-level with a size requirement. `CheckedCast` does **not**
`require Cast` - a conversion that can fail is precisely the one with no
infallible form - and `BitCast` requires neither.

```azora
impl Cast<Fahrenheit> for Celsius {
    prop &.castValue: Fahrenheit {
        return Fahrenheit(self.degrees * 1.8 + 32.0)
    }
}

c as Fahrenheit      // resolves
c as* Fahrenheit     // error: Celsius has no BitCast<Fahrenheit>
```

The target moves from the operator to the **impl**, which is what makes the body
checkable and what makes `where T: Cast<String>` expressible.

An implementation may be generic on both sides, and then covers every pair it
fits:

```azora
impl Cast<Vec<T, N>> for Vec<U, N> {
    prop &.castValue: Vec<T, N> = .(inline for f in reflect<Vec<U, N>>.fields then self.${f.name} as T)
}

fin whole = position as Vec3i
```

A cast between packs nobody declared is refused, whatever their fields look like:
`'A' cannot be cast to 'B' - declare the conversion with 'impl Cast<B> for A …'`.

### 4.1 `FullCast`

```azora
@Since("0.1")
typealias FullCast<To> = [Cast<To>, CheckedCast<To>, BitCast<To>]
```

`where T: FullCast<ULong>` is the bound for all three. An alias, not a fourth
spec: "all three casts" is a convenient bound, not a claim about a type.

### 4.2 `impl as T for Type` is retired

Replaced by `impl Cast<T> for Type`, for the same reason `{ self& -> }` went
from spec impls: a receiver is declared where every other member declares one.

---

## 5. Casts and conversions do not fall back to one another

Deliberately, and this is what keeps five spellings from collapsing into an
unpredictable four.

- `value as T` **never** tries `Into<T>`. If it did, an innocent-looking cast
  could allocate or consume its operand.
- `value.into<T>` **never** tries `Cast<T>`. A conversion is opted into; a type
  that merely has a compatible representation has not agreed to be convertible.
- `T::from(v)` and `v.into<T>` are **not** derived from each other. Deriving
  a blanket `Into` from `From`; Azora does not, because the two differ in
  ownership - `from` constructs, `into` may consume - and a derived direction
  would silently pick one.

A type that wants both writes both. They are two lines.

---

## 6. Diagnostics

```
line 12: 'Celsius' has no 'Cast<Fahrenheit>' - cannot write 'c as Fahrenheit'
  add 'impl Cast<Fahrenheit> for Celsius { prop &.castValue: Fahrenheit { … } }'
  or, if the conversion allocates or consumes, implement 'Into' and write 'c.into<Fahrenheit>'

line 20: 'as*' requires equal sizes - Celsius is 8 bytes, Flag is 1
  a bit reinterpretation cannot change a value's width

line 27: 'impl as Fahrenheit for Celsius' was removed
  write 'impl Cast<Fahrenheit> for Celsius { prop &.castValue: Fahrenheit { … } }'

line 33: 'Username' has 'From<String>' but no 'Into<String>'
  the two directions are separate; 'Username::from(s)' is what this type declares
```

---

## 7. Implementation plan

1. ✅ **`Cast` / `CheckedCast` / `BitCast` in `std/core`**, plus `FullCast`, the
   alias of the three (OPERATOR_OVERLOADING_DIP §11.5): `where T: FullCast<Int>`.
2. ✅ **Dispatch through the spec impls** (`ir/ir_generator/operators.cpp`).
3. ✅ **Retire `impl as T for Type`** with the §6 message (`frontend/parser_impl.cpp`
   now refuses it).
4. ✅ **Retire `oper as<U>`**: `there is no 'oper as'; write 'impl Cast<…> for …'
   and its 'prop &.castValue'`.
5. ✅ **Correct `TYPE_DIP.MD` §9.**

---

## 8. Not proposed

- **Blanket `Into` from `From`.** §5.
- **Implicit conversions of any kind.** All five spellings are written at the
  site the conversion happens.
- **`as` between unrelated packs by field order.** Structural casting is a
  footgun; a conversion says what it means and costs one line.
