# Azora Language

A statically-typed, multi-target programming language with an IR-based compiler
pipeline, an ownership model with no garbage collector, and compile-time
execution.

> **Status: pre-release (`0.1.0-dev`).** The language is usable and heavily tested,
> but nothing here is stable yet: syntax still changes between versions, the
> standard library's APIs are not settled, and two of the three backends have
> gaps. See [the measured foundation repair inventory](ROADMAPs/FOUNDATION_REPAIR_2026_10_04.md)
> for current evidence and the remaining Engine/Studio readiness gates.

## Quick Start

The compiler is written in C++20 with the standard library and OS APIs only.
It builds with `clang++` and `make` from the Xcode command-line tools
(`xcode-select --install`) and is developed and tested on macOS.

```bash
# Build (build/release/azora; ./build.sh debug or asan for the other builds)
./build.sh

# Run a program
build/release/azora run hello.az

# Type-check
build/release/azora check hello.az

# Emit code for a target
build/release/azora compile llvm hello.az

# REPL
build/release/azora repl

# Install `azora` into ~/.azoralang and link it into /usr/local/bin
./install.sh
```

## Azora GPU

Annotate an Azora module with `@Execution("GPU")` for vertex, fragment, and compute shaders. The CLI includes the
GPU compiler and bundles the `gpustdlib` modules from this repository.

```bash
azora check examples/gpu/compute.az
azora compile spv examples/gpu/compute.az --profile vulkan1.4 -o adjust.spv
azora compile metallib examples/gpu/triangle.az --entry triangleVertex -o triangle.metallib
azora compile dxil examples/gpu/triangle.az --entry triangleFragment --profile 6.6 -o triangle.dxil
```

Use `--entry` to build a specific function. By default Metal produces one library
with all entry points, while Vulkan and DirectX produce a module per entry point.
For multiple Vulkan or DirectX modules, pass an output directory to `-o`.
`--emit-source` prints the generated shader source to standard output.

| Output | Tool on PATH | Profile |
| --- | --- | --- |
| `.spv` | Khronos `glslangValidator` | Vulkan environment, defaults to `vulkan1.2` |
| `.metallib` | `xcrun` with the Xcode Metal Toolchain | Apple SDK, defaults to `macosx`. Use `--metal-standard` to select an MSL version. |
| `.dxil` | Microsoft `dxc` | Shader Model, defaults to `6.0` |

Set `AZORA_GLSLANG`, `AZORA_XCRUN`, or `AZORA_DXC` to select a specific
executable. The GPU compiler lowers to GLSL, MSL, and HLSL and delegates final
binary generation to the corresponding toolchain. Direct DXIL emission from
the roadmap remains future work.

The first GPU subset supports `Bool`, `Int`, `UInt`, `Float`, and two- to
four-component numeric vectors such as `Float3` and `UInt3`. It includes
`func`, `pack`, inherent `impl`, `enum`, payload-carrying `variant enum`,
`var`, `fin`, `if`, `when` statements and `return when`, `while`, and
ascending integer-range `for` loops. Match payloads with patterns such as
`.Multiply(factor)`. Metaprogramming, generics, coroutines, and the CPU
standard library are outside the GPU subset. Import `gpustdlib.math` or
`gpustdlib.color` for shared math and color routines.

- Use `@Vertex`, `@Fragment`, or `@Compute(x, y, z)` above an entry function.
  An interface annotation in a parameter goes before its type, as in
  `id: @GlobalInvocationId UInt3`.
- Annotate numeric vertex attributes and varyings with `@Location(n)`.
  Vertex entry points may return a `Float4` position or a pack with a
  `@Position` field and explicit varying locations. Fragment entry points may
  return a `Float4` at color location zero or a pack with explicit color locations.
- For compute, use `@ReadOnlyStorage(n)` or `@Storage(n)` on a parameter
  typed with the buffer's element type (`Float`, `Int`, or `UInt`). Index
  the parameter to access an element. The host supplies valid bounds and
  binds buffers at Metal index `n`, Vulkan set zero and binding `n`, or
  DirectX register `tN`/`uN` in space zero.
- Use the Azora entry name when loading a Metal or Vulkan shader. On Metal,
  pass the declared workgroup dimensions to the dispatch call. Check the
  target device's limits before dispatching.

See [the compute shader](examples/gpu/compute.az) and
[the vertex and fragment shaders](examples/gpu/triangle.az) for complete
examples.

## Hello World

```azora
import std.io

func main() {
    println("Hello, Azora!")
}
```

The standard library is import-gated: a file sees a module's names only after
importing it, and only the items actually referenced are injected. A program
that never touches the stdlib compiles as if it did not exist.

## Architecture

```
Source -> Lexer -> Parser -> AST Validator
                     |
                Stdlib Injection (only the modules you import, transitively)
                     |
                Symbol Collection -> Type Resolution <-> CTCE -> Alloc/Drop -> Effects
                     |
                Derivers (comparison, display, cast, serialization)
                     |
                IR Generator -> IR Optimizer
                     |
        +------------+------------+
        |            |            |
      Wasm         LLVM      Interpreter      (+ IR / AST dump)
```

The IR is target-agnostic. One `Compiler::compile` (`src/driver/compiler.cpp`)
lowers the optimized IR to every active backend in a single pass. A target is
one more backend under `src/backend/`.

---

# Language

Ground truth for this section is the compiler: 93 reserved keywords, listed in
`reservedKeywords()` in `src/frontend/lexer.cpp`.

## Types

- **Primitives**: `Int` `UInt` `Long` `ULong` `Byte` `UByte` `Short` `UShort`
  `Cent` `UCent` `Float` `Double` `Quad` `Bool` `Char` `String` `Unit`
- **Numeric literals** carry an optional suffix: `3L` `7u` `1.5f` `9D` `2c`
- **Compound**: `Array<T, N>`, `List<T>` / `Set<T>` / `Map<K, V>` and their
  mutable forms, `Tuple<A, B>`, function types `(A) -> B`. Types are always
  written with generics: there is no invented type syntax to learn, and a
  type's spelling does not depend on what a file imports
- **User-defined**: `pack` (a struct), `enum`, `variant enum`, `error` sets,
  `variant error`, `unsafe union`, `typealias`
- **Nullable** `T?` with `null`, `??` (coalesce), `?.` (safe access)
- **Failable** `T ?! E`, a `T` or an error from the set `E`
- **Pointer** `T*`, with `alloc` and `*ptr`
- Integer and float promotion: `2 + 1.5` is `3.5`

```azora
pack Point {
    var x: Int
    var y: Int
}

enum Direction {
    Up
    Down
}

variant enum Shape {
    Circle(Int)
    Rect(Int, Int)
}
```

## Repeated initialization

The expected type supplies the collection. Use `.[count]` for zero-initialized
slots and `.[value; count]` for a fill value. A comma separates constructor
arguments. The count expression runs once.

```azora
import std.container.list

pack Entry {
    var name: String
    var active: Bool
    var rank: Int
}

func main() {
    fin count = 4
    fin zeros: List<Int> = .[count]
    fin fives: List<Int> = .[5; count]
    fin entries: Array<Entry> = .["a", true, 3; 9]
}
```

A pack can declare `ctor .[count]` or `ctor .[fill: T; count]`. Such constructors
receive an implicit positive `count: Int`. Use `alloc^ .[count]` for a mutable
buffer. Ordinary construction still uses `.(args)`.

## Bindings

Two axes: whether the **name** can be rebound, and whether the **value** can be
written.

| | value mutable | value frozen |
|---|---|---|
| **name rebindable** | `var` | `val` |
| **name fixed** | `let` | `fin` |

```azora
var count = 0          // rebindable, mutable
fin limit: Int = 10    // fixed, frozen
```

`threadlocal var` and `threadlocal fin` give per-thread storage.

### Releasing values

`purge` releases one value or a list of values in order:

```azora
purge buffer
purge (keys, values, hashes)
```

## Functions

```azora
func add(a: Int, b: Int = 0): Int {
    return a + b
}

func<T> identity(value: T): T { return value }
```

- Default parameters, named arguments (`add(b: 2, a: 1)`)
- Generics with call-site inference
- Variadic generics `...T`, variadic parameters, and the spread `f(arr...)`
- `inline func` for call-site substitution
- Trailing lambdas and implicit `it` in single-parameter lambdas
- Infix calls are declared as macros, not as a function form: `macro $a @to $b`
- Contracts: `in { }` preconditions, `out { }` postconditions with `it`,
  `scope { }` bodies

### Receivers and borrows

A method declares its receiver before the member name, and a borrow is written with a
sigil rather than a keyword:

- `&` shared, read-only
- `!` exclusive, the callee may write through it

```azora
impl Point {
    prop &.magnitude: Int = self.x * self.x + self.y * self.y
    func !.moveBy(dx: Int) { self.x = self.x + dx }
}
```

## Control flow

- `if` / `else if` / `else`
- `while`, `loop { }`, `loop { } while cond` (do-while)
- `loop <iterable> { }`, which drives the iterable's `reset` and `hasNext`
- `for x in a..b`, `for x in a..<b`, `for x in array`
- `for x in a..b by N` (step), `for x in a>..b` (descending, exclusive start)
- `for` / `while` / `loop` with an `else` that runs unless `break` fired
- Labeled loops: `lbl: for …`, `break:lbl`, `continue:lbl`
- `when expr { pattern then value, pattern { }, else value }`, exhaustive over enums and variants,
  with payload destructuring

## Types with behaviour

- `impl Type { }` adds members; `impl Spec for Type { }` implements a spec
- Receiver-free members inside `impl Type { }` and `impl Spec for Type { }` declare statics, reached as
  `Type::member`
- `spec` declares a capability: `func`, `prop` and `oper` requirements. A spec
  may `require` another - `spec Copy requires Clone` - which states what an
  implementer must already have, not what the spec grants
- A receiver-less `func` in a spec is a **static** requirement
- `prop` computed properties, `ctor` secondary constructors, `dtor` destructors
- Dynamic dispatch on a spec-typed value: the value is a fat pointer carrying
  a type id and the data, and the call goes through the spec's dispatch table.
  There is no keyword for it - using a spec as a type is what selects it
- `scope Name { }` namespaces, members reached as `Name::member`

```azora
spec Greet {
    func &.greet(): String
}

impl Greet for Point {
    func &.greet(): String { return "a point" }
}
```

## Operators

Every comparison operator is a member of the spec that governs it, and a type
states its comparison **once**.

- Arithmetic `+ - * / %`, bitwise `& | ^ ~ << >> >>>`, logical `&& || !`
- Assignment `= += -= *= /= %=`, `++`, `--`
- Comparison `== != < <= > >=` and the three-way `<=>`
- Null-conditional `??` `?.` and compound forms `?+= ?-= ?*= ?/= ?%= ?++ ?--`
- Casts `as` `as?` `as*`; type tests `is`, `is!`
- Ranges `a..b` (inclusive), `a..<b` (exclusive), `>..` (descending, exclusive start)

### Overloading

An operator is declared with `oper`, and the specs that own them are in
`std.traits`:

Every operator writes its operand parentheses. Unary operators and other
zero-operand declarations use `()`, for example `oper- &.(): Self`; the
parenthesis-free `oper- &.: Self` form is invalid.

```azora
import std.traits

pack Version {
    var major: Int
    var minor: Int
}

derive Equal for Version         // Order requires Equal

impl Order for Version {
    oper<=> &.(rhs: Self&): Compare = when {
        self.major < rhs.major then .Less
        self.major > rhs.major then .Greater
        self.minor < rhs.minor then .Less
        self.minor > rhs.minor then .Greater
        else .Equal
    }
}
```

A spec may require another, and `Order requires Equal`: a type that orders must
also say what equal means. Write the return type - omitting it is currently
accepted and then fails at runtime (roadmap §1.1).

That one member gives `<`, `<=`, `>` and `>=`: they are rewritten to a single
`<=>` call, never six separate members that could disagree. `!=` is likewise
rewritten from `==`.

The spec you implement decides the result type, so it cannot be got wrong:
`Order` fixes `Compare`, `PartialOrder` fixes `PartialCompare` - which has a
fourth case, `Unordered`, so `NaN` makes all four relational operators false.

Derivation is explicit and separate from manual implementation:

```azora
derive (Equal, Order) for Point  // ==, !=, hash, <=>, <, <=, >, >=
```

`==` on a pack that never said what equal means is a **compile error**, not a
silent structural or address comparison.

**Operator families** group the operators that differ only in which symbol they
spell, and a type implements the part it wants:

| spec | operators |
|---|---|
| `Arithmetic` | `+ - * / %` and their `=` forms |
| `Bitwise` | `& \| ^ << >> >>>` and their `=` forms, `~` |
| `UnaryNeg` / `UnaryPlus` / `LogicNeg` | unary `-` / unary `+` / unary `!` |
| `Index` | `[]` `[]=` `[:]` |
| `Deref` / `DerefMut` | `.*` / `.^` |
| `PartialEqual` / `Equal` | `==` |
| `PartialOrder` / `Order` | `<=>` |
| `Hash` | `hash` |
| `Display` | string interpolation |
| `Cast` / `CheckedCast` / `BitCast` | `as` / `as?` / `as*` |

```azora
impl Arithmetic for Matrix {
    oper+= !.(rhs: Self&) {
        for i in 0..<self.data.length { self.data[i] += rhs.data[i] }
    }
}
```

An operator is written in the implementation of its spec and nowhere else, so
`where T: Arithmetic` says exactly what a generic function may write. A type may
implement one spec for several operands (`impl Arithmetic<Float> for Matrix`),
and a `typealias` lists specs as one bound: `where T: FullCast<Int>`.

`m + n` is then built from `+=` and a clone; `m % n` is an error naming the
member, not a `%` nobody meant.

## Conversion

Five spellings, and the distinction between them is the point: a **cast** is
about representation and never allocates; a **conversion** is about meaning and
may.

| spelling | kind |
|---|---|
| `value as T` | cast, total |
| `value as? T` | cast, checked at runtime, `T?` |
| `value as* T` | cast, bit reinterpretation |
| `value.into<T>` | conversion, may allocate or consume |
| `T::from(v)` | conversion, constructs a `T` |

## Display

A type says how it prints by implementing `Display`, which writes into a
`Formatter` rather than returning a `String` - so a composite renders its parts
into one buffer.

```azora
import std.format

impl Display for Point {
    func &.display(formatter: Formatter!) {
        formatter.write("(")
        formatter.write("${self.x}")
        formatter.write(")")
    }
}
```

`"${value}"` calls `Display` and nothing else. A pack that has not said how it
prints is a compile error, not a leak of its field layout into output.

## Memory and ownership

No garbage collector. Ownership is tracked and checked.

- `alloc <expr>` heap-allocates, yielding `T*`; `*ptr` reads, `*ptr = v` writes
- `purge <expr>` releases
- Pointer arithmetic: `ptr + n`, `ptr - n`, `ptr1 - ptr2`, `ptr1 == ptr2`
- `take <expr>` transfers ownership; `lend` hands a borrow the callee returns
- `expr.clone()` produces an independent deep copy; a `pack` gets it
  field-wise, and the built-in aggregates always have it
- `defer { }` runs at exit, LIFO, through returns and throws
- `unsafe { }` is an opt-in block

## Error handling

- `throw value`, `try { } catch { e -> }`, `expr catch fallback`
- `rescue { }` catches and suppresses
- `error ErrSet { A, B }` declares an error set; `T ?! ErrSet` is a failable
  return, and membership is enforced
- `error defer { }` runs only on an error exit
- a function fails with `return`: `return .Variant`, `return ErrSet.Variant(payload)`,
  or a branch of a failable expression body,
  `func check(i: Int): Int ?! Fault = if i < 0 then .Negative else i`;
  `error ErrSet.Variant` is not a statement

## Metaprogramming

Compile-time execution runs to a fixed point with type resolution, before code
generation.

**Bindings**: `inline fin`, `inline let`, `inline var`, `inline val`, and
`inline name = expr` to re-assign one.

**Blocks**: `inline { }`, `inline scope { }`, and `inline scope { }` at top
level. `deepinline { }`, `deepinline scope { }` and `deepinline prop` evaluate
through nested declarations. `noinline` escapes back to runtime.

**Branching and iteration**: `inline if` / `else if` / `else`, and `inline for`,
which unrolls. There is no `inline while`, `inline loop` or `inline when`.

`inline for` works at statement level, at top level, where each iteration
generates a declaration:

```azora
inline for Ty in (A, B) {
    derive Equal for Ty
}
```

and **inside an `impl` body**, where each iteration generates a member and
`$name` splices the loop variable into it:

```azora
impl Vec3 {
    inline for axis in ["x", "y", "z"] {
        prop &.double$axis: Double = self.$axis * 2.0
    }
}
```

It iterates a compile-time type list (`[A, B]`), a value list (`[…]`), or
several lists in parallel, and `with index` binds the position.

**Diagnostics**: `inline assert`, `inline trace`, `inline panic`.

**Splicing**: `inline "…"` splices a string as source, including into a
signature fragment. Names splice too: `oper$op` builds an operator name from a
loop variable.

**Macros** come in two kinds, and the `@` always leads on both the declaration
and the call. A prefix macro takes arms:

```azora
macro @batch {
    []            => []
    [...$items]   => Array(...$items)
}

fin values = @batch[1, 2, 3]
fin empty: Array<Int> = @batch[]
```

`batch` above is a user-defined macro. The standard `arr`, `vec`, `map` and `set`
macros are removed. Ordinary collection construction uses bracket literals:

```azora
fin values = [1, 2, 3]             // defaults to Array<Int>
fin small: Array<Byte> = [1, 2, 3] // context determines element representation
fin empty: Array<Int> = []
```

Sequence literals also supply the syntax for contextual lists and sets; keyed
literals use `[key: value]`, with `[:]` for an empty map. Construction through
list/set/map factories is still implementation work; see the ecosystem progress
log for supported contexts and targets.

An infix macro puts its holes around the name, so the declaration reads like
the call it enables:

```azora
macro $a @to $b => mapEntry($a, $b)

"key" @to 42         // mapEntry("key", 42)
```

Dropping the `=>` registers the name without a rewrite, so `a @op b` calls the
free function `op(a, b)`.

A name may end in one of `! ? & * ^`, and the sigil is part of it: `@inspect` and
`@inspect!` are two macros. Any word works as a name, including keywords - `@with`,
`@to`, `@in` - because the leading `@` has already said a name follows. A
specific container implementation is reached by naming it, `hashSetOf(…)`
or `treeMapOf(…)`, and a type is always written with generics rather than
invented syntax: `List<T>`, `MutableList<T>`, `Array<T, N>`.

**Compile-time type lists** ship with the standard library: `Numbers`,
`Integers`, `FloatingPoints`, `SignedIntegers`, `UnsignedIntegers`.

**Reflection**: handles, and `inline for … in reflect<*>.withDeco<D>` to
iterate every type carrying a decorator.

Constant folding, constant propagation and dead-code elimination run on the IR.

## Concurrency

- `async func` and `await`; `async { }` and `async func { }` spawn a task
- A discarded handle still runs - the program waits for it before exiting
- `delay <ms>` suspends a task
- `channel()` with `send` / `receive` / `close`
- Streams are **library types**, not language constructs: `Sequence<T>` is the
  synchronous series and `Flow<T>` the asynchronous one, so a producer is an
  ordinary `func` whose return type says which it is

> Threads, `Mutex` and `Atomic` **do not exist yet**. `std/parallelism` names
> them but does not define them. See the roadmap.

## Reactivity

- `react func` and `react async func`
- `remember` / `retain` / `preserve` lifetimes on a `var`/`val`/`let`/`fin` binding
- `effect { }` with automatic dependency tracking, `effect x { }` explicit,
  `effect defer { }` cleanup

## Dependency injection

- `solo pack Name { }` a type there is one of
- `graph Graph { solo|factory|scope Type(args) [binds Spec] }` a dependency graph;
  the first word is the provider's lifetime
- `graph Graph includes [A, B]` composes graphs
- `inject Type` resolves where evaluated; `lazy fin value = inject Type`
  defers the entire initializer to first read

## Declaration lists

Parentheses collect related specs or declaration targets:

```azora
pack Text derives (Copy, Clone, PartialEqual, Equal, Hash)
derive (Equal, Order) for (Point, Size)
impl (First, Second) for Account::name {}
```

A pack has at most one `derives` clause. Use a bare spec for one, such as
`pack Point derives Equal`, and parentheses for several, such as
`pack Text derives (Copy, Clone, Equal, Hash)`.

Import selectors use braces: `import std.traits::{Copy, Clone}`. Array literals
and indexing use brackets: `[1, 2, 3]`, `values[i]`.

## Decorators

- `annot @Name { fields }` declares an annotation, optionally `binds` it to a spec
- `@Name`, `@Name(args)`, `@(First, Second(args))`, `@target:Name`
- Parenthesized decorator and target lists apply each decorator to each target;
  a field wildcard selects every field declared by the pack
- Serialization decorators generate value-tree and AZON methods at
  compile time

## Modules and visibility

```azora
module std.math
import std.container.array
exposed import std.traits.core   // re-exported to importers
```

- Public by default. A single leading underscore makes a declaration private
  where that declaration supports privacy.
- User symbols cannot start with `__`, and `_` is not allowed after the first
  character.
- `confined` narrows a declaration or module to its package.
- `exposed` marks a module or import as auto-imported.
- `scope` groups members under a `::` namespace.
- `scope Name { }` groups members under a `::` namespace; the same scope may
  be reopened and the contributions merge.

## FFI

`bridge <target> { func sigs }` declares extern functions for the active
backend. The interpreter resolves common C math intrinsics directly.

---

# Standard library

48 modules under `std/`, one per file, grouped as: `math` `string` `char`
`container` `algorithm` `functional` `memory` `convert` `io` `time` `random`
`reactive` `reflection` `serializer` `concurrency` `parallelism` `allocator`
`traits` `format` `primitive` `result` `error` `config` `core`.

Highlights:

- Containers are a spec plus its implementations, not one concrete type:
  `List` `Map` `Set` are the specs, `ArrayList` `HashMap` `HashSet` the
  defaults, with `LinkedHashMap` / `LinkedHashSet` and `TreeMap` / `TreeSet`
  alongside them. `Deque` `Queue` `Stack` `Array` are packs
- Smart pointers: `Unique` `Shared` `Weak` `SyncShared`
- Capabilities: `Clone` `Copy` `Equal` `Order` `Hash` `Display` `Into` `From`
  `Cast`
- Algorithms: sort, search, min/max, folds
- Serialization: a `SerialValue` tree plus **AZON**, the one built-in text
  format. Any other is written outside `std` by implementing `Serializer<T>`

> The standard library is **not stable**. APIs will change before `0.1` and
> coverage is uneven. `std.io` is minimal, and `std.filesystem`, `std.os`,
> `std.testing` and number formatting do not exist yet.

---

# Backends

| Target | Output | Status |
|---|---|---|
| **Interpreter** | in-memory execution | Complete. Drives tests, the REPL and the playground |
| **LLVM** | `.ll` text, runnable under `lli` | Partial. Placeholders remain for closures, `defer`, compound types and pointers |
| **WebAssembly** | WAT, linear memory and host imports | Partial. `ForEach`, variant literals and `delay` degrade rather than compile |

`azora compile <wasm\|wat\|llvm\|ll\|ir\|ast> <file.az>`

Backend parity is a release gate for `0.1`: a construct a backend cannot
express should be a compile error for that target, not silently different
output.

---

# Tooling

- **CLI** commands include `azora run`, `check`, `compile`, `fmt`, `doc`, `test`,
  `repl`, `version` and `help`. Use `azora test --list` to discover tests,
  `--filter <name>` to select them and `--azon` for machine-readable results.
- **Projects and packages** support `azora new`, `fetch`, `build`, `run`, `test`, `add` (a
  local path or a git repository) and `remove`, over `azora.azon`,
  `package.azon` and `workspace.azon`.
- **Editors**: `azora analyze`, `hover`, `definition` and `complete` answer
  one JSON line each (protocol 1). `azls/` holds a language server written in
  Azora, built to WebAssembly by `azls/build-wasm.sh`; a native `azora lsp`
  is not written yet.
- **Debugger**: debug builds (`--debug`) mark statements for stepping and
  breakpoints (`src/frontend/debug_instrumenter.cpp`).

## Hot reload

Start a watch session in a terminal or as a long-running editor task. Pick
one command, then change the multiplier in `score` in the
[example](examples/hot-reload/main.az) and save. The score changes on the
next call while the turn counter keeps increasing.

```sh
azora run --watch --llvm examples/hot-reload/main.az
azora run --watch --wasm examples/hot-reload/main.az
azora run --watch --wasm --browser examples/hot-reload/main.az
azora run --watch examples/hot-reload/main.az
```

All watch modes accept projects, for example
`azora run --watch --llvm --project my-game -- player1`. Options after
`--` go to the program. The watcher writes diagnostics and reload events
to stderr. Ctrl+C ends the session.

| Mode | How calls reach new code |
|---|---|
| `--llvm` or `--native` | Clang builds the native executable and each replacement library. The loader publishes a complete table with one atomic store. Existing code, global storage and thread-local storage stay in the process. Set `AZORA_CLANG` to choose Clang. |
| `--wasm` | Node.js runs WebAssembly. A new module imports the live memory, global cells and function table. The host installs it synchronously at a call, entry loop or delay. Set `AZORA_NODE` to choose Node.js. |
| `--wasm --browser` | Open the printed localhost URL. The browser runs WebAssembly in a dedicated worker and applies new code without refreshing the page. Node serves the generated modules. |
| No backend flag | The interpreter switches the function bodies used by new calls across its running tasks. |

A compatible edit changes a function or method body. Calls in progress
finish their original bodies. Closures already created keep their code and
captures. Their calls to named functions use the current version. Globals
initialize once. Existing `remember`, `retain` and `preserve` cells keep
their values even when their initializer changes.

- A syntax, type, code generation or link error leaves the previous program
  running. Save again to retry. The selected backend must support the
  program. There is no automatic switch to the interpreter.
- Changing `main`, a signature, a spec, a type layout, a global declaration,
  a reactive slot or a compiled calling convention can require a restart.
  The watcher reports the reason. A restart resets all three reactive
  stores. Durable `preserve` storage requires a host adapter.
- The interpreter cancels tasks and waits for deferred cleanup. Compiled
  programs can return normally at a top-level loop in a Unit-returning
  `main`. After a one-second grace period the watcher terminates a stuck
  process. Avoid relying on deferred cleanup for durable writes.
- If the previous program finished, the next successful build starts it again.

Keep the loop in `main` and put editable work in named functions. Ordinary
calls stay dynamic even with constant arguments. Explicit compile-time
evaluation and inlining still apply. The watcher checks the lowered program
and the generated storage layout before publishing a change.

Watch mode is for development. Native images remain loaded while old code
or data may still be referenced. Wasm reserves space below the heap for
new constants and appends slots for new closures. Exhausting the constant
space triggers a restart. Regular builds omit the watch machinery.

The watcher follows the entry and sibling Azora sources, or the project's
sources and resolved packages. Native dependencies require `--llvm`.
Restart the command after changing native sources, manifests, dependency
resolution or build options. Project runs without `--watch` still use the
native toolchain.

### Browser sessions

Use Node.js 22 or later and a current browser with cross-origin isolation,
WebAssembly and shared memory. The server binds to loopback on a free port
and prints a private URL. Each tab runs its own instance. A new tab starts
with fresh state and the latest successful code. Existing tabs keep their
memory and active calls. Errors appear in the terminal. An incompatible
build replaces the worker in the same page. Treat the URL as private,
especially when passing arguments to the program.

### Native development targets

Use `azora run --watch --llvm --target=<triple> examples/hot-reload/main.az`.
Without a triple, the CLI builds for its macOS or Linux host. The watch
driver uses Clang and POSIX process APIs. Cross-target launchers reserve
standard input for the update channel. Normal host runs retain stdin.

| Target | Development setup |
|---|---|
| `arm64-apple-macosx`, `x86_64-apple-macosx` | macOS with Clang. Intel programs on Apple silicon require Rosetta. |
| `x86_64-unknown-linux-gnu`, `aarch64-unknown-linux-gnu` | Linux with Clang, matching sysroot and architecture. The program exports its globals and call entries to ELF shared libraries. |
| `arm64-apple-ios-simulator`, `x86_64-apple-ios-simulator` | Select Xcode with `DEVELOPER_DIR`. Boot a simulator or set `AZORA_SIMULATOR` to a matching simulator UDID for standalone launch. |
| `aarch64-linux-android` | Set `ANDROID_NDK_HOME`, `ANDROID_HOME` and `ANDROID_SERIAL` for an authorized development device or emulator, API 29 or later. Uses a temporary adb shell directory. |
| `x86_64-pc-windows-msvc`, `aarch64-pc-windows-msvc` | Run the compiler in WSL with Windows interop, Windows Clang, LLD and the MSVC SDK for the selected architecture. Put `clang.exe` on PATH and set `TMPDIR` to a private directory on the Windows drive. The executable and replacement DLLs are native Windows images. |
| `arm64-apple-ios` | Use the [UIKit runner](tools/watch-ios.py) with Xcode, a development identity and a provisioned iOS 17+ device. See below. |

For a custom development host, `AZORA_CLANG` selects the toolchain and
`AZORA_LLVM_RUNNER` names an executable that receives the program path,
work directory and program arguments. It forwards newline-delimited
`generation slots` commands on stdin after staging each
`<generation>.patch` beside the program. EOF requests shutdown. The iOS
device target requires `AZORA_CODESIGN_IDENTITY` and a runner responsible
for provisioning, installation and the application's lifecycle. Platform
signing and distribution policies still apply.

#### UIKit development app

From a source checkout, set `AZORA_LLVM_RUNNER="$PWD/tools/watch-ios.py"`
and export it. Export `AZORA_IOS_BUNDLE_ID` with a **dedicated** development
bundle identifier. This installs an app, replaces any previous installation
with that identifier and leaves the development app on the device.
The app shows a status screen and forwards program output to the terminal.

- On a booted simulator set `AZORA_SIMULATOR` to its UDID and use the
  simulator triple. Omit the runner and bundle identifier for direct
  standalone execution.
- On a connected development device set `AZORA_IOS_DEVICE` to its
  CoreDevice identifier, `AZORA_IOS_PROFILE` to the absolute path of a
  development provisioning profile and `AZORA_CODESIGN_IDENTITY` to the
  matching Apple Development signing identity. Use `--target=arm64-apple-ios`.
  The CLI defaults to iOS 17.0 unless `IPHONEOS_DEPLOYMENT_TARGET` is set.

The runner stages each signed patch in the app's temporary directory via
Xcode before publishing a numbered marker. The loader keeps the previous
code if the OS rejects a library. Verify deployment and library loading on
your device and OS version. This workflow is for development only.

## Formatting and reference documentation

```sh
azora fmt src/main.az
azora fmt - < src/main.az
azora fmt src --check
azora fmt src --write --width 100
azora doc src --validate -o API.md
azora doc src -o API.md --check
```

A single file or standard input (`-`) prints to stdout. Only `--write`
changes sources. Directory commands walk .az files in sorted order and skip
symlinks, hidden directories, build, dist, vendor and node_modules. The formatter
normalizes indentation and horizontal spacing, keeps physical line breaks,
checks the token sequence and preserves comments and literal contents.
Use `--width N` (20–1000 UTF-16 units) to split long argument and
element lists across lines. This is a soft limit. Ambiguous angle brackets,
comments and multiline strings can keep a line longer. Splitting rechecks
the lexer’s significant newlines and token spellings.
A formatting check exits with 1 when changes are needed. A directory write
checks all inputs first and replaces each changed file individually.

`azora doc` renders documented declarations and members from `/** ... */`
comments, with source signatures, line numbers and `@param`, `@generic` and
`@return` tags. It works directly from source tokens, including annotations.
Use `--validate` to check documented parameter names, declared generic names,
duplicate tags and the presence of a result type for `@return`. The checks
read the written signature without resolving aliases or expanding macros.
Native hover can include a Markdown `documentation` field. Browser AZLS
returns `docStart` and `docEnd` offsets for the source block.
Omit `-o` for stdout. With `-o`, `--check` fails if the Markdown is missing
or stale and leaves it untouched.

## Testing a locked project

```sh
azora fetch
azora test --list --locked --offline
azora test --strict --release --llvm --locked --offline --azon
azora vendor --locked
azora test --vendored --wasm --azon
```

`fetch` resolves the graph and populates the package cache without compiling.
Commit the resulting `azora.lock`. On a fresh machine, run `azora fetch --locked`
to populate the cache using the recorded revisions before going offline.

For a portable checkout, commit the generated `vendor/` alongside the lock.
`build`, project `run` and project `test` accept `--vendored`. See the
[package rules](DIPs/PACKAGES_DIP.MD#vendoring) for the copied files.

`azora test --wasm` uses the bundled assembler and Node.js (set `AZORA_NODE`
to its executable). Each selected test runs in a fresh instance. Use
`--list` to discover tests without launching a runtime. See the
[WASM test report](ROADMAPs/WASM_TESTS.md) for backend limitations.

If tests call foreign functions, set `AZORA_WASM_TEST_HOST` to a trusted
CommonJS file. Node loads it separately for each test. Its factory receives
a function returning the module's memory after instantiation and returns the
host services keyed by import name. For example, `module.exports = memory =>
({ heapPages: () => memory().buffer.byteLength / 65536 })`. Unprovided
imports still fail when called.

---

# Testing

```bash
tools/run-tests.sh              # everything, on the release build
BUILD=asan tools/run-tests.sh   # the same under AddressSanitizer and UBSan
```

That runs the unit tests (`tests/unit`), every recorded case (`tests/cases`:
about 3,800, each a source and everything the compiler answers for it,
compared byte for byte), the whole programs in `tests/runs` (interpreted,
linked natively with clang, run as WebAssembly under node, and under the macOS
leak checker), and the standard library's own `test` blocks. After an intended
change, read what differs with `tools/run-cases.sh --show`, then record the new
answers with `--update`. The answers are generated and not in git: on a fresh
clone, run `tools/run-cases.sh --update` once before changing the compiler.
`tests/cases/README.md` describes the format.

---

# Roadmap

See the [diagnostic code index](DIAGNOSTICS.md) or run `azora diagnostics`.
Use `--warnings-as-errors` to fail a build on warnings.

`ROADMAPs/VERSION_0_1_ROADMAP.MD` is the complete accounting of what `0.1`
needs, what is done, and what is only partly done. The largest open items:

- Known miscompiles and unsound acceptances
- Generic erasure: monomorphisation or a documented erasure model
- Real threads, `Mutex`, `Atomic`
- A package manager
- Backend parity, and the LLVM and Wasm gaps
- 11 unwritten DIPs

---

# Project structure

```
azora-lang/
├── src/          the compiler (C++20): frontend, semantic, ir, backend,
│                 gpu, packages, stdlib, driver
├── tests/        unit tests, recorded cases, whole programs
├── tools/        test runners and code-generation helpers
├── Makefile      the build (build.sh runs it on every core)
├── std/          the standard library
├── gpustdlib/    the GPU standard library
├── azls/         a language server written in Azora (WebAssembly)
├── DIPs/         design documents, one per language area
├── ROADMAPs/     release planning
└── examples/     sample projects
```

# License

Apache 2.0. See `LICENSE`.
