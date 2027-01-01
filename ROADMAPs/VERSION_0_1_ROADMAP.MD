# Azora 0.1 - Road to Production

Status re-measured 2026-11-19: the table and exit gates below, and every entry
marked *(re-checked 2026-11-19)*, were checked against the code and by running
probe programs on the interpreter, LLVM (`lli`) and WebAssembly (node). Entries
without a date may still describe an older snapshot. The ordered work that
remains is §13, the release plan. Evidence for each change is in
[the progress log](ECOSYSTEM_PROGRESS.md).

2026-12-08: the compiler is the C++ one at the repository root (`./build.sh`,
`tools/run-tests.sh`); the previous compiler, its build and its language
server were removed. Entries dated before that describe the state when they
were written.

> The complete list of what has to be true before `0.1` ships, and what is
> already true today.
>
> | | |
> |---|---|
> | ✅ | done - implemented **and** covered by a test |
> | 🟨 | partial - implemented, but not production ready |
> | ⬜ | not started |
>
> A design document is not a ✅. Anything implemented but untested, or
> implemented but not ready to depend on, is 🟨.

---

## 0. What "production ready" means

`0.1` is the first release someone outside the project can build something real
on and expect it to keep working. Four promises, and every section serves one:

1. **It compiles what it accepts.** No construct type-checks and then produces
   wrong output; no backend disagrees with another about what a program means.
2. **It fails clearly.** Every rejection names the problem and the fix.
3. **It does not move under you.** A `0.1` program still compiles on `0.1.x`.
4. **It can be worked in.** Editor, debugger, package manager, docs.

### Exit gates

Hard blockers. `0.1` does not ship with any of these open.

- ✅ **Zero failing tests** *(met 2026-11-06, held since; 2026-11-18: 3,146
  compiler tests and 94 AZLS tests, none failing, none skipped, with the
  native backends required)*. It has to keep holding on every platform
  §12.5 names, which needs CI (§9.2); today it is measured on one Mac
- ⬜ **No known miscompiles** - §1.1 is empty. *(2026-11-20: 9 open)*
- ⬜ **Backend parity** - every construct behaves identically on every backend,
  or is a compile error on the ones that cannot express it (§6). *(2026-11-19:
  no conformance suite yet; float text, variants and synchronization
  still differ or are missing on LLVM or WebAssembly)*
- ✅ **Every shipped feature has a written DIP**
- ✅ **A published stability policy** (§11; STABILITY_DIP.MD, 2026-11-07)
- ✅ **A package manager**, with `new` → `build` → `test` working (§7.4;
  PACKAGES_DIP.MD, 2026-11-07)
- ✅ **Self-hosting decided** - executed or explicitly deferred (§12.1:
  accepted and staged after 0.1, 2026-11-07)

### Where the project stands

*(re-checked 2026-11-19)*

|                  |                                                        |
|------------------|--------------------------------------------------------|
| Tests            | compiler 3,146, AZLS 94 - **0 failing**, 0 skipped     |
| Standard library | 50 `.az` files                                         |
| DIPs             | 51 files in `DIPs/`                                    |
| Backends         | interpreter ✅, LLVM 🟨 (runs under `lli`; links no executable), Wasm 🟨 (refuses variants, synchronization) |
| Engine smoke     | 8 of 31 packages build (§13, M7)                       |
| Open in §1.1     | 9                                                      |

---

## 1. Correctness

### 1.1 Known miscompiles and unsound acceptances

Each lets a program be silently wrong. This list must be empty to ship.

- ✅ *(found and fixed 2026-11-20)* **A `Copy` place stored into a field or an element
  in a sibling module was not copied.** `best.hit = hit` (`fin hit: Hit`,
  `Hit` all `Copy` fields) stored the binding itself, which was freed at the
  end of its scope, leaving the field dangling. The checker inserts the copy in
  the entry file; a sibling module compiles as a library and relied on it in
  vain. Lowering now copies a `Copy` place stored into a field or an element,
  as it does one bound to a name; a non-`Copy` one is refused in both, as it
  was (`Feature003SyntaxTest.aSiblingModuleStoresACopyOfACopyPlace`).
- ✅ *(2026-11-20, not a defect of its own)* Assigning a pack-typed
  `threadlocal` looked like a crash; it was the dangling field above, read
  through it (`Feature003SyntaxTest.aThreadLocalPackTakesAWholeValue`).
- ✅ *(found and fixed 2026-11-20)* **A method in a sibling module named like a string
  intrinsic was lowered as that intrinsic** - `Field.contains(x, y, z)` gave
  LLVM two definitions of one symbol. The intrinsic test now skips every
  function the module defines with a body, a library module's included
  (`Feature003SyntaxTest.aSiblingModulesMethodNamedLikeAStringIntrinsicIsItself`).

- ✅ *(2026-11-07: refused with the field named, OPERATOR_OVERLOADING_DIP §7.2)* **Derivation is not checked against field capabilities.**
  `pack Sample { var value: Double }` with `derive Order for Sample` is
  *accepted*, claiming a total order over a field that has only a partial one.
  `sort` then takes it and NaN sorts as if ordered.
- ✅ *(2026-11-07: strings hash their content everywhere; unsigned values now print unsigned on the interpreter and WebAssembly)* **`hash` disagrees between backends.** LLVM hashes anything behind a
  pointer - including `String` - by address; the interpreter hashes by content.
  A `String`-keyed `HashMap` behaves differently per target.
- ✅ *(2026-11-07)* **`Out` conflict rule unimplemented.** Two impls of one operator family
  differing only in `Out` both match; one silently wins.
- ✅ *(2026-11-15: kept by every generic declaration and checked wherever it is
  used, GENERICS_DIP §5.3)* **`<T: Spec>` in a type-parameter list is parsed and
  discarded.** A bound written there is a lie. Only functions kept it:
  `pack Box<T: Shape>` accepted `Box<NoShape>`, and a member called through it
  failed at run time with `no method 'area'`. A method's own bound was never
  checked at a call, an inline bound on any member but a `func` was dropped, and
  a `where` clause on a pack was checked only where the type was written with
  its arguments. Now a written type in any position, an inferred construction,
  `.(…)`, an `impl Spec<Arg>` head, a member call and an operator's operand are
  checked; generic code that builds a bounded type or calls a bounded function
  must declare the bound it passes on; a bound on a lambda's or bridge's type
  parameter is refused.
  *(2026-11-16)* The four remainders are closed (DIP §5.3): a tuple, nullable,
  pointer or function type argument has the capabilities the language gives it
  (`HashSet<(Int, Int)>` holds; `TreeSet<(Int, Int)>`, `Box<Sq?>` are refused);
  an `impl` member may not demand more than its spec member; what generic code
  passes on is traced through every declared value - locals, fields,
  properties, elements, call results - and a bound no declaration can tell is
  refused with the way to write it; a property's own type parameter takes no
  bound.
- ✅ *(2026-11-07: adopted; a written operand type is also kept)* **A spec member's declared return type is not adopted by its impl.**
  `spec Order` declares `oper<=> …: Compare`, but an implementation that omits
  `: Compare` compiles and then fails at run time with
  `no method 'isLess' on String` - the inferred type stays the enum's runtime
  representation and the `<` rewrite calls `isLess` on it. Writing the return
  type is the workaround; adopting the spec's is the fix.
- ⬜ Audit for the same shape elsewhere - anything parsed and dropped rather
  than enforced. *(2026-11-15, the type-parameter and `where` side: the
  `where` clause of an `oper` (in an `impl` or at top level) and of a `prop` in
  an `impl` was parsed and discarded; both are now kept and checked. Still parsed and
  discarded: a range operator's `by` step, "declarative metadata" by its own
  comment. The rest of the parser is not audited.)* *(2026-11-16: the same
  shape in the operations - tuple and array `==` and `.hash` accepted for parts
  with no equality, a tuple ignoring its parts' declared `oper==`, `2.5.hash`,
  and a derived `Order` through a tuple field failing at run time - fixed:
  both compare and hash by their parts' own operations on every backend,
  GENERICS_DIP §5.3.)* *(2026-11-16, the parser swept for every value it
  reads and does not use. Fixed, each a program that compiled and then failed
  or printed the wrong thing: a bound's spec arguments were dropped
  (`where T: Conv<Int>` accepted an `impl Conv<String>`, and `x.conv() +
  x.conv()` printed `aa` as an `Int`); a member's `where` clause about its
  type's parameters was never decided for the receiver (`Box(NoShape(2))
  .measure()` failed at run time); `impl Box<T: Shape>` dropped its bound; a
  bound in any other type-argument list was dropped. Now the arguments are
  part of the bound, the receiver decides a member's bounds on its type's
  parameters, an impl head's bound is its members', and a bound where nothing
  is declared is refused (GENERICS_DIP §5.3). An impl target's argument that
  is a type is refused too (owner's decision, GENERICS_DIP §6.3):
  `impl Show for Box<Int>` declared a type parameter *named* `Int`, so the
  impl applied to every `Box` and `self.item + 1` concatenated a
  `Box<String>`'s text; the Engine's `impl ButtonInput<KeyCode>` now reads
  `impl ButtonInput<T>`. *(2026-11-17: **the range operator's `by` step** is
  closed by RANGE_DIP, implemented: `a..b` is a `Range<T>` value of any
  ordered type, `for` walks a range of every integer width but `Cent`/`UCent`,
  `Char`, `Float`, `Double` and any `Step` type - literal or value, concrete
  or generic - on the interpreter, LLVM and WebAssembly alike, and an
  `oper..`/`oper..<`/`oper>..` declaration or a `by` after any operator
  declaration is refused; std's 28 numeric declarations (14 types) and the Engine's two
  on `Vec` are gone.)* Open, needing a decision or not yet done: an `inline prop` alias's written type is not compared
  with the member it aliases; a type function's visibility
  (`private deepinline …`) is dropped; `@name[…]` reads a compile-time list
  whatever `name` is. Not drops, but found: a spec member takes no `where`
  clause; `T is Conv<Int>` does not parse; a receiver-free member of an impl
  inside a `scope` cannot name the scope's types unqualified (a member with a
  receiver can) - what still stops the Engine's keyboard members.)*
- ✅ *(2026-11-17, found and fixed while implementing RANGE_DIP; each was a
  program that compiled and then ran wrong on one backend)*
  **Backend disagreements under ranges.** The interpreter compared floats by
  a total order (`1.0 < NaN` true, `NaN == NaN` true, `0.0 != -0.0`);
  it is IEEE now, as LLVM and WebAssembly are. The interpreter and WebAssembly
  refused a `ULong` literal above `Long`'s maximum; both use its bit pattern.
  On WebAssembly a local declared with a type parameter (`fin a: T = …`) was a
  32-bit pointer and truncated a `Double`. On LLVM `fin x: Byte = small - 2`
  did not assemble (the literal was widened to `Int`). On LLVM `take
  o.require()` and `o.take()` of a pack freed the value they had just moved
  out, and `return take o.require()` freed what it returned; both now move
  through the backends' own `__take` (`BindingOwnershipExecTest`, under
  AddressSanitizer). The optimizer turned `var held: Int? = 7; held != null`
  into `icmp ne i32 7, null`, which did not assemble (`KnownOptionalExecTest`).
- ✅ *(2026-11-18, the owner's list after RANGE_DIP; each with tests on the
  interpreter, LLVM and WebAssembly)* **Seven backend disagreements and one
  precedence.**
  - *An unbounded erased `T` interpolated* printed an address on LLVM and the
    interpreter's internal map: showing a `T` (or an array, tuple, optional or
    range of one) not bounded by `Display` is refused - `cannot interpolate a
    'T' - 'T' is not bounded by 'Display'; write 'where T: Display'`, the same
    for `println` (`DisplaySpecTest`).
  - *A generic conditional return of temporaries* (`if c then a else b`, or
    one `return` among several) was freed on LLVM: the call site now frees a
    temporary the callee may hand back only when it is not the value returned
    (`BindingOwnershipExecTest`, AddressSanitizer).
  - *`Cent`/`UCent`* are 128 bits everywhere: the interpreter holds them in a
    `WideInt`, LLVM writes their text itself (printf has no 128-bit
    conversion), WebAssembly holds them in a `v128` with a runtime for the
    arithmetic, conversions (rounded once) and text, and a 16-byte value
    crosses an erased slot in a cell of its own (it was cut to 64 bits on
    LLVM). They are `Step` now (`WideIntegerExecTest`, `RangeLoopTest`).
  - *Mixed `Int` × float arithmetic* converts the integer to the promoted
    float type, as the resolver types it; the float literal used to be cast
    down to the integer's type. WebAssembly's missing float `%` is an exact
    `fmod` in the module (`MixedArithmeticExecTest`). Mixed *comparisons*
    stay refused, as the resolver has always refused them.
  - *`ULong::maxValue - x`*: std's splice folded a lone literal through a
    `Long` (`-1`), and an `inline fin`'s written type was dropped, so
    `Long::maxValue` printed `-1` on LLVM; both kept now, and a signed 64-bit
    text such as `Long::minValue` is accepted by every backend
    (`PrimitiveLimitsExecTest`).
  - *String repeat* runs on the interpreter, LLVM declares the `strcpy` it
    calls, and a negative count fails on every backend
    (`StringRepeatExecTest`).
  - *`dyn` thunks* convert each operand to the implementer's own type and its
    result back (`Step<Double>` dispatch read garbage on LLVM;
    `DynStepExecTest`).
  - *`in` precedence*: `x + 3 in r` is `(x + 3) in r` (owner's decision;
    OPERATOR_OVERLOADING_DIP §5.2).
  Found and fixed on the way: LLVM's float `!=` was ordered (`NaN != NaN`
  false); the interpreter held a `Float` literal at `Double` precision.
- ✅ *(2026-11-18)* **Literal-only arithmetic takes the declared type.**
  Arithmetic on literals alone is read as a lone literal is, at the type of the
  place it lands in, every literal in it included: `fin x: Cent =
  4_611_686_018_427_387_904 * 8`, `fin c: Byte = 100 + 27`, `fin mask: UCent =
  (1 << 100) - 1`, an argument, a return (`func half(): Long = 3_000_000_000 *
  3 / 2`), the other operand's width (`seed * (1 << 70)`), a compound
  assignment, a global. Reals the same: `func f(a: Bool, b: Bool): Double = (if
  a then 1.0 else 0.0) - (if b then 1.0 else 0.0)` is a `Double`, computed in
  one. Each literal must fit (`fin c: Byte = 300 + 1` names `300`); where
  nothing names a type the literals are `Int`s, as before; integer arithmetic
  never becomes a float (`fin d: Double = 7 / 2` is still refused). Fixed on the
  way, each on every backend: the compile-time evaluator folded literal
  arithmetic in 64 bits (a `Cent` global of that form was `0`) and folded a
  call into a bare literal an `Int` had to hold (`println(half())` refused a
  `Long`); a global's initializer was lowered without its declared type (the
  interpreter held `fin big: Long = 3_000_000_000` as an `Int`); `b ?? 0` with
  `b: Cent?` was an `Int` on LLVM and gave `0`; a choice between real literals
  landing in a `Double` was computed in a `Float` (`if a then 0.1 else 0.2`);
  the interpreter cut a 128-bit value passed as `Any` to 64 bits
  (`LiteralArithmeticExecTest`, `LiteralArithmeticTypingTest`).
- ✅ *(2026-11-18)* **A 16-byte value lent to generic code is freed.** `Cent`,
  `UCent` and `Quad` cross an erased `T` in a heap cell; the call site now
  makes it explicitly (a cast to the erased type) and frees it as it frees any
  allocation it lends: after the call, or, when the callee may hand the value
  back, once the result has been read. `leaks --atExit`: 4,000 cells for 1,000
  iterations before, 0 now; AddressSanitizer clean; WebAssembly's heap stays at
  its first 16 pages through 100,000 iterations. A parameter a
  closure names, or one passed to a function value, now counts as kept, so its
  cell is not freed under the closure (`WideCellOwnershipExecTest`).
- ✅ *(2026-12-07)* **A 16-byte value kept by generic code is freed by its
  keeper.** With one owner per `T` (M1.1, next item), the keeper's drop frees
  the cell: a field stored as `T` (`Box<Cent>`, nested `Box<Box<Cent>>`), a
  buffer of cells (`ArrayList<Cent>`, `HashMap<Cent, V>`'s slots), on LLVM and
  WebAssembly; a copy (`where T: Copy`) gets a cell of its own. A `T` or `T?`
  generic code hands back (`id(x)`, `map.remove(k)`, `map[k]`) comes in a
  cell the caller now owns: it reads the value and frees the cell, unless the
  callee returns a borrow. A `T&` parameter (`Range.contains`) gets a
  temporary cell the call frees. `leaks --atExit`: 1,000-1,999 cells per
  1,000 iterations before, 0 now, for boxes, nested boxes, maps and copies;
  WebAssembly's heap stays at its first 16 pages through 100,000 iterations
  (74-147 pages before). Found on the way and fixed: LLVM crashed reading an
  empty `T?` handed back for a `Cent?` (`none(c) ?? 7`); it now reads the
  cell only when one is present. `tests/runs` has a `leaks` way (macOS
  `leaks --atExit`, any leak fails the run) used by `cells`; `cells-heap`
  checks WebAssembly's heap size. Cases: `WideCellOwnershipExecTest`
  (`aKeeperFreesItsCell`, `aCellHandedBackIsFreedOnceRead`,
  `anEmptyOptionalHasNoCellToRead`, `aCellLentToABorrowIsFreed`).
- ✅ **WebAssembly's wide optionals own their cells** (#29). A concrete
  `Cent?` copies its payload out of an erased result before the call releases
  the lent cell. Assignment, return and aggregate storage preserve independent
  copies. Temporary cells are reclaimed on reuse and function exit.
  `tests/runs/{wide-optionals,wide-optionals-heap}`.
- ✅ *(2026-12-23)* **An optional whose null is no address lost it in a `T`
  slot, and nothing destroyed a tuple.** `ArrayList<Int?>` read `null` back as
  a value natively and on WebAssembly: `Int?` is a value and a flag, and the
  slot has eight bytes. Such an optional now crosses as null or the address of
  a heap cell its keeper frees; a `T?` still holds the flag beside the slot. A
  tuple has one owner where a part is not `Copy`, as an array has: `take`,
  `.clone()` or `.&` gives it away, copies it or lends it, and its block and
  its parts, last to first, are destroyed with it. Two tuple types of which
  only one keeps a flag beside a part are refused by name where a tuple of the
  one is read as the other. `tests/runs/{optional-cells,optional-cells-heap,
  optional-half,tuple-owners,tuple-parts}`, `codegen/OptionalCellTest`,
  `codegen/TupleOwnershipTest`.
- ✅ *(2026-12-25)* **Tuples built from type parameters own their parts (#18).** The
  checker requests a typed copy when generic code builds a tuple. Returning
  `(p.1, p.0)` moves the owned parts before the old tuple is destroyed.
  `tests/runs/generic-parts` checks the order of destruction. A member of a
  generic pack, `func &.pair(a: A, b: B): (A, B) = (take a, take b)`, gets the
  same copy: `tests/runs/generic-member-parts`.
- ✅ *(2026-12-25)* **Generic copies and discarded arguments (#19).** A repeated map key is
  destroyed, and two insertions of a `T: Copy` give the collection independent
  values. A local copy also gets concrete cleanup even when it never leaves
  the function. `tests/runs/generic-copy` checks all three paths.
  So does the same local copy, `fin y = x`, in a member of a generic pack:
  `tests/runs/generic-member-copies`.
- ✅ *(2026-12-25)* **Closures called through generic parameters (#20).** A function that
  calls a closure through a type parameter gets a typed copy, including when
  another generic function forwards the call. `tests/runs/generic-apply`
  covers `Double`, `Byte`, `Cent` and `Int?` on all three targets.
  A member of a generic pack that computes with a `T` - calls such a closure,
  applies an operator, reads a slot - gets a copy for the types of its
  receiver too, so `ArrayList<Double>.map`, `forEach` and `filter` hand on the
  element itself: `tests/runs/{generic-members,generic-container-closures}`.
- ⬜ **A generic pack behind a spec runs the generic member**: a view finds a
  member by the pack's name alone, so `func &.over(f: (T) -> T): T` called
  through a spec reaches the body for any `T`, and a closure with a `T` in its
  type traps there on WebAssembly. A `Box<U>` built by a spec's own generic
  member, `func<U> &.boxed(x: U): Box<U>`, does not know its `U` either, and
  leaks its item natively when called through a view.
- ✅ *(2026-12-23)* **A place kept another's value: a loop variable of a list
  nobody keeps, or an optional.** `var kept: Entity = ::invalid`, then
  `for each in query.entities() then kept = each`, read freed memory natively:
  a place started from a type's constant (`::invalid`) only named it, so did
  what it was given later, and changing it changed the constant. It has a copy
  of its own now. So has what holds a `T?` of a `Copy` pack, which nothing
  copied (a field, a slot, an element, a result or a parameter shared it, and
  it was freed twice), and what is given either side of an `if`, a `??` or a
  `catch`, or what a call lends (`pair = (last(points), 1)` too). For a type that is not `Copy` the checker asks
  for `take` or a clone in the same places: for an optional, for packs and
  arrays beside `??` and `catch`, and for the elements of an array literal.
  That refuses programs accepted before, which had two owners for one value
  (`listDirectory(dir) catch empty`; `catch []` is the answer there).
  What is declared an optional borrow (`Dot&?`, `Dot!?`) still shows the value
  where it is, in a name, a field, a parameter or a part of a row.
  `tests/runs/{kept-loop-values,optional-copies,optional-moves,optional-borrows}`,
  `codegen/ByValueTransferTest/anOptionalIsGivenAwayAsWhatItHoldsIs`.
- ✅ *(2026-12-24)* **Plain packs are stored in place natively.** An array of
  packs made only of numbers, `Bool`, `Char`, `String`, enums, optionals of
  these and other such packs, at most 128 bytes, holds them beside one another
  instead of the address of a heap block each; so does a pack's field of such
  a type (`Vec3` in a `Transform`). A generic array does it by the type its
  descriptor names. Other packs, and every pack in the interpreter and on
  WebAssembly, are stored as before. Blocks up to 256 bytes come from the
  runtime's own allocator (`AZORA_ALLOCATOR=system` takes every block from the
  C library, for leak checks). An array may hold at most 2,147,483,647 elements
  natively. Growing an array now moves its elements, so a borrow of one ends
  there (OWNERSHIP_BORROWING_DIP §12). `tests/runs/{inline-elements,
  inline-fields,pages,choices-kept,optional-fields}`, `semantic/HeldBorrowTest`.
- ✅ **A tuple can borrow an array element directly (#21).** The mutable
  part of `Tuple(i, xs[i].!)` refers to the original element even for a
  `Copy` pack. `tests/runs/tuple-place` checks the write after the borrow ends.
- ✅ *(2026-12-24)* **An optional of a type that is not `Copy`, started as
  `null`, was never destroyed.** `var best: Mesh? = null` did not own what it
  was given, so each value it held leaked natively, and so did what a
  parameter `mesh: Mesh?` was given with `take`. Both own it now and destroy
  it once. What only shows a value is therefore no longer taken for an owner:
  the checker refuses to keep what a call or a property lends as a `Mesh&?`
  (in an owning `var`, a field, an element, a by-value argument, a result), to
  `take` it or a name that shows it, and to give a `var` declared `Mesh&?` a
  value just made. Those programs compiled before; most crashed natively or
  leaked, and a few that only looked worked. `tests/runs/optional-owners`,
  `codegen/ByValueTransferTest/{whatACallMayLendIsNotKept,
  aNameThatOnlyShowsGivesNothingAway,aVarThatShowsHoldsNoNewValue}`.
- ✅ *(2026-12-24)* **A filled array, and what is moved into generic code, was
  never destroyed.** `s.xs = .[n]` left behind the array the field held,
  because the pass that frees values did not know that a fill, `[]` of a type
  parameter or a bridge function (`toChars`) makes a new one; so did one lent
  to a call, read from (`made(n).size`) or put in a tuple. An `Array<T>` or a
  `Box<T>` moved into generic code that only looks at it (`count(take xs)`, a
  constructor's `xs: Array<T> = []`, a list literal's elements) was left by the
  callee to its caller, which left it too: a block for every list literal and
  every ECS storage. The caller destroys it now, with what nobody took out of
  it. Found on the way: a fill in generic code reserved four bytes for each
  slot on WebAssembly and wrote eight. `tests/runs/{filled-arrays,generic-given}`.
- ✅ **An array kept on one path is released on the others (#22).** The
  callee cleans up the array on exit. Taking it clears the parameter, so
  only the path that leaves it behind runs its element cleanup.
  `tests/runs/{array-maybe,array-maybe-wide}` cover both paths.
- ✅ *(2026-12-24)* **A text nothing holds was never freed.** One handed
  straight to a function (`f("x${i}")`, `toChars("line ${n}")`), compared,
  measured, looked up by, answered by a function that built it, written over
  (`s = s + "y"`), bound inside a closure, looked at by a `when` or read from
  the system (`envVar`, `readText`) is freed once it was used, natively
  and on WebAssembly; so is the text of a local something keeps only further
  down, on the ways out before that. The compiler works out which
  functions only read a text and which always answer with a new one
  (`src/ir/text_cleanup.cpp`), and a package interface records both. A
  literal lies at an odd address natively, and below the heap on WebAssembly,
  so text that may be either is told apart when it is freed. Five million
  rounds of `size(label(i))`: 484 MB before, 1.7 MB after, in the same time.
  `tests/runs/{texts-freed,texts-system,texts-heap,texts-kept}`.
- ✅ *(2026-12-24)* **A closure did not write to its `!` parameter**: `fin g:
  (Int!) -> Unit = { x -> x = 2 }`, `g(n!)` left `n` as it was, in the
  interpreter, natively and on WebAssembly. A function type forgot which of
  its parameters are written `!`. It says so now, to the checker, the passes
  and every way to run, in a package interface too: such a parameter is the
  caller's own place, as a named function's is - for a number, a text, a pack,
  an optional, a tuple, a spec and a receiver (`Int!.() -> Unit`), through
  generic code, an `inline` parameter and an array of closures. The checker
  asks of such a call what it asks of a named function's: a place that may
  change, not lent twice in one call, not given away with `take`; and
  `(Int!) -> Unit` is no longer taken for `(Int) -> Unit`, nor the other way
  round. `tests/runs/{closures-write,closures-write-generic,closures-write-kinds}`.
- ✅ *(2026-12-24)* **A captured closure lost writes to its `!` parameters
  under `azora run`.** The interpreter now copies the parameter positions
  that refer to the caller's variables with the closure. Two calls to a
  captured `add` take `1` to `9` on all three targets. `tests/runs/closures-write`.
- ✅ *(2026-12-24)* **A closure in a generic function that computes with its
  type parameter had another call's types**: with `func<T> adder(step: T): (T)
  -> T = [step] { x: T -> x + step }`, using `adder(2)` and `adder(0.5)` in one
  program crashed natively and trapped on WebAssembly. Each copy made for a
  call's types now keeps the types of its own closures and `.(…)`.
  `tests/runs/generic-closure-types`.
- ✅ **Native `runCommand` captures the complete command (#24).** A shell
  group sends both streams to the capture file and preserves the exit code.
  `tests/runs/command-group` covers `&&`, combined output and a failing exit.
- ✅ **An inferred constant is a place (#25).** `var best: Mesh = ::none`
  follows the ownership check for `Mesh::none`. For a non-`Copy` pack the
  diagnostic suggests cloning when possible or borrowing the constant.
  `anInferredStaticPackCannotBecomeAnotherOwner`.
- ✅ *(2026-12-24)* **Some values a call makes were never destroyed**
  natively, nor ran their `dtor` in the interpreter: one a statement drops
  (`made(4)` alone), one given by value to a closure, one a borrow field is
  built with (`Shown(made(5))`), one handed back by the function it was given
  to and then lent (`name(same(made(4)))`), one a call lends a part of
  (`name(first(shelf()))`), one side of a choice (`name(if c then made(1) else
  m)`), and what is only compared, asked `is`, or read a field of. Such a value
  now goes when the call it was lent to returns, or, where something still
  looks at a part of it, once the statement is done; one a declaration shows a
  part of (`fin m = first(shelf())`) goes with the block. The ownership pass
  works out which functions hand a parameter back and make every other result
  (`passing`, in a package interface too), and looks at every closure of the
  program a call may run. A variant enum or a spec that holds a pack, kept in
  a `var`, a parameter or an optional, is destroyed like a pack.
  `tests/runs/{dropped-answers,variant-payload-owners}`.
- ✅ *(2026-12-24)* **`take` of a variant enum's payload freed it twice**
  natively (`when e { .Loaded(m) then kept.add(take m) }`): the enum kept the
  payload it gave away. It is moved out of the enum now, which is not whole
  afterwards, so `e` cannot be used again before it is given a new value; and
  a payload of an enum that is only borrowed cannot be taken or returned by
  ownership. `codegen/VariantPayloadOwnershipTest`.
- ✅ *(2026-12-24)* **A part of a row that lends it was destroyed** when the
  row's type is written `Tuple<Id, State!>`, or `Tuple<Id, ...T>` as an ECS
  query's is: `world.named(i).1.rain` ran the `dtor` of a state the world still
  owns, natively and in the interpreter. It is read like `(Id, State!)` now.
  `tests/runs/query-rows-lent`.
- ✅ *(2026-12-24)* **A borrow in a tuple inside a tuple was destroyed with
  it.** `store.deep(1).1.1.rain` for `func !.deep(i: Int): (Int, (Int,
  State!))` freed the inner tuple with the outer one and read it afterwards.
  The type of a tuple did not say which of its parts are borrows, so that was
  asked of the function by its name; a closure, an alias, a field or a pattern
  had nobody to ask, and a `Box&` part of a `Copy` pack was a copy, read once
  it was freed. The type says so now (`IrTypeTuple::lent`): a borrowed part is
  seen where it is, and an inner tuple is the outer one's, whatever it shows.
  `let t: (Int, Box!) = (1, boxes[0].!)` changes the box in the array too.
  `tests/runs/tuples-in-tuples`.
- ✅ *(2026-12-24)* **A tuple that showed a part could pass for one that owned
  it.** The checker distinguishes `(Int, State!)`, `(Int, State&)` and
  `(Int, State)` through generic calls and package interfaces. A tuple may
  borrow a place, but not a fresh `State()`, and `take store.flat(1).1` is
  refused when the store owns the state. `tests/runs/tuple-borrows`,
  `language_test.aTupleCannotGiveAwayWhatItBorrows`.
- ✅ *(2026-12-24)* **What a function read out of a value it made leaked.**
  When `part()` returns an owned `made().1` or `made().sun`, the caller now
  destroys it after lending it to a `&` parameter. A borrowed part stays with
  its owner. `tests/runs/parts-lent-once`.
- ✅ *(2026-12-24)* **What a game's frame lost.** Over the entries above, four
  more ways a value made for one use was never destroyed:
  - `using place.inside(node) { … }` made its value again for every call in the
    block, and lost the one a closure was given. It is made once and goes with
    the block; a closure written there, which may be called later, makes its
    own;
  - a constructor with a receiver and a result (`Row(…) { … }: Entity`) left
    the pack it built to run its body;
  - a clone, or a value taken, given to a `&` parameter (`a.plus(b.clone())`);
  - `fin sun = skyAt(hour).sun` copied the part it had already taken out.
  Blocks lost after 60 and 900 frames: the Dolomites standing still 39,678 and
  45,610 before, 39,177 and 39,176 now; the third-person starter 28,049 and
  329,289 before, 866 and 757 now. What still grows is text a component keeps.
  `tests/runs/{made-for-one-use,using-in-closures}`, and `tests/frame-memory`
  in the Engine.
- ✅ **Ownership of temporary arguments and projections (#26).** A closure
  receives a flag for each owning parameter so it can destroy an unused
  temporary even when another closure keeps its argument. Package interface
  version 9 uses the same convention. Taking an array element clears its
  slot and releases the rest of the temporary array after the statement.
  The checker rejects escaping borrows of temporaries and moving an owned
  field out of a temporary that needs the whole pack for its destructor.
  See `tests/runs/temporary-owners`, `aPrecompiledClosureDropsOnlyTheArgumentsGivenToIt`
  and `temporariesCannotLendBeyondTheirOwnerOrLoseADestructorsField`.
  A part that is itself a borrow (`row(store).1`, `view(store).at`) is judged
  by what the call was lent *(2026-12-25)*: `tests/runs/parts-shown-on`.
- ✅ *(2026-12-24)* **A closure could `take` what it was only lent.** Given to
  a `Place&.() -> Unit`, `{ kept.add(take self) }` was accepted, and the place
  was then destroyed by its owner and by `kept`. A closure's `&` and `!`
  parameters and receivers are borrowed as a named function's are now, whether
  the closure writes the borrow or the place it is given to does: it may not
  take or lend them on, take a field out of a `&` one, or leave an array it was
  lent without its elements. A by-value parameter that has the name of a
  borrowed one around the closure can be taken.
  `codegen/OwnershipTest/{aClosureCannotGiveAwayTheReceiverItWasLent,
  aClosureCannotGiveAwayTheParameterItWasLent,aClosureMayGiveAwayWhatItWasGiven}`.
- ✅ *(2026-12-24)* **A closure could give away or change what it was lent.**
  A `(Place) -> Unit` cannot stand for a `(Place&) -> Unit`. The latter
  borrows its parameter for reading, so `{ p -> p.id = 5 }` is refused.
  A closure cannot return a borrowed, non-`Copy` parameter as its own.
  `language_test.aClosureCannotOwnOrChangeWhatItIsShown`.
- ✅ *(2026-12-25)* **The closure a field held is freed when another is
  assigned to it (#50)**, natively too, and so is the one a captured variable
  or a `!` parameter held. One that puts another in its own place while it
  runs (`late.call = …` inside `late.call`) goes on with what it captured,
  which an array's element already lost on every backend; a call pays for that
  only where something it runs could do so. The interpreter reads the closure
  before the arguments, as compiled code does. `tests/runs/closure-replaced`.
- ✅ *(2026-12-24)* **On WebAssembly a closure's body destroys what it makes to
  lend (#51)**: `{ show(place.inside(7)) }` runs the `dtor` once `show` is
  done. `tests/runs/closure-lends` *(2026-12-25)*.
- ✅ *(2026-12-25)* **A pack only calls make and use runs its `dtor`** in
  compiled code. `println(made(3).n)` freed the `Item` without it in a program
  where no variable holds one: the destructor was left out as unused.
  `tests/runs/temporary-dtor`.
- ✅ *(2026-12-25)* **The array made for a loop goes with it where the body makes
  closures**: `for item in items() { fin shows = [item.&] { … } }` never freed
  it natively, and no backend destroyed its elements.
  `tests/runs/loop-array-closures`.
- ✅ *(2026-12-25)* **A variable a closure borrows is one variable on
  WebAssembly**: what a loop's next turn read of it, and what followed a branch
  that did not run, was not what the closure had written.
  `tests/runs/borrowed-in-memory`.
- ✅ *(found 2026-12-25, closed for #190)* **A closure that borrows a loop's
  variable can leave the turn.** `for i: Int in 0..<3 { calls.add([i.&] {
  println(i) }) }` was accepted, and natively each closure read the last `i`.
  Adding or inserting into a collection now keeps the closure the way an
  assignment does: a borrow of a place that ends before the collection is
  refused. A capture by value, and a collection that ends with the turn, stay
  accepted. Case: `aLoopBorrowCannotBeKeptPastTheTurn`; program
  `tests/runs/loop-borrow-kept`.
- ⬜ **A call that may fail can stand in a closure whose type does not say so**
  (found 2026-12-25): `try { fin f = { println(fails(6)) }; f() } catch { … }` is
  accepted; the interpreter catches it and compiled code ends the program.
- ✅ *(2026-12-26)* **What a function answers cannot borrow its own local
  (#148, #52) or a temporary (#149)**, however the borrow got there: read off
  the local, lent by a call or a property that was lent it, or held by a pack,
  a tuple, a case of a variant enum or an array, named first or not. A call is
  taken to hand back a borrow of what it was lent wherever that may hold what
  the borrow shows. Nor may a place that is there afterwards - a `!` parameter,
  a global - be given one, or a name read one after the block that owned it. A
  lambda in a function that answers a borrow may return a value it made.
  `aBorrowOfALocalStaysInsideTheFunction`.
- ⬜ **A borrow a caller lent can be kept where another caller's place is**
  (found 2026-12-26): `func point(v: View!, m: Mesh&) { v.at = m }` is accepted,
  and nothing at the call says that `v` shows `m` from then on. Nor does a spec
  or a closure a call hands back say what it borrows.
- ✅ *(2026-12-25)* **A tuple literal and a default ask for what they own
  (#152).** `var b: (Mesh, Int) = (a, 1)`, `func keep(m: Mesh = ::none)` and a
  field's default `var m: Mesh = ::none` were accepted, and changing `b.0` or
  what `keep()` gave changed `a` or `Mesh::none`. A part is judged as an
  array's element is: `take a`, `a.clone()`, or `a.&` for a tuple that borrows
  it. `aTupleLiteralAndADefaultAskForWhatTheyOwn`,
  `tests/runs/tuple-literal-parts`.
- ✅ *(2026-12-26)* **A pack kept from behind a pointer has one owner (#53).**
  `q.*` is a place as `q[0]` is: a value that is not `Copy` is taken, cloned
  or borrowed from it (`take q.*`, `q.*.clone()`, `q.*.&`), and `take q.*`
  leaves the block nothing to destroy. `alloc^ item` asks for `take item`, or
  copies a `Copy` pack, which both used to share. `Unique`, `Shared` and `Weak`
  lend what they keep (`get: T&`, `oper.*`), and a `Unique`'s clone has a value
  of its own. `tests/runs/behind-a-pointer`.
- ⬜ **What a store through a pointer replaces is not destroyed** (found
  2026-12-26): `q.^ = Item(2)` leaks the item that was there, natively and in
  the interpreter; `q[0] = Item(2)` frees it natively only.
- ✅ **An `Array<Dot!?>` holds borrows (#54).** Writes through an element
  reach the original pack. Replacing an element or destroying the array
  leaves the pack with its owner. `tests/runs/array-optional-borrows`.
- ✅ *(2026-12-25)* **A `when` inside a branch of another may name its payload
  the same (#55)**, and a payload may hide a local: `when a { .Loaded(m) then
  when b { .Loaded(m) { … } } }`. The pattern binds the name the body reads.
  `tests/runs/when-inside-when`.
- ✅ *(2026-12-25)* **A closure in scope hides a function of its name (#56).**
  A parameter, a local or a loop variable that holds a closure is what a call
  of its name calls, `inline` and generic functions included, and a call of
  constants is no longer worked out with the function. The call is written as
  one of a value once types are known, so no later pass looks the name up.
  `tests/runs/closure-hides-function`.
- ✅ **A closure can replace a pack captured with `.!` (#27).** Assignment
  uses the captured place, even when the body never otherwise reads it.
  `tests/runs/captured-assignment` checks the write and destruction of both
  values on all three targets.
- ✅ *(2026-12-25)* **A closure inside a closure uses what both capture, in
  compiled code (#151)**: `[k.!] { fin inner = [k.!] { k = 7 }; … }`. Neither
  backend counted a variable a closure only assigns to as captured, and
  WebAssembly did not look inside the inner closure at all, so the outer one
  had nothing to hand on. `tests/runs/nested-captures`.
- ✅ *(2026-12-25)* **A closure a local names is copied where it is stored
  (#150)**, as a `Copy` pack is: in an array or a list, by an assignment, and
  chosen by an `if`. The place and the local held one closure and both freed
  it, so `fin fs = [a, b]` crashed natively and trapped on WebAssembly when
  the program ended. `tests/runs/closures-stored`.
- ✅ *(2026-12-25)* **A closure a call makes and nobody keeps is freed,
  natively too**: `made(i)`, `made(i)(3)`, `maybe(i) == null`, the closure
  `put` answers with. A local and a parameter of type `((Int) -> Unit)?` own
  what they hold, as those of type `(Int) -> Unit` do, so `[f, f]` of such a
  parameter no longer frees one closure twice, and `run(maybe(i) ?? a)` copies
  the one `a` holds, which crashed on every backend.
  `tests/runs/closures-unkept`.
- ✅ *(2026-12-25)* **A container built by generic code destroys what is left
  in it, natively too.** `var m: MutableMap<Int, Item> = [:]` leaked every
  value it held and ran no `dtor`: the map's own `dtor` purges its buffers,
  and one allocated where `V` is erased did not know what its slots hold. The
  map does, and `purge self.values` now asks it.
  `tests/runs/containers-destroy`.
- ✅ *(2026-12-26)* **Taking a row apart does not depend on how its type is
  written (#28).** In `let (id, box) = walk.next()`, `box` is the element
  itself where the row's type says `Box!`, for a `Copy` pack too and written
  `(Id, Box!)` or `Tuple<Id, Box!>`: `let` holds a part that is a mutable
  borrow, as it holds what a call lends. `for (id, box) in walk` may change it,
  as `for box in boxes` may; into a `var` or a `fin` it is copied.
  `tests/runs/rows-apart`.
- ✅ *(2026-12-26)* **A row an iterator makes is destroyed with its turn.**
  `for item in maker`, with `func !.next(): Item`, never freed an item nor ran
  its `dtor`, and a row that lends one part (`(Id, Item!)`) kept its others.
  `tests/runs/iterator-rows`.
- ✅ *(2026-12-26)* **WebAssembly: `Cent? == Cent?`, `Cent? == null` and an
  `async func` returning `Int?` do not assemble** (found 2026-12-23). A wide
  optional compares as what it holds, and a task passes on the optional it
  answered. Natively `println` cut a `Cent?` to 64 bits; it writes them all
  now. `tests/runs/wide-optionals`.
- ✅ *(2026-12-07)* **A `T` generic code lets go of is never destroyed**, for
  any `T`, not just 16-byte ones. Now each pack that stores a type parameter
  itself (`T`, the slots of a `T^` or an `Array<T>`) carries a hidden `Int`
  drop descriptor per such parameter, filled where it is built: one more than
  the type's witness descriptor, or 0 where the builder cannot name the type.
  Erased bodies stay shared and destroy what they let go of through
  `__witness_drop`, which destroys the value as its type (a 16-byte value
  frees its cell); while a descriptor is 0 nothing is destroyed, so the value
  leaks rather than being freed as the wrong type (GENERICS_DIP §21.2,
  decision of 2026-12-07). Destroyed now: a field or slot generic code
  overwrites (`self.item = take x`, `xs[i] = x`, a map's put on a present
  key), an old value a member hands back that the caller drops (`put`,
  `remove`), and an argument a member keeps on one path only
  (`getOrDefault`'s default). A pack built in generic code
  (`func<T> boxed(x: T): Box<T>`) gets its descriptors from the binding it
  is declared with or assigned to. Two of the examples first listed did not
  leak natively: a box's shell after `take b.item` and `Range`'s witness
  temporaries were already freed. `leaks --atExit`, 1,000 iterations:
  `Box.set` twice, a map overwrite, a discarded `put`, a discarded `remove`,
  `getOrDefault`'s default and an `ArrayList` slot set each leaked 1,000
  values before, 0 now; a `Box<Cent>` built in generic code and set twice
  leaked 2,000, 0 now. WebAssembly: that box over 100,000 iterations grew
  the heap by 58 pages, 0 now. `tests/runs` has `drops` (`azora run`,
  native, WebAssembly, and the `leaks` way) and `drops-heap` (WebAssembly's
  heap size). Cases: `GenericDropTest` (overwritten field and slot,
  discarded result, argument kept on one path, 16-byte value, binding
  stamp, unknown type).
- ✅ *(2026-12-08)* **A pack generic code builds is described even where
  nothing names its `T`.** Each generic function now takes a hidden `Int`
  drop descriptor per type parameter, after its witnesses, and its callers
  fill it with what they know: the written type argument, else the one an
  argument was declared with, else the inferred one, else the argument's own
  type, else 0. A construction inside generic code reads its type arguments
  off its arguments' declared types, so `Box(take x)` with `x: T` takes the
  function's own descriptor. Bracket literals built through a factory get
  the same parameters. Covered now: a pack stored straight into another
  pack's field (`Holder(boxed(p))`), one nested in what generic code builds
  (`Two(Box(x), x)`), and one built with neither written type arguments nor
  an expected type (`xs[0] = Box(take x)`). The bounded-witness idea was not
  needed. A list built and destroyed inside generic code leaked its
  elements natively too, since the list's own `grow` allocates the buffer
  with no element drop. A pack's destructor now frees the slots of its
  `T^` buffers first whenever its descriptor for `T` is positive. `leaks --atExit`
  at clang `-O0`, 1,000 iterations: boxes held, nested, churned and kept on
  one path, 3,000 leaks before, 0 now. A list built in generic code went from
  2,998 to 1,000; those 1,000 are the variadic argument arrays listed below.
  WebAssembly: the same boxes over 100,000 iterations leave the heap at its
  first pages. `tests/runs/drops` and `drops-heap` cover them. Cases in
  `GenericDropTest`: `aGenericFunctionIsGivenItsDescriptors`,
  `aGenericFunctionDestroysWhatItDoesNotKeep`,
  `aBoxGenericCodeDestroysTakesItsItem`, `aBindingNamesWhatAMemberBuilt`,
  `aListGenericCodeBuiltFreesItsElements`.
- ✅ *(2026-12-16)* **`==` on an unbounded type parameter compared bits in
  compiled code**, so two equal texts built at run time differed natively and
  on WebAssembly while `azora run` found them equal: `eq(name(0), name(0))`,
  a `when` over a `T`, `ArrayList<String>.contains`/`indexOf`/`lastIndexOf`,
  `containsValue`. All three now use the concrete type's `==`, its own one
  included, through the drop descriptor (GENERICS_DIP §21.2). On the way: a
  pack that holds a `T` only in a pack it holds has a drop field, so a list
  built by a field's default, a ctor or a member destroys its elements; a
  default value names its declaration's `T`, not the caller's; `.()` in
  generic code is described by the type declared where it stands; and what a
  position expects no longer reaches the arguments of the call there:
  `var p: Box<Pt> = turned(Box(7))` described the `Box<Int>` as a `Box<Pt>`
  and crashed. `tests/runs`: `generic-equality`, `generic-equality-places`,
  `generic-equality-built`, `generic-equality-defaults`, `drops-held`.
- ✅ *(2026-12-16)* **`==` on a payload-carrying `variant enum` compared
  addresses in compiled code**, so `Shape.Circle(1) == Shape.Circle(1)` was
  false natively and true under `azora run`, which in turn ignored a payload's
  own `==`. Both now compare the case and then each payload by its own `==`
  (VARIANTS_DIP §3), for `!=`, a value pattern in a `when`, an optional, a
  tuple, an array, a `T` and `ArrayList.contains` too. Natively a case without
  a payload never matched in a `when` (`Shape.Empty then …`), and a `when` over
  an absent `Shape?` crashed. `tests/runs/variant-equality`.
- ✅ *(2026-12-17)* **A member's or a constructor's parameter default that
  named an `inline fin` lost the constant's value.** The symbol table took the
  defaults before the fixed-point pass folded the constants into them, and a
  call that leaves a member's parameter out fills it from the table: `azora
  run` passed null, compiled code loaded a global no part declares (a `--parts`
  build stopped with "@name is used but never declared"), and a `ctor` default
  was refused as an undefined value. A top-level function was spared, its call
  reading the folded declaration. The table's defaults are now folded as the
  declarations' are (`CtfeEvaluator::foldRecordedDefaults`), in this module or
  another. `tests/runs/inline-defaults`.
- ✅ *(2026-12-17)* **A field's default could not name an `inline fin`**: the
  fixed-point pass never folded field defaults, so a pack's `var tint: Int =
  lilac` was refused as an undefined value, in the declaring module too (found
  2026-11-24), and a solo's read null. Field defaults (a pack's, a solo's, an
  annotation's) are folded now as a parameter's are, in the declaration and in
  the symbol table.
  A default sees the fields before it, and one of those hides a constant of its
  name. Other constants in field defaults fold too: a default's `-1` is a
  literal now, not `0 - 1`, which changes the recorded IR, never the output, of
  cases that build such a pack: `FieldReplacementOwnershipExecTest` (its own
  `Tree`, re-recorded) and, through std's `TreeMap`,
  `ContainerBorrowExecTest/accessorsBorrowWhatTheContainerStores` and `-2`,
  `ErasedLayoutExecTest/anErasedKeyOfZeroIsAKey` and `-2`,
  `MemberWitnessExecTest/getOrPutReturnsABorrowOfWhatItStored` and `-2`, and
  `StdCollectionLiteralExecTest/collectionLiteralsRunOnLlvm-15` and `-16`, not
  re-recorded because other unrecorded changes are in them too.
  `tests/runs/inline-defaults`.
- ✅ *(2026-12-19)* **An optional pack, tuple, array or list was compared by
  address in compiled code**, and `azora run` compared an optional pack's fields
  instead of calling its `==`: `P? == P?` and `P? == P` where `P` has its own
  `==`, `(String, Float)?` holding `0.0` and `-0.0`, two equal
  `ArrayList<Int>?`. A `when` statement over a pack or a tuple with a value
  pattern went the same way. Both now compare what two present values hold by
  its own `==` (TYPE_DIP §2.2), through the helper an optional variant enum
  used. A generic pack whose `==` takes a descriptor gets a helper for each of
  its type arguments, and the witness dispatchers are built again when a
  helper asks for a type they do not describe yet. `tests/runs/optional-equality`.
- ✅ *(2026-12-19)* **Two instances of a generic pack whose `==` takes a
  descriptor shared it through a type parameter**: with `Tag<Int>?` and
  `Tag<String>?` both compared in `func <T> same(a: T?, b: T?)`, compiled code
  compared one with the other's descriptor, which gave a wrong answer or a
  crash; `azora run` was right. The same went for `T: Equal`, `T: Hash` and
  `T: Clone` code (`ArrayList<Int>` and `ArrayList<String>` cloned through one
  `T`), for the helper comparing `(Tag<Int>, Int)` with `(Tag<String>, Int)`
  tuples, and for a package's precompiled code. A witness descriptor dropped a
  generic pack's type arguments, though a member's descriptors for them are
  worked out from the arguments its caller knows. A descriptor now names a type
  with all its arguments (GENERICS_DIP §21.2), and no recorded case changes.
  `tests/runs/witness-arguments`, unit test
  `eachInstanceOfAGenericPackKeepsItsOwnDescriptorInPrecompiledCode`.
- ✅ *(2026-12-25)* **Descriptors for generic packs (#30).** When a generic function passes
  a pack such as `ArrayList<T>` or `Tag<T>` to another type parameter, the
  compiler makes a copy of the caller for each concrete type. The inner call
  gets the descriptor for that particular pack. The `witness-arguments` test
  clones lists and compares tags for both `Int` and `String` in one program.
  Any number of generic levels pass the types on, members among them, and
  generic code nobody calls is not lowered: `tests/runs/generic-descriptors`.
- ✅ *(2026-12-26)* **A program's own `==` for a package's type was not seen by
  the package's precompiled code**: a package function comparing two of them
  through a `T` compared their bits, so two equal ones differed, unless the
  program compared that type through a `T` too (found 2026-12-19). The program
  now asks of each type the interface describes whether it is compared by
  value in the program, the arrays of it included. Unit test
  `precompiledCodeComparesByTheEqualityTheProgramDeclares`.
- ✅ *(2026-12-19)* **A local passed to a payload without `take` was destroyed
  twice natively**: `return Tree.Many(l)` was accepted, and both the payload and
  the local destroyed the list (found 2026-12-16). A case's payload owns what it
  is given, as a pack's field does, so a place given to one is refused as a
  constructor's argument is: "cannot pass 'l' by ownership - 'ArrayList' is not
  Copy; transfer ownership with 'take l', or create an independent value with
  'l.clone()'". That holds for `Tree.Many(l)`, `.Many(l)`, named payloads,
  generic variant enums (a `T` needs `take` or `where T: Copy`) and `variant
  error`s; a payload declared `T&` or `T!` only borrows, and is not checked.
  `tests/runs/variant-equality` now writes `.Some(take value)`.
  `codegen/VariantPayloadOwnershipTest`, `tests/runs/variant-payload-take`.
- ✅ *(2026-12-25)* **A payload declared as a borrow destroyed what it borrows**:
  with `Of(ArrayList<Int>&)`, `View.Of(l)` freed `l` when the view went - a use
  after free natively, "Cannot index into null" in `azora run` (found
  2026-12-19). Such a payload is neither copied nor destroyed, and a `when`
  branch may not `take` it, or write to one declared `T&`. A `Copy` value given
  to a payload declared `T` was not copied and was freed twice; it is now.
  `tests/runs/variant-borrowed-payloads`, unit test
  `aBorrowedPayloadIsNotTheEnumsToGiveAway`.
- ✅ *(2026-12-24)* **A variant enum value that is only borrowed was never
  destroyed natively**: `size(made().&)` leaked the value, and so did both sides
  of `V.A(f()) == V.A(g())` (found 2026-12-19).
- ✅ *(2026-12-26)* **A caught `variant error` leaked natively (#34)**, with its
  payload and without: `return .Bad(take l)` caught by `catch { e -> … }` never
  destroyed the list (found 2026-12-19). The error belongs to the `catch` now,
  named or not, and to `f() catch 0`: it is destroyed as the block ends unless
  a branch took its payload or it is raised again. `return .Closed`, a case
  without data, was raised as its name alone, so a `when` over it missed in
  `azora run` and crashed natively. `tests/runs/caught-error-values`.
- ⬜ **A caught error has no type** (found 2026-12-26): `catch { e -> … }` gives
  `e` no type, so `e == Fault.Closed` is false natively where `azora run` says
  true, `"${e}"` prints an address natively, `.Closed` in a `when` over it needs
  `Fault.Closed`, and `return e` answers the error as an ordinary value. One
  kept for longer than the `catch` (`last = e`) is not destroyed.
- ✅ *(2026-12-25)* **A generic variant enum could not be built at a concrete
  type (#35)**: `Maybe.Some(3)` where a `Maybe<Int>` is expected said "expected
  T, got Int", and a payload bound by a `when` stayed a `T` (found 2026-12-19).
  A case is now the enum the place it lands in expects, or the one its
  arguments make it, and its payloads are what that enum's type says, in the
  checker and in the generated code. `tests/runs/variant-generic-types`, unit
  test `aGenericCaseHoldsWhatItsEnumSays`.
- ⬜ **A method of a generic variant enum cannot be given a `T`** (found
  2026-12-25): `impl Maybe<T> { func &.or(other: T): T … }` called as
  `m.or(2.5)` says "expected T, got Float". A member learns its owner's type
  parameters from the pack of that name, and a variant enum is none. A method
  that names no `T` works.
- ✅ *(2026-12-19)* **A payload wider than 8 bytes did not compile natively**:
  `Int?`, `Quad`, a SIMD vector and `Unit` gave invalid LLVM, and a `Cent` was
  cut to 64 bits (found 2026-12-16). Such a payload (an optional number, a
  16-byte integer, a `Quad`, a vector) now lives in a heap cell of its own whose
  address its 8-byte cell holds, as an erased `T` holds a 16-byte value, and
  the variant's destructor frees the cell with the value; a `Float`, a `Half`
  and `Unit` fit their cell. A payload is converted to its declared type where
  the case is built, so `5` and `null` given for an `Int?` take an `Int?`'s
  bytes. In a plain variant enum, a generic one and a `variant error`, each is
  built, matched, compared with `==` and destroyed natively as `azora run` does.
  `fin e = Wide.Empty` was never destroyed natively when `Wide` is not `Copy`
  (a `Unit` or vector payload makes it so): a case built there is the binding's
  own now. That adds the `__purge` to the recorded IR of
  `semantic/BoundCheckTest/boundsThatHoldCompileAndRun`, not re-recorded because
  another unrecorded change is in it too. A `Quad` payload links since
  2026-12-26.
  `tests/runs/variant-wide-payloads`.
- ✅ *(2026-12-19)* **`is Case` in a `when` over a variant enum gave invalid
  LLVM** (found 2026-12-16), and `azora run` answered true for any case:
  `V.A(3)` matched `is B`. Both now test the value's tag.
  `tests/runs/variant-wide-payloads`.
- ✅ *(2026-12-25)* **A generic variant enum never destroyed its payloads
  natively (#36)**: it has no drop descriptors, so `func<T> some(x: T): Opt<T>
  = .Some(take x)` leaked a pack it is given, and the cell a `Cent` or a vector
  crosses in (found 2026-12-19). Generic code that builds, takes apart, copies
  or compares a variant enum of its own `T` now has a copy for each type it is
  used at, whose case is built with that type and so destroyed as it.
  `tests/runs/variant-generic-drops`.
- ✅ *(2026-12-25)* **`==` on a generic variant enum's `T?` payload compared
  erased bits natively (#37)**: `Held(T?)` built from two equal `Cent`s
  compared the cells' addresses, and an `Int` `0` read as absent (found
  2026-12-19). A type argument now reaches the inside of a `T?`, a map, a set
  and a closure's type, so the comparison and a copy read an `Int?` as an
  `Int?`. `azora run` cut a `Cent?` payload to 64 bits.
  `tests/runs/variant-generic-optional`.
- ✅ *(2026-12-25)* **`Unit` is `Copy` (#38)**, and so is a pack or a
  `variant enum` whose other parts are: `fin b = a` was refused for one with a
  `Unit` payload. `tests/runs/unit-is-copy`.
- ✅ *(2026-12-25)* **A field read from a clone nobody names leaked the clone
  natively** (found 2026-12-25): `println(h.clone().n)`.
  `tests/runs/values-read-once`.
- ✅ *(2026-12-24)* **Two `List<T>` values compare by their elements in
  order.** The list implementation compares each pair using the element
  type's equality. This also compares `SerialValue.Array` and `.Object`
  recursively, including each field's name and value.
  `tests/runs/{list-equality,serial-value-equality}`.
- ✅ **A pack with no `==` compared through a `T` compares by identity (#40).**
  Two borrows of one pack compare equal on all three targets. Concrete code
  still requires an equality operator. `tests/runs/generic-equality`.
- ⬜ **A generic pack's member that overwrites a field holding a `T` inside a
  pack leaks the old one**: `self.items = .()` with `items: ArrayList<T>`. The
  list now knows its `T`, so it could be destroyed (found 2026-12-16).
- ✅ *(2026-12-25)* **A member generic over its own type parameters took no
  descriptor**: `func<U> &.rebox(x: U): Box<U>` built a box whose item leaked
  when it was stored straight into a field, `==` on its `U` compared bits in
  compiled code, and LLVM lost the item's type in `var b = seed.rebox(Pt(7))`.
  Such a member gets a copy for each set of types it is called with, whatever
  it is a member of. `tests/runs/generic-member-boxes`.
- ✅ *(2026-12-08)* **Taking a lent `Copy` parameter no longer leaks the
  caller's value.** A by-value `Copy` parameter (`x: Pt`) is lent, and
  `take x` takes a copy (`__isolated(x)`), but the ownership pass still
  counted that `take` as the callee keeping, or handing back, the
  parameter. So the caller never freed a temporary it built for the call,
  and nothing else did. The pass now reads a `take` of a lent parameter as
  the copy it lowers to. The caller frees its temporary after the call
  (`taken(Pt(1))`, `Keep(take x)`, `return take x`, through another call).
  `leaks --atExit` at clang `-O0`, 1,000 calls: 999 leaks before, 0 now,
  for each of those shapes. A concrete `xs.add(take x)` of two parameters
  went from 2,998 to 1,000, the variadic argument arrays. Found on the
  way: a generic `Copy` pack built through its constructor
  (`Two<Int>(i)`) leaked the receiver it was built in, since the
  constructor hands back a copy. 999 leaks before, 0 now; nine recorded
  cases now free it. Guard Malloc and the ASan suite are clean.
  `tests/runs/lent` (its callees recurse so that clang `-O1` keeps the
  allocation) found 12,000 leaks without the fix. Case:
  `LentCopyTakeTest/aTemporaryLentToATakeIsFreed`.
- ✅ *(found and fixed 2026-12-08)* **A borrow a call returns could be
  changed.** `func view(): Box& = shared` lends a `fin` global, and the
  checker took `var a = view()` as a value of `a`'s own: `a.n = 2`, a `!`
  argument or a mutating method then changed `shared`. `bump(view())`,
  `view().n = 5`, `holder.peek().n = 6` and `view().grow()` were accepted
  the same way, and so was a `fin` or `let` holding the borrow. The
  Engine's tests wrote through `storageOf<T>`'s shared fallback storage
  like this. Now a call (or a static cast to a borrow type) that returns a
  shared borrow is checked as the borrow it is: nothing is written or lent
  exclusively through it, through a binding that holds it, or through a
  member or element of either. `fin a = view()` and `let a = view()` hold
  the borrow; `var` and `val`, and a binding declared with an owning type,
  need `.clone()` for a type that is not `Copy`, and a `Copy` value is
  copied. Passing or returning it by value is refused the same way.
  `let r: Box& = view()` is accepted (it was refused as a temporary). Cases:
  `SharedBorrowWriteTest` (`nothingChangesThroughABorrowACallReturns` and
  seven more).
- ✅ *(found and fixed 2026-12-08)* **A binding declared with an owning type
  shared the mutable borrow a call lends.** `var copied: Counter =
  counterOf(bag)` (`func counterOf(b: Bag!): Counter!`) bound the borrow
  itself, so `copied.n = 9` changed the bag; it is a copy now. With no type
  written, only `let` holds such a borrow (DIP: a mutable borrow is held by
  `let`); `var`, `val` and `fin` are refused and the error names `let` and
  `.clone()`. Errors about what a call lends name the call as written, an
  `inline func` included (`slotOf<Int>()`, not the `slotNamed<Int>(…)` it
  expands to), and the borrow at the caller's type (`Slot<Int>&`): compile-time
  folds are now kept in every compile, and carried across the folding passes.
- ✅ *(found and fixed 2026-12-09)* **One call could borrow a value mutably
  through one argument and again through another.** With `func
  copyInto(target: Box!, source: Box&)`, `copyInto(box, box)` was accepted,
  and so were `both(box, box)` (two `!` parameters), `box.takeFrom(box)` (a
  `!` receiver), a declared `ctor .(target: Box!, source: Box&)`, a pack of
  `Box!`/`Box&` fields built from one `box`, and `box += box` (`oper+=
  !.(rhs: Self&)`): only a written `box.!`/`box.&` was checked. Now every
  argument a call borrows - through its parameter, its field or what is
  written - is compared with the others, the receiver and an in-place
  operator's operand included: one that borrows mutably may reach nothing
  another one reaches. `box` holds `box.value`; `pair.left` and
  `pair.right` are apart, and so are `values[0]` and `values[1]`, but not
  `values[i]` and `values[j]`. The error names both arguments and their
  parameters. A value passed by copy (`setTo(box, box.value + 1)`) is read
  before the call and stays accepted, as do two shared borrows. The Engine's
  `Composition!.findChild` hands `keyedIn` its own `self.rootChildren` and is
  refused now (`azora-ui/src/compose.az:259`). Cases:
  `CallArgumentAliasingTest` (16).
- ✅ *(found and fixed 2026-12-09)* **An argument that borrowed implicitly
  was not checked against a live borrow, nor against a `take` or `lend` in
  the same call.** `let r: Box& = box.&` then `change(box)` (`target: Box!`)
  and a later read of `r` was accepted while `change(box.!)` was refused,
  and so were `box.grow()` (a `!` receiver), `box += other`, a pack built
  with a `T!` field from `box`, and `both(box.&, Box(bumped(box)))`. An
  argument a call borrows mutably - by its parameter, its field or as the
  receiver - is now refused while a shared borrow of the same value is live,
  held by a binding or written earlier in the statement, as a written `.!`
  is; one that ended (a binding of an inner block) does not count. In one
  call, a `take` or `lend` argument may reach nothing another argument
  borrows or is given: `keep(box, take box)`, `keepPair(take pair.left,
  pair)`, a pack `View(box, take box)`, `lendBoth(lend box, box)` and
  `twoLends(lend box, lend box)` are refused; `keep(pair.left, take
  pair.right)` and `keep(box.clone(), take box)` stay accepted. Measured: no
  case, std test or Engine template changes verdict. Cases:
  `CallArgumentAliasingTest` (8 more).
- ✅ *(found and fixed 2026-12-09)* **A borrow a call lent was not traced
  to its origin.** `self.keyedIn(self.childLists().values[at].list, …)`
  (`func !.childLists(): Storage<Children>!`) handed `keyedIn` its receiver
  mutably and something that receiver lends, and passed. What a call lends
  is now traced to the arguments its origin fence names (every borrowed one,
  the receiver included, when it names none), and an argument reached
  through it meets the call's other arguments as one that reaches all of
  that origin does; a lent `T!` counts as a mutable borrow. Refused:
  `holder.setFrom(holder.innerOf().box)`, `holder.setFrom(holder.peek())`,
  `setFrom(holder, boxOf(holder))`, `holder.readWith(holder.boxOf())`
  (shared receiver, lent `Box!`) and `copyInto(b, either(a, b))`; accepted:
  `copyInto(b, first(a, b))` with `first(…): Box&|a|`, and a borrow lent
  from another value. The Engine's `azora-ui/src/compose.az:261` and `:354`
  are refused now, beside `:259` (owner's rule, 2026-12-09: "C for now").
  Cases: `CallArgumentAliasingTest` (5 more).
- ✅ *(found and fixed 2026-12-10)* **A lent value that is not `Copy` was
  freed by the callee.** `func inspect(h: return Handle)` kept the
  `defer { __purge(h) }` every owned parameter gets, so after
  `inspect(lend h)` the caller read a freed value: `azora run` reported
  `no method 'index' on null`, the native build ended with SIGSEGV. A lent
  parameter is now passed as an exclusive borrow is (`refParams` and
  `exclusiveParams`, free functions and methods): the caller keeps the value
  and frees it, and what the callee writes into it reaches the caller. The
  owner renamed the marker the same day (`x: return T` → `x: lend T`, so the
  declaration and the call say the same word) and forbade giving a lent value
  away: `take h`, `take h.inner` and `take b.names[0]` inside the callee are
  refused, since nothing would be left to come back. Cases: `OwnershipTest`
  (`aLentParameterCannotBeGivenAway`, renamed from
  `aLentParameterMayBeGivenAway`, and 2 new); program `tests/runs/lending`
  (run, native, wasm, leaks).
- ✅ **Compare borrows lent by two calls** (#42). A single return of a
  stored field, including nested fields and method receivers, identifies its
  path within the sole origin. Ambiguous returns keep the whole origin.
  The package interface keeps the marked declaration and invalidates it on
  a body edit. See `CallArgumentAliasingTest` and `tools/test-incremental.py`.
  This compares returned loans. Effects during evaluation of later
  arguments are a separate check.
- ✅ *(found 2026-12-09, closed for #197)* **An owner can be written while a
  shared borrow of it is live.** `let r: Box& = box.&` then `box.value = 3`
  was accepted, and `r` read the write; `box = Box(7)` left `r` naming a
  box `box` no longer held. A field write, an index write and a replacement
  of the owner are refused while that shared borrow is live. The write is
  accepted again once the borrow's scope has ended. Case:
  `anOwnerCannotBeWrittenWhileASharedBorrowIsLive`; program
  `tests/runs/shared-borrow-freezes-owner`.
- ⬜ **A later argument's own call can move or change what an earlier
  argument borrows** (found 2026-12-09): `keep(box, consume(take box))` and
  `show(holder.boxOf(), replace(holder))` (`replace(h: Holder!)` writes
  `h.box`) are accepted; the per-call check compares a call's own arguments
  only.
- ✅ *(found and fixed 2026-12-09)* **A generic function's arguments were
  not checked against its parameters.** With `func<T> twice(value: T, n:
  Int): T`, `twice(1.5, power)` (`power: Double`) was accepted, while a plain
  `func plain(n: Int)` refused it; std's `pow(1.5, 2.25)` (`func<T>
  pow(value: T, exp: Int)`) computed 1.5² in `azora run`. Each argument of a
  generic call is now checked against its parameter as the call's bindings
  make it, with a plain call's message (`arg 2 of 'pow': expected Int, got
  Double`): a parameter written without `T`, one written with it
  (`same(wide, narrow)` binds `T` to `Long` and refuses the `Int`), each
  argument a variadic parameter takes, and a call that states its type
  arguments (`twice<Double>(1.5, power)`). A literal still takes the
  parameter's width (`pow(2.0, 3)`, `same(3, wide)`, a `Short` parameter's
  `70`). Measured: no case, std test or Engine template changes verdict.
  Cases: `GenericSoundnessTest` (`aGenericCallChecksItsPlainParameters` and
  three more).
- ✅ *(found and fixed 2026-12-09)* **A generic method's arguments were not
  checked against its parameters.** `func<T> Holder&.twice(value: T, n:
  Int): T` accepted `h.twice(1.5, power)` with `power: Double`, as a generic
  function did, and so did a spec's generic member (`s.scaled(1.5, power)`).
  A parameter written without the member's own type parameters is checked
  by its declared type, the receiver's included (`b.pairWith(1.5, power)`
  for `again: T` on a `Box<Int>`); one written with them is checked once the
  call binds them, written type arguments first (`h.twice<Double>(…)`,
  `h.same(wide, narrow)`). Measured: no case, std test or Engine template
  changes verdict. Cases: `GenericSoundnessTest`
  (`aGenericMethodChecksItsArguments`,
  `aGenericMethodReadsALiteralAtItsParametersWidth`).
- ✅ **A collection literal takes its element width from another argument
  (#43).** With `wide: Long`, `lastOf(wide, [1, 2, 3])` reads the elements
  as `Long`. A later argument with a known type can supply the width without
  running early. This applies to functions, methods and pack construction.
  See `tests/runs/collection-argument-widths`.
- ✅ *(2026-12-25)* **A generic method's result was not typed by its
  bindings**: `println(h.twice(d, 3))` (`d: Double`) printed `<value>` natively
  and raw bits on WebAssembly, and a spec's generic member returned its `U`
  unsubstituted. The call binds the result as it does the arguments, and what
  comes before a closure gives its parameters their types in `apply(3, { v ->
  v + 1 })`, whose result only the closure says. `tests/runs/generic-own-members`.
- ✅ *(found 2026-12-09, closed for #199)* **A call folded at compile time
  skips its argument checks.** With `func plainI(n: Int): Int = n`,
  `println(plainI(2.5))` was accepted and printed 2, and `plainE(70000)`
  (`n: Short`) printed 4464: CTCE folded a call of constants before the
  type resolver saw it. A folded call now answers for its arguments
  before it is replaced; one the resolver refuses stays written and is
  reported where it is. The same check covers an `inline` or `deepinline`
  function whose body is put in place of the call, including one whose
  argument is a local rather than a constant. Cases:
  `CtfeCallArgumentTest`; program `tests/runs/inlined-call-arguments`.
- ✅ *(found and fixed 2026-12-09)* **std `pow` was wrong for a `Double`
  base off the interpreter.** `pow(2.0, 3)` printed 8.0 in `azora run` and
  0.0 on WebAssembly, and LLVM refused the program (`LLVM cannot apply MUL
  to Any yet (in 'pow')`), for an `Int` base too; `if exp == 0 { return 1 }`
  handed back an `Int` where `T` is promised (`fin r: Double = pow(d, 0)`
  printed `1`). Its body is compiled once over erased slots, and `result *
  value` applied the slots' own arithmetic: none on LLVM, the integer one
  on WebAssembly. A type parameter bounded by `Number` now computes through
  a witness, as `Equal` and `Order` compare (GENERICS_DIP §21.3): `+ - * /
  %` and unary `-` on its values call `__witness_add` … `__witness_negate`,
  one branch per type its descriptor names, and an integer literal read as
  it (`return 1`, `var acc: T = 0`, `acc = 1`, `x * 2`, `if c then 1 else
  x`, a literal compared under `Equal`/`Order`) is converted by
  `__witness_number`. A generic call's result inside generic code is known
  as its `T` (`mixed(x) + mixed(x)`). A pack keeps no `Number` descriptor
  field: `Vec<T, N> where T is Number` keeps its layout. std's `pow` now
  declares `where T: Copy, T: Number`. Cases:
  `GenericSoundnessTest/aStdPowReadsItsLiteralExponentAsAnInt`,
  `WitnessExecTest/aNumberBoundComputesAsTheConcreteType`; program
  `tests/runs/pow` (`Int`, `Long`, `Float` and `Double` bases, exponent 0,
  a generic caller) prints the same on the three targets.
- ⬜ **std's other numeric generics compute on erased slots** (found
  2026-12-09): `min`, `max`, `abs`, `clamp`, `sign`, `factorial`, `gcd`,
  `lcm`, `isEven`, `isOdd`, `sum`, `sumReal`, `product` and `fib` are
  unbounded `func<T>`. With `Double` arguments LLVM refuses them (`LLVM
  cannot apply GT to Any yet (in 'max')`) and WebAssembly uses the integer
  operations on the bits: `abs(-2.5)` prints -2.5 and `sumReal([1.5,
  2.5])` 0.0 (4.0 in `azora run`). Each needs the bounds `pow` now has
  (`Number`, and `Order` or `PartialOrder` where it compares).
- ✅ *(2026-12-26)* **A by-value `Copy` parameter's field write reached the
  caller's pack** (#45): `func kept(k: Keep, x: Pt) { k.p = take x }` called
  as `kept(k, Pt(5))` left `k.p` set in the caller, and natively the value it
  replaced leaked. A parameter given by value is the callee's own, so the
  change is made on a copy: in a function, a method, a receiver `.name()`, a
  closure, generic code (`T: Copy`), a tuple, a vector, and a pack seen
  through a spec. The callee copies only a parameter it changes; one it only
  reads is still lent. Refusing the write was the other answer: it would have
  made a `Copy` bound take a capability away (an owned parameter may be
  changed), and a spec-typed parameter cannot say whether its pack is `Copy`.
  A change that nothing reads is a warning, `the change to 'p' is lost`, with
  the borrow to declare instead. std's `shuffle` and `sample` drew from the
  caller's generator only through this, and take `rng: Random!` now.
  `tests/runs/given-copies` (leak checker), `given_parameters_test`,
  `package_interface_test/aPackAPrecompiledFunctionChangesThroughAViewIsACopy`.
- ✅ *(2026-12-24)* **A `T?` field was not a drop field**: generic code that
  overwrites one leaked the old value (found 2026-12-07), and `self.it = null`
  in it was not valid LLVM. The value is destroyed when it is replaced and
  with its pack. `tests/runs/optional-fields-generic` (leak checker).
- ✅ *(2026-12-25)* **`null` given to a `T?` field in generic code was a present
  null, and a wide `T?` had one cell for all its copies** (#46): `self.v = null`
  left `self.v != null` true natively and on WebAssembly; a `Cell<Cent>` leaked
  its cell natively, and a copy of it read freed memory; `Cell<Double>(4)` held
  the bits of an integer. `tests/runs/optional-fields-wide`.
- ✅ *(2026-12-25)* **Generic code handed out the value it only read**: a `T?`
  of a `T: Copy` bound to a name, returned, given to a constructor or chosen by
  `if`, `??` or `catch` was the same block as the place it came from, which
  then freed it. Such code is copied per type now, and a generic call's result
  inside generic code is an erased `T` there too (`expected (Any, Any) but got
  (T, Any)`). `tests/runs/generic-optional-copies`.
- ✅ *(2026-12-25)* **A closure that generic code returns was called as another
  type**: `func<T> giver(x: T): () -> T = [x] { x }` called with a `Double` or a
  `Cent` gave a wrong number natively and trapped on WebAssembly. A generic
  function or member that answers a closure in terms of its `T` is copied per
  type. `tests/runs/generic-returned-closures`.
- ✅ *(2026-12-25)* **A value only read from leaked when it was a `clone()`, a
  moved field handed back by generic code, or a generic pack put into a tuple or
  an array by the function it was given to**: `p.clone().x`,
  `cell.lift() != null`, `two(Slot(3)).0.v`. `tests/runs/values-read-once`.
- ✅ *(2026-12-08)* **A free generic function that keeps an argument on one
  path only destroys it on the other**, through its own hidden descriptor
  (`func<T> putIf(b: Box<T>!, x: T, yes: Bool)`; counted in the 3,000
  above, 0 now; `aGenericFunctionDestroysWhatItDoesNotKeep`).
- ✅ *(2026-12-26)* **A package interface did not say which members hand back an
  old value**, so generic code of a program built over a precompiled package
  (the Engine) did not destroy one it dropped, which leaked (found
  2026-12-07). The interface now names the functions whose erased result is
  always the caller's. Unit test
  `anOldValueAPrecompiledMemberHandsBackIsItsCallers`.
- ✅ *(2026-12-24)* **A call's result dropped as a statement was never freed**,
  generic or not (`mkPt()`, `mk(Pt(3))`; found 2026-12-07).
- ✅ *(2026-12-25)* **A generic closure's captures were never freed** - a
  captured `Pt` as much as a captured `Cent` (found 2026-12-07).
  `tests/runs/generic-returned-closures`.
- ✅ *(measured 2026-12-24)* **A variadic `ArrayList` construction leaked its
  argument array** (32 bytes, `.()` included; found 2026-12-07). It no longer
  does.
- ✅ *(2026-12-16)* **A string template leaked natively, and on
  WebAssembly**: `var s = "x${i}"` in a loop of 1000 left 2000 blocks, the
  number's text and the joined string (found 2026-12-10). A template, a `+`
  on strings and a vector's text now free each converted part and each
  partial result once it is joined on, and `println`, `print` and `trace`
  free text built only for them (`TextPiece` in both code generators). A
  local whose initializer builds text, and which nothing keeps, is freed at
  every way out of its block (`src/ir/text_cleanup.cpp`, run by both code
  generators once constants are folded); a function that only reads its
  `String` parameter counts as not keeping it, recursion included.
  WebAssembly also frees the text of the reals, unsigned numbers and
  characters it prints. `tests/runs/templates` (leak checker),
  `templates-heap` (WebAssembly's heap stays put) and `templates-kept` (text
  something still holds is not freed).
- ✅ *(2026-12-24)* **Text something holds had no owner and leaked**, natively
  and on WebAssembly: kept in a field, an array, a list, a map, a tuple or as a
  `T`, captured by a closure or given to one, handed back by a function that
  may answer what it was given (`envOr(name, fallback)`), written through a
  `String!` parameter, read in a `defer`, made by a task or given to a
  `bridge .C` function. A `String` is still `Copy` and shares its pointer; the
  block now counts its owners in its header. Whatever keeps one is an owner
  more (`__azora_text_keep`, `$__text_keep`), whatever lets go one less, and
  the last frees it. A call counts nothing: an argument is the caller's until
  the call returns, a result the caller's to free (`src/ir/text_cleanup.cpp`,
  run by both code generators). A constant is told apart by its address - odd
  natively, below the heap on WebAssembly - and never counted. What it costs:
  storing a text that is already kept takes 5-7 ns more; building text, lists
  and maps take what they took. Of the Engine's 22 tests, 17 lost memory and 6
  still do: packs and what they hold, and buffers the Engine frees by hand
  (`world-partition` 240,165 blocks before, 2,722 now; `forge` 135,063 and
  1,455). `tests/runs/texts-{owned,owned-native,
  owned-heap,replaced,taken-out,generic,tasks,addresses,exported}`.
- ✅ *(2026-12-24)* **An enum value compared by address relied on the linker**:
  a value is the address of its variant's name, and a program built from
  several modules had that name in each. They were one only where the linker
  joins equal C strings. The name is now one symbol in the whole program
  (`@__azora_variant.<name>`, `LlvmUnits`). `tests/runs/enums-in-parts`, run
  in the new way `parts` of `tools/run-programs.sh`, which links a program
  from modules compiled on their own.
- ✅ *(2026-12-24)* **Removing from a set left its last element twice in the
  storage**, destroyed twice once it owned memory.
  `tests/runs/set-removals`.
- ✅ *(2026-12-26)* **A `defer` in a loop read the last turn's locals** natively
  and on WebAssembly (found 2026-12-24): `for i in 0..<3 { fin name =
  "turn ${i}"; defer { println(name) } }` printed `turn 2` three times. A
  function with such a `defer` now lists what it reaches, with what the
  variables the `defer`s look at held as each turn ended
  (`src/ir/deferred.cpp`); any other keeps a counter for each `defer`. What a
  `defer` in an inner block looks at stays until the function ends: it was
  destroyed with its block, and read after that on every backend. A failure a
  `try` catches destroys what the blocks it leaves hold before the `catch`
  runs; it did as the function ended, natively for the last turn only.
  `tests/runs/defers-in-loops`, `tests/runs/caught-failures`.
- ⬜ **A pack made in either branch of an `if` and lent to a call leaks**
  natively (found 2026-12-24): `sum(if c then a.clone() else b.clone())`. One
  made in only one of them does not.
- ⬜ **A `String` an exported function answers has no owner** (found
  2026-12-24): the C host cannot free it (BRIDGE DIP §6).
- ⬜ **A call given `p!` keeps `p` borrowed though it answers a number** (found
  2026-12-24): after `fin a = inc(p!)`, reading `p.x` is refused as "a mutable
  borrow of it is active".
- ✅ *(2026-12-16)* **A pack given to a parameter of spec type leaked the view
  it was seen through**, natively and on WebAssembly: `a == b` on two
  `ArrayList`s left 48 bytes (8 on WebAssembly) each time, since `oper
  ==(rhs: List)` is given a `{ type, address }` box made at the call, which
  nothing freed. `SpecViews` (`src/ir/spec_views.h`) finds the spec parameters
  a callee only looks at - a function's, a member's called through a spec, a
  closure's. Such a view is a slot of the caller's frame natively and
  part of the pack on WebAssembly. The pack stays its owner's. A
  package interface records the same (`looks`). 1,000 calls: 1,000 boxes
  before, 0 now. `tests/runs/spec-views` (leak checker), `spec-views-heap`
  (WebAssembly's heap stays put) and `spec-views-kept` (a view something still
  holds is not taken back).
- ✅ **A pack holds the spec view a callee may keep (#58).** Local names,
  returned borrows, stored views and tasks share the pack's lifetime. On
  WebAssembly a later argument can fail without leaving a box behind.
  `tests/runs/spec-views-kept` and `tests/runs/spec-views-heap`.
- ✅ *(2026-12-17)* **A `Copy` pack passed by value to a spec parameter that
  keeps or returns it was freed twice**: `func same(s: Shape): Shape {
  return s }` crashed on `same(b)` natively and trapped on WebAssembly, and
  under `azora run` a change to the result changed `b` (found 2026-12-16). The
  view pointed at the caller's own pack, so what the callee made of it and the
  caller each destroyed it. The ownership pass now asks `SpecViews` what the
  callee does with the view: one that only looks at it is lent the caller's
  pack as before, with no copy and no allocation; any other is given a pack of
  its own, a copy of one the caller holds. A pack built for the call
  (`same(Box(2, 3))`) was freed while the result still saw it, since its own
  address and not the view's was compared with the result. Free functions,
  members, members called through a spec, constructors, operators, closures'
  captures and tasks, from a precompiled package too.
  `tests/runs/spec-views-given` (leak checker, WebAssembly),
  `aPackAPrecompiledFunctionKeepsIsItsOwn`.
- ✅ *(2026-12-26)* **A by-value spec parameter kept on some paths is destroyed
  on the others (#48).** After `if keep then self.held = take s` the function
  that was given `s` destroys it where it did not take it, on an early return
  too, and so does a member called through a spec. A closure is told with each
  call whether it is given the value or lent it, as it is for a pack, so one
  that only looks at a `Shape` beside one that keeps it leaks nothing.
  `tests/runs/spec-kept-sometimes`.
- ⬜ **A closure can take what it was only lent** (found 2026-12-26): `give(h)`
  with `let give = { s: Shape -> self.held = take s }` is accepted without
  `take h`, and `h` is freed twice. So is a pack that is not `Copy`. The call
  has to ask for `take h` where the closure may keep it, which its type does
  not say.
- ✅ *(2026-12-22)* **A closure that keeps or returns a by-value `Copy` pack
  freed it twice**: `let hold = { b: Box -> Holder(take b) }` crashed on
  `hold(a)` natively and trapped on WebAssembly, and under `azora run` a
  closure that returned its pack shared it with the caller (found
  2026-12-17). The ownership pass lowered a closure's body with no lent
  parameters, so what it kept was the caller's own pack. A closure is now
  lent a `Copy` pack given by value, as a named function is: its body copies
  what it keeps or hands back (`take b` takes a copy), and a call through a
  function value frees a pack built or moved for the call after it. The
  closure type is unchanged, and a closure that only looks at its pack
  allocates nothing. A closure's spec parameter is given a pack of its own
  where some closure of the program may keep the view at that position
  (`SpecViews`), and is lent the caller's otherwise. Closures passed to
  functions, stored in fields, given closures, made or called by a
  precompiled package, and called by generic code over its own slots
  (`forEach`). `tests/runs/closures-lent` (leak checker, WebAssembly),
  `closures-lent-generic`,
  `aClosureAPrecompiledPackageMakesOrCallsCopiesTheCopyPackItKeeps`.
- ✅ *(2026-12-24)* **Generic code that gave a closure a pack it owns leaked it
  natively**: `apply(a, { b: Box -> Holder(take b) })` for `func<T> apply(x: T,
  f: (T) -> Holder): Holder = f(x)` leaked a `Box` per call (found 2026-12-22).
- ✅ *(measured 2026-12-24)* **A pack moved into a named function's lent `Copy`
  parameter leaked natively** (`hold(take a)`, `look(take c)`,
  `hold(Box(3, 3)).box.h`; found 2026-12-22). It no longer does.
- ✅ *(2026-12-22)* **The ownership pass did not reach into `${}` and
  `defer`**: a call there that kept a `Copy` pack (`"${append(l.!, b)}"`,
  `defer { store.put(b) }`) kept the caller's own, freed twice natively, the
  `defer` on WebAssembly too, and shared with the caller under `azora run`
  (found 2026-12-17). A call in a template, a `defer` body, a `when` pattern,
  a trace, a set, map or variant literal, a tuple access or a spread now gives
  its arguments as anywhere else: a `Copy` pack the callee keeps is a copy, and
  one built for the call goes after it. A function that hands a parameter to a
  keeper only there keeps it too. A local of a `defer` body goes where its
  block ends, since a `defer` inside one would never run.
  `tests/runs/templates-defer-calls`, `tests/runs/templates-defer-owned`
  (leak checker).
- ✅ *(2026-12-22)* **A pack assigned to a local of spec type was stored
  without its view natively**: after `s = a`, `s.area()` was 0 (found
  2026-12-17). LLVM's assignment stored the value as it came, where a
  declaration converts its initializer to the local's type; an assignment now
  converts it the same way, for locals, parameters and closures' parameters
  and captures. Who owns what was already right: a `Copy` pack its owner still
  holds is copied, a taken one becomes the local's, and the value replaced is
  destroyed once. `tests/runs/spec-assign` (leak checker).
- ⬜ **Assigning a whole value to a `!` parameter does not reach the caller**
  natively or on WebAssembly: after `func reset(b: Box!) { b = Box(9, 9) }`,
  the caller's `Box` is unchanged, while `azora run` replaces it; a spec
  parameter the same (found 2026-12-22).
- ⬜ **A `Copy` pack given to a `Box?` parameter that returns it is freed
  twice**, natively and on WebAssembly (found 2026-12-17).
- ✅ *(2026-12-25)* **An operator asks for the operand it takes by value
  (#59)**, as a call does: `bag + name`, `bag += name`, `bag[name]` and `bag <
  name` need a borrow in the declaration, a `take` or a clone when `name` is
  not `Copy`. Both sides destroyed it (found 2026-12-17). Equality on std's
  maps and sets took the other side that way and now borrows it.
  `anOperatorAsksForTheOperandItTakes`, `tests/runs/operator-operands`.
- ✅ *(2026-12-26)* **A pack built for an `async` call was freed before the task
  read it (#60)**, natively: `let t = later(Box(2))` (Guard Malloc; found
  2026-12-17). The call lent it, as an ordinary call does, and the task read on
  after the call was over. A task owns a copy of a `Copy` pack or tuple it is
  given now; one it was lent also showed what its caller wrote there later, on
  every target. `tests/runs/tasks-own-arguments`.
- ⬜ **What a task answers has no owner until it is bound** natively: `(await
  t).n`, `await mo()` alone and a task nobody awaits leak it, and awaiting one
  task twice binds one value twice, which is then freed twice (found
  2026-12-26). What a second `await` means is not decided
  (`CONCURRENCY_DIP.MD` §9).
- ⬜ **An `async` generic function or member is not awaited as a task**: `await
  gen(3)` of `async func<T> gen(b: T): T` and `await s.ask(2)` are refused with
  "await requires a task, got Int" (found 2026-12-26).
- ✅ *(2026-12-22)* **`is` on a spec value was wrong everywhere**: for `s:
  Shape&`, `s is Box` was true for a `Dot` under `azora run`, false for a
  `Box` on WebAssembly, and crashed natively (found 2026-12-17). The test was
  written for variant enums, whose value begins with its case's name, while a
  spec value is a `{ type, address }` view; `azora run` answered true for any
  pack. The view's type id is now compared with the pack's, and the
  interpreter compares the pack's own type. `s is Named`, another spec, holds
  for each pack that implements both, which the IR lists. WebAssembly's `when
  s { is Box -> … }` compared `s` with the test's result instead of taking it.
  `tests/runs/spec-is` (leak checker).
- ✅ *(2026-12-26)* **`is` on an `Any` value failed in compiled code**: `a is
  Dot` crashed natively and did not assemble for WebAssembly, since an erased
  slot holds the pack itself and no type (found 2026-12-22). A function that
  asks what its `T` or its `Any` holds is now called through copies made for
  what each call gives, as generic code that computes with a `T` is, and a
  `fin a: Any = 3` remembers what it was given. `x is T` asks for the `T` of
  the copy. A `when` with `is` branches reads its subject once: `when made() {
  is Box … is Own … }` called `made` for every branch. `tests/runs/type-questions`.
- ⬜ **An `Any` that was stored has no type in compiled code**: `is` and `as?`
  on an `Any` read from a field, a list or a reassigned `var`, in a closure's
  parameter, or in a member a spec's table names, is refused by both compiled
  targets ("cannot tell whether an 'Any' is a Box yet"), where `azora run`
  answers it. The slot would have to carry a type id (found 2026-12-26).
  Under `azora run` an enum's case kept in such an `Any` is a `String`.
- ⬜ **A member of a spec nothing implements cannot be compiled**, natively or
  for WebAssembly ("LLVM cannot call '.area' on Shape yet"), though such a
  call is never reached. A package that declares a spec for its users to
  implement therefore gets no interface and is compiled with every program
  (found 2026-12-17).
- ✅ *(2026-12-18)* **A pack given to a generic parameter whose `T` is a spec
  was not seen through it in compiled code**: `each<Shape>(a, { s -> s.area()
  })` was 0 natively, and a `Hold<Shape>` built from a pack crashed natively
  and trapped on WebAssembly (found 2026-12-16). Generic code is erased, so the pack
  reached it bare where the spec's code reads a `{ type, address }` view. The
  call, where `T` is known, now makes the view: for a function's or
  constructor's argument, a member's, a value stored into a `T` field and each
  argument of `...xs: T`, whether `T` is written or inferred. `SpecViews`
  judges the erased parameter as it judges a spec parameter: a view the callee
  only looks at is a slot of the caller's frame, and a `Copy` pack the caller
  still holds is copied for a view that may be kept. `tests/runs/spec-views-generic`
  (leak checker), `spec-views-generic-held` (WebAssembly),
  `spec-views-generic-variadic`. On WebAssembly `each<Shape>(…)` still traps,
  since its closure is called through `(T&) -> Int`: that belongs to the
  closure entry below ("A closure with a 16-byte parameter or result…").
- ✅ *(2026-12-18)* **An `if` of two packs that share a spec takes its first
  branch's type in compiled code**: `area(if big { square } else { circle })`
  read the circle as a square natively and on WebAssembly. An `if`, and a
  `when` (a chain of them), is now the spec the place its value goes to names
  (an argument, a member's or a closure's, `let`/`fin`, a return or `=` body,
  a field), each branch seen as that spec, and the ownership of each branch is
  judged at its own type. A callee that only looks gets one view for whichever
  branch runs, so nothing is boxed for it or left behind. Where nothing names
  a spec, two different packs are an error that asks for one, as a literal's
  elements are (GTC DIP §5.6, Generics DIP §9.3). `tests/runs/spec-branches`
  (leak checker), `tests/runs/spec-branches-heap` (WebAssembly heap),
  `SpecBranchTest`.
- ✅ *(2026-12-24)* **A pack built in a branch of an `if` lent to a call leaked
  natively**: `lent(if c { Square(1) } else { a })` (found 2026-12-18). So did
  one behind a `??` or a `catch`.
- ✅ *(measured 2026-12-24)* **Assigning a field of spec type leaked the value
  it replaces** natively (`frame.shape = Circle(i)`; found 2026-12-18). It is
  destroyed, and its `dtor` runs, natively and under `azora run`.
- ✅ *(2026-12-24)* **A member called on a returned spec value leaked it**
  natively: `pick(i).area()` where `pick` returns a `Shape`, and `pick(i) is
  Box` (found 2026-12-18).
- ✅ *(2026-12-25)* **A pack is accepted where an optional spec is declared
  (#62)**: a local, a parameter, a field and a result of type `Shape?` take a
  `Square`, owned or borrowed, as one of type `Shape` does, and its view is
  freed with it. `tests/runs/optional-spec`. An optional parameter tested for
  null is now narrowed in compiled code too, where a call on it was refused;
  `tests/runs/optional-parameter-narrows`.
- ✅ *(2026-12-26)* **An array made for a bridge function that borrows it was
  never freed natively**: `fromChars(toChars(text))`, and so each `Infinity` or
  `NaN` a program printed. `tests/runs/lent-to-a-bridge`.
- ✅ *(2026-12-24)* **WebAssembly never destroyed a buffer's elements**, so
  lists and maps of owned values grew the heap for any element type
  (`HashMap<Int, Pt>` too), nor packs and arrays lent to a call. A block's
  header says what it holds, and freeing it destroys that: 3,000 rounds of a
  list and a map of 50 packs, and 100,000 calls given an array and a pack,
  leave the heap as it was (59 and 46 pages more before).
  `tests/runs/wasm-heap-stays`.
- ✅ *(2026-12-26)* **`Quad` did not link natively**: LLVM calls the soft-float
  helpers of a runtime library (`___netf2`, `___trunctfdf2`) that macOS does not
  have. A program that uses a `Quad` now carries binary128 arithmetic of our
  own, in integer operations, correctly rounded: `+ - * / %`, comparisons, and
  conversions with every integer and real type. `tests/runs/quad`;
  `tools/quad-runtime-check.py` checks it against exact fractions. The
  optimizer no longer folds a `Quad` sum in `Double`s, and `-0.1` keeps its
  digits.
- ⬜ **`azora run` and WebAssembly compute a `Quad` as a `Double`** (found
  2026-12-26), so `9007199254740993.0 as Quad as Long` is one less there than
  natively. `azora run` does not round a `Half` either (`65519.0 as Half` stays
  65519.0, natively 65504.0), and a `Half` literal does not assemble on
  WebAssembly.
- ✅ *(2026-12-07)* **Generic code can put one `T` into two owners, and LLVM then frees it
  twice.** `func<T> twice(x: T): Pair<T> { return Pair<T>(x, x) }` and
  `dst.item = src.item` pass the checker; `twice(Pt(3))` crashes under
  AddressSanitizer (double free when `Pair<Pt>` is dropped).
  *(re-checked 2026-11-19)* This needs no new decision. OWNERSHIP_BORROWING_DIP
  §20 already gives the rule: a type parameter with no capability is moved by
  a by-value use (`return take value`), and duplicating one needs `where T:
  Copy` (or `.clone()` under `where T: Clone`). The checker does not apply it
  to type parameters. Enforcing it is the fix, and the item above depends on
  it (a keeper may free what it keeps only once a `T` cannot have two owners).
  *(Measured 2026-11-19, then reverted.)* The check is one line in
  `TypeResolver.checkByValueTransfer`, which returns early for any type
  parameter; it can read the declared parameter with `typeParamOf` and accept
  it only under a `Copy` bound. With it, `twice` is refused as it should be,
  and **190 sites in std** stop compiling: sorts, searches and merges that
  copy array elements, `Map` rebuilds, the variadic list constructors,
  `random`'s shuffle, `reactive`, `range`. `String`, the numbers and
  field-wise packs are `Copy`; `ArrayList` and anything with a destructor are
  not. Each site needs `where T: Copy`, a `Clone` bound with `.clone()`, or a
  `take` - a std API choice, so it waits for decision R-8 (§13). The
  matching IR half: an implicit copy of a `Copy`-bounded `T` has to clone
  through the descriptor (`Witnesses.bounds` gives `Copy` the `Clone`
  witness; `IrGenerator.withImplicitCopy` calls it), or `where T: Copy` code
  still aliases a pack (`twice` crashes under AddressSanitizer with `Pt`, which
  is `Copy`).
  *(2026-11-19, R-8 decided and started.)* Done: the IR half - `where T:
  Copy` gives the `Clone` witness, and an implicit copy of a `T` that has it
  clones (`twice` with `where T: Copy` runs clean under AddressSanitizer and
  on WebAssembly, `FoundationArgumentOwnershipExecTest`); list and set
  literals and variadic constructors move their elements (`take
  elements[i]`); `Set`'s `has`/`contains` borrow (`T&`), as `Map`'s lookups
  do. The check itself is reverted again: the sweep is **blocked** on R-10.
  Copies out of a borrowed collection (`Map.keys()`, `values()`, `entries()`,
  `putAll`, `getOrPut`, the sorted-map views) need a `Clone` bound, and they
  are spec members - a spec member takes no `where` clause, and an impl
  member may not demand more than its spec member (GENERICS_DIP §5.3).
  Two more gaps found: the check cannot see a `T` reached through
  `self.field[i]` (`_entrySnapshot` builds `MapEntry(self.keys[i],
  self.values[i])` - aliases - unflagged), and a `return` of a place the
  function does not own is never checked (`getOrPut` returns
  `self.values[index]`, which the map keeps). So the 179 sites (list, set,
  map 60, functional 25, algorithm 21, sort 14, math 12, reactive, random,
  search, range, generators, thread, sync, channel, convert) are a lower
  bound.
  *(2026-11-20)* R-10 is implemented (GENERICS_DIP §5.3: a spec member may
  bound its spec's parameters; `BoundPlacementTest`). Re-measuring with it,
  R-8 is a std ownership redesign rather than a sweep: besides the 179
  hand-offs, about **90 accessors** return a place they do not own (`Map.get`,
  `getOrDefault`, `getOrPut`, list indexing, `first()`…), which aliases a `T`
  exactly as `Pair<T>(x, x)` does, and reads through `self.field[i]` are not
  seen by the check. The accessors need decision R-11; the check stays
  reverted until std is swept with it.
  *(2026-11-20, R-11 decided: borrows.)* Done: `Map.get`, map `[]`,
  `firstKey`/`lastKey`/`lowerKey`/`floorKey`/`ceilingKey`/`higherKey`, `List`
  and `Set` `get` and `[]`, `Indexed.get`, `Deque.peekFront`/`peekBack` and
  `Slice` `[]` return a borrow of the stored value (`V&|self|`, `K&|self|?`);
  a borrowed `Int` or `String` reads as one in arithmetic, calls and
  bindings, on every backend (`ContainerBorrowExecTest`, also under
  AddressSanitizer). Next, and blocking the `Clone` copy-outs (`keys()`,
  `values()`, `entries()`, `getOrDefault`, `getOrPut`, `Guard.get`): **a
  member's bound on its type's parameter gets no witness descriptor.** A pack
  carries descriptors only for its own declaration's bounds, so `where V:
  Clone` on a `HashMap` member cannot clone a `V` on WebAssembly and panics
  `no Clone witness` for a `K` on the others. The descriptor has to be passed
  at the member's call site from the receiver's type, as a function's own
  bounds are (and through spec dispatch); giving `HashMap` a `V` descriptor
  instead would make every generic constructor of a map declare `V: Clone`.
  *(2026-11-20, built.)* A member's bound on its type's parameter now takes
  its descriptor from the call site, read off the receiver's declared type
  (generic code passes its own), and a call through a spec-typed value passes
  the spec member's (R-10) through the dispatch tables, so every
  implementation of such a member takes the same descriptors in the spec's
  order (`IrGenerator.initMemberWitnesses`). `getOrDefault` (`where V:
  Clone`), `getOrPut` (a borrow of what it stored, `where K: Clone`) and
  `Guard.get` (`where T: Clone`) are back on that footing
  (`MemberWitnessExecTest`). WebAssembly copies a `String` and a scalar
  through a clone now. Found and fixed on the way: a generic function bounded
  `V: Clone` that took a `HashMap<K, V>` failed with `parenthesized tuple
  types were removed` - the variadic monomorphizer refused the maps' `(K, V)`
  constructor type, naming a `Tuple<…>` that does not exist.
  *(2026-12-03 to 2026-12-07.)* The check is on. A by-value use of a `T`
  with no capability needs `take`; a duplicate needs `where T: Copy`, or
  `.clone()` under `where T: Clone`; a `return` of a place the function does
  not own is refused (return a borrow, `T&|self|`, or require `Copy`). Each
  arm of `if c then a else b`, and of a `when`, is judged as the value it
  stands for, and `acc = f(take acc)` gives the old value away before it
  binds the new one. `twice` is refused; with `where T: Copy` it runs clean
  under AddressSanitizer. Conditional conformance (GENERICS_DIP §17.8) came
  with it, since an `ArrayList` is `Clone` only where its `T` is: `impl Clone
  for ArrayList<T: Clone>`. A call or member that needs one is refused where
  its bound fails, naming the condition (`Box implements Show only where 'T
  is Shape'`). std is swept by R-8 and R-11: what builds a new collection from
  a borrowed one is `where T: Clone` (`sort`, `sortDescending`, `sortBy`,
  `mergeSort`, `merge`, `unique`, `reverse`, `shuffle`, `sample`, `slice`,
  `chunk`, `filter`, `distinct`, `rotateLeft`, `swap`, `fill`, `Map.keys()`,
  `values()`, `entries()`, `putAll`, `headMap`/`tailMap`,
  `firstEntry`/`lastEntry`, `List.subList`/`reversed`/`filter`,
  `Set.union`/`intersect`/`difference`/`filter`, the map and set `+`, `-` and
  slice operators); what hands a value over takes it (`delay(take ms)`, list
  and map constructors); `minOf`/`maxOf` return a borrow (`T&|arr|`),
  `Range.lower`/`upper` borrow and `Range.reversed` needs `T: Clone`,
  `reactive`'s `Read.value` borrows and `set`/`update`/`subscribe`/`observe`/
  `snapshot` need `T: Clone`; `pow`, `gcd` and `lcm` need `T: Copy`. Found and
  fixed on the way: a constructor's `where` bound gets its descriptors, by a
  call and by a literal; a declared ctor called without type arguments binds
  its pack's parameters from its arguments (`Bag(4, 5, 6)` is `Bag<Int>`),
  and its `where` clause is decided for them instead of being skipped; a
  computed property passes its member descriptors (`Range.reversed`);
  `.clone()` on a spec-typed value clones through the spec member's
  descriptor (on WebAssembly it failed with `cannot copy a Any`); a
  `typealias` field no longer makes a pack lose `Copy`; a `where` on a
  receiver function's member stays on that member; and the witness
  dispatchers are built until no new type is described (`ArrayList<String>`
  cloned under `T: Clone` panicked `no Clone witness`, since cloning it
  describes `String`). Cases: `TypeParameterOwnershipTest`,
  `TypeParameterOwnershipExecTest`, `ConditionalConformanceTest`,
  `BoundWitnessExecTest`; `BindingFromPlaceTest/aTypeParameterNeedsTakeCopyOrABorrow`
  and `BoundPlacementTest/aBoundOnAnImplementationMakesItConditional` changed
  their verdicts on purpose and their names with them.
- ✅ **Ownership through generic calls and containers** (#65). Calls through
  function values and array literals check what the callee or element owns.
  A generic pack is Copy only when the arguments it stores are Copy.
  Collection callbacks borrow the elements they inspect. Borrowed slots
  release their buffer without destroying the objects they show. An owner
  cannot receive an explicit borrow or a named allocation without a transfer.
  Returning a field of an owned parameter moves it when needed.
  Map derives Clone conditionally. Spec properties and slice operators can
  carry member bounds. A conditional view checks its arguments and explains
  a failed bound. Erased member calls select the concrete implementation at
  runtime. See \`tests/unit/given_parameters_test.cpp\` and
  \`tests/runs/ownership-witnesses\`.
- ✅ *(2026-11-18)* **LLVM: `b ?? 0` with `b: Cent?` gave `0`**: the
  fallback literal is read at what `b` holds (with the literal-arithmetic fix
  above).
- ⬜ **A closure with a 16-byte parameter or result, called through a generic
  function type, is wrong on LLVM and traps on WebAssembly.** `func<T> hand(x:
  T, sink: (T) -> Unit) { sink(x) }` called with `{ v: Cent -> println(v) }`
  prints the cell's address on LLVM; `func<T> later(x: T): () -> T = [x] { x }`
  returns garbage there; WebAssembly stops with `function signature mismatch`.
  The interpreter is right. *(2026-12-24: a 16-byte `!` parameter, which
  cannot be shared so either, is refused natively when the program is
  compiled.)* *(2026-11-20: broader than 16 bytes on
  WebAssembly - a generic member calling a `() -> T` closure given `{ Pt(11)
  }`, a pack result, traps with `function signature mismatch`; it is what
  keeps `getOrPut` off WebAssembly.)* Under the generics decision (§12.2, GENERICS_DIP
  §21.2: "calling convention differs by argument" requires specialization),
  the fix is an adapter where a closure over a 16-byte type becomes an erased
  function value, the way `dyn` thunks already convert operands.
  *(2026-12-18: on WebAssembly any closure whose parameters differ from the
  erased ones traps, both ways. `func<T> apply(x: T&, f: (T&) -> Int): Int =
  f(x)` traps on `apply<Int>(3, { v -> v + 1 })`: the closure takes an `i32`,
  `apply` passes the erased `i64`. A generic closure, whose `x: T&` is an
  `i64`, traps when generic code hands it to a caller that calls it as
  `(Shape&) -> Int`, with an `i32`. This keeps `each<Shape>(a, { s -> s.area()
  })` off WebAssembly.)*
- ⬜ **The backends print a `Double` differently.** `0.1 * 3.0` prints
  `0.30000000000000004` on the interpreter, `0.3` on LLVM and WebAssembly;
  `1.0 / 3.0` prints `0.3333333333333333`, `0.333333` and `0.333333333333333`.
  The value is the same everywhere; only its text differs (§6.1).
  *(re-checked 2026-11-19: worse than text.)* LLVM disagrees with itself:
  `println(x)` uses `%g` (six digits) and `"$x"` uses `%.17g` (`0.1` reads
  `0.10000000000000001`). WebAssembly's `__double_to_str` drops a small
  exponent (`0.1 / 1e10` prints `0.1`) and **traps** on an infinity (`float
  unrepresentable in integer range`). Infinities and NaN read `Infinity`/`NaN`,
  `inf`/`nan`, or trap; `1e19` reads `1.0E19` or `10000000000000000000.0`.
  The interpreter writes the shortest round-trip digits in its own layout
  (`1.0E19`). The fix is one written rule (shortest decimal that reads back
  as the same value, in one notation) implemented exactly on every backend
  and checked against an oracle on a large random set.
- ⬜ *(found 2026-11-19)* **The interpreter computes `Float` at `Double`
  precision.** An unannotated real literal is a `Float`, so `var u = 0.1;
  println(u * 3.0)` prints `0.30000000000000004` on the interpreter, a 64-bit
  result, while WebAssembly computes in `f32` (and prints
  `0.300000011920929`). Every `Float` operation has to round to 32 bits on
  every backend.
- ✅ *(2026-12-25)* **A literal nothing types has to fit an `Int` (#66).**
  `println(4_611_686_018_427_387_904)`, which printed `0`, is refused:
  `integer literal … does not fit Int`. Checked once every place has typed the
  literals in it, so one a place does type is read whole there: `fin d: Double =
  5_000_000_000` was `7.05E8`, and `id<Long>(5_000_000_000)` its low 32 bits.
  `tests/runs/wide-literals`, `aLiteralNothingTypesHasToFitAnInt`.
- ✅ *(2026-11-19: narrowing, TYPE_DIP §2.1, owner's decision R-9; `OptionalNarrowingExecTest` on every backend)* **A `fin` optional does not narrow after `!= null`.** `fin key = code as?
  KeyCode; if key != null && pressed(key)` is refused (`expected KeyCode, got
  KeyCode?`), and there is no optional binding; `?.` is still interpreter-only.
  *(re-checked 2026-11-19: both still so; LLVM and WebAssembly refuse `?.`
  with a target error, so that half is missing, not miscompiled.)* No
  optional narrows anywhere, of any binding kind: the resolver has no
  narrowing, and TYPE_DIP §2 specifies none (only `??`, `?.`, `as?` and the
  guarded `.require()`). An `Int?` *seemed* to narrow only because
  compile-time evaluation folded the call that produced it into a literal.
  So this was a missing rule, not a miscompile. The rule, as decided (R-9)
  and implemented: a `fin`, `val` or `let` local, or a parameter, of type `T?` reads as
  `T` where a condition proves it non-null - the `then` branch of `if x !=
  null`, the right operand of `x != null && …`, the `else` branch of `if x ==
  null`, the right operand of `x == null || …`, and the rest of a block after
  `if x == null { return | throw | break | continue }`. A `var` or `val`
  (whose name can be rebound) does not narrow; `val` was in the proposal by
  mistake. The resolver and the IR generator apply one rule
  (`OptionalNarrowing`), and a narrowed read lowers as `.require()` does,
  without the guard. A write through a narrowed copy (an `Int` lent as `a!`)
  is refused; through a narrowed pack it reaches the optional's value.
  Safe member access now runs on the interpreter, LLVM and WebAssembly.
  The receiver is evaluated once and the result is optional (`tests/runs/safe-member`).
  The optional arithmetic found here is covered by §1.2 (#10).
- ✅ *(2026-11-19: a plain call is a value in a `when` expression, as in a
  statement `when`; `WhenValuePatternExecTest` on every backend)* **A `when`
  arm written `Long(53) ->` is read as a payload pattern**
  (`cannot destructure a slot payload`); `53 ->` works against a `Long`.
  *(re-checked 2026-11-19)* Only in a `when` *expression*: a statement `when`
  takes `Long(53) ->` on every backend. The expression form decides in the
  parser, before names are known, that a call with arguments is a payload
  pattern.

- ✅ *(found 2026-11-19, fixed 2026-12-26)* **`as?` from `Any` to an enum.** `fin code: Any =
  KeyCode.A; code as? KeyCode` is `null` on the interpreter (a pack works).
  LLVM emits a call to an undefined `@__dynCast` and WebAssembly to an unknown
  `$__dynCast`, so the output does not assemble instead of being a target
  error; with a pack the program is refused (`purge of Any is not supported`).
  *(2026-12-22)* `s as? Box` from a spec value does not assemble either, and
  the ownership pass purges what it gives (`let b = s as? Box` on an `s:
  Shape&` would free the caller's pack): `b` sees the view's pack and owns
  nothing. *(2026-12-26)* Fixed: `x as? T` holds exactly where `x is T` does,
  and what it finds is lent, as by a function that answers a `T&?`: the
  checker refuses to keep, take or outlive it. Between two types the answer is
  known (`300 as? Long` is null: an `Int` is not a `Long`, and `as` converts
  it). `s as Box` from a spec value, which read the view as the pack, is
  refused for `as?`. `tests/runs/type-questions`.

- ⬜ *(found 2026-11-20)* **LLVM crashes on a generic pack holding an array
  of a pack narrower than a slot.** `pack Store<T> { var items: Array<T> }`
  with `func &.at(i: Int): T = self.items[i]`, used as `Store<Pt>` (`pack Pt
  { var x: Int }`), crashes under `lli`; so does a borrowed optional return
  (`func &.find(i: Int): T&|self|?`). WebAssembly refuses the same program
  with GENERICS_DIP §21.2's diagnostic (item 021.3, arrays narrower than a
  slot); LLVM has to refuse it too until 021.3 specializes it. A borrowed
  return (`func &.at(i: Int): T&|self| = self.items[i].&`) runs on LLVM.

- ✅ *(found and fixed 2026-11-20)* **LLVM freed a map's value through
  `get`.** `HashMap<String, Pt>.get` returned the map's own `Pt` as a value
  the caller's binding owned, and LLVM freed it at the end of the scope (a
  crash in `__azora_free` - any pack value, any map). `get` returns a borrow
  now (R-11), and a declared borrowed optional (`V&|self|?`) is no longer
  read as an owned result (`IrGenerator.borrowedRef`).
  `ContainerBorrowExecTest`.

### 1.2 Type system

- ✅ Type inference for bindings, call-site generic inference
- ✅ Integer/float promotion (`2 + 1.5` → `3.5`)
- ✅ Nullable types `T?`, `??`, `?.`, null-conditional compound assignment
- ✅ Exhaustiveness checking on enums and variants in `when`
- ✅ Variadic generics and the spread operator
- ✅ Const generics, including enum-valued and defaulted parameters
- ✅ Type-parameter defaults (`<Rhs = Self>`)
- 🟨 `where` constraints - evaluated, but four cases are unimplemented:
  element-wise conformance for variadic packs, membership in array/set
  literals, unary operators in constraint position, calls in constraints
- ✅ *(decided 2026-11-07, §12.2; re-checked 2026-11-19)* **Generic erasure.**
  The owner chose erasure plus specialization where erasure cannot represent
  a call (GENERICS_DIP §21, A6). The three §1.1 items blamed on erasure need
  that decision applied, not a new one: one `T` in two owners is
  OWNERSHIP_BORROWING_DIP §20's move rule left unenforced; a kept 16-byte cell
  and a closure over a 16-byte type are §21.2's "destruction or calling
  convention differs by argument" cases
- ⬜ Variance rules stated, checked, documented
- 🟨 Integer overflow semantics defined and identical across backends.
  *(re-checked 2026-11-19)* Defined: fixed-width arithmetic wraps modulo
  2^width on every execution path (TYPE_DIP; `src/base/int_math.h`). Not yet
  qualified on every backend, as TYPE_DIP itself says: division edge cases
  (`Int::minValue / -1`, division by zero), shift counts at or past the width,
  and 128-bit execution. These go into the conformance suite (§13, M2)
- ✅ *(2026-12-25)* **No `T?` is silently read as `T` (#10).** Arithmetic,
  ordering and bitwise operators require a present value. A guarded update such
  as `x ?+= 1` unwraps only the target inside the guard. An optional fallback in
  `x ?? y` keeps the result optional. `as` refuses an optional too: a null `x as
  Int` was `null` in the interpreter and `0` in compiled code. See
  `optionalOperandsNeedAProofOrAnExplicitUnwrap`,
  `aCastNeedsAProofThatAnOptionalHoldsAValue` and
  `tests/runs/optional-operators`.

### 1.3 Memory and ownership

The ownership model is the language's main claim; its DIP is the largest (1494
lines).

- ✅ `alloc` / `ptr.*` / `ptr.^` / store-through / `purge`
- ✅ Pointer arithmetic - offset, distance, equality
- ✅ `unsafe { }` blocks, `expr.clone()` deep copy. The `isolated(expr)`
  keyword is removed: it was `.clone()` without the `Clone` contract. `Clone`
  is granted by declaration - auto-derived field-wise for a `pack`, written out
  for the containers - and `impl Clone for Array` now covers the aggregate
  builtins, which had no way to be copied once `isolated` went
- ✅ `defer` (LIFO, through return and throw), `error defer`
- ✅ `take` / `lend` / return parameters
- ✅ Borrow forms `&` / `!` including at call sites
- 🟨 Borrow checking - needs verification for closures, generators, `defer`,
  contracts, `async` and pattern bindings
- ✅ Use-after-move for `var`/`val`/`fin`/`let` (#12, `useAfterMoveForEveryBindingKind`)
- ✅ Destructor order for owned locals, fields, arrays, tuples and allocated
  buffers (#13). See the ownership DIP and `tests/runs/destruction-order`
  on the interpreter, LLVM and WebAssembly.
- ✅ Custom allocation policies for owned typed storage (#14). See
  `std.allocator` and `tests/runs/custom-allocators` for Arena, Pool, StackAllocator
  and a user-defined policy. The API uses handles local to a store. Raw
  `alloc^ ... in ...` syntax and replacing the process heap remain separate.
- ⬜ `unsafe` boundaries documented and enforced
- ✅ `azora test --check-leaks` (#16) reports explicit Azora heap allocations
  and cloned pointer buffers left live after the test and its tasks. It excludes
  global initialization and host allocations. Use the native leak checker for
  process-wide memory accounting.

---

## 2. Language - core

### 2.1 Types and declarations

- ✅ Primitives: `Int` `UInt` `Long` `ULong` `Byte` `UByte` `Short` `UShort`
  `Cent` `UCent` `Float` `Double` `Quad` `Bool` `Char` `String` `Unit`
- ✅ `pack` (structs), empty packs without a body
- ✅ `enum`, `variant enum`, `variant error`, `error` sets
- ✅ *(2026-11-18, owner's design)* **Fixed case values**: `enum Key: Int
  { W(87) }`, tuples too (`enum Y: (Int, String) { a(1, "One") }`), read
  with `.value`, found with `raw as? Key` (`Key?`); values are literals of
  the type, distinct, one per tuple element; `Key.W as Int` is refused
  (ENUMS_DIP §6, CAST_DIP §1.2; `EnumValueTest`, `EnumValueExecTest` on the
  interpreter, LLVM and WebAssembly). A bridge's several targets are written
  `bridge (.C, .WebAssembly)`; brackets are refused (BRIDGE_DIP §2.1)
- ✅ `unsafe union` - C-style overlapping storage
- ✅ `typealias`
- ✅ Tuples with positional access, variadic tuples
- ✅ Fixed arrays, `List` / `Set` / `Map` and their mutable forms
- ✅ Function types, nullable, failable `T ?! E`, pointer `T*`, `T^`
- ✅ Prefix `*x` requires a raw pointer. A failed dereference in `a ** b`
  points to the second star and suggests `pow` or `powr` from `std.math` (#166).

### 2.2 Bindings, functions, control flow

- ✅ `var` / `let` / `val` / `fin` with their mutability axes
- ✅ Named arguments, default parameters
- ✅ Borrow sigils on parameters and receivers: `&` shared, `!` exclusive
- ✅ `inline func`, trailing lambdas, implicit `it`
- ✅ `if` / `while` / `for` / `loop`, do-while (`loop { } while cond`),
  loop-else, and `loop <iterable> { }` over `reset`/`hasNext`
- ✅ `for x in a..b by N`, `for x in a>..b` (descending, exclusive start)
- ✅ Labeled loops with `break @lbl` / `continue @lbl`
- ✅ `when` with destructuring
- ✅ *(2026-12-25)* **The branches of a `when` have no arrow.** A branch is
  `condition then value` or `condition { statements }`, and the last one
  `else value` or `else { statements }`, in every `when`: a statement, a value,
  `return when`, `inline when` over fields and type computations. The old form
  is refused with the new one named. CONTROL_FLOW_DIP §3;
  `tests/runs/when-branches`, `tests/unit/when_test.cpp`.
- ✅ *(2026-12-25)* **A `when` used as a value runs statements and names the
  parts of a case**: `fin area = when shape { .Rect(w, h) { log()  w * h } else 0 }`,
  wherever a value stands in a function. A branch may also leave, with `return`,
  `break` or `continue`. One that lends uses `.&`, and lends only what outlives
  it. In the same change a `for` used as a value works inside `"${…}"`, and a
  generic function whose `when` takes a parameter destroys the ones it did not
  take. CONTROL_FLOW_DIP §3.1; `tests/runs/when-value-blocks`,
  `when-value-owners`, `when-value-payloads`, `when-value-members`,
  `tests/unit/when_test.cpp`.
- ✅ *(2026-12-25)* **A `when` used as a value asks once and covers everything.**
  What a call gives is worked out once, not once per branch (#153); a case left
  out is refused in place of taking the last branch for it, `null` of an
  optional and what is known while compiling included (#159). A guard `when`
  that is a statement or a `return when` narrows what its conditions tested, as
  an `if` does (#155). What a `when` asks about is destroyed after it, also
  where its patterns are compared by `==`; and a `when` used as a value keeps its
  type in a program that splices an `inline` block. CONTROL_FLOW_DIP §3, §3.1;
  `tests/runs/when-asked-once`, `when-beside-inline`,
  `tests/unit/when_test.cpp`.
- ⬜ **A block of an `if` used as a value holds one expression**:
  `fin x = if a { f()  2 } else { 3 }` is refused; a `when` takes it.

### 2.3 Types with behaviour

- ✅ `impl` methods with a bracketed receiver
- ✅ Extensions declared beside a type they merely use
- ✅ `spec` (traits) with validated impls
- ✅ Computed properties (`prop`), secondary constructors (`ctor`), `dtor`
- ✅ Static members as receiver-free declarations inside `impl Type { }` and
  `impl Spec for Type { }`
- 🟨 Dynamic dispatch on spec-typed values (fat pointer + type-id switch); no
  keyword, using a spec as a type is what selects it. Bindings, parameters,
  returns and fields work; see `DYNAMIC_DISPATCH_DIP.MD`
- ⬜ **A collection of spec-typed values cannot be built** - `@arr[Square(2),
  Circle(1)]` is rejected because the elements are not upcast to the annotated
  element type before the shared-type check. Every "a list of things sharing a
  capability" program is unwritable, which is most of what dispatch is for
- ⬜ **WebAssembly has no spec dispatch at all** - zero occurrences in
  `WasmCodegen`; a spec-typed program compiles and does something else (§6.1)
- ⬜ The dispatcher's default branch returns a default value: a plausible wrong
  answer where it should trap
- ⬜ Boxes are never freed - every upcast leaks
- ✅ A static member or a result containing `Self` rules out a spec as a
  value type, including through inheritance. Generic bounds remain valid (#68).
- ✅ Infix calls, declared as macros (`macro $a @to $b`)
- ✅ Named scopes and `::` namespacing
- ✅ Modules, imports, scopes, import gating
- ⬜ **`use scopeName` at a use site**, the equivalent of C++'s
  `using namespace std`: bring a scope's members into scope unqualified for the
  rest of the file or block, so `println(x)` works where `println(x)` is
  written today. is written today.
  - ⬜ Scoping: file-level, block-level, or both
  - ⬜ Ambiguity rules when two opened scopes export the same name; a
    collision should be an error at the use, naming both candidates, not a
    silent winner
  - ⬜ Precedence against local declarations, imports and the prelude
  - ⬜ Interaction with import gating: opening a scope must not import a module
    that was never asked for

### 2.4 Operators

- ✅ Arithmetic, comparison, logical, bitwise, assignment, `++`/`--`
- ✅ `<=>`, with `<` `<=` `>` `>=` rewritten from it and `!=` from `==`
- ✅ `Compare` / `PartialCompare` and their members
- ✅ `PartialEqual` / `Equal` / `PartialOrder` / `Order` / `Hash`
- ✅ Derivation from a bodyless `derive Equal; derive Order; derive Hash`
- ✅ `==` without a conformance is a compile error
- ✅ Operator families: `Arithmetic` `UnaryNeg` `UnaryPlus` `Bitwise` `LogicNeg` `Index`
  `Deref` / `DerefMut`, each implementable in part
- ✅ A spec declaring only operators registers its conformance, so another spec
  can `require` it. The guard for `impl oper== by Map for HashMap` - where the
  name is an operand type, not a spec - was skipping every operator impl,
  including real conformances. An operator impl for a spec the type already
  conforms to now refines that conformance rather than duplicating it
- ✅ `Deref` / `DerefMut` split: `.*` reads through a value, `.^` writes through
  it, and `DerefMut requires Deref`. The compiler already named the operators
  separately; only the std declaration lumped them together
- ✅ Unary dispatch, including `oper!`
- ✅ In-place compound assignment (`oper+=` and family)
- ✅ `oper` members on a `spec`; the impl reads its return type from the spec
- ✅ `where T: Spec<Args>` and `where K: [A, B]` bounds
- ✅ Index and slice overloading
- ⬜ Member-selecting bounds - `where T: Arithmetic[+, /]`
- ⬜ `Iterator` spec - **blocked on `Range<T>`** (§2.7)
- ✅ *(2026-12-26)* Every operator is written inside the `impl` of its spec:
  beside its type, in a plain `impl` or in another spec's it is refused, with
  the implementation to write. `oper as<U>` is gone, `!=` and `<` say what they
  come from, and a method called `plus` or `equals` no longer answers an
  operator. std's own moved, numbers implement `Arithmetic`, `Bitwise`,
  `UnaryNeg` and `UnaryPlus` for every operand they take, so generic code may ask
  for them, and a type may implement one spec for several operands
  (OPERATOR_OVERLOADING_DIP §6.5)
- ✅ *(2026-12-26)* A subscript through a spec (`xs: Index<Int, T>&`) runs the
  type's own `oper[]` on LLVM and WebAssembly, for a type that leaves out some of
  its spec's operators as well; asking for one it leaves out stops the program
- ✅ A pack can implement `Index` for several key types. The key selects
  the read, write or slice, including through an index view (#164).

### 2.5 Conversion and display

- ✅ `as` / `as?` / `as*` with `Cast` / `CheckedCast` / `BitCast`, target on
  the impl
- ✅ `Into` (generic `prop` with a `use as` alias) and `From` (static)
- ✅ *(2026-12-09)* Number casts mean one thing on every backend: an integer
  narrows to its low bits, a real to an integer saturates (NaN is `0`), and
  `as*` between numbers, `Char` and SIMD vectors checks equal sizes where it
  is written (CAST_DIP §1.1, §1.3)
- ✅ `Display` + `Formatter`, with `"${v}"` routed through it
- ✅ String interpolation, raw strings
- ✅ *(2026-12-26)* `typealias Name<T> = [SpecA<T>, SpecB]` lists specs, as one
  bound: `where T: FullCast<Int>` is a cast of every kind
  (OPERATOR_OVERLOADING_DIP §11.5)
- ⬜ Number and date formatting
- ⬜ **`Display` allocates a `Formatter` per interpolated value** - `"${a} ${b}"`
  builds two buffers; the top-level site should share one

### 2.6 Metaprogramming

Compile-time execution runs to a fixed point with type resolution, before IR
generation. Every form the parser accepts:

- ✅ Bindings: `inline fin`, `inline let`, `inline var`, `inline val`, and
  `inline <name> = expr` (re-assignment of a compile-time binding)
- ✅ Blocks: `inline { }`, `inline scope { }`, `inline scope { }` (top level)
- ✅ `inline if` / `else if` / `else`, at statement and top level
- ✅ `inline for` - unrolls at statement level, at top level, and **inside an
  `impl` body**, where each iteration generates a member
- ✅ `inline for` over a compile-time type list, a bracket list, or several
  lists in parallel; `with index` binds the position
- ✅ `inline func` - body substituted at the call site
- ✅ `inline assert`, `inline trace`, `inline panic`
- ✅ `inline "…"` string splice, including into a signature fragment
- ✅ Inline field forms in a `pack` body (conditional and repeated fields)
- ✅ `deepinline` blocks, scopes, `if`, `prop`, top-level `func` and
  `= deepinline { }` function bodies
- ✅ `noinline` - escape back to runtime
- ✅ Constant folding, constant propagation, dead-code elimination
- ✅ Prefix macros: `macro @name { }` arms, invoked `@arr[1, 2, 3]`, `@vec[]`
- ⬜ `@map["k": v]` - `MacroPattern.MapEntryCapture` parses and stores its
  capture names, but the invocation side was staged and never built: there is
  no `Expr.MapEntryArg`, so `key: value` arguments do not parse. `@map` and
  `@map!` are declared in `std` and unusable; two failing tests track it
- ✅ Infix macros: `macro $a @to $b => …`, invoked `a @to b`; bodyless
  `macro $a @op $b` registers the name and calls the free function `op(a, b)`
- ✅ Macro name sigils `! ? & * ^` are part of the name, so `@vec` and `@vec!`
  are two macros; any word may be a name, including keywords (`@with`, `@to`)
- ✅ Name splicing (`oper$op`), compile-time type lists (`Numbers`, `Integers`,
  `FloatingPoints`, `SignedIntegers`, …)
- ✅ Reflection handles and `inline for … in reflect<*>.withAnnot<D>`, which
  unrolls to direct calls - no function values, no registry, nothing at runtime
- ✅ `REFLECTION_DIP.MD` written
- ⬜ **`reflect<T>.fields` and `ReflectedField` are declared and unreachable.**
  `inline for f in reflect<P>.fields` is rejected, and nothing can produce a
  `ReflectedField`. Implement iteration or delete the declarations
- ⬜ `withAnnot` unrolls into statements, not declarations: at top level it fails
  with `Unknown compile-time list`, so a library cannot generate a function per
  decorated type
- ⬜ `withAnnot<D>` is the **only** enumeration - no "every pack", no "every
  implementer of a spec", no filter by scope. Discovery requires a decorator
- ⬜ No method or signature reflection: a declaration's members, parameter types
  and return type are not askable
- ⬜ `reflect<T>(includeInherited: Bool = false)` takes a parameter nothing
  reads, left from the removed inheritance model
- ⬜ Enumeration order is declaration order, which the tests rely on and nothing
  states as a guarantee
- ✅ Explicit compile-time control forms in 0.1 (#73, CTCE_DIP §4).
  Unroll with `inline for`, branch with `inline if` or `deepinline if`.
  Pack fields also support `inline when`. The parser rejects prefixed
  `while` and `loop` (previously accepted as a single field group),
  `deepinline for`, and `deepinline when` with a supported alternative.
- ⬜ Macro hygiene rules written down and tested
- ⬜ Recursion and termination limits for compile-time evaluation specified

### 2.7 Language decisions still open

- ⬜ **`Range<T>` as a real type** - unblocks `Iterator`, user-defined ranges,
  generalised slicing
- ⬜ **Associated types** - `Out` is a type parameter with a conflict rule today
- ✅ *(2026-12-26)* **Error model unification** - `?!` is the one way a function
  says that it can fail, and ERROR_HANDLING_DIP §7 says why. A signature now
  tells the whole truth: `try` passes on only what the function declares, a
  member fails only as its spec says, and `?!` takes only error sets. A failure
  of a member called through a view is no longer lost natively and on
  WebAssembly, and one that leaves a function that does not declare it ends the
  program on every target
- ✅ *(2026-12-26)* **Fallible conversion** - `TryInto<T, E>` and `TryFrom<T, E>`
  in `std.core` (CAST_DIP §1.6)
- ✅ *(2026-12-26)* **Several conversions on one type (#165)**. The argument
  selects `Port::from(80)` or `Port::from("http")`. A target type, its alias
  or a typed view selects the property. The same rules cover fallible
  conversions. See `tests/runs/spec-overloads`.
- ⬜ Operator precedence table published and frozen
- ⬜ Reserved-word list frozen
- ⬜ Trailing-closure / named-argument interaction rules

---

## 3. Language - systems features

### 3.1 Error handling

- ✅ `throw`, `try`/`catch`, `expr catch fallback`, `rescue`
- ✅ Error sets, failable types `T ?! E`, enforced membership
- ✅ `error defer`
- ✅ `return .Variant` shorthand
- ⬜ Stack traces on error paths
- ⬜ Error messages from the runtime as good as the compiler's

### 3.2 Contracts

- ✅ `in { }` / `out { }` / `scope { }` clauses with `assert`. At most one `in`
  and one `out` per function; several conditions go inside the one clause
- ✅ `it` binding in `out`
- ✅ `CONTRACTS_ASSERTION_DIP.MD` written
- ⬜ Contract behaviour in release builds **specified**. They are checked today -
  `IrOptimizer` never eliminates an assert, and `--release` does not drop one -
  but that has never been stated as a decision rather than an optimiser detail
- ⬜ An `inline assert` whose condition does not fold silently becomes a runtime
  check; decide whether that should be an error
- ⬜ Contract inheritance: a spec cannot state a contract its implementers honour
- ✅ *(2026-12-26)* Wasm discards a failed assertion's message (`unreachable`): it
  prints it before the trap, and `panic`'s too (`tests/runs/assert-message`,
  `tests/runs/panic-message`)

### 3.3 Concurrency

- 🟨 Streams as library types, so a producer is an ordinary `func`. But
  `sequence` runs its producer immediately into an `ArrayList`, and `Flow<T>` is
  that same eager list - not asynchronous, no suspension points. The names
  promise laziness and asynchrony, and the implementation is a list builder
- ✅ `async { }` / `await`, real parallelism on a thread pool
- ✅ *(2026-12-24)* **Under `azora run` and `azora test`, a task and the code
  that started it raced on the variables they share**: `await` of an `async
  [n.!] { n = n + 4; n }` now and then failed with `Cannot add null and 4`, or
  the task's write was lost. A scope kept its variables in one block of memory,
  and a declaration in the starting code moved them while the task looked one
  up. A variable now stays where it was made and can be found only once it is
  whole, so it is looked up without a lock; its value is read and written
  whole, under a lock of its own that is taken only once the run has started a
  task. The same search (ThreadSanitizer) also found and closed: a borrowed
  parameter was a copy, written back when the call ended, so what a task or
  another caller wrote meanwhile was lost - it is the caller's variable now; a
  `lazy` value read by two tasks at once was evaluated twice or called cyclic,
  and an effect two tasks set off was called a cycle - the second waits for the
  first now, and a real cycle through a task still fails; the tasks of a `test`
  shared its thread-local variables; and output of two tasks could mix. Programs
  without tasks run as fast as before. `tests/runs/{tasks-share,tasks-share-lazy}`.
- ⬜ **Two tasks that change what one array or pack holds** (found 2026-12-24):
  two tasks may both capture `words` with `.!`, one writing `words[0]` and the
  other reading it. The checker accepts it and the interpreter can crash.
- ✅ *(2026-12-24)* **A task could keep a parameter after the call it was
  lent to.** A task that captures a borrowed parameter by reference must be
  awaited directly. A capture by value can outlive the call.
  `language_test.aTaskCannotKeepAParameterPastItsCall`, `tests/runs/tasks-share`.
- ✅ *(2026-12-24)* **An `async func` writes to its `!` parameter** on all
  three targets. A call borrowing a writable place must be awaited directly.
  It runs inline, with the same write-back as an ordinary call.
  `tests/runs/async-writes`.
- ✅ *(2026-12-25)* **`async { }` runs on WebAssembly (#145)**, where it is
  written, as the body of an `async func` does where that is called; it was
  `unknown function '$async'`. A task that answers nothing can be kept and
  awaited there too. `tests/runs/async-blocks`.
- ✅ *(2026-12-25)* **The first function that starts a task waits for it and
  frees it** natively. Only functions compiled after the first use of a task
  got the scope that does: `func main() { fin worker = async { … } }` ended
  without the block having run. `tests/runs/async-unawaited`.
- ✅ *(2026-12-26)* **There is no `launch { }`** (#81): a discarded `async { }`
  is the task nobody waits for, so the intrinsic that stood behind the form,
  which no program could reach, is deleted (CONCURRENCY_DIP §2.1)
- ✅ `channel()` with send/receive/close. *(re-checked 2026-11-19: it is no
  longer a compiler builtin but `std.parallelism.channel::channel<T>()`,
  returning the library `Channel<T>`; runs on the interpreter and LLVM.)*
- ✅ `delay`
- 🟨 *(re-checked 2026-11-19)* **`Mutex` and `Atomic` exist** in
  `std.parallelism.sync`: `Atomic` is an `Int` word behind four bridges
  (`_atomicLoad`, `_atomicStore`, `_atomicAdd`, `_atomicCas`), `Mutex` spins
  on an `Atomic`, and `withMutex` runs a closure under one. They run on the
  interpreter and LLVM; WebAssembly refuses them with a target error (no
  shared memory or atomic instructions). Missing for 0.1: a lock that waits
  instead of spinning, atomics wider or narrower than `Int`, and any
  statement of ordering (they are sequentially consistent by implementation,
  not by rule)
- ⬜ `Send` / `Sync` capabilities
- ⬜ Real OS threads, `JoinHandle`, scoped threads
- ✅ *(re-checked 2026-12-26)* `Channel<T>` moved out of the compiler into std
- ✅ Removed the experimental `std.parallelism.thread` delay wrappers (#84).
  Await each task handle to join its work.
- ✅ *(2026-12-26)* **Two unrelated channels**: one is left, the library
  `Channel<T>`, and its `receive` waits for a message instead of asserting that
  there is one. A closed channel gives what was sent before it closed, and
  receiving after that is refused (`tests/runs/channel-waits`)
- ⬜ A memory model - ordering, visibility, and what a data race *is* in Azora
  terms. Every atomic operation's meaning depends on it
- ✅ Fix `module std.pareallelism.sync` (typo - unimportable under its own path)
- ⬜ Cancellation and structured concurrency
- ⬜ Data-race freedom claim made testable
- ⬜ Concurrency story for Wasm and LLVM
- ✅ `CONCURRENCY_DIP.MD` and `PARALLELISM_DIP.MD` written

### 3.4 Reactivity

- ✅ `react func`, and reactive state as **a lifetime plus a binding**:
  `preserve var settings = …`, `retain val session = …`, `remember fin id = …`.
  The lifetimes form a ladder - `remember` survives reactive reruns, `retain`
  survives owner recreation in the same process, `preserve` is serialized and
  restored across process restarts. Renamed from `mem` / `rem` / `ret`, which
  said nothing about which outlived which
- ✅ A reactive lifetime cannot be combined with `threadlocal` - both answer
  where a value lives, and rejected in both orders
- ✅ Reactivity is contagious:
  a reactive function may only be called from another one, as `async` colours
  its call graph
- ✅ `effect { }`, explicit dependencies, `effect defer`
- ✅ `REACTIVE_DIP.MD` written
- ✅ Effects are first-class Azora IR nodes. The interpreter tracks runtime cell
  reads and subscriptions; LLVM and Wasm lower compiler-visible dependencies
- ✅ Owner-backed cells preserve reactive values across repeated calls, with
  coroutine-safe exactly-once initialization in the interpreter
- ✅ `lazy fin` and `lazy let` provide first-read initialization; inside a
  reactive owner they are cached derived values invalidated by reactive inputs
- ✅ LLVM and Wasm executable tests cover effects, lazy values, and remembered
  state; LLVM also covers reactive async owner storage
- ✅ `std.reactive` defines `Read`, `Write`, `State`, `Derived`, subscriptions,
  snapshots, restoration, and composition without a rendering dependency
- ⬜ Native effects still observe compiler-visible assignments rather than
  arbitrary writes hidden behind aliases, pointers, or calls
- ⬜ Native reactive owner storage is not yet atomic, and durable `preserve`
  storage still requires a host adapter
- ✅ *(2026-12-25)* **A closure can capture a `lazy` value (#146)** natively and
  on WebAssembly, and so can a task natively: whichever read comes first works
  the value out, once, from the variables of the place it was written in, which
  a closure's own of the same names hid from it in the interpreter; `[value]`
  copies the value. Compiled code worked a value out again after a plain `var`
  it reads was written, and could use what that held before the first read;
  WebAssembly worked it out before the statement that reads it, even in a
  branch that does not run. The block that declares a lazy value destroys it if
  anything read it; no backend did, and compiled code made one that nothing
  reads. `tests/runs/{lazy-shared,lazy-tasks}`.
- ⬜ **A derived value worked out again does not destroy the one before**
  (found 2026-12-25): `lazy fin item = made(count)` in a `react func` leaves the
  old `Item` once `count` is written. A borrow of it may still be in use.
- ✅ *(2026-12-24)* **An effect that runs inside a closure can read the other
  remembered variables.** LLVM looks up their current values in the enclosing
  function's reactive storage. `tests/runs/effect-closure`.

### 3.5 Dependency injection

- ✅ *(2026-12-26)* `solo pack`, `graph`, `inject` - resolution works on every
  target (`tests/runs/injection`)
- ✅ `DEPENDENCY_INJECTION_DIP.MD` written. A `graph` is a **graph**; every entry
  states its provider lifetime first (`solo` per graph, `factory` per
  resolution, `scope` per active scope); `bind` binds a definition to the specs
  it satisfies; `include` composes graphs
- ✅ Syntax parses: lifetimes, `bind`, `include`, and lazy bindings around
  injection (`lazy fin service = inject Service`)
- ✅ Keywords added: `lazy`, `factory`, `include` (and `derive`, reserved ahead
  of use). `solo` became a modifier on `pack`, so a `solo pack` follows every
  pack rule: fields only, members in an `impl` block, receiver `self`
- ✅ *(re-checked 2026-12-26)* ~~`__inject` has no lowering in LLVM or Wasm~~:
  both resolve it, to the one instance the program keeps
- 🟨 *(2026-12-26)* **Lifetimes were parsed and ignored** - `factory` and
  `scoped` behaved as `solo`. A `factory` entry builds a value for each
  `inject` now, and whoever asked owns it, on every target
  (`tests/runs/injection`). What builds each definition is a function the checker
  reads like any other, so an entry's arguments are checked and a declared
  `ctor` runs. ⬜ `scoped`: nothing opens the scope such an entry lives in, so
  injecting one is refused instead of answering with one instance for the whole
  program
- ✅ *(re-checked 2026-12-26)* ~~`bind` is parsed and ignored~~: `solo Client()
  binds Api` answers `inject Api` with the same instance `inject Client` gives,
  and a pack that does not implement `Api` is refused
- ✅ *(found and fixed 2026-12-26)* The one instance of a `solo` could be given
  away: `keep(take inject Db)` destroyed it, and the next `inject Db` read freed
  memory natively. The program keeps it: it is lent, as what a function
  returning `Db!` answers is, a `Copy` one is copied where it is stored, and
  taking or replacing it is refused (`everyInjectionHasOneAnswer`)
- ✅ `includes` composes graphs across modules, including transitive and
  shared dependencies. ⬜ `replace` has no keyword
- ✅ `func main() { using AppGraph { ... } }` selects one graph and its
  inclusions for the entire program before injection checking. Without a
  selection, all graphs in the program participate as before.
  `tests/runs/injection-selection`, `staticGraphSelection`
- ✅ *(2026-12-26)* Missing and ambiguous definitions are diagnosed at compile
  time: `nothing answers 'inject Db'`, `'inject Db' has 2 answers: …` naming
  both. The definition an `inject` means is chosen by the checker and named by
  the symbol of the function that builds it
- ✅ *(2026-12-26)* One concurrent construction attempt and one successful
  instance: the first task that asks builds it and the others wait
  (`tests/runs/injection`)
- ⬜ Graph-owned values destroyed in reverse dependency order; `solo`/`scope`
  return a shared ref natively, `factory` an owned value. ✅ *(2026-12-26)* the
  second half; ⬜ what a graph owns is not destroyed when the program ends
- ⬜ `Many<T>` in `std.di` for multibinding. ✅ *(2026-12-26)* `inject T` errors
  on ambiguity instead of colliding
- ⬜ `reflect<Graph>.implementations<T>` - compile-time discovery, separate
  from runtime resolution
- ✅ *(re-checked 2026-12-26)* ~~`lazy` defers nothing yet~~: `lazy fin c = inject
  Cache` builds the `Cache` when `c` is first read
- ✅ *(2026-12-26)* Injection cycles are refused: `'A' cannot be built: it injects
  'B', which injects 'A'`. One that goes through a function or a `ctor` is only
  known when it runs, and is a panic there instead of a stack overflow
  (`tests/runs/injection-ring`)
- ✅ *(found and fixed 2026-12-26)* A `solo pack` was not a declaration of its
  module: a second module's of the same name was mixed with the first's, and a
  graph could name nothing of another module. Each is its module's own now, and
  `graph App includes (Network)` brings the `Network` another module declares
  (`tests/runs/injection-modules`)
- ✅ *(2026-12-26)* Graph validation: every injection satisfiable, no cycles, no
  ambiguity (`everyInjectionHasOneAnswer`)
- ✅ *(re-checked 2026-12-26)* ~~`solo` method bodies are never type-checked~~: its
  members live in an `impl`, which is checked as any other is, and the defaults
  of its fields are checked now too

### 3.6 Annotations

- ✅ `annot`, `@Name(args)`, targeted application, annotation impls on fields
- ✅ Individual field applications and field wildcards
- ✅ Serialization derives value-tree and AZON methods at compile time
- ⬜ `ANNOTATIONS_DIP.MD` covers syntax; runtime semantics need an audit

### 3.7 Dynamic execution (`std.dynamic`)

Running Azora *from* Azora: a compiled program embeds the interpreter and runs
`.az` source at runtime. `DIPs/DYNAMIC_DIP.MD` sketches it.

```azora
import std.dynamic

fin result: Any = try runScript("script.az", entry: "h1")
when result {
    is Int then println(result)     // smart-cast
    else println("Unknown return type")
}
```

- ⬜ `std.dynamic` with `runScript(path, entry:)` returning `Any`
- ⬜ `ScriptError` and the failure modes: missing file, parse error, missing
  entry point, a runtime error inside the script
- ⬜ Smart-casting the `Any` result through `is` in a `when`
- ⬜ **A compiler switch for embedding the interpreter.** A program that never
  imports `std.dynamic` must not carry it, so this is opt-in and the flag is
  what decides whether the interpreter is linked in
- ⬜ Passing arguments to the entry point, and getting typed values back
- ⬜ The sandbox question: what a script may reach - filesystem, network, the
  host program's memory
- ⬜ Interaction with ownership: a value crossing the boundary is owned by whom
- ⬜ `DIPs/DYNAMIC_DIP.MD` filled out from the sketch into a real DIP

### 3.8 FFI

- ✅ `bridge <target> { }` extern declarations
- ✅ Interpreter resolves C-math intrinsics
- ⬜ **FFI scope decided and specified** - C interop claimed, needs verifying
- ⬜ Callbacks across the boundary, struct layout guarantees, ownership rules
- ✅ `BRIDGE_DIP.MD` and `COMPILER_INTRINSIC_DIP.MD` written

#### Automatic binding generator for C headers

Hand-writing `bridge` blocks for a real C library does not scale: a header of
any size is hundreds of declarations, and every upstream release invalidates
them silently. A generator reads the header and emits the `bridge` block, so
the bindings are derived from the header rather than transcribed from it.

- ✅ A tool, `azora bindgen <header.h>`, emitting an Azora module of `bridge`
  declarations
- ✅ Header parsing: functions, `struct` / `union` / `enum`, `typedef`,
  function pointers, opaque handles, and `const` qualifiers
- ✅ C type to Azora type mapping table, written down and tested: the fixed
  width integers, `size_t` / `ptrdiff_t`, `char*` versus `const char*` versus
  a byte pointer, arrays decaying to pointers, and by-value struct passing
- ✅ Preprocessor handling: which `#define` constants become `fin`, which are
  skipped, and how include paths and macro definitions are configured
- ✅ Struct layout must agree with the platform ABI, checked by generating a C
  program that asserts every `offsetof` and `sizeof` against the Azora side
- ✅ Name mapping: C's flat namespace and library prefixes to Azora scopes and
  names, with an override file for the cases a rule cannot get right
- ✅ Bitfields, anonymous members, variadic functions, and `va_list`: each
  either supported or rejected with a diagnostic naming the declaration
- ✅ Regeneration is reproducible and diffable, so a header upgrade shows as a
  reviewable change rather than a rewrite
- ✅ Generated bindings for one real library, compiled and executed as a test,
  so the generator is checked against something it did not choose

---

## 4. Standard library

### 4.1 State

Everything here exists and works. None of it is ready to depend on: the APIs
are unstable, coverage is uneven, and §4.4 lists what is missing outright.

- 🟨 47 modules covering math, string, char, container, algorithm, functional,
  memory, convert, io, time, random, reactive, reflection, serializer,
  concurrency, parallelism, allocator, traits
- 🟨 Import-gated injection - only referenced items are pulled in, transitively
- 🟨 Container hierarchy: `List` `Map` `Set` `Deque` `Queue` `Stack` `Array`,
  hash/linked/tree variants
- 🟨 Smart pointers: `Unique` `Shared` `Weak` `SyncShared`
- 🟨 `Clone` / `Copy` with field-wise derivation
- 🟨 *(2026-12-09)* `std.simd`: 128- and 256-bit vectors (`Float4`, `Int8`,
  `Double2`, …) with lane-wise operators, masks, `sum`/`dot`/`min`/`max` in a
  fixed order, lane-by-lane `as` and `as*`; one instruction per operation on
  LLVM and WebAssembly (128-bit only there), the same lanes on the interpreter
  (SIMD_DIP.MD; `@Experimental`)

### 4.2 Quality bar for 0.1

- ⬜ Every public item has a doc comment with an example
- ⬜ Every module has tests; coverage target agreed and met
- ⬜ Naming consistency pass across all 47 modules
- ⬜ `@Since` accurate on every public item
- 🟨 Stability markers audited - what ships stable is a deliberate list.
  *(2026-11-14)* Internals the listing exposed are `@Experimental`: the
  `std.unicodedata` tables (through their generator), `std.time`'s host clock
  bridges, `std.serializer`'s `serialFieldAt` / `serialValueAt` / `serialAs…`
  helpers, `atomicLoadWord` / `atomicAddWord`, and the storage fields
  `Deque.data/head/tail`, `Queue.data`, `Pool.freeStack`, `Unique.active`,
  `StringBuilder.parts/count`, `Formatter.buffer`. So is what §3.3 leaves
  undecided - `Atomic`, `Mutex`, `Guard`, `CountDownLatch`, `SpinLock`,
  `Channel`, `channel()` - and `sharedOf` / `syncSharedOf` (they return
  experimental types) and `Alloc` (every member already experimental);
  `std/testme.az`, a scratch module nothing referenced, is deleted (owner's
  decision). `StdSurfaceTest` now also refuses a stable
  declaration that names an experimental type. Open: the owner's review of the
  remaining 455-line listing; public `var` fields a caller can corrupt
  (`Deque.size/capacity`, `Queue.size/capacity`, the allocators' counters,
  `Slice.count`) - stable to read, but writable
- ⬜ Iteration protocol unified and documented
- ⬜ Capacity/growth semantics documented

### 4.3 Distribution: the standard library is a file tree, not a compiler blob

`std/` used to exist only inside the compiler, generated into its source and
injected from memory. That had to change before `0.1`.

The standard library should be **read from the filesystem where the language is
installed**, the way every other toolchain does it. In the browser the same
files ship alongside the compiler and are read from there.

- ✅ `std/` installed as `.az` source next to the compiler (`install.sh` copies
  it to `$INSTALL_DIR/std`), found by a documented resolution order
  (`src/stdlib/az_stdlib.h`): an explicit override → `AZORA_STDLIB` →
  project-local `std/` (walking up to a workspace marker) → `$AZORA_HOME/std`
  → the bundled tree
- ✅ The compiler reads it from disk instead of from an embedded blob. The
  bundle (`tools/embed-std.sh`) is *data only*; resolution, the handshake,
  parsing and caching are hand-written in `src/stdlib/`
- ✅ Browser and playground: the same `.az` files ship inside the artifact and
  are read through the same reader as a disk tree - the bundle is the virtual
  filesystem, not a second code path (`stdlibDiskRoots()` is simply empty there)
- ✅ A version handshake: a `std/` root uses the `package.version` from the
  sibling `package.azon`, checked against the standard-library package bundled
  with the compiler. A root the user *named* and that lacks a valid manifest is
  rejected; a merely *discovered* directory without one is skipped, so a stray
  `~/std` cannot break a working install
- ✅ Users can point at a different standard library without rebuilding the
  compiler - `AZORA_STDLIB=/path/to/std azora run main.az`
- ✅ Parse/inject caching: the resolved tree and its parsed programs are cached
  and reused, and invalidated when the root changes

This is what makes the standard library **replaceable and inspectable** rather
than a compiler implementation detail: a user can read the source of what they
are calling, and a fix does not need a compiler release.

### 4.4 Gaps

- ✅ **`sort` is insertion sort - O(n²).** Now a stable bottom-up merge sort,
  O(n log n), with insertion sort for short runs. `sortDescending` shares the
  engine via a direction flag. Stability is asserted in `SortStdlibTest`
- ✅ `sortBy`'s key function is typed `(T) -> T` and cannot express a key of
  another type. Now `sortBy<T, K>(arr, key: (T) -> K) where K: Order` - stable,
  O(n log n), keys computed once per element rather than once per comparison
- ✅ `std.io` - `stdin` reads bytes, lines (LF or CRLF) and remaining UTF-8 text.
  `stdout` and `stderr` write bytes, text and lines, and flush separately.
  `readLine()` distinguishes an empty line from EOF (`null`). Use byte operations
  for binary data including NUL. The Wasm runner supplies synchronous input and
  output. Other hosts can supply `readByte` (0..255, -1 EOF, -2 failure),
  `writeByte(channel, byte)`, `writeError(text)` and `flush(channel)`.
  Byte writes and flush return a success flag. Channels 1 and 2 are stdout
  and stderr. An unavailable input service reports `StreamError.ReadFailed`.
- ✅ `std.filesystem` - files, directories, paths, metadata. `Path` as a value
  with a pure algebra (`join`, `parent`, `fileName`, `stem`, `extension`,
  `isAbsolute`, `normalized`, `withExtension`); `readText`/`readBytes`,
  `writeText` (atomic) / `appendText`, `listDirectory` (absolute, sorted),
  `createDirectory`/`createDirectories`, `remove`/`removeAll`, `copyFile`,
  `rename`, `fileInfo`, `exists`/`isFile`/`isDirectory`, `canonical`,
  `temporaryDirectory`/`createTemporaryDirectory`. Every disk operation is
  failable with `FileError` - a missing file and an empty one are different
  answers, which is what `engine.io`'s `Blob` could not express. Designed in
  `DIPs/FILESYSTEM_DIP.MD`; `oper /` awaits that DIP's §10.1, and the LLVM
  backend is step 8
- ✅ `std.os` - process, environment. `envVar`/`hasEnvVar`/`setEnvVar`/`envOr`,
  `currentDirectory`/`changeDirectory`, `processId`, and `runCommand` returning
  a `ProcessResult`. Compiler bridges rather than C declarations, because
  `azora run` executes through the interpreter, which has no FFI - a `bridge .C`
  API would compile and then fail to run. Web and iOS implement the same surface
  by refusing clearly rather than returning a wrong answer
- ✅ `std.http` deferred beyond 0.1 (#100, FULLSTACK_DIP §5).
- ✅ Audited `std.time` (#99). It provides civil and monotonic time, fixed
  offsets, ISO parsing and formatting, and durations. Milliseconds and
  microseconds now split whole seconds before scaling to prevent intermediate
  overflow across the full Long range. Named time zones remain outside std.
- ⬜ `std.testing` - assertions, fixtures, parametrised tests
- ✅ `std.azon` (#99) exposes `parseAzon` and `writeAzon` with optional
  serializer settings and the original errors. Like `SerialValue`, these
  run in the interpreter and on LLVM. WebAssembly still needs variants.
- ✅ Regular expressions deferred beyond 0.1 (#100, STABILITY_DIP §2).

---

### 4.5 Serialization: one built-in format

The standard library ships **AZON only**. JSON comes out, and anyone who wants
it - or CBOR, or YAML, or a wire format of their own - implements `Serializer`
for it. A format in the standard library is a format the language has to
maintain forever; a spec anyone can implement is not.

The surface removed:

- ✅ `std/serializer.az`: the `JsonSerializer<T>` spec, the `JsonSerializable`
  annotation, `toJson` / `fromJson`, and `_JsonMetadataFixture`
- ✅ `SerializationFormat` deleted outright rather than reduced to one case.
  The parameter was threaded through `encodeSerialValue`, `decodeSerialValue`,
  `_encodeSerialValueAtDepth` and `_SerialReader` and **never read** by either
  the encoder or the decoder, so JSON and AZON were already byte-identical.
  Both entry points now take `(value, options)`
- ✅ `serialization_deriver.cpp`: the `json` role, `FormatSet`, and the format
  cross-product. `appendFormatMethods` collapses to `appendTextMethods`
- ✅ `@Serializable`'s `bind (Serializer, JsonSerializer, AzonSerializer)`
  collapses to `bind (Serializer, AzonSerializer)`
- ✅ Tests: `SerializationDeriverTest`, `AnnotratorConformanceTest`,
  `StdlibInjectionTest`
- ✅ `compiler/…/README.md`, `README.md`, `ANNOTATIONS_DIP.MD`

Two latent bugs surfaced while removing it and were fixed in passing:

- ✅ `SerializationError.MissingField` was committed as `MissingFiel` + newline
  + `d,`, which parsed as two members, while `serialField` returned
  `.MissingField`
- ✅ `"json rejects azon separators"` and `"azon rejects json separators"`
  contradicted each other and a third test: one demanded AZON reject `:`, the
  other demanded AZON use `:`. Both passed only because the format argument
  was inert. AZON uses `:`, and one test now checks that `=` is rejected

And what has to be true after it, or the removal just loses a feature:

- ✅ `Serializer<T>` is genuinely implementable from outside the standard
  library. It was **not**, when this was first written: a user program could
  not name the pieces it needs, because a type declared in a scope keeps its
  bare name while `Scope::Type` arrives mangled, and six separate positions
  never mapped it back. Each is fixed and covered by
  `ScopeQualifiedAccessTest`:
  - ✅ `?!` took a single identifier, so no function outside `std` could
    declare `?! SerializationError` - which every `Serializer<T>` member
    must. `Parser.parseErrorSetName`
  - ✅ `impl Serializer<T> for MyCodec` did not parse; the name after
    `impl` was a bare identifier. `Parser.parseImplHeadName`
  - ✅ `SerialValue.Text(x)` did not resolve, in expression or pattern
    position. `lookupEnum` / `lookupSlot` / `lookupFail` now take the
    scope-qualified form that `lookupStruct` already accepted, and
    `SymbolTable.canonicalTypeName` gives the resulting type its declared
    identity
  - ✅ `SerialField(…)` construction failed: the injector recorded the
    qualifier and the mangled name as referenced, never the bare tail that is
    the declaration, so the pack was never injected
  - ✅ `ArrayList<SerialField>` was a parse error; `isGenericCallAhead`
    stopped at `::`
  - ✅ `impl Spec for Scope::Type` named a *field*, because `Type::member` is
    the decorator's field target and the two share a spelling. A member target
    must be bodyless, so a body settles it in the parser; a bodyless one is
    settled by `ScopeQualifiedImplTargets`, once every declaration is present,
    on what the names denote - `A::B` is a type when `B` is a declared type and
    `A` has no member `B`, so a field named after a type still reads as a field
- ✅ A worked example of a third-party format, tested: `ThirdPartyFormatTest`
  builds `KV`, a line-oriented `key=value` format sharing no grammar with
  AZON, and round trips a compiler-generated codec through it. A second test
  implements `Serializer<T>` entirely by hand for a pack carrying no decorator
- ✅ The decorators work for it exactly as for AZON: `@SerialName` renames,
  `@SerialIgnore` omits and restores the declared default on read, and
  `ignoreUnknownFields` behaves the same, because they shape the value tree
  rather than the text format

None of these were serializer-specific. `Compare.Less` was equally
unspellable, so the fixes reach every scope-scoped type in the language.

---

## 5. Diagnostics

- ✅ Errors that name the problem *and* the fix (the comparison and cast
  diagnostics are the standard to hold)
- ✅ Line numbers on diagnostics
- ✅ Scope/import hints for unknown names
- ✅ CLI diagnostics show the file, line, column and underlined source span.
  Messages with only a line use the quoted identifier or that line (#102).
- ✅ Multi-line spans underline the affected part of each line (#102).
- ✅ [Diagnostic code index](../DIAGNOSTICS.md), also printed by `azora diagnostics` (#103).
- ✅ Warnings separated from errors, with `--warnings-as-errors` (#103).
- 🟨 Parser mutation tests and source diagnostics for excessive nesting
  (#130, §9.2). Internal failures in other compiler passes still need auditing.
- ⬜ "Did you mean…" suggestions
- ✅ Import, receiver, cast and comparison hints use current syntax (#104).
- ✅ Exact text for every registered diagnostic class, checked against the
  registry in `tests/unit/diagnostics_test.cpp` (#104).

---

## 6. Backends

### 6.1 Parity - a release gate

- ✅ The [conformance suite](../tests/CONFORMANCE.md) runs whole programs
  and checks target-specific compile errors (#105). Each supported execution
  compares stdout with the same file. Each unsupported target must refuse
  with the recorded diagnostic and produce no artifact. The suite currently
  checks 46 refusals. Host-specific programs require their own adapters.
- ⬜ The known silent divergences, each of which compiles everywhere and means
  something different per target:
  - ✅ *(re-checked 2026-12-26)* `inject` (§3.5)
  - ⬜ `await` under Wasm lowers to its operand; tasks run inline (§3.3)
  - ✅ WebAssembly refuses `delay` without a host clock (#105).
  - ✅ *(2026-12-26)* A failed `assert` under Wasm loses its message (§3.2)
  - ✅ `hash` for pointer-backed values disagrees between LLVM and the
    interpreter (§1.1; closed 2026-11-07)
  - ✅ *(2026-11-19; closed 2026-12-09)* Float and Double text, and `Float`
    precision on the interpreter (§1.1). A real is written as its shortest
    round-trip text by one function in std.core (`_doubleText`, `_floatText`)
    that every compiled target calls, and the interpreter computes `Float`
    arithmetic in single precision. Real-to-integer `as` saturates and `as*`
    reads bits identically everywhere (CAST_DIP §1.1, §1.3); a shift count
    outside the width panics, or traps on WebAssembly. `"x " + m` with a null
    `m` writes `null` everywhere. Programs: `tests/runs/reals`, `nullables`,
    `shifts`

### 6.2 Interpreter

- ✅ Executes the full language; drives tests, REPL and playground
- ✅ Real parallelism for tasks
- ⬜ Performance adequate for large test suites
- ⬜ Leak/ownership checking mode

### 6.3 LLVM

- ✅ Emits `.ll` runnable under `lli`
- ✅ Structs, arrays, methods, operators, casts
- ✅ Scoped-arena subsystem deleted. It was left behind by the `scope alloc`
  removal and was **unreachable**: `arenaStack` was cleared, read and restored
  but never pushed to, and `stmtUsesAllocScope` had no branch that could return
  `true`, so `programUsesArena` was permanently `false`. Around 300 lines went,
  including the `%azora.arena` type, the `@__azora_current_arena` thread-local,
  `__azora_arena_begin` / `_alloc` / `_free_all` / `_detach_current`, and the
  branching `__azora_alloc`. The interpreter's matching `regionAllocations`
  deque, also never pushed to, went with it
- ✅ *(re-checked 2026-11-19)* ~~Placeholders remain for closures, `defer`,
  compound types, pointers~~: a closure with a capture list, `defer`, tuples
  and `alloc`/`purge` through a pointer print the same on `lli` as on the
  interpreter and WebAssembly. What is left of the placeholder shape is the
  next two items and the 16-byte closure crossing (§1.1)
- ✅ `hash` for pointer-backed values (§1.1; closed 2026-11-07)
- ✅ *(2026-12-26)* Unsupported global statements emit a comment
  (`; unsupported global statement`) - must be an error, and are one
- ✅ *(found 2026-11-19, closed 2026-12-26)* `println` of a type the LLVM printer does not know
  prints the text `<value>` (`LlvmCodegen` print fallback, twice) - must be
  an error, or unreachable and asserted so. The reachable case is closed:
  printing or interpolating a **function value** showed an internal object
  name on the interpreter, `<value>` or an address on LLVM and a table index on
  WebAssembly; it is refused now (`cannot print a function value - a
  function has no text; …`, `DisplaySpecTest`). The fallback is an error now,
  `the LLVM target cannot write a value of type Any as text`, and so is the
  number WebAssembly wrote (`tools/test-cli.sh`). What reached it has its text
  on every target: a caught error is its case's name (`Closed`), an optional is
  what it holds or `null` (`Color.Red`, `[1, 2]`), and `x as String` of a
  generic `x` needs `where T: Display`, as `"${x}"` does. `ArrayList.into`,
  `Set.into`, `Deque.toString` and `Queue.toString` need it too
  (`tests/runs/text-of-values`, `containers-as-text`, `errors-with-data-named`)
- ✅ *(found and fixed 2026-12-26)* A member of an applied type lost the type's
  arguments: `Self` in `impl Pair<T>` was a bare `Pair`, and
  `Pair<Double>::right` called the property without `Double`, so a field read
  off either had no type, and `<value>` was printed for it. A number written in
  such a member, or given to a field of a generic pack (`Pair(1, 0)` where
  `T is Number`), stayed an integer's bits: `Pair<Double>::right.x` printed
  `4.9E-324` (`tests/runs/members-of-applied-types`)
- ⬜ *(found 2026-12-26)* Generic code may answer `One<Int>` where it declares
  `One<T>`: `func<T> f(x: Int): One<T> where T is Number = One(x)` is accepted,
  and `f<Double>(1).x` reads the integer's bits. Outside generic code the same
  is refused (`expected One<Double> but got One<Int>`)
- ✅ *(reported and fixed 2026-11-20)* Adding a new module that declares one
  trivial annotated pack (an `@Panel` pack) and importing it from the entry
  made a multi-file program that built on LLVM fail with `LLVM cannot read
  member '.Digit5' of Any yet`. Cause: the type a leading dot (`.Name`,
  `.(…)`) resolved to was recorded by line and column alone, and every module
  numbers its lines from 1 - a library's `.(key)` at 262:50 overwrote a
  program's `.Digit5` at 262:50 whenever it resolved later, which one more
  module made it do. The record is keyed by the member's name too
  (`Feature003SyntaxTest.leadingDotsAtTheSamePositionInTwoFilesKeepTheirOwnTypes`)
- ⬜ Debug info (DWARF)
- ⬜ Optimisation pipeline and `--release`
- ⬜ Native linking - produce an executable, not just `.ll`

### 6.4 WebAssembly

Several constructs degrade silently; each is a potential miscompile.

- ✅ Emits WAT with linear memory and host imports
- ✅ Value-returning `when`/`if` (fixed - was rejected by the validator)
- ✅ *(re-checked 2026-11-19)* ~~`ForEach` is a no-op~~: `for` over an array
  literal, an `ArrayList` and a range prints the same as on the interpreter
- ✅ *(re-checked 2026-11-19)* ~~Unsupported methods "degrade to the
  receiver"~~: a method WebAssembly cannot lower is a target error
  (`emitMethodCall`)
- 🟨 *(re-checked 2026-11-19)* `VariantLit` / `SlotPattern` no longer emit
  `(i32.const 0)`: a variant is a target error (`no WebAssembly layout for
  pack 'Shape'`, `cannot lower an anonymous variant value yet`). Explicit, but
  a `variant enum` does not run on WebAssembly at all - including std's
  `Option<T>`
- ✅ `?.` on all three targets (#109, `tests/runs/safe-member`)
- ⬜ `Set`/`Map` literals are target errors
- ✅ *(2026-12-24)* Call temporaries (packs and arrays lent to a call) were
  never freed (§1.1). `tests/runs/wasm-heap-stays`
- ⬜ Synchronization (`Atomic`, `Mutex`, `Channel<T>`) is a target error -
  needs the threads proposal's shared memory, or a single-threaded meaning
  stated (§3.3)
- ✅ `delay` requires a host clock and is a tested target error (#105).
- ⬜ Strings and memory management beyond the MVP
- ⬜ Host interop story - imports and exports across the Wasm boundary
- ⬜ `wasm-opt` integration and a size budget

---

## 7. Tooling

### 7.1 CLI

- ✅ `azora run` / `check` / `compile` / `repl` / `version` / `help`
- ✅ Targets `wasm`/`wat`, `llvm`/`ll`, `ir`, `ast`
- ✅ `--debug` / `--release` / `--test` flags
- ✅ Multi-file projects auto-discovered
- 🟨 `azora test` - first-class runner with reporting. *(re-checked
  2026-11-19: runs a file's, a directory's or a project's `test` blocks,
  `--llvm` for a project; no `--wasm`, no filtering, no machine-readable
  report.)*
- ⬜ `azora fmt` - **no formatter exists**
- ⬜ `azora doc` - **documentation generator: nothing exists, not even
  partially.** There is no `doc` command and no doc-comment pipeline: the lexer
  discards `/** … */` entirely, so the `@param` / `@return` / `@generic` tags
  written throughout `std` are read by people and by nothing else. Today's
  documentation is hand-written Markdown - this roadmap, the DIPs, the READMEs -
  kept true by review rather than generation. What a generator needs first:
  - ⬜ The lexer keeps doc comments and attaches them to the declaration that
    follows, instead of dropping them
  - ⬜ A tag vocabulary that is specified and checked: `@param` naming a
    parameter that exists, `@return` on something that returns, `@generic` on a
    declared type parameter
  - ⬜ Output format decided, and whether it renders the scope/module tree
  - ⬜ `azls` hover reads the same comments, so the editor and the generated
    docs cannot disagree
- ✅ `azora new` - project scaffolding *(re-checked 2026-11-19; with `build`,
  `run`, `test`, `add`, `remove` - PACKAGES_DIP)*
- ⬜ Consistent exit codes; `--json` diagnostics for tooling
- ⬜ Diagnostics output format is `--json`; it should be AZON, like every other
  structured format the project emits

### 7.2 Language server

- 🟨 Error-tolerant highlighting, diagnostics, completion, hover, document
  symbols. *(re-checked 2026-11-19: 94 tests, none failing; it was 16 of 42
  failing.)* Still 🟨 for the open items below
- ✅ Reflective loading for Azora Studio, optional prelude
- ✅ `AZLS_DIP.MD` written
- ✅ *(re-checked 2026-11-19)* ~~The server points at `../Internal/Std`~~: no
  reference to that layout is left in `azls/src`
- ⬜ **Hover reads `///` and `//`, not `/** */`.** `std/math.az` has 65 `/** */`
  blocks and zero `///` lines, so every doc comment the standard library carries
  is invisible in the editor
- ⬜ The server still assumes the `use` import model the language replaced with
  `import`, which is why five debug-session tests time out
- ✅ The LSP wire format uses JSON-RPC 2.0 with Content-Length framing
  (#114). This leaves Azora-owned project formats unchanged.
- ⬜ Nothing checks that the highlighter and the compiler's lexer tokenize the
  same source the same way
- ✅ R-5 (#114). Use one long-lived `azls --stdio` process per workspace,
  speaking LSP to all editors (AZLS_DIP §13).
- ⬜ Implement and ship the new server against this compiler. The CLI
  `analyze`, `hover`, `definition` and `complete` commands remain available.
  The IDEA plugin can keep using its bundled server during the transition.
- ⬜ Go-to-definition across files (it finds declarations in the current file
  and reports an external one by name only)
- ⬜ Find references
- ⬜ Rename
- ⬜ Signature help
- ⬜ Inlay hints
- ⬜ Workspace indexing and cross-file intelligence
- ⬜ Incremental parsing
- ⬜ Code actions wired to §6 diagnostics
- ⬜ Semantic tokens
- ⬜ Formatter integration
- ⬜ LSP conformance tested against a real client
- ✅ ~~`AZLS_DIP.MD` is empty~~ *(re-checked 2026-11-19: 1,899 lines)*

### 7.3 Debugger

- ✅ Line markers in debug builds; step/breakpoint execution
- ⬜ Variable inspection
- ⬜ Call stack
- ⬜ Conditional breakpoints
- ⬜ Native debugging via DWARF
- ⬜ DAP conformance

### 7.4 Package manager - the largest missing piece

`build-tool` is four files: `Main`, `AzoraConfig`, `TomlParser`,
`HtmlGenerator`. None of it is dependency management.

- ⬜ **Drop TOML: the manifest is AZON.** `TomlParser` and `AzoraConfig` read
  `azora.toml`, which is the one place in the project that uses a foreign
  configuration format - JSON came out of the serializer for the same reason,
  and a language that ships AZON should not ask its users to learn TOML to
  configure it. The example projects are converted (`azora.azon`), and the
  `azora` CLI's package commands read only AZON (2026-11-07). The separate
  `build-tool` (`azora-build`, whose commands `azora` now has) still reads
  `azora.toml`: convert it or retire it.
- ✅ Manifest format specified (PACKAGES_DIP.MD §1-§2)
- ✅ Dependency resolution with a lockfile (PACKAGES_DIP §3-§4)
- ⬜ Semantic versioning policy
- ✅ Registry decision (#118, R-3). Defer hosting, publishing, authentication
  and yanking until after 0.1 (PACKAGES_DIP §2.5).
- ✅ Path and git dependencies
- ✅ Build profiles and feature flags (#119, PACKAGES_DIP §2.7)
- ✅ Reproducible builds with fixed inputs (#120, PACKAGES_DIP §5.1)
- ⬜ Vendoring / offline mode
- ✅ Workspaces (one lockfile at the root; `azora build` checks every member)
- ✅ Package sources cannot shadow the active standard library (#120)

### 7.5 Editors

- ✅ Azora Studio hosts `azls`
- ✅ IntelliJ plugin (`org.azora.lang.idea`)
- ⬜ Both track `0.1`
- ⬜ VS Code extension
- ⬜ tree-sitter / TextMate grammar for third-party editors

---

## 8. Performance and the edit-run loop

Nothing here is measured today.

- ⬜ Benchmark suite: compile time and runtime
- ⬜ Published baselines tracked per commit, with regression alerts
- ⬜ Compile-time target for a 10k-line project
- ⬜ Runtime within a stated factor of C on a defined set
- ⬜ Binary size budget
- ⬜ Parallel compilation
- ⬜ `IrOptimizer`'s effect measured

---

### 8.1 Incremental compilation

Architectural rather than an optimisation bolted on late.

- ⬜ A compilation unit smaller than the whole program, with a stated boundary
  (module? file? declaration?)
- ⬜ A dependency graph precise enough to know what a change invalidates,
  including through `inline`, macros and CTCE - a compile-time function's
  result depends on its inputs, so the graph has to model that
- ⬜ On-disk cache of parsed, resolved and lowered artefacts, keyed by content
- ✅ Package interfaces (#123) are keyed by the interface format, compiler
  version and caller's compiler identity (`--interface-compiler`, use a build
  identifier for development binaries), std version and sources, package
  paths and contents, program naming and imports, profile, sorted defines,
  warnings policy and part count. A change to the package declarations reached
  by the program rebuilds the interface before linking. Native objects also
  depend on the clang version and flags.
- ✅ `python3 tools/test-incremental.py` compares the LLVM parts and native
  executable byte for byte after a one-function edit against an empty cache.
  The cold build discovers the package interface and compiles against it
  immediately. This adds a front-end pass to a cold build.
- ✅ The same test times compilation through linking. Locally the edit rebuilt
  1 of 9 objects in 0.266 s versus 0.743 s clean (36%). The object count and
  output are checked on every run. Timing is reported without a threshold.

### 8.2 Hot reload

- ✅ [Hot reload for LLVM, WebAssembly and the interpreter](../README.md#hot-reload) (#124). A running
  program swaps a complete set of compatible bodies at once. Calls already
  on the stack keep their code. New calls see the new version.
- ✅ The parser records declarations outside function bodies. The watcher
  checks signatures, type layouts, spec dispatch, globals, ownership metadata,
  reactive slots and conditional effects before publication.
- ✅ A swap keeps existing owners and their `remember`, `retain` and
  `preserve` cells. A fresh process clears them. Durable persistence
  remains a host concern (§3.4).
- ✅ `azora run --watch` works from the CLI or an editor task with files and
  projects. `--llvm` loads native images through a shared dispatch table.
  `--wasm` replaces function entries in Node.js or, with `--browser`, a
  browser worker while sharing the original memory, global cells and
  closure table. See [native target requirements](../README.md#native-development-targets).
- ✅ Invalid edits keep the previous run. Incompatible valid edits report a
  reason and request a clean restart. Compiled workers have a bounded
  shutdown period. `tools/test-hot-reload.py` exercises live file and project
  edits, including escaped closures and calls from a running task.

---

## 9. Testing and CI

### 9.1 The 75 failing tests - a release gate

✅ *(closed 2026-11-06, delivery-plan step A1, "the suite has no failures" in
the progress log; re-checked 2026-11-19.)* Every one of the 75 (in
`TypeRefTest`, `LlvmAggregateExecTest`, `StdlibInjectionTest`,
`ArrayStdlibTest`, `WebsiteExamplesTest` and 25 other classes) was fixed or
deleted with a stated reason, and the suite has had no failure at any
recorded run since. Last run of the previous suite 2026-11-18, with the
native backends required: compiler **3,146 tests, 0 failures, 0 skipped**;
AZLS **94, 0 failures**. Since 2026-12-08 the gate is `tools/run-tests.sh`
(unit tests, the recorded cases, whole programs and std's own tests). What
keeps this gate shut is CI on every platform (§9.2).

### 9.2 Infrastructure

- ✅ 3,146 compiler tests and 94 AZLS tests covering language, stdlib and
  codegen *(2026-11-18)*
- ✅ Execution tests through the interpreter, LLVM (`lli`) and Wasm (`wat2wasm`)
- ✅ Golden-file codegen tests
- ✅ `ReadmeSnippetTest` compiles every `azora` block in `README.md`, so the
  documentation cannot drift from the language without failing the build
- ✅ `TESTING_TRACING_DIP.MD` written: `test` blocks, `.This` / `.All`,
  `azora test`, `trace` and `panic`
- ✅ A failed direct scalar comparison shows both operand values (#125).
- ✅ *(re-checked 2026-12-26)* `azora test --wasm` runs them under node
- ⬜ Tests compile with `release = false`, so a release-only miscompile cannot
  be caught by the suite at all
- ✅ *(2026-12-26)* Tests shared one interpreter: a `solo` or a thread-local one
  changed was seen changed by the next, and a task that failed ended the whole run.
  Each is a program of its own now, as it is natively and as WebAssembly
  (`tools/test-cli.sh`)
- ⬜ No test filtering, setup/teardown, parametrised tests, timing, skip markers
  or machine-readable output
- ✅ A failing `test .All` names the child that failed on every backend (#127).
- ✅ `--trace-level` filters or disables runtime traces and `--trace-sink`
  selects stdout or stderr (#128).
- ⬜ CI on every push across all backends and platforms, using `--strict` (a
  compile error only fails the run under that flag)
- ⬜ Coverage measured against an agreed target
- ✅ Parser mutation tests (#130). `make unit` runs 2,000 mutations of
  language examples plus an excessive nesting check. Reproduce a run with
  `AZORA_FUZZ_SEED=130 AZORA_FUZZ_CASES=2000 build/release/unit-tests robustness_test`.
- ✅ Ownership property tests (#130). Compare the checker with an independent
  model of live owners across moves, rebinds and early returns on both
  branches, for each of two resources (90 cases).
- ✅ Run the conformance suite with `AZORA_TEST_COMPILER` (#105).
- ⬜ Performance regression tests
- ⬜ Nightly builds

---

## 10. Documentation

### 10.1 Specification

- ✅ **All 34 DIPs are written.** Every shipped feature now has one
- ⬜ Stale DIPs corrected:
  - ✅ `TYPE_DIP.MD` §9 documented deleted intrinsics and `oper as<U>`
  - ✅ `FUNCTIONS_DIP.MD` and `PACK_IMPL_DIP.MD` documented
    `impl oper[] for X { self&, index -> }`, a form that errors
  - ⬜ `SYNTAX.MD` shows `where T: oper<` and operator-list typealiases, both
    rejected
- ⬜ A single normative language reference assembled from the DIPs
- ⬜ Grammar published (EBNF) and the parser verified against it
- ⬜ Memory model written down
- ⬜ Loose docs folded in or archived: `LAMBDA.MD`,
  `Scope.md`, `RealmEnum.md`, `StdDynamic.MD`, `UNSAFE.MD`

### 10.2 Learning material

- ✅ Book, playground, docs and landing repos exist
- ⬜ All of them track `0.1`
- ⬜ Tutorial: install → first program → first package
- ⬜ Cookbook covering every major feature
- ⬜ Migration guide to `0.1`
- ⬜ Generated stdlib API docs

---

## 11. Stability

- ✅ Stability policy published - what `0.1` guarantees (STABILITY_DIP §1-§2,
  2026-11-07)
- ✅ Deprecation process defined (warn → error → remove; STABILITY_DIP §4)
- ✅ *(2026-11-14)* `@Since` / `@Experimental` / `@Deprecated` semantics
  documented and enforced (STABILITY_DIP §3): each use of a deprecated
  declaration in the unit's own code is a warning naming the replacement -
  calls (folded ones included), constructions, types, cases, members, fields,
  spec members, globals, decorators; experimental uses are reported when asked
  for (`azora check --experimental`; owner's decision, since most of std is
  experimental); `@Supress(kind: .Deprecated)` silences. `spec` declarations and
  their members now keep their decorators (the parser dropped them). Open:
  uses the language makes implicitly (operators, indexing, iteration,
  templates, `as`)
- ✅ *(2026-11-14)* The public surface of `0.1` explicitly enumerated:
  `std/STABLE_SURFACE.txt`, generated from std (STABILITY_DIP §2.1) and
  checked by `StdSurfaceTest`. It shows what std has not yet marked - see
  §4.2's marker audit
- ✅ In 0.1 only reporting experimental uses requires opt-in (#134).
  `check` and `analyze` cover both modes in `tools/test-cli.sh` (STABILITY_DIP §3.2).
- ⬜ A compatibility suite `0.1.x` must keep passing - its contents are
  defined (STABILITY_DIP §5); no release job runs it yet
- ⬜ Release process: versioning, changelog, signed artefacts, announcement

---

## 12. Strategic decisions

Settle these early; each reshapes the schedule.

- ✅ **12.1 Self-hosting.** Decided 2026-11-07 (A6), revised 2026-12-08: the
  `0.1` compiler is the C++ one at the repository root; the Azora compiler is
  accepted and staged after 0.1 as roadmap Track E (E1 parser, E2 semantics
  and IR, E3 code generation and the bootstrap fixpoint, E4 switch-over), each
  stage differential against the C++ compiler.
- ✅ **12.2 Generics: erasure or monomorphisation** - decided 2026-11-07:
  erasure, plus monomorphization where erasure cannot represent a call or a
  measurement shows it costs (GENERICS_DIP §21)
- ✅ **12.3 Primary backend** - LLVM for native, Wasm for web
- ✅ **12.4 ABI stability** is outside 0.1 (#137). Distribute Azora
  libraries as source and rebuild all Azora objects with one toolchain.
  STABILITY_DIP §2 describes the boundary with C and the host.
- ✅ **12.5 Target platforms** - decided 2026-11-07 (TARGETS_DIP.MD): macOS
  arm64/x64, iOS arm64, Android arm64-v8a, Windows x64/arm64, Linux x64/arm64,
  wasm32; supported once CI runs on each, `arm64-apple-macosx` today
- ✅ **12.6 Inheritance** - `dyn` spec dispatch is the whole story: composition
  plus capabilities, dispatched through a spec-typed value. There is no
  implementation inheritance and none is planned

---

## 13. Release plan

*(Written 2026-11-19, replacing the earlier "stop the bleeding → hardening"
outline, whose first stage - §9.1 and the §12.1–12.3 decisions - is done.)*

Milestones run roughly in this order; within one, items are independent
unless a line says otherwise. A milestone is done when its exit check holds,
not when its items are ticked. Each change goes through every stage it
touches (parser → semantics → IR → interpreter, LLVM, WebAssembly), with
tests on each backend, and the full suite stays at zero failures.

**M1 - No known miscompiles (§1.1 empty).** In order:

1. One `T` in two owners: apply OWNERSHIP_BORROWING_DIP §20 to type
   parameters (a by-value use of an unbounded `T` moves it; a second use is
   use-after-move unless `where T: Copy`). Then sweep std and the Engine for
   code that duplicated a `T`.
2. Kept 16-byte cells: once (1) holds, the keeper frees its cell (drop glue
   per GENERICS_DIP §21.2) *(done 2026-12-07)*; WebAssembly's `Cent?` gets
   its own cell *(open)*. Found on the way, each its own §1.1 item: a `T`
   that generic code lets go of is never destroyed *(done 2026-12-07, drop
   descriptors; the cases still leaking are §1.1 items)*, nor are a generic
   closure's captures.
3. Closures over 16-byte types through a generic function type: an adapter
   at the conversion (§21.2).
4. Reals: `Float` rounds to 32 bits on the interpreter; one text rule for
   `Float` and `Double` on every backend (shortest decimal that reads back as
   the same value), implemented exactly once per backend and checked against
   an oracle on a large random set; WebAssembly's exponent and infinity bugs
   go with it.
5. ~~A wide literal where nothing types it is checked against `Int`~~ *(done
   2026-12-25, #66)*.
6. ~~Optionals narrow after `!= null`~~ *(done 2026-11-19, R-9)*; ~~`?.` on
   LLVM and WebAssembly~~ *(#109)*; `Int? + Int` refused; `as?` from `Any` to an enum.
7. ~~`Long(53) ->` in a `when` expression~~ *(done 2026-11-19)*.
8. The parsed-and-dropped remainder: an `inline prop` alias's written type,
   a type function's visibility, `@name[…]` whatever `name` is.

Exit: §1.1 has no ⬜, and each closed item has a test on every backend.

**M2 - Backend parity (§6 gate).**

- A conformance suite: one directory of programs, each with its expected
  output, run on the interpreter, LLVM and WebAssembly by one test. A program
  a backend cannot express names the target error it must produce, so a
  missing feature is visible as an expectation, not a skip.
- Integer overflow qualified on it: division edge cases, shift counts, 128-bit
  arithmetic (§1.2).
- Every remaining silent degradation becomes a target error: WebAssembly's
  `await`, `delay` and `inject` (§6.1). LLVM's print fallbacks are errors, and a
  failed `assert` keeps its message, since 2026-12-26.
- WebAssembly: variants (and with them std's `Option<T>`), `Set`/`Map`
  literals, freeing call temporaries.
- LLVM: linking an executable, not only `.ll` under `lli` (toolchain per
  decision D-1).

Exit: the conformance suite passes on all three backends, and a grep of both
code generators finds no placeholder output.

**M3 - Memory and ownership (§1.3).** Native `String`s freed; destructor order
written down and identical on every backend; the borrow-check matrix
(closures, generators, `defer`, contracts, `async`, pattern bindings) and the
use-after-move matrix per binding kind, each as tests; leak checking for test
runs (LLVM under `leaks`/AddressSanitizer in the suite, as
`WideCellOwnershipExecTest` does).

Exit: the matrices are in the suite, and the conformance programs run clean
under AddressSanitizer.

**M4 - Concurrency scope (§3.3). Owner's decision first.** Proposed for 0.1:
`async`/`await`, `delay`, `Channel<T>` whose `receive` waits, `Atomic` and a
`Mutex` that blocks, with a one-page memory model (sequentially consistent
atomics; a data race is a program error). WebAssembly keeps refusing them. Out
of 0.1: OS threads and `JoinHandle`, `Send`/`Sync`, structured cancellation.
`launch` is deleted *(done 2026-12-26)*; the three experimental delay wrappers
were removed in #84.

Exit: what 0.1 promises is written in CONCURRENCY_DIP, and everything else is
listed in §14.

**M5 - Packages (§7.4).** Retire `build-tool` and its `TomlParser` (the
`azora` CLI already does its job with AZON); a semantic-versioning policy in
PACKAGES_DIP; a test that a lockfile reproduces a build byte for byte.
**Decision (R-3).** Ship path and git dependencies only in 0.1.

Exit: `new` → `add --git` → `build` → `test` on a clean machine, twice, with
identical lockfiles, LLVM text and executables.

**M6 - Tooling and documentation.** `azls` (the LSP server and open items in §7.2); debugger variable inspection and call
stack (§7.3); `azora test` filtering and a machine-readable report; the std
quality bar (§4.2); diagnostics (§5: no internal exception reaches a user,
spans and carets, error codes); a language reference assembled from the DIPs
and a tutorial from install to first package (§10).

Exit: a newcomer can follow the tutorial on 0.1 without help, and every
diagnostic class has a test asserting its text.

**M7 - Release mechanics.**

- CI on every platform in §12.5. *(2026-12-08: the compiler builds offline
  with `/usr/bin/clang++` and `/usr/bin/make` alone; a CI machine needs only
  the Xcode command-line tools.)*
- The Engine as the smoke test: today 8 of its 31 packages build; 0.1 needs
  31 of 31 on the release compiler.
- The compatibility suite (STABILITY_DIP §5) runs as a job.
- A release-candidate cycle with `std/STABLE_SURFACE.txt` enforced
  (`StdSurfaceTest` already fails on drift; the RC freezes it), a changelog,
  and the owner's review of the stable listing.

Exit: an RC built by CI on every platform, the Engine building on it, and two
weeks without a change to the stable surface.

**Decisions waiting for the owner**

| # | Decision | Proposed |
|---|---|---|
| R-1 | Float text notation (M1.4): keep today's interpreter form (`0.30000000000000004`, `1.0E19`, `Infinity`, `NaN`) or another | keep it; only the digits are fixed by the rule |
| R-2 | Concurrency in 0.1 (M4) | as proposed under M4 |
| R-3 ✅ decided | Registry in 0.1 (M5) | path and git only, registry after 0.1 |
| R-4 ✅ decided and done 2026-12-26 | `launch { }`: syntax or delete | deleted; `async { }` covers it |
| R-5 ✅ decided | `azls`: speak LSP or keep the bespoke interface (§7.2) | LSP |
| R-6 ✅ decided | Experimental features: opt-in to use, or only to report (§11) | report only for 0.1 |
| R-7 ✅ decided | ABI stability in or out of 0.1 (§12.4) | out |
| R-8 ✅ decided 2026-11-19 | How std's generic code duplicates a `T` once §20 is enforced (M1.1; 190 sites) | `take` where the value is consumed (constructors, rebuilds, swaps); `where T: Clone` and `.clone()` where a new collection is made from a borrowed one (sorts, merges, slices), so containers and resources stay sortable; `where T: Copy` only where a copy must be implicit |
| R-9 ✅ decided and implemented 2026-11-19 | Optional narrowing (M1.6): which bindings and which conditions | the rule written under §1.1's narrowing item: immutable locals and parameters; `!=`/`==` null in `if`, `&&`, `\|\|` and early exits; never a `var` |
| R-10 ✅ decided 2026-11-19, implemented 2026-11-20 | How a spec member states what it needs of its type's parameters (R-8 is blocked on it) | allow a `where` clause on a spec member (`func &.keys(): List<K> where K: Clone`); an implementation may then rely on it, and a caller must satisfy it - the same rule members of a type already follow |
| R-11 ✅ decided 2026-11-20 (borrows), accessors done | What an accessor of a generic container returns once §20 holds (`get`, `getOrDefault`, `first`, `list[i]`; ~90 sites) | a borrow of the stored value (`func &.get(key: K&): V&?\|self\|`), so reading never copies and works for any `V`; an owned copy stays available as `.clone()` under `V: Clone` |

---

## 14. Explicitly out of scope

Recorded so they do not creep in.

- Incremental/parallel compilation beyond the §8 targets
- Standard HTTP clients, servers and regular expressions (#100)
- A GUI framework or game engine in the standard library
- Binary compatibility of Azora libraries across compiler builds (#137)
- Full C++ interop (C only)
- Distributed or actor concurrency beyond threads and tasks
- A JIT
- Formal verification of the ownership model
