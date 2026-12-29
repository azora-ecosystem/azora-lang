# Azora Compiler Intrinsics - DIP Implementation Profile

> Status: **implemented**, except where marked. This is the `Compiler` bridge
> target's other half: what the compiler itself provides, under which names, and
> what a backend must do about each.

`BRIDGE_DIP.MD` describes how a declaration says *"someone else provides this"*.
When that someone is `Target.Compiler`, this document says who, what and where.

An intrinsic is a name the compiler knows the meaning of. It is not looked up in
any module and cannot be shadowed by writing a function with the same name -
which is why the internal ones are spelled with a leading `__`, a prefix no
user-written name should use.

---

## 1. Three ways the compiler provides something

They differ in what the author writes and in where the meaning lives.

| kind                   | written as                      | meaning lives in            |
|------------------------|---------------------------------|-----------------------------|
| **Declared intrinsic** | `bridge func` in `std`          | each backend, keyed by name |
| **Internal intrinsic** | never written; the parser emits | each backend, keyed by name |
| **Generated code**     | a decorator or bodyless `impl`  | a deriver, as ordinary AST  |

The third is the one to reach for. A deriver writes Azora that the author could
have written, so every backend sees ordinary checked code and no backend has to
learn anything. An intrinsic is what is left when that is impossible - when the
operation has no Azora spelling at all.

---

## 2. Declared intrinsics

Written in the standard library as a bodyless `bridge func`, so they carry a
signature, documentation and a stability decorator like any other API:

```azora
/** Number of characters in `value`. */
@Experimental(since: "0.1")
bridge func stringLength(value: String): Int
```

The author calls `stringLength(s)`. The compiler recognises the name and
supplies the body per backend.

### 2.1 The string and character primitives

`stringLength` `charAt` `ord` `chr` `isDigit` `isAlpha` `substring`
`startsWith` `endsWith` `contains` `indexOf` `toUpper` `toLower` `trim`
`replace` `split` `toChars` `fromChars`

These exist as intrinsics because `String` has no Azora-level representation to
write them against. Under LLVM they are emitted as runtime helpers rather than
declared - `LlvmCodegen.stringIntrinsics` is the list that suppresses the
`declare`.

### 2.2 The math primitives

`sin` `cos` `tan` `asin` `acos` `atan` `atan2` `sqrt` `cbrt` `hypot` `exp`
`exp2` `log` `log2` `log10` `powr` `fill`

`sin`, `cos`, `tan`, `asin`, `acos`, `atan`, `atan2`, `sinh`, `cosh`, `tanh`,
`exp`, `exp2`, `log`, `log2`, `log10`, `cbrt`, `hypot` and `powr` (and C's
spelling, `pow`) are **correctly rounded on every backend**. `std.math` has no
hyperbolic functions, but a `bridge .C` naming `sinh`, `cosh` or `tanh` gets
the routine too. The interpreter, LLVM and WebAssembly run one routine,
written once in a small kernel language (`backend/rounded_math_kernels.cpp`,
read by `backend/rounded_math.cpp`). The interpreter evaluates it, and the two
code generators translate it operation for operation, with no fused
multiply-add and no reassociation. All three compute the same bits and print
the same digits. The C library is not used for these: its results differ from
platform to platform, and WebAssembly has none.

Each routine has three parts:

- **A fast path:** a table-driven approximation carried in double-double, with
  a proven error bound:
  - 2^-63 relative for `sin`, `cos`, `exp`, `exp2`, `log`, `log2`, `log10`
    and `cosh`;
  - 2^-62 for `tan`, `atan`, `atan2`, `asin` and `acos`;
  - 2^-61 for `sinh` and `tanh` from 1/8 up, and 2^-63 below;
  - 2^-63·(1+|y·log x|) for `pow`.

  `cbrt` takes two Newton steps and a third in double-double. `hypot` takes a
  double-double square root, known to within r·2^-98.
- **A rounding test:** when the bound cannot decide the rounding, an exact
  path recomputes the result in double-double, to about 2^-104 relative.
- **Exact ties:** a result exactly halfway between two `Double`s is found
  exactly and rounds to even:
  - A whole-number power whose result fits is computed exactly, so
    `pow(3, 34)` rounds to even.
  - For `y = n/2^k`, `x^y` is a tie only when `x` is `c^(2^k)` for a `Double`
    `c`. Exact square roots find `c`, and `c^n` is a whole-number power, so
    `(t^2)^1.5 = t^3` rounds right for odd `t` near 2^18. `pow(x, 0.5)` is
    `sqrt(x)`.
  - Near a midpoint `m`, `hypot` takes the sign of `x^2 + y^2 - m^2` exactly,
    with Shewchuk's expansion arithmetic. `hypot(2^27 + 1, 2^53 + 2^27)` is
    such a tie. Subnormal results use the same test on the integer grid.
  - The others have no ties. A cube root of a `Double` is never halfway
    between two `Double`s. The rest are transcendental, so their results at
    a nonzero `Double` are irrational, apart from exact ones such as
    `log10(1000)`.

Arguments up to 2^20 are reduced by a four-part π/2; larger ones by
Payne-Hanek with 1,280 bits of 2/π. Subnormal results are rounded once. The
tables and constants are generated by `tools/rounded-math-tables.py`, which
computes them from π, e, ln 2 and ln 10 with Python's `Decimal` at 520 digits.

Correct rounding is proven only to the exact path's precision. A result
within about 2^-104 of a rounding boundary, and not exactly on one, is not
decided by the proof. The hardest arguments known for double precision lie
closer than that, so a few may still round the wrong way, though the same way
on every backend. A third, triple-double level would close this.
`tests/runs/math` checks the eighteen across the backends and against exact
or high-precision references.

The other math primitives are answered differently by each backend, and the
differences are the reason the intrinsic exists rather than an Azora
implementation:

| backend     | how                                                                           |
|-------------|-------------------------------------------------------------------------------|
| interpreter | the C library, in `Machine::callExtern`                                       |
| LLVM        | `declare double @sqrt(double)`, with the mangled Azora symbol calling it      |
| Wasm        | the instruction where the instruction set has one, a host import otherwise    |

The LLVM path matters: `scope std { bridge func sqrt(…) }` mangles to
`std__math__sqrt`, a symbol nothing provides. Rather than ship a hand-written C
shim, the compiler declares the libm function and *defines* the mangled name as
a call to it. Nothing has to be linked beyond libm.

Matching is by the name without its scope (`std__math__sqrt` is `sqrt`), its
arity, and an all-`Double` signature. An unrelated user extern called `log`
with a different signature keeps its own linkage, and so does one with
underscores of its own: a library's `wave_sin` is not `sin`. `powr` is Azora's real-exponent power, the
correctly rounded `pow`. A correctly rounded function is never declared: calls
go to `@rm.<name>`, which the compiler defines from the shared routine, and the
mangled symbol calls the same routine.

The interpreter's table also carries the **libm spellings** - `fabs`, `fmod`,
`fmin`, `fmax`, `atan2`, `hypot`, `log2` - so a `bridge .C` naming the C
function rather than an Azora alias still runs under the interpreter. Without
them such code could only be tested by a native build.

### 2.3 Reflection

```azora
bridge func<T> reflect(includeInherited: Bool = false): Reflected<T>
```

`reflect<T>` is a compile-time handle, not a runtime value. The parser
rewrites it and its members into internal intrinsics (§3.4).

---

## 3. Internal intrinsics

Never written by an author. The parser or IR generator emits them while
desugaring a syntactic form, and each backend implements them by name. They are
the ones with the `__` prefix.

### 3.1 Memory

| name            | from                | meaning                              |
|-----------------|---------------------|--------------------------------------|
| `__alloc`       | `alloc expr`        | heap-allocate, yielding `T*`         |
| `__allocBuffer` | `alloc T(count)`    | a zero-initialised buffer of `count` |
| `__purge`       | `purge expr`        | release                              |
| `__deref`       | `ptr.*`             | read through a pointer               |
| `__derefAssign` | `ptr.* = v`         | write through a pointer              |
| `__ptrAdd`      | `ptr + n`           | offset                               |
| `__ptrSub`      | `ptr - n`           | offset backwards                     |
| `__ptrDiff`     | `p1 - p2`           | distance                             |
| `__isolated`    | `v.clone()`, `Copy` | an independent deep copy             |

`__isolated` is the one shared by two surfaces: `.clone()` lowers to it when the
type's `Clone` conformance has no written member, and implicit `Copy`
duplication uses the same call. A pack with a pointer is copied by a function the
compiler makes for it, which asks for the block behind the pointer:

| name            | meaning                                                                |
|-----------------|------------------------------------------------------------------------|
| `__blockCopy`   | another block with the same slots (an array's, or behind a pointer)     |
| `__blockLike`   | a block with as many slots, empty, which knows what they hold           |
| `__blockSlots`  | how many slots the block behind a pointer has                           |

### 3.2 Control and values

| name              | from                    | meaning                         |
|-------------------|-------------------------|---------------------------------|
| `__nullCoalesce`  | `a ?? b`                | first non-null                  |
| `__safeMember`    | `a?.b`                  | member read that tolerates null |
| `__isCheck`       | `x is T`                | runtime type test               |
| `__panic`         | `panic "msg"`           | unrecoverable abort             |
| `__null`          | internal                | the null sentinel               |
| `__tag`           | internal                | a variant's discriminant        |
| `__self`          | a generated constructor | the value under construction    |
| `__displayString` | `DisplayDeriver`        | the generated render member     |

### 3.3 Concurrency and services

| name       | from          | meaning                                                |
|------------|---------------|--------------------------------------------------------|
| `__delay`  | `delay ms`    | suspend the current task                               |
| `__inject` | `inject Type` | resolve a DI singleton                                 |
| `channel`  | `channel()`   | a buffered channel                                     |
| `async`    | `async { }`   | spawn the thunk as a task; the program waits for it    |

`channel` and `async` are the two that are **not** `__`-prefixed, because they
are called by those names in source. `channel` is a stated exception: it is
meant to live in `std.concurrency` and is blocked there on `Mutex` and `Queue`,
which the standard library does not yet define.

- ⬜ Move `channel` into `std.concurrency` once `Mutex` exists (§3.3 of the
  roadmap)

### 3.4 Compile-time

| name         | from                     |
|--------------|--------------------------|
| `__reflect`  | `reflect<T>`        |
| `__hasAnnot`  | `reflect<T>.hasAnnot<D>`  |
| `__annotMeta` | `reflect<T>.annotMeta<D>` |
| `__withAnnot` | `reflect<*>.withAnnot<D>` |

These never reach a backend. They are consumed by CTCE and the reflection
expander, and a program that still contains one after compile-time evaluation is
a compiler bug rather than a runtime call.

### 3.5 Debug

`__dbg(line)` is emitted by `DebugInstrumenter` in debug builds only, and is what
the debugger's stepping and breakpoints are attached to.

---

## 4. Generated code, not intrinsics

The preferred mechanism. A decorator or a bodyless `impl` asks the compiler to
*write Azora*, which is then checked and lowered like anything else.

| deriver                | trigger                     | writes                                                     |
|------------------------|-----------------------------|------------------------------------------------------------|
| `SerializationDeriver` | `@Serializable`, `@Azon…`   | `toSerialValue` / `fromSerialValue`, `toAzon` / `fromAzon` |
| `ComparisonDeriver`    | `derive Equal for T; derive Order for T` | `oper==`, `oper<=>`, `hash`                                |
| `CastDeriver`          | a cast spec implementation  | renames `_cast` to `operas@Target`                         |
| `DisplayDeriver`       | a `Display` implementation  | `prop __displayString`                                     |

They run in that order in `Compiler.compile`, each on the previous one's output.

### 4.1 `@Derive` - how a library opts in

A generator is selected by metadata on the decorator, not by the compiler
knowing a library's module paths or decorator names:

```azora
@Derive(
    generator: "serializer",
    role: "all",
    provider: "std",
    providerModule: "std.serializer",
    deferGeneric: true
)
annot @Serializable for .Pack bind (Serializer, AzonSerializer) { … }
```

`generator` selects an installed generator; `role` says how this decorator
participates in it; the `provider` fields say where the generated code should
import its helpers from. This is what makes the derive machinery reachable from
outside `std` - a third-party format declares its own decorator and names the
same generator.

- ⬜ The generator set is closed: `"serializer"` is the only one. Whether a
  library may install a generator, and what that would mean for compile times
  and trust, is undecided

---

## 5. Compiler-provided types

`bridge pack` and friends, declared in `std/core.az`, carrying no
implementation:

| declaration                                                     | why the compiler owns it              |
|-----------------------------------------------------------------|---------------------------------------|
| `bridge pack Unit`                                              | the empty type                        |
| `bridge pack Any`                                               | the erased top type                   |
| `bridge pack Self`                                              | the receiver's type in a signature    |
| `bridge pack Type`                                              | a type as a compile-time value        |
| `bridge pack Array<T, N>`                                       | storage supplied by each backend      |
| `bridge enum Target`                                            | the bridge targets themselves         |
| `bridge enum DecoTarget`                                        | what a decorator may be applied to    |
| `bridge enum TestMethod`                                        | `This` / `All` test aggregation       |
| `bridge enum LogLevel`                                          | `inline trace` levels                 |
| `bridge annot @Stable` / `Experimental` / `Since` / `Deprecated` | stability metadata the compiler reads |
| `bridge annot @EnforceNumFields`                                 | a checked field-count constraint      |
| `bridge annot @Derive`                                           | §4.1                                  |

None can be constructed directly, and none is auto-derived over: a bridge pack
has no fields the compiler owns, so field-wise reasoning would be a guess.

---

## 6. What is not specified

- ⬜ **No intrinsic registry.** The set is whatever the three backends happen to
  handle. Nothing enumerates it, nothing checks the backends agree, and adding
  one to the interpreter alone produces a program that runs interpreted and
  fails to link natively. This is the same shape as the backend-parity gate
- ⬜ **`__` is a convention, not a rule.** Nothing rejects a user-written
  `__alloc`, and what happens if one is declared is undefined
- ⬜ **Behaviour is not specified anywhere.** `substring`'s bounds, `split`'s
  treatment of an empty separator, `round`'s tie-breaking, `chr` on a value
  outside the code-point range - each is whatever the backend does, and the
  three do not obviously agree
- ⬜ **Failure is unmodelled.** An intrinsic cannot fail: `charAt` out of range
  and `chr` of an invalid value have no stated result
- ⬜ **The math surface is partial.** `LIBM_INTRINSICS` covers 25 functions,
  `std.math` declares fewer, and the Wasm software implementations cover fewer
  again. Which is the contract is unstated
- ⬜ **No conformance tests.** An intrinsic's three implementations are never
  compared against each other. The exception is the seven correctly rounded
  math functions: one routine, compared in `tests/runs/math`

---

## 7. Rules

1. An intrinsic is recognised by name, not resolved through a module. A
   function the program writes under that name, or declares in a foreign bridge
   (`BRIDGE_DIP.MD` §2.3), is the program's. A foreign bridge to a math function
   by its C name and signature is the one exception: it gets the routine of §2.2.
2. A declared intrinsic is a `bridge func` targeting `Compiler`, carrying a full
   signature and documentation.
3. An internal intrinsic is `__`-prefixed and never appears in source.
4. Prefer generation to an intrinsic. A deriver writes ordinary Azora, so every
   backend sees checked code and learns nothing new.
5. Every backend must implement every intrinsic it can be handed. One that
   cannot is a failure of that backend, not of the call.
6. A compile-time intrinsic must not survive CTCE.

---

## 8. Related

- `BRIDGE_DIP.MD` - the declaration form, targets, and the other three
- `CTCE_DIP.MD` - what compile-time evaluation does with §3.4
- `ANNOTATIONS_DIP.MD` - `@Derive` and decorator binding
- `ROADMAPs/VERSION_0_1_ROADMAP.MD` §6.1 - the backend-parity gate these fall
  under
