# Azora `bridge` - DIP Implementation Profile

> Status: **implemented**, except where marked. `bridge` is the one keyword that
> says *"someone outside Azora provides this"* - the compiler, a C library, or a
> WebAssembly host.

A declaration normally carries its own implementation. A `bridge` declaration
does not: it states a name, a signature and nothing else, and something outside
the language supplies the rest. That "something" is named by a **target**.

```azora
bridge .C {
    func sqrt(x: Double): Double
}
```

The declaration is a promise about a symbol. Azora type-checks every call
against it and then hands the call to whichever backend is being generated.

---

## 1. Two things wear the same keyword

`bridge` is used for two related but distinct jobs, and telling them apart is
the first thing to get right.

**A bridge block is FFI.** It declares extern functions and names the target
that provides them.

```azora
bridge .C {
    func @foreignName("azora_time_unix_nanoseconds")(): Long
}
```

**A bridge modifier is "the compiler already knows this".** It marks an ordinary
declaration as one the compiler provides rather than one the standard library
writes out.

```azora
bridge pack Unit
bridge spec Equal requires PartialEqual
bridge enum Target { Compiler, C, ObjectiveC, WebAssembly }
```

The two never mean the same thing. A block says *link to this*; a modifier says
*do not expect a body, I am built in*.

---

## 2. Targets

A target names who provides the implementation. It is a member of `Target`,
declared in `std/core.az`:

```azora
bridge enum Target {
    Compiler,
    C,
    ObjectiveC,
    WebAssembly
}
```

| target        | meaning                                           |
|---------------|---------------------------------------------------|
| `Compiler`    | the compiler itself supplies it, on every backend |
| `C`           | a C symbol, resolved by the native linker         |
| `ObjectiveC`  | an Objective-C entry point                        |
| `WebAssembly` | a host import, taken from the `env` module        |

### 2.1 Writing a target

Four spellings, all equivalent:

```azora
bridge { … }                        // no target named: Compiler
bridge .C { … }                     // the member, leading dot
bridge Target.C { … }               // qualified in full
bridge (.C, .WebAssembly) { … }     // provided by several backends
```

A parenthesized list means more than one backend supplies the symbol; the targets
are recorded comma-joined. Brackets (`bridge [.C, .WebAssembly]`), the earlier
spelling, are refused with a diagnostic naming the parenthesized form (owner's
decision, 2026-11-18). `std/time.az` uses exactly this, because the clock
comes from the C runtime natively and from the host in the browser.

A target may also be a compile-time constant already bound to a member, which
lets a build configuration choose one:

```azora
inline fin HOST = Target.WebAssembly
bridge HOST { func now(): Long }
```

A bare `bridge C { … }` is **rejected**. An unqualified identifier is only a
target if it was bound first - otherwise the diagnostic names all three ways to
write it:

```
'C' is not a bridge target at line 3 - write '.C' for the Target member,
'Target.C' in full, or bind it first with 'inline fin C = Target.<Variant>'
```

That strictness is deliberate. A mistyped target would otherwise become a
plausible-looking symbol that fails at link time instead of at the declaration.

### 2.2 The target list is duplicated on purpose

`Parser.bridgeTargetMembers` mirrors the `Target` enum, because a `bridge` is
parsed long before the standard library is available to consult. The two must be
kept in step by hand; the mirror carries a comment saying so.

- ⬜ Derive the parser's set from `std/core.az` instead of mirroring it, or add
  a test that fails when the two drift

### 2.3 A foreign name is the symbol, whatever it is

A function under any target but `Compiler` is the one that is linked or
imported, even when the compiler has a builtin of the same name:

```azora
bridge .C {
    func ord(s: String): Int      // calls C's `ord`, not the compiler's
}
```

The standard library's own uses of `ord` still reach the compiler's. The same
holds when a module the program imports declares the function, and when only its
symbol has the name (`func "ord" measured(s: String): Int`); there `ord` itself
is the standard one wherever the foreign one is not in scope. Text
passed to such a function is never taken to be only read: the callee may keep
it, so the caller does not free it after the call. The math functions are the
exception: one declared by its C name, with C's all-`Double` signature, is the
routine every backend runs (§5).

---

## 3. The block form

```azora
bridge .C {
    func name(params): Ret
    func @foreignName("foreign_symbol")(params): Ret
    fin @foreignName("API_VERSION"): String = "1.2.3"
}
```

Function entries are bodyless. `: Ret` may be omitted, in which case the return
type is `Unit`. A bridge may also publish initialized `fin`, `let`, and `var`
storage under an exact backend symbol.

### 3.1 Foreign names are ordinary metaprogramming

Backend symbol names are the backend's business and may not be legal Azora
identifiers. `std.core` therefore provides a normal declaration-position macro:

```azora
bridge (.C, .WebAssembly) {
    func @foreignName("clock_gettime")(): Long
    fin @foreignName("API_VERSION"): String = "1.2.3"
}
```

The macro expands to two adjacent declaration fragments: the exact backend
name followed by the local Azora name. The compiler supplies the declaration
target as the macro parameter. The standard macro selects `upperCamel` for
types and `lowerCamel` for functions and values:

```azora
// generated declaration form
func "clock_gettime" clockGettime(): Long
fin "API_VERSION" apiVersion: String = "1.2.3"
bridge pack "native_HTTP_client" NativeHttpClient
```

For a function, the bridge declares the exact extern and expansion writes an
ordinary forwarding function named `clockGettime`. For storage, Azora references
`apiVersion` while LLVM emits `@API_VERSION` and WebAssembly exports
`API_VERSION`.

The compiler does **not** recognize the name `foreignName`. It accepts any
visible declaration-position macro whose expansion contains exactly two String
fragments. The standard macro is defined in `std/core.az` as ordinary Azora
meta code:

```azora
macro @foreignName { target ->
    ($name: String) =>
        $name
        inline if target.isType {
            $name.upperCamel
        } else {
            $name.lowerCamel
        }
}
```

`target` is a macro parameter supplied when the macro decorates a declaration;
`target.isType` is true for packs, specs, enums, errors, and the other type
declaration categories. Declaration-position macros return the backend name
first and the local name second. This keeps ABI naming policy in the standard
library rather than hardcoding a special foreign-name facility into the
parser. Bridge `use as` syntax does not exist. The unrelated spec-member
`use as "template"` feature is unchanged.

### 3.2 The single-function shorthand

```azora
bridge func stringLength(value: String): Int
bridge .C func fabs(x: Double): Double
```

Exactly a one-entry block. A bare `bridge func` defaults to `Compiler`, which is
what most of the standard library's primitives are. Type parameters may be
written before or after the name and are accepted but not retained - an extern
is monomorphic.

---

## 4. The modifier form

`bridge` in front of a declaration marks it compiler-provided. What that changes
depends on the kind.

| form                   | effect                                                 |
|------------------------|--------------------------------------------------------|
| `bridge pack`          | no struct is emitted, and it **cannot be constructed** |
| `bridge func`          | bodyless; becomes an extern                            |
| `bridge impl`          | registers its members, emits no IR                     |
| `bridge spec`          | conformance does not require the members be written    |
| `bridge enum`          | accepted marker; otherwise an ordinary enum            |
| `bridge annot`         | accepted marker; otherwise an ordinary annotation      |
| `bridge typealias`     | accepted marker                                        |
| `bridge variant enum`  | accepted marker                                        |
| `bridge oper` / `prop` | a member the compiler supplies                         |

### 4.1 `bridge pack`

```azora
bridge pack Unit
bridge pack Any
bridge pack Array<T, N: Int> { fin data: T* }
```

The type exists for the type checker and has no runtime representation of its
own - the backend supplies the storage. Constructing one directly is an error:

```
compiler bridge pack 'Any' cannot be constructed directly
```

A bridge pack is also excluded from the derivations that read a type's fields:
`Clone`/`Copy` are not auto-derived for it, and neither is comparison. It has no
fields the compiler owns, so field-wise reasoning would be a guess.

### 4.2 `bridge spec`

```azora
bridge spec Equal requires PartialEqual
bridge spec Clone { func &.clone(): Self }
```

Implementing a bridge spec does not require writing its members - the compiler
supplies the default. `derive Clone for Point` is a complete implementation, and
`Point.clone()` resolves to the compiler's deep copy.

For a non-bridge spec the members are required, and their absence is reported at
the `impl`. The exception exists because a bridge spec's contract is with the
compiler, not with the author.

---

## 5. What each backend does with an extern

Every `bridge` signature lowers to one `IrTopLevel.Extern`. From there the three
backends diverge, and the divergence is the point: the same declaration is a
link-time symbol natively and a host import in the browser.

### 5.1 Interpreter

A table of built-in implementations, looked up by name and then by the name
without its scope - so `std__math__sqrt` finds `sqrt`. It covers
the C-math surface (`sin`, `sqrt`, `pow`, …) and the libm spellings (`fabs`,
`fmod`, `atan2`, `hypot`, …) so that a `bridge .C` naming the C function still
runs under the interpreter. The eighteen correctly rounded functions of
COMPILER_INTRINSIC_DIP §2.2 (`sin` to `hypot`, and `pow`) run the routine
every backend runs, not the C library. An extern with no entry is an error at
the call.

### 5.2 LLVM

- A math extern whose signature is all-`Double` and matches a libm name by arity
  becomes a `declare double @name(…)`, and the mangled Azora symbol is defined as
  a call to it. `sqrt` therefore needs no hand-written C shim. The eighteen
  correctly rounded functions are not declared: their calls go to
  `@rm.<name>`, defined in the module from the shared routine.
- The `Compiler` target's string primitives (`stringLength`, `charAt`,
  `substring`, …) are emitted as runtime helpers, so their `declare` is skipped.
- Everything else becomes a plain `declare`, left to the linker.

### 5.3 WebAssembly

- A float operation Wasm has natively is emitted directly.
- The eighteen correctly rounded functions are the shared routine, as
  `$rm.<name>`, with its tables in a data segment below the heap.
- Everything else becomes `(import "env" "name" …)`, which the host must supply.

That last line is the contract the browser embedder has to meet.

- ✅ The compiler emits it (2026-11-08): `WasmHost` generates, with each
  module, the JavaScript host that supplies its imports - printing
  implemented, every other import taken from the embedder by name, a missing
  one failing with its name (TARGETS_DIP §4).

---

## 6. What is not specified

The blocking items for `0.1`. Each is a promise the language currently makes
without saying what it means.

- ⬜ **The C ABI mapping is unwritten.** Which Azora type corresponds to which C
  type, what `String` is across the boundary, whether a `pack` may be passed by
  value, and what the alignment and padding rules are
- ✅ **A `String` a bridge returns is copied** (decision D-5, 2026-11-07). At
  the call, the foreign bytes are copied into a `String` Azora owns; the
  foreign memory stays the foreign side's to free. So
  `fin t = bufferText(b); closeBuffer(b); println(t)` prints what the buffer
  held. An Azora `String` is never null: a NULL result stops the program
  natively (`panic: the bridge 'name' returned a null String`) and traps on
  WebAssembly. Implemented on LLVM (every externally linked call, and the
  compiler's own `envVar`, which read `getenv`'s memory) and on WebAssembly
  (every host import); the interpreter has no foreign calls
  (`FoundationAbiExecTest`, `ForeignStringWasmExecTest`). A `String` a C
  callback *receives* is still the caller's memory.
- ✅ **A `String` given to a bridge is lent for the call** (2026-12-24). The
  bytes are the program's and may be freed as soon as the call returns, so C
  code that keeps the text copies it (`strdup`). The same holds for its address
  given as a number (`send(text as Long)`), and for a host function on
  WebAssembly. `tests/runs/foreign`, `tests/runs/texts-addresses`.
- ✅ **A `String` C gives an exported function is copied** (2026-12-24): the
  function owns its parameter for as long as it wants, and the host may free
  or reuse its own at once. `tests/runs/texts-exported`.
- ⬜ **A `String` an exported function returns has no owner.** The host is given
  a pointer it may read but has no way to free, so each one leaks
- ⬜ **Ownership across the boundary is otherwise undefined.** Who frees a
  pointer the callee returns, whether a borrow may be handed out, and what
  happens to a value taken by a foreign function
- ⬜ **Callbacks are not addressed.** Passing an Azora function to C requires a
  calling convention and a lifetime for the closure environment
- ⬜ **No safety story.** A `bridge` call is not `unsafe`, so a program can enter
  arbitrary foreign code without saying so. Decide whether extern calls require
  `unsafe`, and whether a target may declare itself safe
- ⬜ **Failure is unmodelled.** An extern cannot fail: there is no `?!` on a
  bridge signature and no mapping from `errno` or a host exception
- ⬜ **`ObjectiveC` has no backend.** It is a valid target that nothing consumes
- ⬜ **Variadic externs** (`printf`) are not supported and not rejected with a
  diagnostic that says so
- ⬜ **Struct layout is not guaranteed.** `bridge pack` has no `repr` control, so
  a type shared with C has no stated layout
- ✅ `azora bindgen` derives a native bridge and checks C record layouts (§6.1).

### 6.1 Generating native bindings

```sh
azora bindgen include/points.h -I include -DWITH_NAME -o points.az \
    --module points --strip-prefix point_ --rename names.txt
azora compile llvm main.az -o main.ll
clang -I include -DWITH_NAME main.ll points.bindgen.c -lpoints -o main
```

The command uses the host Clang (`AZORA_CLANG` or `clang` on PATH) and its
C11 preprocessor. Use the same include paths and definitions when compiling
the companion. With no `-o` the module goes to stdout. The C file is generated
when there are layout checks or adapters. `--shim path.c` selects its path and
is required for adapters when generating the module on stdout. The generator
checks the C source with Clang before writing the outputs.

The header stem supplies the default module. Only the header's own declarations
are roots. `--only adler32,Z_OK` restricts the selection to those C names plus
types they use. Included declarations supply type information. The generator
strips the requested prefix from public names, joins underscore-separated
words in camel case, and appends `Value` to keywords. An override file contains
one mapping per line, for example `point_add=sum` or `Point.y=height`.
A parameter uses the same convention as a field. Names must remain distinct.
The module carries the original C symbols and signatures. No absolute input
path, Clang node ID or timestamp goes into the generated files.

| C spelling | Native Azora representation |
|---|---|
| `int8_t`, `int16_t`, `int32_t`, `int64_t` | `Byte`, `Short`, `Int`, `Long` |
| `uint8_t`, `uint16_t`, `uint32_t`, `uint64_t` | `UByte`, `UShort`, `UInt`, `ULong` |
| `short`, `int`, `long`, `long long` | host-width signed integers, unsigned equivalents for `unsigned` |
| `size_t`, `uintptr_t` | `USize` |
| `ptrdiff_t`, `intptr_t` | `ISize` |
| `float`, `double`, `_Bool`, `void` | `Float`, `Double`, `Bool`, `Unit` |
| `const char *` input | `String` for NUL-terminated text |
| `char *` and returned character pointers | pointer to a byte with the host's character signedness |
| `uint8_t *`, `const uint8_t *` | `UByte^` |
| `void *`, complete record addresses | `Byte^` |
| forward-declared `struct Handle *` | `Handle^` with an opaque byte alias |
| `T a[]` parameter | the pointer Clang adjusts it to |
| 32-bit enum | `Int` alias and one `fin` per enumerator, retaining explicit numeric values |
| function pointer input | a fixed-signature callback, given a direct noncapturing lambda |
| scalar typedef | `typealias` |
| struct or union value | `pack` or `unsafe union` and a C adapter |

Pointer constness remains in the C signature. Azora has no general const-qualified
raw pointer. A caller must respect C's lifetime and mutation rules. Addresses
inside records occupy `USize` slots and carry no ownership. Use raw byte pointers
for binary data, including buffers with embedded zeroes.

For a by-value parameter, pass a slot holding a pack, such as
`fin p = alloc^ Point(1, 2)`. For a by-value result, pass a final destination
slot initialized the same way, then read `destination.*`. The C adapter copies
values across that boundary using the compiler's own calling convention.
Release slots with `purge`. The generator calculates offsets, sizes and
alignments from the Azora scalar layout and emits C static assertions for each
field and aggregate. Packed or specially aligned layouts that disagree fail
generation. A pointer to a C record addresses the record bytes directly and
has a different representation from a slot holding a pack.

Object-like macros become `fin` for signed-64-bit-range integer literals
(decimal, hexadecimal or octal, optionally parenthesized) and simple string
literals without escapes or interpolation. Empty defines, expressions,
function-like macros and aliases are skipped. Bitfields, anonymous members,
inline aggregate fields, variadics, `va_list` and unsupported callback signatures
are diagnosed at the declaration. Select a supported subset with `--only`.

`tools/test-bindgen.sh` checks the mapping table, regeneration, diagnostics,
the C layout checks, a round trip through structs, unions and a callback, and
an actual system zlib call linked with `-lz`.

---

## 7. Rules

1. A bridge target is a `Target` member, written `.X`, `Target.X`, or a
   constant bound to one. A bare identifier is not a target.
2. A bridge signature is bodyless. Its return type defaults to `Unit`.
3. A declaration-position name macro must expand to one two-string
   `[backendName: localName]` mapping. No local-name policy is inferred by the
   bridge parser.
4. `bridge` on a declaration means the compiler provides it: no body, no struct,
   no required spec members, and no field-wise derivation.
5. A `bridge pack` cannot be constructed.
6. An extern is monomorphic. Type parameters parse and are discarded.
7. Bridge storage keeps its exact symbol in LLVM and is exported under that
   exact name in WebAssembly.
8. Every extern reaches every backend. A backend that cannot provide one is a
   failure at that backend, not at the declaration.

---

## 8. Related

- `COMPILER_INTRINSIC_DIP.MD` - the `Compiler` target's other half: what the
  compiler provides and under what names (currently empty)
- `TYPE_DIP.MD` - the type spellings a bridge signature may use
- `ROADMAPs/VERSION_0_1_ROADMAP.MD` §3.8 - FFI's release blockers, and the
  binding generator
