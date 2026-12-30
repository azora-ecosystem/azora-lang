# Azora ecosystem execution log

Plan: [150-step delivery plan](ECOSYSTEM_DELIVERY_PLAN.md).
Initial evidence: [2026-09-08 audit](ECOSYSTEM_AUDIT_2026_09_08.md).

## Current status — 2026-11-16

The ordered short- and long-term plan for the language, Engine and Studio
(every OS and graphics backend, written in Azora; packages; editor plugins;
self-hosting; a flagship game as the qualification) is
[the 2026-11 roadmap](ECOSYSTEM_ROADMAP_2026_11.md).
Last full run, native tools required: **3,055 tests, 0 failures, 0 skipped**;
AZLS 93 tests, 0 failures (2026-11-16). Roadmap steps A1 and A2 closed 2026-11-06 (with
decision D-6), A3 to A6 on 2026-11-07 (`Char` is a code point on every
backend; the package manager, PACKAGES_DIP.MD; decisions D-1 to D-5 and D-7,
all by the owner; D-7 and D-5 implemented the same day). On 2026-11-14 two of
0.1's §11 items closed: uses of deprecated declarations are reported
(experimental ones on request, owner's decision) and std's stable surface is
generated and checked in, and std's exposed internals were marked; see the
entries at the end. Next in §11: feature gating (undecided), the compatibility
suite's job, the release process; the owner's review of the 455-line stable
listing; Track B can start (D-1 to D-4 settled). On 2026-11-15/16 0.1's
§1.1 was worked down: bounds are kept and checked everywhere they are written
(spec arguments, a member's bound on its type's parameters and impl-head
bounds included), and tuples and arrays compare and hash by their parts. An impl
target written with a type as its argument (`impl Show for Box<Int>`) is
refused (owner's decision). §1.1 stays open on the range operator's `by` step
with `Range<T>` (a decision) and three smaller drops; see the last entries.

## Status — 2026-10-04

See [the foundation repair inventory](FOUNDATION_REPAIR_2026_10_04.md) for the
current measured results, repaired defects and remaining native qualification
work. Earlier entries below are historical observations.

Studio's required architecture is Azora compiled through LLVM to native code,
with no virtual-machine runtime or tooling dependency in the installed product.
The earlier Studio prototype is a legacy one and does not meet that gate.
Engine package/template compatibility and native Studio implementation remain
open; green language suites alone do not establish readiness for either product.

## Status — 2026-09-19

- Completed: 001–006 and 009; strict disk and bundled standard-library loading pass.
- Completed substeps: 010.C1–C2, bracket grammar and contextual array execution.
- Completed: 010.C3.1–C3.2, selected-import implementation reachability and
  removal of implicit collection storage reinterpretation.
- Completed: 010.C3.3 (closed 2026-09-19 by user decision). ArrayList runs on
  the interpreter, LLVM and WASM; its remaining items moved to 016, 019/022,
  023 and 063.
- Completed: 010.C3.4 (closed 2026-09-19 by user decision), target-owned literal
  factories for packs and specs, sequence and associative, with `where`,
  failure and ownership behaving as a call to the factory.
- Completed: 010.C3.5. Factory dependencies are discovered and carry canonical
  identities; nothing injected becomes nameable, and program names capture no
  library reference.
- In progress: 007/014. Block imports bind lexically in every file, for
  declarations, type functions and named type macros, and an import that names
  nothing is an error (2026-09-22). §5.2 keeps `func .name()`. 007 is proposed
  for closure; 014's scope members and access checks remain.
- Completed substep: 021.1. A generic call with inferred type arguments is typed
  by them in IR, so its value is no longer erased on LLVM and WASM.
- Completed substeps: 010.C4.1–C4.2. List and Set literals build the standard
  collections on the interpreter, LLVM and WASM.
- Completed substep: 010.C4.3. Map literals build the standard maps on every
  target. 010.C4.4 (untyped `[k: v]`) needs a decision.
- Completed substep: 022.1. `Hash`, `Equal` and `Order` bounds reach erased
  generic code through witness descriptors and are checked where types are
  chosen.
- Completed substep: 010.C4.4. An untyped `[k: v]` builds the standard
  `LinkedHashMap`. 010.C4 is closed; C5 (qualification) remains.
- Completed substep: 018.1. `ctor .()` runs on the interpreter, LLVM and WASM
  wherever a construction writes no arguments, once.
- The remaining 008 fixture review and 010.C5 remain open. Older entries below
  preserve the evidence at each stage.
- Engine/Studio build and release qualification remain open.

## 004 — assertion migration completed

The parser and current assertion DIP agree on `assert condition panic message`.
Migrated 172 literal-message brace forms and one `then` message in 18 library
files. The condition and message text were preserved and compared against a
reviewed before/after inventory. Existing edits in `std/quantum.az` were preserved.

Updated directly related contract/repeated-construction/test-scope fixtures and
stale comments. Assertions about the actual contracts were retained. Runtime
assertion parsing now restores trailing-lambda parser state on exceptions, like
the inline forms already do.

Added isolated tests through AST validation, semantic analysis, IR generation,
optimization, and interpreter execution. They cover condition evaluation count,
lazy messages, computed failure messages, Bool/String requirements, rejected old
forms, compile-time assertions, and pre/postconditions. Added real LLVM execution
of the stateful condition and lazy-message example, optimized and unoptimized.
The LLVM harness can execute already-emitted IR so stage tests need no stdlib.
These tests do not replace the full compiler/import integration suite.

Validation:

The previous test suite, filtered to `AssertionSemanticsTest`, `AssertionNativeExecTest`, `ContractScopeBodyTest`, `RepeatConstructionTest`, `GenericDelimiterTest`.

Result: **42 passed, 0 failed, 0 skipped**. Native tests executed with LLVM `lli`.
The broader run resolved six stale frontend failures: **14 remain** from the
earlier 20. Standard-library files with parse failures fell from **26 to 11**;
the entire library still does not load. The full 2,204-test baseline has not been
rerun because library loading still blocks its interpretation.

Historical library parse blockers observed after step 004:

| Source | First blocking construct |
|---|---|
| `algorithm/search.az` | `arr.size>..0` range spelling |
| `algorithm/sort.az` | call used as a condition in a `when` expression |
| `allocator/allocator.az` | single-statement destructor `scope` body |
| `char.az` | single-statement contract clause and `scope` body |
| `container/array.az` | single-statement `unsafe` body |
| `container/queue.az` | loop variable initialized with `=` |
| `core.az` | function named with the reserved `then` token |
| `filesystem.az` | newline before `then` in returned if-expression |
| `os.az` | explicit conditional bindings using `then` |
| `quantum.az` | single-statement contract clause and `scope` body |
| `serializer.az` | newline after an assertion's `panic` introducer |

## 005 — lifecycle and multiline body repair completed

Constructors, destructors, and properties now share a body parser accepting a
block or one statement after `scope`. Function `scope` bodies also permit a
newline before the body. Existing receiver modes, contract rewriting, and
rejection of receivers moved inside bodies are retained.

Contract clauses accept one statement or a block, including a newline before
the block. Duplicate `in`/`out` clauses remain errors; named results still use
the braced form and single-statement postconditions use `it`. Runtime and inline
assertion messages may continue after a newline following `panic`.

Fixed newline handling before `then` in statement, expression, and returned
conditionals. Explicit bindings may reuse a named condition when it should
be evaluated once.
Single-statement `unsafe` bodies lower to the existing explicit unsafe scope;
the following statement remains outside that boundary.

Corrected malformed library bodies: removed the premature opening brace before
the contracts of `groverIterations`, removed two extra allocator property closing
braces, and removed `return` from an allocator expression body. Pre-existing user
edits remain preserved. Updated the related DIPs to describe the implemented
forms and existing assertion message requirements.

Evidence:

- Declaration regressions verify repaired body and condition parsing.
- Interpreter tests execute optimized and unoptimized IR, covering successful
  and failing single-statement pre/postconditions, constructor contracts and
  property access, both conditional branches, and condition evaluation count.
- Semantic checks reject an unsafe call immediately outside a single-statement
  unsafe body. Native LLVM executes the contract, constructor/property, shared
  conditional, and lazy assertion programs in both optimization modes.

The previous test suite, filtered to `AssertionSemanticsTest`, `AssertionNativeExecTest`, `ContractScopeBodyTest`, `RepeatConstructionTest`, `GenericDelimiterTest`, `DeclarationBodyTest`, `StdlibParseDiagnosticTest`.

Result: **59 passed, 1 failed, 0 skipped**; the failure is the aggregate library
parse check. The broader frontend plus semantic/native/library run had **363
tests, 15 failures**: the same 14 previously observed frontend failures and that
library check. After the last allocator source correction, rerunning the library
check confirmed **five files** still fail (down from 11 after step 004 and 26 at
the initial baseline). These are first errors per file, not necessarily all errors:

| Source | First remaining blocker | Follow-up |
|---|---|---|
| `algorithm/search.az` | `arr.size>..0` unsupported range spelling | 006; validate empty, singleton, and descending boundaries before migration |
| `algorithm/sort.az` | guard `when` misclassifies a call condition as payload destructuring | 008–009; distinguish guards from patterns without relaxing pattern safety |
| `container/queue.az` | loop uses `=` instead of `in` | 006–007; inspect remaining scoped imports too |
| `core.az` | comparison member named `then`, which is a reserved token | 006; reconcile member naming with operator DIP and callers |
| `quantum.az` | explicit `result.h(j)` and `result.x(j)` calls | 008–009; inspect intended evaluation and written call order |

Historical inspection before the latest instruction found that the language used `reverse for` with
`..`/`..<`, while the search source alone uses `>..`. The operator DIP explicitly
proposes comparison chaining named `then`, so that collision is a design conflict
to resolve from naming rules and member-call behavior. The 2026-09-09 instruction
below supersedes the initial reverse-loop migration idea.

Full stdlib loading, the full compiler suite, WASM parity, lifecycle destruction
ordering, and Engine/Studio integration remain open. Parser body support is not
a claim that every operation inside the library is semantically implemented.

## 006 — descending ranges and member-name conflicts completed

The user's latest instruction explicitly removes the reverse keyword and loop
modifier in favor of `>..`. Implemented `for i in size>..0`, which visits
`size - 1` through `0`. Equal or inverted bounds are empty; `5>..0 by 2`
visits `4, 2, 0`. `reverse` now lexes as an ordinary identifier and remains usable
as a library function or local name. The old modifier and old operator declaration
are rejected, including when a variable named `reverse` exists.

The range AST carries direction in source-bound order, and the IR carries the
same boundary contract. The three backends now evaluate bounds and step once,
in source order; reject nonpositive steps even on empty ranges; and use widened
progression so iteration terminates correctly at Int limits. LLVM no longer
reevaluates the bound inside the loop. Compile-time loop expansion, argument
expansion, and generic constraints share descending constant progression.

The header regressions exposed passes that ignored the existing `by` expression.
Repaired step type checking, usage/effect/access analysis, relevant transformations,
and optimizer reference collection/folding. Functions referenced only from a step
are retained. Header state changes do not change an already-started range. Tests
cover ordinary and labeled continue, ordinal indices, and returned-loop break/else.

Kept `.then()` as the comparison API. `then` is allowed in explicit member-name
positions and still rejected as an unqualified local/function name. Its runtime
branch meaning is unchanged. The real comparison implementation executes in
interpreter, LLVM, and WASM with and without optimization.

Migrated the existing loop/operator tests without changing their intended output;
added the descending operator declaration beside the ascending one in the library;
corrected the queue's two `for … =` headers. The original search `size>..0` source
now parses without a workaround. Updated the controlling DIPs and superseded the
contradictory older upgrade-plan direction proposal.

Tooling source changes:

- AZLS no longer classifies `reverse` as a keyword.
- Studio's vendored lexer/parser/AST and source printer preserve `>..`. Node
  conversion uses its existing source fallback for unsupported structured range
  forms, preserving the operator instead of silently turning it into an ascending
  visual node. Full compiler-API consolidation remains step 131.
- The IDE lexer recognizes `>..` as one token, treats `reverse` as an identifier,
  and offers a descending-range snippet. Its range/member lexer probe passed
  against locally installed IntelliJ platform libraries.
- The playground's CodeMirror and Prism source definitions recognize `>..` and
  no longer reserve `reverse`; local Node checks passed. Existing generated and
  published AZLS binaries/snapshots were preserved; rebuilding installed artifacts
  remains an integration/release gate after the library loads.
- The Engine math range declaration uses the new operator spelling; this does
  not claim that generic vector iteration or the Engine build is complete.

Validation:

The previous test suite, filtered to the `frontend` package, `RangeBoundaryTest`, `ThenMemberTest`, `RangeAndMemberExecTest`, `AssertionSemanticsTest`, `AssertionNativeExecTest`, `StdlibParseDiagnosticTest`.

**376 tests: 361 passed, 15 failed, 0 skipped.** The failure names are unchanged
from step 005: 14 frontend failures plus the aggregate library parse diagnostic.
All 13 new range/member cases pass. Combined with the prior focused cases this
gives 72 passing focused checks. LLVM `lli` and Node/WASM actually executed,
including expected invalid-step failures, optimized and unoptimized.

Studio and IDE-plugin builds could not configure offline: build plugins they
need were missing from the cache.
Isolated compilation of Studio's frontend/printer and the IDE lexer uses
real local dependencies, not stubs; this is not full application qualification.
Both committed Studio range round-trip tests passed under the local test
runtime, including rejection of the former modifier. Prism and CodeMirror token
checks also verify that `..<` and `...` retain their complete token boundaries.

First library parse errors at the end of step 006 (superseded below):

| Source | Remaining blocker |
|---|---|
| `algorithm/sort.az` | call condition in guard `when` treated as payload destructuring |
| `container/queue.az` | stale `import std.{…}` selector spelling |
| `quantum.az` | explicit `result.h(j)` and `result.x(j)` calls |

Current executable numeric ranges require Int bounds. Other widths, general
user-defined iterators, and general compile-time membership assertions remain
separate completion work. Constraint-range membership was verified through the
constraint evaluator; inline assertions currently do not evaluate general `in`
expressions, including ascending ones.

## 007 — grammar repairs verified; import scope remains open

Updated five stale import fixtures from `path.{…}` to `path::{…}` without changing
path/selector expectations. Corrected receiver fixtures to use explicit prefix
receivers and compare genuinely distinct shorthand/long forms. The removed
body-receiver diagnostic now recommends the current `func &.name(...)` spelling.
Import groups now require a comma or physical newline between members, including
nested groups and multiline comments. The module DIP no longer advertises square
selector groups. The initial focused run reproduced the separator and diagnostic
bugs: **50 tests, 2 failed** before the fixes.

A verified scope defect remains: `Parser.parseStmt` appends block imports to
`pendingTopLevels`, replacing the local statement with an empty scope. The
resolver therefore sees a file-wide import. `TestScopedImportTest` even asserts
that hoisted shape in two cases; passing those tests does not prove correctness.
Its remaining obsolete bracket fixture was not simply migrated to make this
incorrect contract pass. The next import repair must preserve lexical scope in
both the AST and name resolution, with tests for sibling tests/functions,
shadowing, imported types, and nested scopes. This brings the necessary portion
of 014 forward; 007 is deliberately not marked complete.

A separate receiver discrepancy also needs reconciliation: FUNCTIONS_DIP §5.2
requires an explicit type for owned receivers (`Self.member`), while the parser
and a shorthand fixture still accept `func .member`. No owned-receiver removal
or lifecycle change is claimed in this iteration.

## 009 — library unblocking and cross-stage guard repairs

The subjectless `when` form and `when true` now treat their arms as Boolean guards
rather than classifying every call with arguments as payload destructuring.
They require `else`; previously the last guard was discarded and its value
returned even when false. Guard order, comma-arm short circuiting, fallback, and
lazy branch values are exercised through AST validation, semantic analysis,
IR generation, optional optimization, and all three execution backends.

Those tests exposed and repaired two underlying defects:

- `TypeResolver` resolved an if-expression condition without requiring Bool.
  It now enforces the same requirement as an if-statement, including lowered guards.
- WASM implemented logical AND/OR using eager integer instructions. It now emits
  conditional expressions; bitwise `&` and `|` retain their integer instructions.
  Tests cover both taken/skipped RHS paths with stateful calls in both optimization modes.

Before the guard repair, **4 of 5 new guard tests failed**. After the parser
repair, tests caught the missing Bool check and WASM's eager evaluation rather
than weakening their assertions. All five now pass.

Library migrations preserve the intended operations:

- Queue's local selector uses `std::{…}` (lexical import scope remains unresolved).
- Sorting's obsolete `if condition -> return` uses `then return`.
- Quantum's final loop uses `in` rather than `=`.
- Grover invokes `result.h(j)` and `result.x(j)` as separate statements in
  a braced loop body. Both calls retain their written order and Int arguments.
  The sequence harness executes the interpreter, LLVM, and WASM forms.

The new sequence harness initially omitted the primitive range bridge required
by the language, and failed at IR generation. It now supplies the same explicit
bridge used by the existing isolated range harness; no production range bypass
was added to satisfy the test.

Final validation:

The previous test suite, filtered to the `frontend` package, `RangeBoundaryTest`, `ThenMemberTest`, `RangeAndMemberExecTest`, `AssertionSemanticsTest`, `AssertionNativeExecTest`, `WhenGuardSemanticsTest`, `WhenGuardExecTest`, `MemberSequenceSemanticsTest`, `StdlibParseDiagnosticTest`.

Result: **384 tests, 377 passed, 7 failed, 0 skipped**, versus step 006's
376 tests / 15 failures. All eight added tests pass; eight old failures are
resolved and no new failure remains. Remaining failures: five increment AST/
expression fixtures, one obsolete scoped-import fixture, and the aggregate
stdlib parse gate. Logs: `/tmp/azora-step007-final.log` and
`/tmp/azora-step007-results.json`. `git diff --check` passes.

Only **one library source** now fails parsing: `algorithm/sort.az:246`,
`result[i] <> result[j]`. GTC §23.2 requires evaluating both mutable locations
once before moving either value, alias/borrow checks, and no cloning or extra
destruction. Implement the exchange through typed locations and all backends;
do not replace it with ordinary assignments that can duplicate move-only owners.
This is the next library gate dependency, not a completed swap implementation.
Full disk/bundled loading and the full compiler suite remain blocked and have
not been claimed as passing. Studio's vendored frontend and published tooling
artifacts were not rebuilt in this iteration.

Other match work remains under 042: subject-based when expressions currently
reuse the scrutinee across conditions and assume an omitted final test is
exhaustive without proof. The guard-only repair does not certify those forms.

## 007 follow-up — full-compiler scope leak confirmed

A controlled desktop probe used `Compiler` with a test-owned minimal stdlib
manifest (the bundled version), an empty `std.core` module, and an additional
`helpers` library containing `func answer(): Int { return 42 }`. This isolates
import resolution from the unrelated sorting parser blocker without changing
production loading rules.

| User source | Required result | Observed result |
|---|---|---|
| `main` calls `answer()` without an import | Reject | Rejected |
| `main` imports `helpers` and calls `answer()` | Accept | Accepted |
| `allowed` imports `helpers`; unrelated `main` calls `answer()` | Reject | **Accepted: leak** |
| A test imports `helpers`; unrelated `main` calls `answer()` | Reject | **Accepted: leak** |

The exact probe and output were archived at
`/tmp/azora-step008-ScopedImportProbeTest` and
`/tmp/azora-step008-import-probe.log`. The investigation probe was removed from
the regression suite: a test that merely reports acceptance is not a passing
isolation regression. It restores the previous stdlib override and invalidates
the cache in `finally`; production strict loading remains unchanged.

Removed the unused semantic `ImportResolver` class and its pipeline invocation.
It stored a module map but never read it, never received a Program, and always
returned an empty error list. No compiler, AZLS, Engine, or Studio caller used
its registration API. Pipeline documentation now accurately identifies
`Compiler`/`StdlibInjector` as the current import implementation and documents
the unresolved lexical-scope defect. Removing that placeholder is not a scope fix.

Required resolution work, before closing 007:

1. Preserve lexical import declarations and their enclosing scope in the AST;
   do not append block imports to `pendingTopLevels`.
2. Separate declaration identity `(module, namespace, declaration)` from the
   source spelling visible in each lexical scope. The current single map of
   imported short names cannot represent two scopes importing different modules'
   same-named declarations.
3. Resolve values, functions, types, extensions, annotations, and macros against
   that scope's bindings; local declarations and parameters retain shadowing.
4. Carry resolved identities through injection, macro/CTCE rewriting, semantics,
   and lowering. Injecting a dependency must not grant source-level access to it.
5. Turn the two failing probe scenarios into negative compiler regressions and
   add sibling-test, nested-scope, same-name-provider, and imported-type cases.
   Correct `TestScopedImportTest`'s hoisting assertions as part of that repair.

This brings 014's binding/identity foundation forward. A parser-only change
would leave the injection leak in place, so no such partial support is claimed.
Independent work on 008 proceeded while 007 remains open.

## 008 — increment fixtures and execution repaired

Five frontend failures assumed local increments were assignments and that
`counts[i++]` had to be rejected because the backends lacked a value-producing
node. The current AST, semantic resolver, and all three IR backends already
have variable `IncDec` support. Corrected those fixtures to retain postfix/prefix
metadata and distinguish increments from compound-assignment overload dispatch.
Added an explicit prefix/postfix parser test.

Execution tests exposed real defects rather than merely blessing the existing AST:

- WASM postfix increments/decrements emitted a read after the write and therefore
  returned the new value. Lowering now saves the old value and the updated value,
  writes once, and returns the correct one for the written form.
- WASM also unconditionally declared the target as a local. Reads and writes now
  use the existing local/global/boxed-storage rules; assignment and increment
  share the storage-write helper. Thread-local global mutation is executed in
  the tests; cross-thread TLS behavior and reactive notification are not certified.
- Constant propagation attempted to replace an increment target with a literal,
  then cast it back to `IrExpr.Var`, crashing optimized compilation. Targets now
  remain locations. Expression-nested increments invalidate old constant facts,
  including those in loop headers, call arguments, branches, and nested scopes.
  Assigned-name collection also recognizes these mutations at control-flow joins.

Four new semantic/backend tests initially produced **three failures** (two
optimizer crashes and the WASM postfix failure). They now pass optimized and
unoptimized, covering old/new values, both directions, Int and Double examples,
left-to-right call arguments, short-circuit skipping, conditional branches,
while-header increments, scope/branch exits, and thread-local global storage.
Immutable/non-numeric targets are rejected. During test development, corrected
a reserved `scoped` variable name and changed an invalid unrestricted global to
`threadlocal var`; no language restrictions were weakened for the tests.

The non-variable statement tests still describe the existing assignment
lowering. They are explicitly not proof of one-time evaluation for complex
receivers, indices, or pointers. General lvalue increments, numeric overflow,
reactive notification, and escaping-capture mutation remain under 032–034/041/056.

Final broad command is the step-007 command plus `--tests '*IncrementSemanticsTest'`
and `--tests '*IncrementExecTest'`. Result: **389 tests, 387 passed, 2 failed,
0 skipped**. All five added tests pass; the five stale increment failures are
resolved. The remaining failures are `TestScopedImportTest.aTestMayOpenWithItsOwnImports`
and the aggregate stdlib parse gate (`algorithm/sort.az:246`, `<>`). Logs:
`/tmp/azora-step008-final.log`, `/tmp/azora-step008-results.json`.
`git diff --check` passes. The full suite remains blocked by strict library
loading; the isolated backend checks do not replace it.

## Finding to retain: primitive mutable-borrow lowering

An initial assertion-condition test exposed this separate reproducer:

```azora
func increment(value: Int!) { value = value + 1 }
func main() {
    var count = 0
    increment(count)
    assert count == 1 panic "the caller must observe the write"
}
```

Through `SemanticPipeline` → `IrGenerator`, the parameter is emitted as an
ordinary value parameter (`i32 %arg.value`), so the caller's value does not change
in LLVM execution. The initial report also implicated the interpreter; the
2026-09-10 full baseline corrects that: all `ParamModifiersTest` interpreter cases
pass, including caller mutation. Its RefCell/copy-back path is separate from
native address passing. LLVM and WASM do not consume `IrFunction.refParams`;
backend parity and alias-preserving borrow lowering remain unverified.
No borrow-lowering repair is claimed here; follow up under 032–034 and 053–054,
including a full-compiler reproducer once the library loads.

The assertion evaluation test uses an explicit Counter pack to test its own
evaluation-order contract independently. This does not waive the primitive
borrow failure. WASM assertion-message loss also remains open under 043/056.


## 2026-09-10 — Step 009 complete; first useful full baseline under 010

The final parse blocker, `algorithm/sort.az`'s `<>`, is now a dedicated exchange
operation through the lexer, statement AST, semantic analysis, typed IR,
optimizer and all three execution backends. It is not desugared into ordinary
assignments, which could introduce ownership copies/drops or repeat location
evaluation. Relevant AST/IR walkers, macro/substitution paths, symbol validation,
stdlib name discovery and effect analysis now account for both operands.

The supported storage forms are mutable ordinary bindings, stored pack fields
and built-in array elements with the same static type. Each backend captures the
left location, then the right, before reading and writing the values. Array
indices are checked before writes. Identical complete locations preserve their
value after both expressions have run. Optimizer constant propagation keeps
locations intact and invalidates exchanged roots through scopes and control flow.
Exchange is conservatively effectful and is not compile-time evaluated yet.

Safety restrictions are explicit in GTC §23.2. Shared/conflicting borrows,
immutable storage, type mismatches and known owner/projection overlap are
rejected. Calls, overloaded index arithmetic, raw dereferences, borrowed binding
exchange, lazy/reactive storage and custom accessors require further location
loan work. LLVM rejects physical/resolved generic field type mismatches; WASM
rejects aggregate elements wider than its current four-byte slot layout.
Ordinary Double variable exchange works. These tests do not establish general
move-only destruction, pointer provenance, reactive notifications or all capture
and borrow forms. Packages 032–034/041/053–056 remain open.

Verification:

- **19 focused compiler tests passed, 0 skipped**, using
  the previous test suite, filtered to `ExchangeSemanticsTest`, `ExchangeExecTest`, `StdlibResolutionTest`, `StdlibParseDiagnosticTest`.
  Log: `/tmp/azora-step009-public.log`. Eight exchange tests cover raw/optimized
  execution on interpreter/LLVM/WASM, variable and field/array storage, handle
  preservation, mixed/identical locations, side-effect order, scope/loop
  invalidation, bounds traps and semantic rejection. A simple exchange also runs
  through the public `Compiler` API and real stdlib injection on all backends.
- All **49 library source files** parse. Strict production loading succeeds for
  both the explicit disk root and the actual bundled fallback, preserving the
  `Numbers` compile-time environment. Version/manifest/root-switch tests pass.
  The old bundled test was misleading: clearing the explicit override still
  found the checkout. Resolution now accepts an internal explicit search path;
  an empty path tests fallback and verifies its origin before strict parsing.
- Studio preserves exchange statements when parsing/printing variables, fields
  and indices. **Four Studio range/exchange tests passed** in isolated compilation
  of its real vendored frontend, helper files and source printer. Its older
  parser still rejects `i++` inside an index; that separate expression-parity gap
  is recorded rather than obscured by the round-trip fixture. Full Studio build
  qualification remains blocked by the previously recorded offline dependency.
  Log: `/tmp/azora-step009-studio.log`.
- The actual IDE lexer compiles against installed IDE platform jars and passes
  exchange/range/comparison checks; its checked-in lexer regression now covers
  atomic `<>` and `<=>`. This is not a full plugin build.
  Log: `/tmp/azora-step009-ide.log`.
- Playground CodeMirror and Prism recognize atomic exchange, spaceship and
  descending-range operators, including CodeMirror interpolation. The durable
  command `npm run test:lexer` passes. Published AZLS artifacts were not rebuilt.

Test development exposed an unrelated repeated-construction issue in the
isolated pipeline (`.[0; 3]` became array-literal multiplication); the storage
regressions use explicit `Array(0, 0, 0)` so they measure exchange. Native borrow
limitations and the interpreter correction are recorded above. No tests were
skipped or weakened to certify unsupported ownership semantics.

### Full compiler baseline

Command: the full previous test suite.
Result: **2,271 tests, 2,001 passed, 270 failed, 0 skipped**, in 3m39s.
This snapshot precedes the additional strict disk-loader and public-pipeline
exchange tests; their later focused result is reported separately above.
Log: `/tmp/azora-step009-full.log`; original XML snapshot:
`/tmp/azora-step009-full-xml`. A per-suite/per-failure inventory, with
explicitly truncated long diagnostic excerpts, was kept as
`ECOSYSTEM_BASELINE_2026_09_10.json` (removed 2026-12-08 with that suite).

| Test source area | Tests | Passed | Failed |
| --- | ---: | ---: | ---: |
| Frontend | 356 | 355 | 1 |
| Semantic | 112 | 103 | 9 |
| IR | 6 | 6 | 0 |
| Backend | 20 | 20 | 0 |
| Codegen / full compiler / execution | 1,752 | 1,492 | 260 |
| Diagnostics | 16 | 16 | 0 |
| Library resolution | 9 | 9 | 0 |

These are test-directory groupings, not proof that every compiler stage is
complete. Initial diagnostic groups are: 79 unresolved `arr` macros; 28 removed
assertion-message syntax cases; 113 other compilation failures; 7 expected
rejections that were accepted; 9 parser/runtime exceptions; 34 other assertions
or execution failures. Several failures in one group can share a cause, while a
single test can hide additional defects. Some negative tests fail before their
intended invariant is reached (for example signature access is masked by `arr`).

The frontend's remaining failure is the scoped-import fixture already tracked
under 007. Semantic test failures include old decorator binding/impl forms and
an old operator declaration; each needs comparison with current design before
fixture changes. Collection/serialization injection, numeric argument typing,
namespace visibility, metaprogramming constraints and backend execution have
independent work remaining. Sorting execution is still masked by `arr` failures;
loading its source does not certify sorting's runtime behavior.

**Next:** continue 010 triage with the 28 assertion fixtures and 79 `arr` failures,
reviewing intended invariants before changes. Keep 007/014's lexical imports and
identity redesign open. The full baseline is now reproducible, but 010 is not
marked complete until independent causes and cascades are sufficiently resolved.

## 2026-09-14 — Contextual array literals and collection migration (010.C1–C2)

The user's collection decision supersedes older macro and List-default designs:
`[]` supplies sequence syntax for arrays/lists/sets, `[:]` is the empty map shape,
and a non-empty sequence without a target defaults to `Array`. Standard `arr`,
`vec`, `map` and `set` construction macros are absent; user-defined macros remain
supported. DIPs are design intent: GTC §8.4/§20 now record the Array default, and
§8 distinguishes implemented array behavior from the pending factory protocol.

### Completed changes

- Bracket parsing accepts multiline contents and trailing commas, distinguishes
  keyed entries from elements, and recognizes `[:]`. Literal member/index access
  no longer conflicts with removed receiver-list call syntax or capture headers.
  The removed `![...]` set form has a targeted diagnostic. Studio's vendored
  parser and source-printer round-trip tests follow the same literal shapes.
- Expected array types survive AST copies and propagate to elements, nested
  literals, global/local bindings, assignments, function arguments/returns, conditional
  branches and pack-construction fields. Context-free non-empty sequences infer
  Array; empty sequences require an element context. Fixed nested lengths,
  incompatible primitive elements and out-of-range integer constants are checked.
  Unsupported boxing/spec targets are not silently admitted as array storage.
- IR lowering retains contextual numeric widths, including literal constants
  beyond Int's range, and converts indexed-assignment literals consistently.
  WASM array allocation, element addressing, loads, stores and exchange use the
  resolved element width instead of an unconditional four-byte i32 slot.
- The Int<7> regression exposed finite named-width sets being used as numeric
  predicates. Classification now recognizes all IrType.Integer values in the
  affected semantic/IR/native paths. Promotion uses actual integer bit widths;
  LLVM integer casts compare bits, avoiding missing sext/trunc between Int<7>
  and Byte. Named widths retain their canonical source names when reconstructed
  for type functions; unnamed widths retain structured Int<N>/UInt<N> arguments.
  Full-suite comparison caught and verified this distinction in generic promote
  resolution. This does not certify every arbitrary-width arithmetic/ABI path.
- Migrated 110 obsolete arr invocations in 31 test files, plus stale map uses and
  removed arrayOf fixtures. The macro suite defines its own `batch` macro and
  checks that standard collection macros are unavailable. Two array-property
  tests now explicitly import their declared std extensions. No compiler-only
  property shortcuts or blanket skips were added to satisfy those fixtures.
- Migrated the remaining native map macros and retired ![...] set fixtures to
  contextual Map/MutableMap and Set/MutableSet forms. Their deduplication,
  insertion/removal, string equality, iteration and global-initialization
  assertions remain intact; failures still expose unfinished collection factories.
  Six of these set checks passed with the old intrinsic punctuation and now fail
  under the required contextual syntax. This is a recorded implementation gap,
  not evidence that removing the old spelling completes its replacement.

### Validation and remaining work

Focused command: the previous test suite, filtered to `ContextualArrayLiteral`, `CollectionLiteralSyntaxTest`, `MacroTest`, `Exchange`, `ArrayTest`, `ArrayStdlib`, `WideInt`, `Numeric`.
Result: **70 tests, 70 passed, 0 skipped**. Log:
`/tmp/azora-collections-width-final.log`. Public-Compiler regressions execute the
same array program with and without optimization on interpreter, LLVM and WASM.
They cover Byte/Double/Long/Int<7>, same-byte-width casts, nested fixed-size arrays,
empty returns, context propagation and typed indexed writes/exchange.

**Six Studio tests passed** using isolated compilation of the real vendored
frontend, helpers and source printer: range, exchange and collection round trips.
Log: `/tmp/azora-collections-studio-final.log`. Full Studio/IDE build qualification
remains subject to the previously recorded offline dependency limitations.

List/Set/Map/custom target-owned factory registration and allocation are **not
implemented**. Those contextual literals receive a diagnostic rather than a
mismatched physical representation. Next: 010.C3 canonical target/factory
resolution and generic substitution, then 010.C4 actual standard implementation
construction, then 010.C5 backend/ownership/tooling qualification. The existing
ordinary listOf/setOf/mapOf functions are not proof of those requirements: they
rely on generic/spec layout and module dependency handling that remain open.

A migrated global Set fixture revealed that non-lambda top-level initializers
were seeded but never semantically resolved. This allowed a declared Set to
receive array storage and print the wrong runtime result. Global initializers
now run expression resolution and declared-type validation, with callable context
preserved for lambdas. New negative tests cover invalid global element ranges,
fixed lengths, heterogeneous/untyped-empty literals, unsupported targets and a
scalar type mismatch. A valid global Byte array executes on all three backends.
The global Set fixture now fails compilation instead of emitting incorrect code.
Focused global/type-function/native validation passed all five contextual-array
tests; its 21 remaining failures are the existing type-function constraint and
native collection/aggregate cases. Log: `/tmp/azora-collections-globals.log`.

Remaining baseline failures now expose actual sorting index-out-of-bounds errors
and removed Array::fill fixtures that were previously hidden by arr failures.
Lexical imports (007/014), generic identity, complete ownership/boxing, wide WASM
pack fields, arbitrary-width native layout and Engine integration remain open.

### Final compiler baseline for this change

Command: the full previous test suite.
Result: **2,280 tests, 2,075 passed, 205 failed, 0 skipped**.
Log: `/tmp/azora-collections-full-final.log`; XML snapshot:
`/tmp/azora-collections-full-final-xml`. The
2026-09-14 inventory (removed 2026-12-08 with that suite) recorded suite totals,
individual failures and the comparison with September 10.

Compared with the earlier 270-failure baseline, **62 previously failing test
identities now pass**, 9 old failing identities were replaced/renamed, and
6 newly failing identities remain. Renamed tests are not counted as fixed bugs.
The contextual Set migration retains six formerly passing old-syntax checks as
acceptance tests for real set factories; their behavior assertions are unchanged.
No tests were skipped to obtain this result. Full-suite failures still mean the
compiler and ecosystem are not release-qualified.

The final full run also passes all **70 tests** selected by the focused array,
collection syntax, macro, exchange and numeric suite patterns, including the new
global-initializer regression. Studio's six round-trip tests remain separately
verified; no full Studio/Engine build claim is made.

## 2026-09-15 — Collection factory prerequisites (010.C3.1–C3.2)

The implementation audit found independent blockers beneath contextual factory
syntax. The work below repairs those foundations; it does not mark List/Set/Map
literal construction complete or add a parser-only literal-factory declaration.

### Selected declarations retain their implementations

`import std.container.list::ArrayList` injected the pack but omitted its impls,
while a whole-module import included them. Declaration selection resolved the
full path, but implementation reachability only recognized module/folder paths.
The reachability pass now resolves a selected declaration's owning module. This
change affects the dependency closure, not which unrelated names are imported.

Three regressions cover a selected type's own methods, a selected factory's
result methods, and rejection of unrelated declarations/other-module extensions.
They execute through the public compiler and interpreter. Full lexical import
scope and canonical identity work under 007/014 remains open.

### Collection storage identity

Removed six implicit compatibility shortcuts between intrinsic Array/Map/Set
storage and named List/MutableList/Map/MutableMap/Set/MutableSet declarations.
Those checks only examined the short type name and performed no construction or
conversion. IR lowering also stopped overriding explicit named collection types
with the initializer's unrelated storage type. Named expected types reconstructed
for contexts now retain generic and const arguments.

Regressions use independent user-defined packs named List/MutableList/Map rather
than relying on standard-library injection. They reject storage mismatches in
bindings, assignments, arguments and returns, and verify explicit pack
construction still works. Broader generic nominal identity is still open.

### Real ArrayList growth

The default list has capacity zero; grow previously computed zero times two and
then insertion wrote to an empty buffer. Growth now allocates an initial capacity
of eight, matching clear's reusable capacity, and subsequent growth doubles it.
Capacity checks reject negative capacity and Int overflow before multiplication.
The existing mutable-list test now passes. A new interpreter regression covers
first insertion, multiple growth boundaries, order preservation, insertion at the
front, clear and reuse, with and without optimization.

The native counterpart remains enabled as acceptance work. Actual execution found:

- LLVM emits a generic get result as i8* and then compares it directly with an
  integer literal. The owner type arguments and physical return ABI must remain
  distinct and be converted explicitly. The module is rejected by lli.
- WASM emits undefined __allocBuffer and __purge calls and an undefined __null
  local. Buffer allocation and lifetime lowering are not implemented there.
- Source inspection also confirms LLVM's raw-pointer purge currently emits only
  an advisory comment. Passing scalar behavior alone would not qualify ownership
  or reclamation. Some repeated-constructor allocation expressions also lower to
  unsupported pointer multiplication; those constructors require separate repair.

No native test is disabled, and no no-op purge was added to make a test pass.
The next work is generic method/constructor type preservation and real allocation
and deallocation across targets, followed by the target-owned factory protocol.

Focused command: the previous test suite, filtered to `CollectionTargetSafetyTest`, `SelectedImportImplementationTest`, `ListConstructionTest`, `ContextualArrayLiteral`, `TypeFunctionTest.genericFunctionCallUsesTypePropertyForItsResult`.
Result: **14 passed, 0 failed, 0 skipped**. Log:
`/tmp/azora-collection-target-safety.log`. Earlier native reproducers:
`/tmp/azora-list-selected-imports.log` (6 tests, 4 passed, 2 failed).

### Full compiler validation

The full previous test suite completed with
**2,290 tests: 2,084 passed, 206 failed, 0 skipped**.
Log: `/tmp/azora-collection-foundations-full.log`; raw XML:
`/tmp/azora-collection-foundations-full-xml`. The
inventory (removed 2026-12-08 with that suite) compared test identities
with the preceding 2,280-test/205-failure snapshot. It separates formerly passing
regressions from newly added native acceptance failures; it does not count a
new failing test as a previously supported behavior regression.

This run fixes the existing `CollectionCtorTest.mutable_list_pack_exists` failure.
**No previously passing test now fails.** The two new failures are the enabled
LLVM/WASM list-execution regressions documented above; all eight other new tests
pass. No prior tests were removed or skipped.


## 010.C3.3 — generic constructor and direct method signatures (partial)

Constructor results now retain explicit owner type/const arguments. Source
parameter and return type references are retained on member symbols, and a shared
substitution helper supplies call-site types to semantic analysis and IR lowering.
The registered function retains its physical signature. LLVM calls use that
physical return type and explicitly convert the result into the call-site type.
This fixes `ArrayList<Int>().get(...)` returning a pointer-shaped value that was
previously compared directly with an integer.

Constructor checking now validates fixed and every variadic argument against the
instantiated parameter type. Variadic construction always packs its tail, including
zero and one element, and uses the callee's physical element slots. This avoids
passing `Array<Int>`'s four-byte slots to a generic constructor reading erased
pointer-sized slots. Numeric literals take their logical parameter type before
packing or boxing; direct and named method arguments follow the same rule.

New tests exercise declared generic constructors, mutable methods and results for
Int, Double and String, rejection of mismatched constructor/method arguments and
results, and all positions in a variadic tail. The native regression exposed a
separate missing literal conversion: passing 2.5 to a Double member had boxed its
Float bits and then read them as Double. Method argument lowering now preserves
the expected representation before crossing the erased boundary.

The list lifecycle test additionally checks one-element and multi-element Int
construction and multi-element Double construction. Interpreter and LLVM execute
these and the existing growth/insert/clear/reuse checks, both optimized and
unoptimized. The WASM acceptance test remains enabled and failing on undefined
`__allocBuffer`, `__purge` and `__null` references. No WASM allocation/lifetime
implementation is claimed here; LLVM raw-pointer purge also remains advisory.
Generic property/index/spec-dispatch paths, aggregate parameters/results and
values wider than the erased slot still require ABI work. List/Set/Map literals
are not yet connected to real target-owned factories.


### Broader regression check and correction

The first full run exposed six LLVM async regressions introduced by looking up
body return types at the call boundary. An async function's public symbol returns
a task handle, while its body returns the payload. The return-type index now
records the spawner ABI for those symbols. All six existing regressions pass in
the follow-up focused run; no async tests were changed.

The new extra-argument test initially required constructor-specific wording even
though the resolver correctly rejected the call with a field-count diagnostic.
Its assertion now checks rejection and the reported extra count. This is a test
expectation correction, not a relaxed acceptance rule.

Focused follow-up command covered `GenericMemberSignature*`, `ListConstruction*`
and the six affected async tests: **14 tests, 13 passed, 1 failed, 0 skipped**.
The sole failure is the documented WASM list acceptance test. Log:
`/tmp/azora-generic-member-async-focused.log`. The earlier array/generic/list run
was **12 tests, 11 passed, 1 failed, 0 skipped**; log:
`/tmp/azora-generic-member-focused.log`.


## 2026-09-19 — Full check of 010.C3.3 and the WASM heap allocator

The generic-signature changes above had only a focused run. A full run before
this work (2,295 tests, 205 failed) showed **no previously passing test now
fails**; `concreteListRunsOnLlvm` changed to passing. All work to this point is
committed as `29f57876` on branch `collection-foundations`.

### Allocator

WASM previously had a bump allocator that never freed memory. It never grew
memory past its initial 16 pages and never checked a request. The IR's raw-pointer
intrinsics had no WASM lowering: `__allocBuffer`, `__purge`, `__deref`,
`__derefAssign` and `__null` referenced undefined names. `__alloc(value)` fell
through to the runtime's `__alloc(size)`, so `alloc^ 5` allocated five bytes and
never stored the value. That was a silent miscompile.

The runtime is now a segregated free-list allocator (`WasmCodegen.ALLOCATOR_RUNTIME`):

- A block has an 8-byte header (size class, live/free tag) and a power-of-two
  payload from 8 bytes to 1 GiB. Payloads are 8-aligned.
- `__alloc` reuses the most recently freed block of the same class, zeroing the
  requested bytes, or takes new memory. When needed it grows memory with `memory.grow`.
  Oversized or negative requests and exhaustion execute `unreachable`, like
  LLVM's abort on allocation failure.
- `__free` accepts null. It traps on a second free, an interior or misaligned
  pointer, and memory outside the heap. The tag check detects misuse; it is not a
  proof against every forged pointer.
- Freed blocks are not coalesced or returned to the host. Power-of-two classes
  trade up to half of each payload for constant-time allocation and free.

Lowering by operand type:

- `alloc .[n]` computes a checked `n × element width` (8 bytes for Long/Double)
  and yields zeroed memory. A Long count is range-checked before narrowing.
- `alloc value` stores the value in a block of its width.
- `alloc array` moves the elements into a buffer of their own instead of aliasing
  the array's storage, so purging it releases exactly that buffer.
- `purge` of a raw (or nullable raw) pointer releases storage only. It does not
  destroy elements, which containers that moved them out rely on. Purging any other
  type is an explicit WASM codegen failure, not a no-op.
- `__null` is address 0; strings and the heap start above it.
- A module that calls through a callable parameter without creating a lambda now
  declares its function table.

### Evidence

- `WasmAllocatorExecTest` (11 tests) runs the emitted runtime directly. It covers
  class-local and most-recent-first reuse, alignment and disjointness for sizes
  0–64, zeroing on reuse, growth from one page, null free, and traps for double
  free, interior/misaligned/foreign pointers, oversized and negative requests
  and exhaustion under a memory maximum. The trap helper requires
  `RuntimeError: unreachable`, so unrelated crashes do not count. Removing zeroing
  and the live-tag check made two of these tests fail; both were restored.
- `RawPointerExecTest` (5 tests) compiles programs through the public compiler.
  Single values (Int, Double), Int and Long buffers, and a purged allocated array
  give identical output on interpreter, LLVM and WASM, optimized and unoptimized.
  A 300,000-element buffer grows WASM memory and is reallocated after purge. A pack
  purge is rejected by the WASM backend.
- Full run: **2,311 tests, 2,106 passed, 205 failed, 0 skipped**. The 16 new tests
  pass; no failure identity changed relative to the preceding run.

`ListConstructionExecTest.concreteListRunsOnWasm` stays enabled and failing. Its
allocation, purge, null and table errors are gone. The remaining errors are not
allocator defects:

1. WASM erases a generic `T` to a four-byte slot. `ArrayList<Double>(1.25, 2.5)`
   stores `f64` into those slots and compares the `i32` result of `get` with `f64`.
   LLVM's eight-byte erased slot holds a double bit for bit. WASM needs boxing or
   eight-byte erased slots. That is the generic representation choice of 021 and
   is not decided here.
2. `ArrayList.hash` reads `self._data[i].hash` although `T` has no `Hash` bound.
   Semantic analysis accepted it and lowered it as a field load (019/022).

### Recorded for follow-up

- LLVM `purge` still emits an advisory comment. LLVM `alloc array` returns the
  array's data pointer (`array + 8`), so implementing `free` there first requires
  the same fresh-buffer ownership as WASM.
- Buffer contents differ by backend: the interpreter fills with null, LLVM uses
  uninitialized `malloc` memory and WASM zeroes. `alloc .[n]` names a default
  construction, so the three need one defined contract.
- A pointer's declared type does not reach the `alloc` operand: `var r: Double^ =
  alloc^ 2.5` infers `Float^`, and `alloc^ [3, 4, 5]` gives the literal an `Int`
  target.
- `Tier3MemoryTest.dropIsAdvisoryNoOp` asserts that reading through a pointer after
  `purge` returns the old value. That contradicts LIFETIMES_ALTERNATIVE_DIP (a
  purged binding is dead). It passes only on the interpreter and needs 008 review
  together with use-after-purge checking.
- Whether pointer purge should also run the pointee's destructor, as
  CUSTOM_ALLOCATORS_DIP's `purgeWith` does, remains open under 037.

The previous test suite, filtered to `WasmAllocatorExecTest`, `RawPointerExecTest`, `ListConstructionExecTest`.


## 2026-09-19 — Eight-byte erased generic slots on WASM (021 decision)

The user chose eight-byte erased generic slots for WASM over boxing wide values.
This matches LLVM, where an erased slot is a pointer-sized `i8*`, and needs no
per-value heap lifetime. The allocator work above is committed as `24b01472`.

### Representation

- `Any`, the IR type of an erased type parameter, is an `i64` value and an
  eight-byte slot in arrays, buffers and pack fields.
- Crossing into or out of `Any` preserves bits rather than converting a number.
  `f64` uses `reinterpret`, `f32` goes through its 32-bit pattern, and 32-bit
  values are extended and wrapped. Casting an erased value uses the same rule.
- Conversions happen where values land: local, global, lazy and reactive
  initializers, assignments, returns, direct and indirect call arguments and
  results, array elements, pack fields, dereference, `if` branches and `when`
  subjects. A mixed `T`/concrete binary operation is computed at the concrete
  type and erased again when its result is `Any`. The WASM backend now records
  each callee's declared parameter and physical return types, as LLVM does.
- Packs previously stored every field with `i32.store` at `index × 4`, so any
  Long, Double or erased field failed to assemble. Each field now sits at an
  offset aligned to its width; a union's size is its widest member. Two-field
  and three-field Int packs keep their previous sizes. Exchange uses the typed
  layout instead of rejecting wide fields.
- `__null` is an eight-byte zero narrowed by its destination. A closure
  environment is an explicit pointer type rather than `Any`.
- Reading a member the layout does not contain is now a codegen error. It
  previously loaded offset 0 (or −4 for a missing field) silently.

### IR corrections exposed on the way

- `Box<Long>(5000000000)` typed its literal by the template field (`Any`) and
  therefore as `Int`. **LLVM silently printed 705032704**; WASM emitted an
  invalid `i32.const`. Construction now types a type-parameter field by the
  call's type argument, as member reads already did (`typeParamIndex`).
- `box.value = 4.25` on a `Box<Double>` stored a `Float` literal. The assignment
  now takes the instantiated field type too.

### Evidence

`ErasedGenericExecTest` (5 tests) runs generic functions returning Int, Double,
Long and String values; `Box<Double/Long/String>` construction, reads and writes;
a Mixed Int/Double/Bool/Long pack; an erased field between concrete ones; and a
Double field exchange. Interpreter, LLVM and WASM agree, optimized and
unoptimized. LLVM is excluded only from the generic-function case (see below).
The 177 existing WASM-executing or WAT-inspecting tests kept every pass/fail status
at each step.

Full run: **2,316 tests, 2,111 passed, 205 failed, 0 skipped**; no failure
identity changed.

### Remaining and recorded

- `concreteListRunsOnWasm` now stops explicitly at
  `no WebAssembly storage for member 'hash' of Any`. `ArrayList.hash` reads
  `self._data[i].hash` although `T` has no `Hash` bound, and the method is kept
  even in release builds. LLVM compiles the same access to a default zero
  (`member .hash … not lowered`), so its list test passes over a silent
  placeholder. Rejecting or dispatching that access belongs to 019/022/044.
- `apply(1.5, { x -> x * 2.0 })` for `func<T> apply(value: T, change: (T) -> T): T`
  infers no type argument, so the call and lambda stay `Any`. The interpreter
  prints 3.0; WASM prints the Float's raw bits (1077936128) and LLVM prints
  `<value>`. Inference with lambda arguments is 023.
- LLVM prints `<value>` for a Long returned from a generic function.
- Passing an `Array<Int>` where `Array<T>` is expected mismatches element
  widths on both native targets: ordinary generics are erased, not specialized.
- Printing an `Any` value on WASM prints its bits; only integers read correctly.
- `T?` (`Nullable(Any)`) is still a four-byte WASM value.

The previous test suite, filtered to `ErasedGenericExecTest`, `RawPointerExecTest`, `WasmAllocatorExecTest`, `ListConstructionExecTest`.


## 2026-09-19 — `ArrayList.hash` parked; WASM spec dispatch; list runs on WASM

The eight-byte slot work is committed as `923047bd`.

### `ArrayList.hash` parked (user decision)

`ArrayList.hash` summed `self._data[i].hash` although `T` carries no `Hash`
requirement. The type checker accepted the read; LLVM compiled it to zero and
WASM could not lower it. The user chose to remove it until a `Hash` bound can be
required and called through a generic slot (019/022/044), rather than keep an
implementation that is wrong on LLVM. It was an inherent property, not a `Hash`
conformance; no derive, test or caller used it. `list.az` notes the absence.
Set (three `hash` properties) and Map (three aggregate `hash` properties and the
`key.hash` reads its lookup and insertion depend on) have the same unconstrained
reads. They are not changed here and will block those containers on WASM.

### Spec dispatch on WASM

With the member access removed, the next WASM error exposed another silent
miscompile. `ArrayList ==` reads its right side, a `List<T>`, through
`rhs.size` and `rhs.get(i)`. WASM lowered every `MethodCall` by returning the
receiver, so the equality compared elements with the list pointer. Under
four-byte erased slots this assembled; the eight-byte slots made it a type error.
A `size` member on a spec value also loaded the box's first word.

WASM now follows LLVM's design:

- A pack converted to a spec it implements is boxed as `[type id, pack pointer]`.
  The conversion lives in `coerceWasm`, so every destination boxes.
- Each spec method or property used gets a `__dyn_Spec_member` dispatcher. It
  switches on the type id and calls the implementer's function, converting
  arguments and results at the erased boundary. An unknown id traps; LLVM's
  dispatcher instead returns a default zero.
- A method call on any other receiver is an explicit WASM codegen error instead
  of evaluating to the receiver. No existing test depended on the old behavior.

### Evidence

- `SpecDispatchExecTest` (2 tests): a user spec with two implementers, a method
  and a property, with upcasts at a call and a declaration. The second test
  covers `ArrayList ==` and `!=` over equal, different and shorter lists.
  Interpreter, LLVM and WASM agree, optimized and unoptimized.
- `ListConstructionExecTest.concreteListRunsOnWasm` now passes, optimized and
  unoptimized. The 176 other WASM-executing or WAT-inspecting tests kept their status.
- Full run: **2,318 tests, 2,114 passed, 204 failed, 0 skipped**. The only change
  in failure identities is the list test now passing.

The previous test suite, filtered to `SpecDispatchExecTest`, `ListConstructionExecTest`, `ErasedGenericExecTest`.


## 2026-09-19 — LLVM `purge` releases memory

Dispatch and the parked hash are committed as `bcbd8340`.

LLVM lowered `purge` to an advisory comment, so native programs never freed raw
memory. Three changes make freeing safe:

- `purge` of a raw (or nullable raw) pointer calls `__azora_free`, the existing
  null-safe `free` wrapper. Purging any other type is an explicit LLVM codegen
  failure, matching WASM.
- `alloc array` returned `array + 8`, a pointer into the array, which `free`
  cannot release. The elements are now copied into a buffer of their own, like
  WASM; a pointee whose width differs from the array's elements is rejected.
- `alloc .[n]` used uninitialized `malloc` memory. Once blocks are reused,
  such buffers can hold old values, and Map relies on zeroed `occupied` flags.
  Buffers now come from `__azora_alloc_zeroed`, a `calloc` wrapper that aborts on
  a negative count or failed allocation, like `__azora_alloc`.

Evidence:

- `RawPointerExecTest` gains two tests (7 total). After a purge, a second 64-Long
  buffer sums to 0 on LLVM and WASM. A second purge of one pointer stops the
  program on both: WASM traps, and libc aborts LLVM's double free, which also
  shows `free` runs. The existing single-value, buffer and allocated-array tests
  now execute real frees on LLVM, and LLVM rejects a pack purge.
- Three mutations were run separately and restored. Returning the interior
  pointer made `anAllocatedArrayCanBePurged` fail (free of an interior pointer),
  and removing the free call made `aSecondPurgeStopsTheProgram` fail. Removing
  zeroing was **not** detected by execution: this macOS allocator zeroes memory
  on free, and the reused block came back at the same address holding zeros. The
  test therefore also asserts that the buffer is allocated through
  `__azora_alloc_zeroed`; glibc and WASM keep the execution check meaningful.
- Full run: **2,320 tests, 2,116 passed, 204 failed, 0 skipped**; no failure
  identity changed. Stdlib containers whose LLVM execution tests already fail
  (several Set/Map cases in `LlvmAggregateExecTest`) are not yet evidence that
  their purges are correct.

Still open here: the interpreter fills new buffers and `Array.fill` slots with
null rather than each element type's zero (052). Whether purging a pointer
should also run the pointee's destructor remains 037.

The previous test suite, filtered to `RawPointerExecTest`, `ListConstructionExecTest`.


## 2026-09-19 — 010.C3.4.1: sequence literal factories declared by packs

010.C3.3 is closed (commit `c3c75b8d`); LLVM purge is `1a0c1f1a`. C3.4 is split
into four substeps in the plan.

GTC_DIP §5.7 and §8.7 make a collection literal's target own its construction
through a static `literal` factory selected from the expected type. This substep
implements that for packs:

- `literal` is a reserved keyword with its own token (the DIP rules out a
  contextual keyword). AZLS's two `rangeIs`/`rangeStarts` parameters named
  `literal` are renamed, and AZLS highlights the keyword. One test fixture used
  `literal` as a variable name. It is renamed `inferred`, which matches the
  annotated/inferred comparison the test makes.
- `literal [...elements: T]: Type { … }` is accepted inside `impl Type { … }`. It
  has no receiver and lifts like any type-scoped member, to `Type__literal` with
  the impl's type parameters. Because `literal` is a keyword, `Type::literal(…)`
  cannot be written. Top-level and pack-body declarations, duplicates, a
  non-variadic parameter and (for now) a two-tuple element type get targeted errors.
- The resolver selects the factory when a sequence literal's expected type is a
  pack, from bindings, arguments and returns. It computes the element type with
  the target's type arguments in place, checks each element against it (literal
  adoption included) and checks that the factory builds the target. It records
  the selection on the literal, and IR lowering reads it rather than selecting
  again (§14.2).
- Lowering is one direct call. The elements are evaluated once, left to right,
  into an array at the factory's physical element width (the erased slot for a
  generic factory). Probing an ordinary `Type::make(...)` static call showed it
  packs at the logical width instead, which misreads on native targets; the
  factory path does not use it.
- Top-level function symbols now record their source parameter types, as members
  already did, so a lifted type-scoped member can be instantiated for its owner.
  Without this, `Bag<Double>` elements stayed `Float` and read back as garbage.
- A spread inside `[…]` was parsed as the inclusive-range operator. It is now a
  parse error until literals have the builder form §8.11 requires.

Evidence:

- `LiteralFactoryTest` (11): a generic `Bag<T>` built through a binding, an
  argument and a return (Int and Double elements). A `Digits` factory shows
  elements run once, in order, into the factory, and that an empty literal works.
  Also: the missing-factory, element-type, result-type, duplicate, misplaced,
  non-variadic, associative and spread diagnostics, the reserved keyword, and
  that the factory has no callable name.
- `LiteralFactoryExecTest` (2): both programs on LLVM and WASM, optimized and
  unoptimized. The ordering side effect is a field write through an exclusive
  borrow. A `threadlocal var` written from a function **segfaults LLVM under
  `lli` on this machine**; that pre-existing TLS defect is recorded, not fixed.
- AZLS tests pass. Full run: **2,333 tests, 2,129 passed, 204 failed, 0 skipped**;
  no failure identity changed.

The previous test suite, filtered to `LiteralFactoryTest`, `LiteralFactoryExecTest`.
The full previous test suite.


## 2026-09-19 — 010.C3.4.2: spec-owned literal factories

C3.4.1 is committed as `757f5a02`.

A spec may now declare its own factory (GTC_DIP §8.7):

```azora
spec Stack<T> {
    func &.top(): T
    literal [...items: T]: Self { return ArrayStack<T>(items.size, items[items.size - 1]) }
}
fin ints: Stack<Int> = [1, 2, 3]
```

- In a spec body, `literal` is not a requirement. It is the spec's own function,
  lifted to `Stack__literal` with the spec's type parameters, and `Self` means the
  spec. Selection, element checking and lowering are the C3.4.1 path. The body's
  concrete result is converted to the spec on return, which boxes it for dispatch
  on the native targets. The DIP's `bridge literal` spelling is not accepted;
  plain `literal` is the one form in both packs and specs.
- A child spec does not inherit its parent's factory. The parent's builds a
  parent value, and the child target asks for more (DIP: each spec defines its own).
- Owner substitution (`instantiateMember`) now accepts a spec owner as well as a
  pack. Without it, a spec target's element type stayed erased: every element
  type-checked and Double literals kept their Float bits.
- Spec method and property signatures now keep their source types.
  `Stack<Double>.top()` is typed Double in the resolver and IR, and arguments
  such as `choose(1.25, true)` take `T` = Double. Before, the result was `Any`: WASM
  printed the value's raw bits and LLVM printed `<value>`. LLVM now converts spec
  dispatch results (methods and properties) to the call-site type, as WASM does.
  Members a child spec inherits from a parent still use the parent's erased
  signature; mapping parent arguments through `spec Child<T>: Parent<T>` is open.
- `isUnboundTypeParam` treated any argument-less name that is not a pack or enum
  as a type variable, including a spec such as `Shape`. A `Shape` literal
  therefore skipped factory selection. It also let `Array<SomeSpec>` unify with
  any declared array element. Specs are now excluded.

Evidence: `LiteralFactoryTest` adds the `Stack` program and three rejections: a
spec without a factory, a child spec without its own, and a factory body
returning a non-implementation (15 tests). `LiteralFactoryExecTest` runs the
`Stack` program on LLVM and WASM, optimized and unoptimized, with interpreter
parity (`3, 3, 2.5, 1.25, 2`). `SpecDispatchExecTest` still passes. Full run:
**2,337 tests, 2,133 passed, 204 failed, 0 skipped**; no failure identity changed.

## 2026-09-19 — 010.C3.4.3: associative literal factories

C3.4.2 is committed as `d3e8ecca`.

**Declaration rule (user decision).** A factory is associative when its declared
element type is written as a two-tuple: `literal [...entries: (K, V)]`. A factory
whose element is a type parameter, `literal [...items: T]`, is a sequence even
when `T` is instantiated as a pair, so `Bag<(Int, Int)> = [(1, 2), (3, 4)]`
remains a sequence literal. The associative member lifts to
`Type__literal_entries`. That name contains an interior underscore, which the
token validator rejects in source, so no program can call it; a lifted declaration
passes program validation. Duplicate associative factories get their own message.

**Selection and lowering.** `[k: v, …]` and `[:]` whose expected type is not map
storage select the target's associative factory, from packs or specs alike. The
key and value types come from the instantiated `(K, V)` and each is checked on
its own. The literal lowers to one direct call. Each entry is a tuple built at
the factory's *physical* entry layout (erased `(K, V)` for a generic factory),
its key evaluated before its value and each entry before the next. A literal of
the other shape reports that the target lacks that kind of factory.

**Tuples, which this required.** Tuple values worked only in the interpreter.
LLVM lowered a tuple literal to `null` and a component read to a default value,
each with a "not lowered" comment; WASM lowered both to `(i32.const 0)`. `t.0`
parsed as a member named `0`, which the resolver rejected on a structural tuple.
Now:

- The resolver and IR read a numeric member of a structural tuple as a
  positional component (out-of-range index diagnosed). Nominal `__Tuple_…` packs
  keep their numeric fields.
- LLVM and WASM lower tuples as heap aggregates like packs, each component at an
  offset aligned to its width, with components evaluated left to right. A
  component read loads the stored type and converts it to the use's type.

Still open: a concrete tuple passed across a generic boundary keeps its concrete
layout while the callee reads erased eight-byte slots. `second((1, 2.5))` for
`func<K, V> second(entry: (K, V)): V` gives wrong native results, like
`Array<Int>` passed as `Array<T>`. Factories avoid this by building entries at the
erased layout directly. The general fix is a layout conversion at the boundary,
which belongs with the erased-aggregate work (021/053).

Evidence: `LiteralFactoryTest` (20) adds a generic `Ledger<K, V>` (String/Double,
binding and argument contexts), an ordering program (`1234` from keys and values
in order, plus `[:]`) and the sequence-of-pairs rule. It also adds shape-mismatch,
key-type, value-type and duplicate rejections and the uncallable
`literal_entries`. `LiteralFactoryExecTest` runs all six programs on LLVM and
WASM, optimized and unoptimized, with interpreter parity. Full run: **2,342 tests,
2,138 passed, 204 failed, 0 skipped**; no failure identity changed.

## 2026-09-19 — 010.C3.4.4: factory constraints, failure and ownership

C3.4.3 is committed as `952d3ff9`.

GTC_DIP §8.7/§8.10 require a factory to take part in ordinary `where`
constraints and failure, and its elements to follow ordinary argument
ownership. Measured against an equivalent call first:

- **Failure already matched.** The literal lowers to a direct call of the
  factory, so a failable factory (`: Small ?! SizeError`) behaves like a failable
  call. `[…] catch fallback` gives the fallback on the interpreter and LLVM, and
  `try { … } catch { e -> … }` catches on the interpreter. On LLVM, that `try`
  form exits with code 1 for **any** failing call, not only factory literals. This
  pre-existing error-transport defect is recorded here, not fixed. WASM has no
  exception support; a failure traps instead of reaching the fallback.
- **Ownership already matched.** Elements resolve as arguments do: `[take res]`
  moves `res` and a later use gets the same "use of taken value" error as
  `hold(take res)`. A plain `[res]` is accepted, as `hold(res)` is. Borrowed
  elements and their lifetimes follow the argument rules and their open work
  (033/035). Destroying already-built elements after a later failure is 037.
- **Constraints were missing.** A factory now takes a `where` clause after its
  result type (`literal [...items: T]: Index<T> where T is Keyed { … }`). The clause
  is stored on the function symbol and decided at selection by `ConstraintEvaluator`,
  with the factory's type parameters bound to the target's arguments. Nominal
  conformance means `T is Keyed` holds only where `impl Keyed for T` exists.
  Undecidable clauses and still-generic arguments (a literal inside `func<T>`) are
  accepted, as for any declaration. A violation reports that the literal does not
  satisfy its factory's `where` clause.

Evidence: `LiteralFactoryTest` (25) adds the `where` clause satisfied, violated and
undecided inside a generic function. It also adds a failable factory (success and
`catch`, plus interpreter `try`/`catch`) and a moved element with its use-after-take
rejection. `LiteralFactoryExecTest` runs the `where` and ownership programs on LLVM
and WASM. The failable program gives `2, 0` on LLVM and traps after printing `2`
on WASM. Full run: **2,347 tests, 2,143 passed, 204 failed, 0 skipped**; no failure
identity changed.

## 2026-09-19 — 010.C3.5: factory dependency discovery; identity gap measured

C3.4.4 is committed as `ef276a7f` and C3.4 is closed in `679b9d9d`.

A literal needs its target's factory and whatever that factory builds, though
the program names neither. Measured with a test-owned library (`lib.seq`):

- A pack's factories were already injected with a selected pack. Its lifted
  `Pack__literal` / `Pack__literal_entries` members are type-scoped statics, which
  `attachStaticMembersForType` attaches.
- A spec's factory was never injected, even with a whole-module import.
  `attachStaticMembersForType` returned early for anything but a pack or enum.
  Specs now own static members too, and the transitive walk then reaches what
  the factory body builds (`Vector` and its impls).

`FactoryDependencyTest` covers a selected spec with sequence and associative
factories, a selected pack with both factory shapes, a whole-module import, and
an unrelated declaration that stays unimported; all four pass.

Two invariants C3.5 names ("canonical declarations, no unrelated short-name
matches") fail. Both are recorded as enabled acceptance tests:

1. **Injected dependencies leak into source.** After `[1, 2, 3]` injects
   `Vector`, the program can write `Vector<Int>(3)`. This is not specific to
   factories: `import lib.values::makeValue` followed by `Value(7)` compiles
   when `makeValue()` is also called (which injects `Value`) and is rejected when
   it is not.
2. **A program's own declaration captures the library's reference.** With
   `pack Vector<T>` in the program, the injector skips the library `Vector` as
   shadowed. The factory body's `Vector<T>(…)` then binds to the program's type
   (rejected here only because that type does not implement `Seq`; a conforming
   type would be silently used).

Both follow from identifying declarations by short name. That is the redesign
outlined under 007/014: lexical import scope, declaration identity separate from
source spelling, and identities carried through injection. It is not attempted
here without a decision.

Full run: **2,353 tests, 2,147 passed, 206 failed, 0 skipped**. No previously
passing test fails; the two new failures are the acceptance tests above.

## 2026-09-19 — 007/014: declaration identity and lexical imports; 010.C3.5 closed

C3.5 discovery is committed as `813ee22d`. This entry is the redesign outlined
under 007/014, done now by user decision.

**Declaration identity.** A library declaration the program cannot name gets a
canonical identity, its module path plus its name: `lib.seq`'s `Vector` becomes
`lib__seq__Vector`. Source cannot spell it (an identifier rejects `_` after its
first character). `DeclarationRenamer` rewrites the declaration and every
reference to it within the modules that bind it. Lifted statics (`Owner__member`)
follow their owner, and parameters, locals, lambda parameters and type
parameters shadow.

- A library reference resolves in its own module's scope: the module's
  declarations, its imports and their re-exports, then the implicit root. It no
  longer resolves in the program's scope, so a program's `pack Vector<T>` does not
  capture the factory's `Vector<T>(…)`.
- A declaration the program imports and does not shadow keeps its short name.
  So do compiler-known declarations: bridge packs, specs and decorators, the
  collection specs, `Formatter` and `Channel`.
- An impl attaches when its target resolves to the injected type, and a static
  member only from its owner's module.
- Injection runs up to four times per compile and is now idempotent.
  `Program.injectedNames` records what injection added, so a later pass does not
  mistake it for the program's own declaration and inject a second copy.

**Lexical imports.** In a program (a file without a `module` header), an
`import` inside a block is a `Stmt.Import` that stays in the block. It binds in
that block and the blocks it encloses, and locals shadow it. The injector
resolves each importing block, injects what the block uses, rewrites those uses
to the identities they resolved to, and drops the statement. A name imported only
in a block carries a hidden identity everywhere else. An outside use gets the
same diagnostic as a program with no import:
`undefined function 'answer' - 'answer' is provided by 'lib.one': add 'import lib.one::answer'`.
Namespace and selection validation, module cycles, library reachability and
type access also see block imports; type access is checked per block. The
language server counts a block import file-wide for completion and hover, as the
old hoisting did, and the compiler reports a use outside the block.

The 007 follow-up probe, rerun with test-owned libraries:

| User source | Required | Observed |
|---|---|---|
| `main` calls `answer()` without an import | Reject | Rejected |
| `main` imports the module and calls `answer()` | Accept | Accepted |
| `one` imports the module; unrelated `main` calls `answer()` | Reject | Rejected |
| A test imports the module; unrelated `main` calls `answer()` | Reject | Rejected |

Evidence:

- `FactoryDependencyTest`: 6/6. Both C3.5 acceptance tests pass: an injected
  `Vector` is not nameable, and a program's own `Vector` does not capture the
  factory's.
- `LexicalImportTest`, new: 13/13. Covers a function's and a test's import, both
  leak rows, sibling blocks importing different providers of `answer`, nested
  blocks (inward and not outward), an imported type and its leak, local
  shadowing, block plus file import, selected imports and namespace validation.
- `TestScopedImportTest` asserts the lexical shape, 4/4. Its obsolete bracket
  fixture is migrated to `std::{…}`. A new case checks that library modules still
  hoist.
- AZLS: `completesWhatABlockImports` added; 91/91.
- Full compiler run (the full previous test suite):
  **2,367 tests, 2,164 passed, 203 failed, 0 skipped**. Compared by test identity
  with the previous run, no failure is new. Now passing:
  `TestScopedImportTest.aTestMayOpenWithItsOwnImports` (its obsolete fixture) and
  the two `FactoryDependencyTest` acceptance tests.

Remaining, with owners:

- Library modules still hoist block imports to module scope (007).
- Type functions and type macros imported in a block are not in scope there;
  import them at file scope (007).
- Scope members (`std__math__floor`) and scope types keep their names. A
  scope-qualified path to an injected dependency's scope member is not verified
  as closed (014).
- Macro templates are not renamed (028).
- The FUNCTIONS_DIP §5.2 receiver discrepancy remains (007).
- Found here and pre-existing: an import naming no module compiles silently, at
  file and block scope alike (`import std.nothere`, `import lib.missing`). This
  is 014; only namespace paths are rejected.

The full suite now runs in about 1m50s instead of about 4 minutes, because far
less is injected.

## 2026-09-19 — 021.1: inferred generic calls typed in IR

A generic call whose type arguments were inferred got the callee's erased result
type in IR. The resolver inferred `T` and typed `wrap(4)` as `Box<Int>`, but
`IrGenerator` substituted type arguments only when the call wrote them. An
unannotated binding then took the erased `Box<Any>`, and a field or element read
through it was lowered as `Any`.

**Change.** Inference stays in the resolver. Where it already binds type
parameters from the arguments (the `isGeneric` block of `Expr.Call`), it now
records them on the call as `Expr.Call.inferredTypeArgs`. This follows the
`ArrayLiteral.literalFactory` precedent: a constructor field the resolver writes
and `copy` carries through `InlineCallables`. It records only when:

- the call wrote no type arguments;
- every type parameter is bound to a single type; and
- the callee has no variadic type parameter.

Otherwise the field is null. `IrGenerator` reads the written arguments, or the
inferred ones when none were written, through its existing branch for written
arguments. Two cases keep that rule unchanged:

- A call that writes a hole is not completed: `pairOf<Int, _>(1, "two")` is still
  `Pair<Any, Any>`.
- Arguments naming the enclosing function's type parameters erase: `wrap(u)`
  inside `func<U> rewrap` is `Box<Any>`, the same as the written `wrap<U>(u)`.

Nothing in the IR re-derives inference. No Expr- or declaration-keyed hash
collection exists after resolution, so the mutable field does not disturb one.

Before and after, unoptimized and optimized alike (the interpreter was already
right in every row):

| Program | LLVM before | WASM before | After, both targets |
|---|---|---|---|
| `fin b = wrap(4)`, `wrap("hey")` | `<value>`, `<value>` | 4, 1024 | 4, hey |
| `fin xs = listOf(1, 2, 3); xs.get(0)` | `<value>` | 8589934593 | 1 |
| `identity(big)`, a Long | `<value>` | 5000000000 | 5000000000 |
| `rewrap(9).item` (generic calling generic) | `<value>` | 9 | 9 |
| The `listed` test program | invalid IR (`ptr` used as `i32`) | wrong | correct |

**Changed and still wrong (023).** The call `apply(x, { … })` for
`func<T> apply(value: T, change: (T) -> T): T` is now typed by the `T` inferred
from `x`. The lambda is still checked and lowered against the erased
`(Any) -> Any`, as recorded under 010.C3.3.

| Call | Before, LLVM / WASM | After, LLVM / WASM | Written `apply<T>`, before and after |
|---|---|---|---|
| `apply(1.5, { x -> x * 2.0 })` | `<value>` / 1077936128 | 0.0 / 3.0 | 0.0 / trap |
| `apply(d, { x -> x * 2.0 })`, a Double | `<value>` / 0 | 0.0 / 0.0 | 0.0 / trap |
| `apply(4, { x -> x + 1 })` | `<value>` / 5 | 0 / 5 | 5 / trap |

The LLVM zero is computed in the erased lambda; `<value>` used to hide it. It is
now a plausible wrong number rather than a placeholder, which makes 023 more
urgent. Written type arguments behave the same before and after this change.

**Not changed, measured.** `listOf` packs its variadic arguments at their own
width while its body reads `Array<T>` as erased slots (the known
`Array<Int>`-as-`Array<T>` mismatch). The annotated form behaves identically
before and after this change:

- `fin xs: List<Int> = listOf(1, 2, 3)` reads `xs.get(2)` as 0 on LLVM and
  1098542913 on WASM.
- Float lists are wrong past the first element.
- A String `listOf` traps on WASM.

`listOf(1, 2, 3).get(0)` reads 1 only because the first Int is the low half of
the first slot. Long lists, and lists built from erased values inside a generic
body, read correctly at every index.

### Evidence

- `InferredGenericCallTest` (commonTest, 6 tests): IR binding types written out
  with their type arguments. `IrType.Named` equality ignores type arguments, so
  comparing types directly would pass on the erased result. The tests cover
  `Box<Int>`/`Box<String>`, and inferred and written forms agreeing. They cover
  `List<Int/Long/String/Float>` from `listOf` and a user `twice`, a `Long`
  result, the generic-body and hole rules above, and interpreter output
  optimized and unoptimized.
- `InferredGenericCallExecTest` (desktop, 2 tests): the same programs on LLVM and
  WASM, optimized and unoptimized.
- `ErasedGenericExecTest.genericFunctionsReturnWideValues` now runs on LLVM too.
  Its exclusion was this defect: "LLVM prints `<value>` for a Long returned from
  a generic function" (above). This resolves that item.
- With the change reverted, 7 of the 13 focused tests fail (the hole and
  interpreter tests pass either way, by design).
- Full compiler run: **2,375 tests, 2,172 passed, 203 failed, 0 skipped**,
  against **2,367 / 2,164 / 203** at `f7b26292` measured just before. Compared by
  (suite, test) identity, no previously passing test fails and no failure
  changed its message. The 8 new tests pass.
- AZLS: 91/91 (`Expr.Call` gained a field).

This was developed and measured in a separate worktree at `f7b26292`. Another
session had uncommitted edits to `TypeResolver` and `IrGenerator` in the
main tree (list literal factories, spec ancestor members), and both measurements
exclude them.

The patch was also applied to a snapshot of those edits, and it applies cleanly.
There, the reported `func<T> twice(v: T): List<T> { return [v, v] }` prints
`5`/`hey` for `twice(5).get(1)` and `twice("hey").get(0)` on all three targets,
optimized and unoptimized. Without this change it prints `<value>` twice on LLVM
and `1024` for the string on WASM. `GenericMemberSignature*`,
`StdCollectionLiteral*` and `LiteralFactory*` pass there with and without it.

The previous test suite, filtered to `InferredGenericCall`, `ErasedGenericExecTest`.
The full previous test suite.
The full previous test suite.

## 2026-09-19 — 010.C4.1–C4.3: standard collection literals

The 007/014 identity work is committed as `f7b26292`. This entry was written in
the same working tree as 021.1 above, which is also uncommitted; each lists its
own files.

**Factories.** GTC §8.4 and Phase 4 name the defaults; each is a `literal` on
the spec, with a module-private builder so the spec and its default pack share
one body. Spread arguments are not implemented, so the builder takes the
factory's variadic `Array<T>`.

| Expected type | Builds | Duplicates |
|---|---|---|
| `List<T>`, `MutableList<T>`, `ArrayList<T>` | `ArrayList<T>` | kept |
| `Set<T>`, `MutableSet<T>`, `LinkedHashSet<T>` | `LinkedHashSet<T>` | first kept |
| `HashSet<T>`, `TreeSet<T>` | themselves | first kept |
| `Map<K, V>`, `MutableMap<K, V>`, `LinkedHashMap<K, V>` | `LinkedHashMap<K, V>` | last value wins |
| `HashMap<K, V>`, `TreeMap<K, V>` | themselves | last value wins |

`Set<T>` defaults to `LinkedHashSet<T>`: §8.4 asks for a deterministic default,
and insertion order is what `setOf` already chose. Duplicates collapse through
each pack's own `add`, and repeated map keys through `put`.

**Compiler defects found and repaired on the way:**

- *Inherited spec members were erased.* `MutableList<String>.get` is declared on
  `List<T>`, so it kept the erased `T` and printed `<value>` on LLVM and a pointer
  on WASM. Specs now record their parents with arguments
  (`SpecSymbol.parents`), and a member is read where the receiver is seen as its
  declaring spec (`MutableList<String>` as `List<String>`).
- *`oper[]` results were erased* in both the resolver and IR generation; they are
  now instantiated like a method call's.
- *The interpreter ran a global initializer before later functions existed.*
  `fin primes: List<Int> = [2, 3, 5]` failed there alone (`Undefined function`),
  and so did `fin xs = listOf(…)`. Every function is now registered before any
  initializer runs.
- *A type's own impls did not follow it into a library.* An impl was attached
  only if the program imported its module, so a program that reached
  `ArrayList` through the serializer got it without `add`, `size` or `get`. This
  was the pre-existing "no method 'add' on ArrayList" in the filesystem,
  reactive, generator and quantum tests. Impls declared in the type's own module
  now come with it; other modules' impls still need the program to import them.
- *A library reference fell back to the global flat index.* A name missing from a
  library's scope (a member name the collector gathered, say) pulled in any
  module's top-level declaration of that spelling. That is why using a map
  injected `std.filesystem`. Library references now resolve only in their
  module's scope, plus compiler-known declarations (`Copy`, bridges). This
  exposed `std.filesystem` using `mutableListOf` without importing it; it now
  imports `std.container.list::{MutableList, mutableListOf}`.
- *Parameters and locals did not shadow compile-time constants.* CTFE replaced
  every identifier named like a seeded `std.config` constant, so `var target = 0`
  read the compiler target (`CompilerTarget`). That was the pre-existing error
  in the map, filesystem and quantum tests. A body's parameters and locals now
  shadow them for the whole body (`localNamesDeclaredIn`, now shared with the
  renamer). `std.filesystem`'s `fileInfo` then reached `fin kind = when … { … ->
  .File }` with nothing stating the type; it is annotated `FileKind`.
- *A bridge function lost its declaration under the identity rename.* Quantum's
  `sqrt` reference became `std__math__sqrt` while `bridge func sqrt` kept its
  name, a regression from `f7b26292` hidden inside an already-failing test. A
  bridge function is called by its foreign symbol, which is also its source name,
  so it is compiler-known and keeps it. An injected bridge function remains
  nameable (014).

**Standard library repairs.** The map module did not compile on any backend:
`keys()`/`values()` returned an `Array` where `List` is declared (implicit
conversion was removed in C3.2), and `TreeMap`'s rotations declared their node
indices `Bool`. Both are fixed. The three set `hash` properties read `.hash` on an
unconstrained `T`, as `ArrayList.hash` did; they are parked by the same decision,
which the C3.3 entry anticipated would otherwise block sets on WASM.

**Harness.** `LlvmExec` and `WasmExec` wait at most 60 s for a program and fail
its test with what it printed. Before, a program that did not end hung the suite.

**Maps natively (C4.3, open).** Measured with `HashMap`, `LinkedHashMap` and
`TreeMap` programs:

- WASM cannot lower `key.hash` on an unconstrained `K` (019/022/044). The `Map`
  factory designates `LinkedHashMap`, so every program that reaches `Map` meets
  it.
- An explicit `ctor .()` never runs on LLVM or WASM, only in the interpreter,
  which calls `Type_ctor` implicitly after construction. `LinkedHashMap`'s
  buckets therefore stay zero, and `_insertBucket` does not end. A separate
  session is repairing this.
- `HashMap` and `TreeMap` insert and look up on LLVM, but `get` returns `V?` and
  LLVM prints a nullable as `<value>`.

Three `LlvmAggregateExecTest` map tests now time out at 60 s instead of stopping
at "does not define a factory". `mapInsertsMissingEntry` stops at `values[3] = 30`
on a `MutableMap`: the spec declares no `oper[]=`.

**Not changed, recorded:**

- *for-in over a collection.* `for x in set` is rejected: `List` and `Set` offer
  no iteration protocol (`setForEachSum`, `setRemoveReturnsWhetherRemoved`).
- *TreeSet is not sorted.* It keeps insertion order despite its documentation.
- *Spec-typed elements.* `List<Shape> = [Square(2), Rect(2, 3)]` upcasts and runs
  on the interpreter. An `ArrayList<Shape>` segfaults on LLVM even when built by
  `add` (044/053).
- *Stale fixtures.* `ContainerStdlibTest` calls `add` on a read-only `List`/`Set`.
  `FilesystemStdlibTest.metadataReportsKindAndSize` calls `Instant(…)` without
  importing `std.time`, which the injected dependency used to allow.

**Untyped associative literals (C4.4, decision needed).** GTC §8.4 infers
`Map<K, V>` backed by `LinkedHashMap` for `["a": 1]`. The compiler makes it the
structural `IrType.Map`, which programs mutate (`values["b"] = 99`,
`LlvmAggregateExecTest.mapUpdatesExistingEntry` and others pass that way). A
read-only `Map<K, V>` would reject those writes.

### Evidence

- `StdCollectionLiteralTest` (5), new: list, set and map literals in every
  context, element and entry checks, spec element upcast, empty literal without
  context. `StdCollectionLiteralExecTest` (2), new: the list and set programs on
  LLVM and WASM, optimized and unoptimized.
- `GenericMemberSignatureTest.inheritedMembersAndIndexingUseTheReceiversArguments`
  and two exec tests (LLVM, WASM). With the fix stashed, both exec tests fail.
- Full compiler run: **2,385 tests, 2,193 passed, 192 failed, 0 skipped**, with
  021.1's changes in the tree. Against the C4.1-stage run (2,376 / 203), no test
  newly fails, and 11 now pass: five `LlvmAggregateExecTest` set tests and
  its `packedCollectionsSupportWideValues` (which builds a set),
  `decimalCollectionsUseExplicitPackedAlignment`,
  `CollectionCtorTest.mutable_map_pack_exists`, `PlaygroundExamplesTest.generators`,
  `WebsiteExamplesTest.ch31_flow` and `ReactivityTest.stdStateObservationAndDisposalWork`.
- Every failure message was compared error by error with a full run of the
  pre-identity commit `813ee22d` in a separate worktree. Errors new inside an
  already-failing test are:
  - compilation reaching further (the for-in and `oper[]=` items above);
  - the generated `std::serialAsInt` call, of the existing `std::serial*` family;
  - `metadataReportsKindAndSize`'s missing `std.time` import and its cascade.

  This comparison is what found the `sqrt` regression.
- AZLS: 91/91.

The previous test suite, filtered to `StdCollectionLiteral`, `GenericMemberSignature`.
The full previous test suite.
The full previous test suite.

## 2026-09-19 — 018.1: `ctor .()` runs on every target

A pack's `ctor .()` ran only in the interpreter, and only on unoptimized IR.
`IrInterpreter` called `<Type>_ctor` whenever it evaluated a `StructCtor` and
that function took nothing but the receiver. Nothing in the IR asked for the
call, so LLVM and WASM never made it. In release, the optimizer removed the
uncalled ctor as dead code, so the interpreter skipped it there too. A ctor with
parameters was already lowered to a factory call.

**Change.** Lowering asks for the call. A construction that writes no
arguments is one of:

- `.()` where the type is stated: a binding, a field default, a return, an
  argument or a default parameter;
- `Type()`;
- `Type<Args>()`.

Such a construction builds the value exactly as before. It then passes the value
to `__ctor_<Type>_run` (`ctorRunSymbol`), a generated function that runs the ctor
on it and returns it. The interpreter's implicit call is gone, so the ctor runs
once. `receiverOnlyCtorSymbol` finds the ctor in the symbol table for both the
resolver and the IR generator, so the two stages agree on which calls run it.

- *Beside other ctors.* `ctor .()` is emitted as `<Type>_ctor_0` when the type
  declares another ctor. The interpreter's lookup of `<Type>_ctor` never found it,
  and the resolver rejected `.()` with "'P' has no argument for 'v'". It now
  answers a call writing no arguments, ahead of a ctor whose parameters all have
  defaults. A call with arguments runs only the ctor it selected.
- *Memberwise construction does not run it.* `Q(8, 9)` fills the fields it
  names. The unoptimized interpreter used to run `ctor .()` afterwards and
  overwrite them. That is not what the call says, and no other target did it.
- *A default parameter `p: Plain = .()`* lowered to a member named `''` and
  failed on every target, with or without a ctor. It now lowers through the same
  helper as every other `.()` (`lowerInferredMember`).

Measured on `f7b26292` without and with the change, unoptimized / optimized:

| Program | Interpreter before | LLVM, WASM before | After, all three |
|---|---|---|---|
| The reported program: `Counter` and `Gen<Int>` via `.()`, `Counter()`, `Gen<Int>()` | 5, -1, 5, 7, 7 / 1, null, 1, 1, 1 | 1, 0, 1, 1, 1 | 5, -1, 5, 7, 7 |
| `.()` beside `ctor .(v: Int)` | rejected | rejected | runs `ctor .()` |
| `Q(8, 9)` beside `ctor .()` | x = 50 / x = 8 | x = 8 | x = 8 |
| `p: Plain = .()` | fails | fails | 4 |
| Open-addressing table whose buckets `ctor .()` sets to -1 | correct / "Cannot compare null and 0" | nothing stored | correct |

**The `LinkedHashMap` consequence.** `LinkedHashMap`'s `ctor .()` sets its
buckets to -1. The program builds `var m: LinkedHashMap<Int, Int> = .()`, puts
40 keys, then re-puts one. Measured on 010.C4's map module (then uncommitted):

- *Before:* `lli` did not finish within 60 s, unoptimized and optimized. The
  optimized interpreter failed with "Cannot compare null and 0".
- *After:* LLVM stores 40 entries, deduplicates the re-put, and `keys()` returns
  40. A looked-up value still prints as `<value>`, the C4.3 nullable item.

WASM still stops at `key.hash` on an unconstrained `K`.

**Not changed, recorded under 018.** A receiver-only ctor may declare a return
type (`ctor .(): Int`). Construction yields the value the ctor filled and ignores
the returned value, although a ctor with parameters that declares a return type
yields its result. Decide whether to reject the declaration or honor it.

### Evidence

- `ReceiverOnlyCtorTest` (2), new: five programs on the interpreter, optimized and
  unoptimized, plus the IR shape. `main` calls `__ctor_Counter_run`, which calls
  `Counter_ctor`. The programs cover:
  - plain and generic packs, with the ctor running exactly once;
  - overloads, a defaulted overload and named arguments;
  - memberwise construction;
  - a field default, `return .()`, `Self()`, default parameters and
    `Box<T>()` in a generic function;
  - the open-addressing table.
- `ReceiverOnlyCtorExecTest` (2), new: the same programs on LLVM and WASM,
  optimized and unoptimized.
- With the compiler change reverted, all four new tests fail.
- Focused suites pass: `CtorOverloadTest`, `RepeatedConstructionTest`,
  `LiteralFactory*`, `ListConstruction*`, `RepeatConstructionTest`,
  `DeclarationBodyTest`.
- No existing test exercised the implicit call. With it instrumented, a full
  run on `f7b26292` reached it zero times.
- Full compiler run on `f7b26292`: 2,367 → 2,371 tests, 2,164 → 2,168 passed,
  203 failed before and after. No test newly fails.
- Full compiler run on `2b89a938`: **2,385 → 2,389 tests, 2,193 → 2,199 passed,
  192 → 190 failed**, 0 skipped. No test newly fails. `LlvmAggregateExecTest`'s
  `mapLengthAndEmptyProperties` and `typedStdlibCollectionLiteralsExposeSize` now
  pass. Both used to stop at the 60 s limit, as did `mapLiteralReadsIntegerKeys`.
  That test now finishes in 0.1 s and fails on the C4.3 `<value>` item.
- `StdCollectionLiteralTest` still says `LinkedHashMap`'s `ctor .()` does not run
  natively. That reason no longer holds; its maps remain interpreter-only for the
  other two C4.3 items.

The previous test suite, filtered to `ReceiverOnlyCtor`, `CtorOverload`.
The full previous test suite.

## 2026-09-19 — 022.1: `Hash`, `Equal` and `Order` through erased generic code; 010.C4.3 closed

C4.1–C4.3 are committed as `2b89a938`. The 018.1 patch (`ctor .()` on every
target) was applied from its session's worktree, uncommitted, and is recorded in
its own entry above.

**The defect.** A generic value is an erased eight-byte slot. `key.hash` inside
`HashMap<K, V>` read the slot's bits and `==` compared them. That is right for an
`Int` and wrong for anything else:

- a `String` built at run time hashed and compared by its address on LLVM;
- WASM could not lower `.hash` on a slot at all;
- `TreeMap` ordered its keys by address on LLVM.

**Design.** Descriptors, the shared-code form GENERICS_DIP §21.3 permits beside
the §21.1 specialization strategy, and the one erased slots (021) allow:

- *Bounds.* A type parameter bounded `where K: Hash`, `Equal` or `Order` carries
  a descriptor, an `Int` naming the concrete type. `Hash` and `Order` imply
  `Equal`. `Witnesses` reads bounds from the `where` clause, which the parser
  already lowers to `K is Hash`.
- *Where descriptors live.* A bounded pack gets a hidden `__witness_K` field
  (default `-1`) added to its AST, so layout and copying treat it like any other
  field; its methods read `self.__witness_K`. A bounded function, and a bounded
  pack's lifted statics (`literal`), take it as a hidden trailing IR parameter.
  A function whose receiver or parameter is a bounded pack reads it from that
  value (`oper+ HashMap<K, V>&.(…)`).
- *Filling them.* Constructions fill the field from written type arguments or
  the declared type they are built for (`var m: HashMap<K, V> = .()`). Calls pass
  the parameter, taking the type arguments in this order: written, bound by
  matching the callee's parameter types against the arguments' declared types
  (variadic elements included), then 021.1's inferred ones. A literal passes its
  target's.
- *Knowing an operand is a `K`.* IR types erase `K` to `Any`, so lowering reads
  declarations: parameters, locals, pack fields (with the owner's arguments
  substituted), and elements of `K*` and `Array<K>`.
- *Dispatch.* `x.hash`, `==`/`!=` and `<`/`<=`/`>`/`>=` on such an operand call
  `__witness_hash`, `__witness_equal` or `__witness_compare`. Each is generated
  last, with one branch per descriptor that needs its operation. A branch binds
  the slot at the concrete type and lowers the ordinary `x.hash`, `a == b` or
  `a < b` on it, so a pack's derived or written operator is exactly what
  concrete code would call. An unset descriptor panics.

**Built-in hashes** now agree on every backend:

- integers, `Char` and `Bool` hash to their value;
- floats hash to their bit pattern (a `Float` as a `Float`);
- a string hashes to the 64-bit FNV-1a of its UTF-8 bytes (`__azora_str_hash`
  on LLVM, `__str_hash` on WASM, the same in the interpreter).

WASM had no `.hash` lowering before this.

**Enforcement.**

- *Concrete types* are checked against the bound, reusing `ConstraintEvaluator`.
  This covers written types (`HashMap<Double, Int>`, now with a line), explicit
  constructions (`HashSet<Double>()`, new), literal factories (C3.4.4) and
  generic calls (`code(2.5)` with `where T: Hash`, new; 022 had no call-site
  check).
- *Width aliases.* `Long` is `Int<64>`, so a width answers with its family's
  conformances. Before, `Long does not implement Equal`.
- *Generic code* passing a type parameter to a bound it does not declare is
  rejected: `'T' of 'HashSet' must be Hash, and 'T' is not declared to be; add
  'where T: Hash'`. The IR generator's `WitnessError` is reported as a compile
  error.

**Standard library.**

- `HashMap` and `LinkedHashMap` require `K: Hash`, and `HashSet` requires `T: Hash`.
- `LinkedHashSet` and the `Set`/`MutableSet` factories require `T: Equal`.
- `TreeMap` and `TreeSet` require `Order`, as their documentation already said.
- Factories and helpers that build those collections declare the same bounds.
- A `TreeMap` slice now builds a `TreeMap`. It built a `LinkedHashMap`, which
  needs a `Hash` its keys do not promise.

**Defects found by running maps natively:**

- *Each buffer allocation has its own typed statement.* The map rehash path
  allocates its key, value, hash and occupied buffers separately.

- *`HashMap._rehash` looped over `0..newCapacity` and `0..oldCapacity`*,
  inclusive ranges, one slot past each buffer. It never ran natively before.
- *`m[k] = v` passed its value at the literal's width.* `3.5` is a `Float` there.
  It is now coerced to the operator's instantiated parameters, as a method call is.
- *WASM held every nullable as an `i32`,* truncating an erased `V?` and a
  `Long?`. A nullable now has its inner type's representation, null being zero.
- *The interpreter did `ULong` arithmetic as signed.* Division, remainder,
  ordering and right shift on `ULong`/`USize` are now unsigned. FNV hashes made
  bucket indices negative.
- *LLVM `boxToI64` for `Float`* took its result temporary before the bitcast's,
  numbering them out of order.

**Not changed, recorded:**

- `.hash`/`==` on an unbounded type parameter still compares the erased bits;
  the DIP asks for a bound there.
- A bounded pack whose ctor takes arguments cannot be given descriptors yet
  (`WitnessError`).
- `<=>` on a bounded parameter is not dispatched.
- A generic key type (`Pair<Int, String>`) hashes through its own member, whose
  erased fields are not dispatched.
- LLVM prints a nullable as `<value>`, and `??` does not lower natively
  (`__nullCoalesce`); `LlvmAggregateExecTest.mapLiteralReadsIntegerKeys` reads
  `values[1]` through a `Map<Int, String>` that way.
- `mapInsertsMissingEntry` writes `values[3] = 30` through `MutableMap`, which
  declares no `oper[]=`.
- On WASM a null value-type nullable is indistinguishable from zero.

**Decision needed.** `LlvmRegressionExecTest.decimalCollectionsUseExplicitPackedAlignment`
passed after C4 and now fails. It checks packed `fp128` stores and builds
`Set<Quad>`. `Quad` is `PartialEqual`, not `Equal`, so a set of it no longer
satisfies the `Equal` bound GTC §8.4 implies ("duplicates collapse according to
`Equal`"). Either the fixture drops `Set<Quad>` (the array and map lines still
produce the stores it checks), or sets accept `PartialEqual`. The test is
unchanged.

### Evidence

- `WitnessTest` (5), new:
  - bounded packs and functions over run-time strings, integers and a derived
    pack, including a bounded function calling bounded ones;
  - native maps and sets with run-time keys, grown past their first buffers;
  - built-in hash values;
  - explicitly typed buffer assignment IR;
  - rejected key types and unbounded generic code;
  - unsigned `ULong` arithmetic in the interpreter.
- `WitnessExecTest` (2), new: the programs on LLVM and WASM, optimized and
  unoptimized.
- `StdCollectionLiteralTest`/`ExecTest` run the map programs on every target. The
  set program's `LinkedHashSet<Double>` is `LinkedHashSet<Long>`, since `Double`
  is not `Equal`.
- Full compiler run: **2,396 tests, 2,205 passed, 191 failed, 0 skipped**, against
  2,385 / 192 before 018.1 and this. Newly failing: the `Set<Quad>` fixture above.
  Newly passing: `LlvmAggregateExecTest.typedStdlibCollectionLiteralsExposeSize`
  and `mapLengthAndEmptyProperties`. Errors new inside already-failing tests were
  compared line by line; there are none.

The previous test suite, filtered to `Witness`, `StdCollectionLiteral`.
The full previous test suite.

## 2026-09-22 — 010.C4.4: untyped associative literals build the standard map

022.1 is committed as `95ab0bad`. Both open decisions from that entry are taken.

**Sets keep their `Equal` bound.** `LlvmRegressionExecTest.decimalCollectionsUseExplicitPackedAlignment`
built a `Set<Quad>` to check packed `fp128` stores. A float is `PartialEqual`,
not `Equal`, and a set decides membership by equality (GTC §8.4), so the fixture
drops its set line and keeps the array and the map, which store the same
`fp128`. It passes again.

**An untyped `[k: v]` builds `LinkedHashMap<K, V>`.** GTC §8.4 names that as the
backing implementation. The inferred type is the concrete pack, as a sequence
without a context infers `Array<E>` rather than `List<E>` (the 2026-09-10
decision), so `m["b"] = 99` and `scores[40] = 40` keep working - a read-only
`Map<K, V>` view would have rejected the website and playground examples that
write to a map they just wrote down. The compiler's structural `IrType.Map`
remains only where the standard library is absent, as in a stage test. Keys must
be `Hash`, as for any map. The literal's target is injected without an import,
and stays unnameable: it is retained through the visibility filter by a new
`implicitLiteralTargets`, not by the compiler-known set that would have kept its
short name.

**Defects this uncovered, all fixed:**

- *Two declarations, one symbol.* The IR canonicalizer collapsed every run of
  underscores, so a module's public `linkedHashMapOf` and its private
  `_linkedHashMapOf` both became `__std_container_map_linkedHashMapOf` once the
  identity rename joined them to their module - `invalid redefinition` at link.
  A run of three or more now keeps one underscore of its own.
- *A program's own name is the program's.* A user `pack Map` and the injected
  standard `Map` spec shared the short name, because compiler-known declarations
  are never renamed; `fin value: Map<Int, Int> = data` then accepted a standard
  map (`CollectionTargetSafetyTest.keyedValuesCannotMasqueradeAsNamedMaps`).
  A compiler-known name the program declares now takes its module's identity.
- *A `using` block's members lost to globals.* Inside `using self { purge (keys,
  values, …) }`, `values` resolved to a global of that name rather than the
  field, so any program with a global named `values` failed as soon as the map's
  destructor was injected. A member a `using` block opens now stands closer than
  a global (and a parameter or local closer than either), in the resolver and in
  lowering. This also fixed a latent defect: a global holding any non-`Copy`
  pack (`fin values: HashMap<String, Int> = …`) could not be used at all.
- *LLVM printed a nullable as `<value>`.* It now branches on null and prints
  `null` or the value at its own type, which is what `println(map.get(k))`
  asked for (`LlvmAggregateExecTest.mapGetPutAndContainsKey`).
- *Global map literals* were typed as the structural map by symbol collection,
  which disagreed with the resolver; it names the standard map too.

**Open, recorded.** A global initialized through a literal factory does not link
on LLVM: the factory is defined in the module and the initializer's call still
reports `use of undefined value`. `globalSetInitializerRunsBeforeMain` has failed
that way since C4.2; `globalMapInitializerRunsBeforeMain` now joins it, having
passed while untyped maps were structural. Every other context - local bindings,
arguments, returns, fields - links and runs.

### Evidence

- `StdCollectionLiteralTest.untypedMap`, new, runs on the interpreter, LLVM and
  WASM: reads, an update, a new key, growth, `Double` values and insertion order.
- `CollectionTargetSafetyTest` 4/4, `WitnessTest` 5/5, `StdCollectionLiteral*`
  7/7, `LlvmRegressionExecTest.decimalCollectionsUseExplicitPackedAlignment`.
- Full compiler run: **2,396 tests, 2,205 passed, 191 failed, 0 skipped**,
  against 2,396 / 191 at `95ab0bad` measured in a scratch worktree. One test
  newly passes (the `Set<Quad>` fixture) and one newly fails (the global map
  initializer above).

The full previous test suite.

## 2026-09-22 — 014: an import that names nothing is an error

010.C4.4 is committed as `c6550959`; this entry starts from it.

**The defect.** `validateImports` rejected one kind of bad import, a bare
namespace (`import std`). Anything else that named nothing imported nothing and
compiled. Measured on `c6550959`, each of these compiled:

- `import std.nothere`, `import lib.missing` and `import nowhere`, at file scope
  and inside a function;
- `import std.nothere::*`, `import nowhere::{*, without x}`;
- `import std::{math, nothere}`;
- `import std.math::nothere`, `import std.math.nothere`,
  `import std.math::{abs, nothere}` and `import lib.one::nothere`.

**Change.** Each clause of an import must name one of:

- a module;
- a namespace, for a wildcard (a plain namespace keeps its existing error);
- something a module declares: a declaration, type function, type macro, scope,
  scope member or scope type.

The modules are the standard library's plus the compilation's library sources:
the project's other files in `azora build`/`run`, and the workspace catalog in
the language server. The error is reported at the clause's own line, so a
multi-line group names the member that is wrong. It names the first missing
piece: `std.nothere::thing` reports `std.nothere`.

```text
line 2: there is no module 'std.nothere' to import
line 4: module 'std.math' has nothing named 'nothere' to import
line 2: there is no module or namespace 'nowhere' to import from
```

Two kinds of name are not missing although no library module declares them:

- *The program's own module,* and anything the program declares. That includes
  its scopes: `import Const` beside `scope Const { … }` stays a no-op, as
  `ModulesTest.useDoesNotCreateBareAlias` expects. A module *below* the
  program's own (`app.util` from `module app`) is looked up like any other.
- *A module that exists but cannot be imported from here* (a `confined`
  module). It still imports nothing and compiles; see below.

Every standard-library module's own imports pass the check. The check sees only
imports the program wrote. Imports the compiler generates (a derived
serializer's) are added after it runs.

**Stale fixtures.** Four fixtures imported modules that do not exist. Only
their imports changed. What each asserts is unchanged, and each passes again:

| Fixture | Import | Where the declarations are |
|---|---|---|
| `ConvertSpecTest` (3 programs) | `std::convert` | `From` and `Into` are in `std.core`, which every program sees |
| `CastSpecTest` (3) | `std::convert` | `Cast`, `CheckedCast` and `BitCast` are in `std.core` |
| `Feature003SyntaxTest` (2) | `std::convert` | `Cast`, in `std.core` |
| `LlvmRegressionExecTest.decimalCollectionsUseExplicitPackedAlignment` | `std.container.core` | nothing is used from it |

`Feature003SyntaxTest.implAsStringDoesNotCreateToString` expects a failure
mentioning `toString`. It would have reported the import instead, so the
missing-import error could not stand in for the error it checks.

**Decision needed: `std.convert`.** CAST_DIP §1 says `Into` and `From` are
`std.convert`'s, and `std/serializer.az` declares
`@Derive(conversionModule: "std.convert", conversionProvider: "convert")`. A
derived serializer therefore imports `std.convert` and calls
`convert::toString`. No `std.convert` module exists. The generated import is not
checked (see above), and serializer derivation already fails in the baseline.
There are two options:

- add a `std.convert` module that owns or re-exports the specs, and gives the
  serializer its `toString`;
- correct CAST_DIP §1 and the serializer's metadata to `std.core`.

**Not changed, recorded:**

- `ResultUnwrapOrTest` (2) imports `std::result` and calls `ok`, `err` and
  `unwrapOr`. None of them exists anywhere. The test failed before and now
  fails at the import. It is a missing implementation or an obsolete test.
- Importing a `confined` module from outside its package imports nothing and
  compiles. MODULES_DIP says the folder comparison behind module visibility does
  not exist yet, and a same-package entry must still be able to import it.
- `import std::*` and `import std::{math, time}` fail with the serializer's
  derive errors (`undefined function 'std::serialFieldAt'`, …) on `95ab0bad`
  as now.
- These errors are legacy strings. In the editor, a missing item underlines its
  name and a missing module underlines the whole import line.

### Evidence

- `UnknownImportTest` (13), new:
  - each form above, with its message and line;
  - a block import and a test's import;
  - a module file;
  - a module below the program's own;
  - a scope the program declares;
  - every accepted form, which still compiles and runs: module, namespace
    wildcard, selected and dotted item, type function, scope, scope member, and
    a library whose own imports resolve.
- Full compiler run: **2,409 tests, 2,218 passed, 191 failed, 0 skipped**,
  against 2,396 / 191 at `c6550959` in a scratch worktree. The 13 added tests
  pass. The same 191 tests fail, none newly. Only the two `ResultUnwrapOrTest`
  messages changed, as described above. Before the fixtures were repaired,
  the same run showed exactly the eight stale imports above and
  `useDoesNotCreateBareAlias`. That test is why the program's own scopes are
  not missing.
- AZLS: 91/91, as at `c6550959`.

The previous test suite, filtered to `UnknownImportTest`, `ModulesTest`, `CastSpecTest`, `ConvertSpecTest`.
The full previous test suite.
The full previous test suite.

## 2026-09-22 — 007: block imports in module files, type-level imports, §5.2 receivers

014's import check is committed as `c45f1b6`; this entry starts from it. It
covers the three items the 2026-09-19 007/014 entry left open.

### Block imports in a file that declares a module

The parser hoisted every block import in a file with a `module` header to module
scope. That covers every library module and any program that declares one.
One function's import then reached its siblings. Measured on `c45f1b6` with
the new `ModuleBlockImportTest`, 5 of 8 failed:

- two library functions importing `answer` from `lib.one` and from `lib.two`
  both called `lib.one`'s, and printed `1` and `1`. That is a silent miscompile;
- a library function used `answer` that only its sibling imported, and compiled;
- a `module app` program's block import reached `main`.

**Change.** A block import is a `Stmt.Import` in every file. A library body now
resolves like a program's:

- As the dependency walk adds a library declaration, it finds the blocks in it
  that import.
- It binds each block's imports as that library's imports bind. That allows
  its own library's `confined` modules and follows re-exports
  (`libraryImportBindings`, now shared with `libraryScope`).
- It injects what the block uses from them.
- The module's renamer then renames those uses within the block alone. A
  block's binding stands closer than the module's, and a local closer still.
- The blocks are keyed by module, because an import compares by value and two
  files may write the same one at the same position.

The standard library's one block import, `std.container.queue`'s metadata test
importing `reflect`, now binds in that test.

### Type functions and type macros

Probed on `c45f1b6` with a test library, `lib/rows.az` in
`TypeLevelImportTest`. It declares a type function `wider<A, B>` and a type
macro `macro @rows { $T => Rows<$T> }`. `rows` is the test's name, not
language syntax, and a use is written `@rows Int` since the entry below.

| Program | Before | After |
|---|---|---|
| file `import lib.rows` | works | works |
| block `import lib.rows` | not in scope | works, in that block |
| `import lib.rows::wider`, `::{Rows, rows}` | imported nothing | selects it |
| use outside the importing block | rejected (as `type mismatch … declared wider`) | rejected; the macro now says `undefined type macro 'rows'` |

- *Selection.* File-level and block imports share one helper
  (`typeLevelImportedBy`). It takes a module's type functions and named
  macros, all below a namespace, or the one a dotted path selects, and follows
  re-exports. Type functions did not follow re-exports before; type macros did.
- *Block scope.* Inside the block, each use is renamed to the module-qualified
  spelling a program may write in full (`std.traits.promote<…>`), and a copy of
  the declaration is added under that name. It is not renamed to
  `module__name`: `TypeFunctionEvaluator` resolves a bare use to the one
  declaration ending in `__name`, the scope suffix, which would have leaked it
  to the whole program. A shape macro has no name to scope, so a block cannot
  import one.
- *Macro templates read their own module.* A named type macro's template now
  resolves in the module that declares it, at file scope and in a block. Its
  names are walked in that module's scope, injected, and renamed to the
  identities they were injected with. Before, `Rows<$T>` meant whatever the
  use site called `Rows`. That was nothing when the program imported only the
  macro, and the program's own `Rows` when it declared one. This is 028's
  "macro templates are not renamed", for type macros only; expression macros
  are unchanged.

### FUNCTIONS_DIP §5.2: the owned receiver keeps its bare spelling

§5.2 said there is no `func .consume()`. The parser accepted it, and
`ReceiverShorthandTest` and `PropReceiverTest` used it; all three arrived in
`e849c53`. User decision: keep it. §5.2 and §5.5 now say that `func .name()`,
`func Self.name()` and `func (self: Self).name()` are the same owned
receiver. `ReceiverShorthandTest.theOwnedSpellingsAgree` checks it. A property
still only observes; `prop .name` stays rejected.

### Not changed, recorded

- `std.traits`'s `promote` resolves in a program that imports nothing
  (probed; 014). A type function that injected library code names is added
  under its short name, visible to the whole program
  (`dependencyTypeFunctions`).
- A type function or macro that is not in scope is reported as a type mismatch
  against its bare name (`declared wider but initializer is Float`), not as an
  undefined type (020).
- `fin r: @rows Int = .(4)` failed; fixed in the entry below.
- A type function's body names sibling type functions by short name, program
  wide. A block-imported one whose body calls a sibling that nothing else
  imported would not find it. No standard type function does.
- A block's imports do not bring shape macros (unnamed type grammar); import
  those at file scope (028).

### Evidence

- `ModuleBlockImportTest` (8), new: 5 fail on `c45f1b6`. The cases:
  - sibling providers;
  - a sibling leak;
  - nested blocks, both ways;
  - a block-imported type;
  - local shadowing;
  - a library block import that the program cannot name;
  - a `module app` program.
- `TypeLevelImportTest` (8), new:
  - block type functions and macros, and their leaks;
  - selection by name;
  - a macro template reading its own module, and one not captured by the
    program's `Rows`;
  - a library block importing both.

  With the template renaming disabled, four of them fail.
- `TestScopedImportTest.aModuleKeepsItsBlockImportsInTheBlock` replaces the
  test that asserted the hoisting. The 007 entry had already said that passing
  it proved nothing.
- `ReceiverShorthandTest` 9/9, `PropReceiverTest`.
- Full compiler run: **2,425 tests, 2,234 passed, 191 failed, 0 skipped**,
  against 2,409 / 191 at `c45f1b6`. The same 191 fail, and none newly. The
  receiver test was added after it; its suite passes.
- AZLS: 91/91.

The previous test suite, filtered to `ModuleBlockImportTest`, `TypeLevelImportTest`, `LexicalImportTest`, `TestScopedImportTest`, `ReceiverShorthandTest`.
The full previous test suite.

## 2026-09-22 — Type macros are invoked with `@`; `.(…)` builds their type

007 is committed as `b0df2c3`. MACRO_DIP §3.2 said type macros were removed.
The compiler kept them, and the engine's `macro @query` (2026-08-22) uses them.
User decision: they stay, and a use leads with the macro's sigil like any other
macro call, `fin r: @rows Int = .(4)`.

**The sigil is required.** The parser read a type macro both as `@rows Int` and
bare, as `rows Int`: any lowercase name followed by a type in a type position.
A bare use is now an error:

```text
a type macro is invoked with '@': write '@rows …' instead of 'rows …' at line 4
```

No source had to change apart from `TypeLevelImportTest`. The engine declares
`@query` and its documentation already writes `@query [...]`; nothing calls it.
The standard library and the compiler tests have no other type macros.
`azora-engine/proposals/ARCHITECTURE.MD` still writes `res Time` and
`query [...]`. It is a proposal, and `res` has no declaration.

**`.(…)` builds the expanded type.** A binding's `.(args)` was turned into
`<declared type>(args)` by `parseInitializer` while parsing. For
`fin r: @rows Int = .(4)`, the declared type is still the macro call at that
point, so the call named the macro's encoded name:
`undefined function '__azora_named_type_macro__Prefixrows'`. An argument and a
return already kept the leading dot for the resolver, which sees the expanded
type, and both worked. A binding whose type is a macro call now does the same.

**MACRO_DIP.** New §1.3, *Type arms*, covers:

- uppercase holes, and the arm's `with`/`without` clauses;
- the `@` rule;
- that the template reads its module;
- imports: by module, by name, in a block;
- `.(…)`.

§3.2 is now *Built-in type grammars*: `macro .Type` and the grammars it built in
(`[T]`, `{T}`, …) stay removed, and `res`/`query` point to §1.3.

### Evidence

- `TypeLevelImportTest` (10):
  - `aTypeMacroIsInvokedWithItsSigil`, new, rejects `rows Int`;
  - `theInferredConstructorBuildsTheExpandedType`, new, runs `.(4)` in a
    binding and `.(5)` as an argument. Before the parser change it failed with
    the error above;
  - the six other tests that use the macro now write `@rows`.
- A probe of `.(…)` against `@rows Int` in `fin`, `var`, argument and return
  position printed 4, 4, 5 and 6. Against `Rows<Int>` it was already correct.
- Full compiler run: **2,428 tests, 2,237 passed, 191 failed, 0 skipped**. The
  same 191 fail as in 007's run; the three added tests pass.
- AZLS: 91/91.

The previous test suite, filtered to `TypeLevelImportTest`, `MacroTest`, `MacroFormTest`.
The full previous test suite.

## 2026-09-27 — 010.C4.5 / 057: global initializer dependencies survive release optimization

The workspace starts at `ad7b0af`, with existing edits to the Azora AZLS source.
A fresh full compiler run reproduces **2,428 tests, 2,237 passed, 191 failed,
0 skipped**. `Bugs.MD` and the release roadmap carry older inventories; their
headers now point to the current delivery plan and progress log.

**The global set/map failure is an optimizer defect.** The two existing LLVM
tests pass on raw IR and fail on optimized IR: unused-symbol elimination visits
function bodies, then gathers references from global initializers after the
function worklist has finished. A factory referenced only by a global is
therefore removed, leaving a call to an undefined symbol. Adding its name to a
used-name set does not retain the factory or its transitive dependencies.

Functions and global initializers now share a traversal. A reachable global
can call a function that reads an earlier global, whose initializer calls
another function; all are followed before filtering declarations. Test bodies,
spec implementation methods and exported bridge globals retain their roots.
Indirect singleton dependencies are followed from global/test references as
well as function bodies. Unreferenced functions and globals are still removed.
This changes reachability, not initializer order.

**Regression evidence:**

- `GlobalInitializerTest`, three new cases, and `GlobalInitializerExecTest`,
  two new cases: interpreter, LLVM and WASM execution of raw and actual
  optimized IR. They check transitive function/global dependencies, global
  List/Set/map factories, duplicate set elements, exactly-once evaluation in
  declaration/element order, and thread-local custom factories with empty and
  nonempty literals.
- `IrOptimizerReachabilityTest`, two new cases: exported bridge globals and
  test roots keep transitive dependencies without `main`; unrelated functions
  are still removed and export metadata survives.
- Both existing `LlvmAggregateExecTest` global set/map regressions now pass.
- Initial focused run: **43 tests, 0 failures, 0 skipped**.

**The shared release helpers now execute optimized IR.**
`StdCollectionLiteralTest`, `LiteralFactoryTest` and `WitnessTest` compiled with
`release = optimized` but returned `result.ir` in both branches. Their native
and interpreter loops therefore exercised raw IR twice. They now return
`result.optimizedIr` for the release branch. The follow-up run covering these
three families and the new regressions passes **48 tests, 0 failures, 0 skipped**.
Earlier claims of release execution through these helpers should be read with
that correction; the new run supplies actual optimized execution evidence.

**Full verification:** **2,435 tests, 2,246 passed, 189 failed, 0 skipped**.
Compared by `(suite, test)` identity against the freshly measured pre-change
run, the global set/map tests are the only previous failures now passing, no
previously passing test fails, and all seven new tests pass. AZLS is **91/91**.
The full run precedes the helper corrections; the affected suites were rerun
afterwards and all still pass. The inventory, failure messages and comparison
are saved in
`ECOSYSTEM_BASELINE_GLOBAL_INITIALIZERS_2026_09_27.json` (removed 2026-12-08 with that suite).

**Recorded for follow-up (055/059):** `WasmExec` obtains the exported memory
only after instantiation, but a WASM start function runs global initializers
during instantiation. An initializer printing a string therefore reaches the
host's `readStr` before its memory variable is assigned. The ordering regression
uses numeric initialization logs, which do not require host memory access.
String output during WASM start remains unqualified. Collection lifetime and
remaining factory/backend/tooling qualification remain under 010.C5.

The full previous test suite.
The previous test suite, filtered to `GlobalInitializer`, `IrOptimizerReachability`, `LlvmAggregateExecTest.globalMapInitializerRunsBeforeMain`, `LlvmAggregateExecTest.globalSetInitializerRunsBeforeMain`, `StdCollectionLiteral`, `LiteralFactory`.
The full previous test suite.
The previous test suite, filtered to `GlobalInitializer`, `IrOptimizerReachability`, `StdCollectionLiteral`, `LiteralFactory`, `Witness`.

## 2026-09-27 — 022.2 / 025: enforce variadic pack-size constraints

The prior work package leaves **2,435 compiler tests, 189 failures**. Three
existing `TypeFunctionTest` failures accept invalid concrete specializations:
`stdlibPromoteRequiresTwoTypes`, `variadicConstraintProducesDiagnostic` and
`aConcreteInvalidSpecializationIsAnError`. GENERICS_DIP §12 and the standard
library use `.size`, but `ConstraintEvaluator` reads only `.length`; the
canonical spelling therefore yields an unknown constraint and is accepted.

The evaluator now reads both `T.size` and `(...T).size`, retaining `.length`
compatibility. A shared binding adapter binds fixed parameters individually and
counts only the variadic tail. Previously, pack specialization counted the
fixed prefix, then overwrote its pack binding with the first element's type.
Type properties and specialized impl-method filtering now use the same adapter.
Generic function calls bind the tail even when it has zero or multiple elements;
an undecidable fixed argument no longer suppresses a decidable size predicate.
A runtime spread leaves its cardinality unbound instead of counting it as one
written argument.

**Regression evidence:** `PackSizeConstraintTest` adds eight cases and
`PackSizeConstraintExecTest` two. They cover canonical/grouped/legacy queries,
empty/singleton/oversized calls, both equality boundaries, fixed-prefix exclusion,
a generic fixed argument, constrained type-property overload selection,
specialized method availability, and deferred runtime-spread compilation. A valid
heterogeneous pack/type-property program and a generic forwarding call print
`42`, `7`, `2` on the interpreter, LLVM and WASM with raw and actual optimized IR.
The focused qualification also covers `TypeFunctionTest`, witness dispatch and
literal-factory bounds: **71 tests, 0 failures, 0 skipped**.

**Final full verification:** **2,445 tests, 2,259 passed, 186 failed, 0 skipped**.
Compared by `(suite, test)` identity with the prior 2,435-test / 189-failure
inventory, the three existing failures above now pass, no previously passing
test fails, and all ten new tests pass. AZLS is **91/91**. The inventory,
diagnostic messages, comparison and focused qualification are saved in
`ECOSYSTEM_BASELINE_PACK_SIZE_2026_09_27.json` (removed 2026-12-08 with that suite).

**Remaining scope:** element-wise variadic conformance still evaluates as
unknown, as do unsupported constraint expressions. Runtime-spread compilation
is covered; its execution is not qualified. A probe calling
`count(...values)` with `fin values = [10, 20]` throws
`Spread should be handled by evalCall, not evaluated directly` in the
interpreter. `IrGenerator` nests the spread inside the variadic `ArrayLiteral`,
while `evalCall` only splices spreads that are direct call arguments. This
lowering defect remains under 025. Tasks 022 and 025 stay open.

The previous test suite, filtered to `PackSizeConstraint`, `TypeFunctionTest`.
The previous test suite, filtered to `PackSizeConstraint`, `TypeFunctionTest`, `Witness`, `LiteralFactory`.
The full previous test suite.

## 2026-09-27 — 013.1 / 025.1 / 053.1 / 056.1: 28 roadmap checks

The user requested at least ten checks before stopping. This work package checks
**28 concrete behaviors**, rather than marking 28 broad roadmap items complete.
The starting inventory is **2,445 compiler tests, 186 failures**, from the
pack-size work package. Existing workspace edits, including the Azora AZLS
source, are preserved.

**Repairs:**

- The interpreter expands `IrExpr.Spread` segments within the array packed for a
  variadic tail. Each source is evaluated once and copied before the next
  argument, so a later argument's mutation cannot change an earlier segment.
- Semantic inference reads the source array's element type, diagnoses non-array
  sources, and rejects incompatible homogeneous or explicitly typed arguments.
- Variadic calls use the callee's physical element type. A generic callee reads
  erased slots even when the caller knows `T`; packing narrow typed slots had
  supplied the wrong ABI. LLVM and WASM load each spread's source width and
  convert into the destination slots, retaining floating-point bits at erased
  boundaries. The native builders free replaced temporary buffers and preserve
  the caller's source array; the final buffer follows the existing array
  allocation/lifetime policy. Growth is per segment, not an amortized builder.
- WASM emits array `for-in` loops instead of silently dropping them. It evaluates
  the source and length once, loads typed elements, binds the ordinal and routes
  `continue` through progression. Nested loops and `break` keep their targets.
  Unsupported non-array iteration now reports a backend error.
- Control-header brackets no longer absorb the following loop body as a capture
  lambda. Explicit argument, grouping and literal delimiters restore lambda
  parsing internally and then restore the header's suppression state.
- A spread occupying a fixed slot of a variadic function is explicitly rejected
  until that expansion is implemented. Ordinary fixed-arity expansion still
  executes on the interpreter; LLVM/WASM generators now report their unsupported
  expansion instead of emitting a null/pointer placeholder.

**Individually checked behaviors:** I/L/W means interpreter, LLVM and WASM,
each on raw and actual optimized IR. Compiler rejection rows run in both modes;
parser rows inspect the AST and preserve the distinction they name.

| # | Check | Roadmap | Result / evidence |
|---|---|---|---|
| 1 | Nonempty runtime array spread | 025/052/054/056 | `123`; I/L/W |
| 2 | Empty spread has zero elements | 025 | `0`; I/L/W |
| 3 | Singleton spread retains its element | 025 | `7`; I/L/W |
| 4 | Scalars, multiple spreads and an empty segment preserve order | 025/041 | `123456`; I/L/W |
| 5 | Explicit fixed prefix stays outside the variadic tail | 025 | `9123`; I/L/W |
| 6 | Homogeneous inference uses spread element type | 023 | Inferred Int result `20`; I/L/W |
| 7 | Double values cross erased slots | 016/053 | `2.5`; I/L/W |
| 8 | Byte source width converts to erased slot width | 016/053 | `9`; I/L/W |
| 9 | Float values retain their bits at erased boundaries | 016/053 | `2.5`; I/L/W |
| 10 | String inference and result ABI | 023/053 | `two`; I/L/W |
| 11 | Ordinary generic variadic calls retain physical slots | 053 | Byte/Double/Float/String: `9`, `2.5`, `2.5`, `two`; I/L/W |
| 12 | Argument expressions run exactly once, left to right | 041/057 | Trace `1, 2, 4, 5, 7`, then `1234567`; I/L/W |
| 13 | Callee mutation affects its packed copy, not the source | 025/062 | `9`, then unchanged source `1`; I/L/W |
| 14 | An earlier spread is copied before a later argument mutates its source | 041/057 | `123`, then source `9`; I/L/W |
| 15 | Nested generic forwarding preserves the full tail | 025 | `123`; I/L/W |
| 16 | Variadic closure accepts a runtime spread | 025/044 | Length `3`; I/L/W |
| 17 | Array ordinal, `continue` and `break` progression | 042/056 | `134`; I/L/W |
| 18 | Nested array iteration preserves outer and inner rows | 042/056 | `13142324`; I/L/W |
| 19 | Iterable expression is evaluated once | 041/042 | Trace `99` once, then `123`; I/L/W |
| 20 | Typed array iteration loads Byte, Float and String correctly | 053/056/062 | `7, 9, 1.5, 2.5, one, two`; I/L/W |
| 21 | Scalar cannot be spread as an array | 017/025 | Located compiler diagnostic |
| 22 | Homogeneous spreads cannot mix Int and String elements | 023/025 | Compiler diagnostic |
| 23 | Int variadic parameter rejects a String spread | 017/025 | Compiler diagnostic |
| 24 | Unsupported spread into a fixed variadic slot is explicit | 025/060 | Compiler diagnostic; fixed arguments must be passed separately |
| 25 | Literal loop headers retain array shape and body | 013 | Numeric, identifier and String arrays; parser AST checks |
| 26 | Capture lambda inside a header's call argument remains a lambda | 013/044 | Parser AST check |
| 27 | Array-valued header can contain capture lambdas | 013/044 | Parser AST check |
| 28 | Fixed-arity native expansion is explicitly unsupported | 054/056/060 | Interpreter prints `6`; both generators reject, raw/optimized |

`VariadicSpreadTest` supplies twenty positive cases and four diagnostic cases.
`VariadicSpreadExecTest` independently reports every positive case, backend and
optimization mode: **80 native test cases**, alongside interpreter execution in
both modes, for **120 program executions** across the three backends. Three new
`CollectionLiteralSyntaxTest` cases check parser shape; two
`FixedSpreadBackendDiagnosticTest` cases qualify the explicit target limitation.
The earlier `PackSizeConstraintTest` spread case now executes and prints `2`.
The integer encoding fixtures explicitly cast their erased values to Int;
unbounded generic arithmetic is not qualified by those fixtures.

**Focused verification:** **122 tests, 0 failures, 0 skipped**. The broader
callable/lambda qualification has **223 tests, 220 passed, 3 failed, 0 skipped**;
all three failure identities already occur in the starting baseline:
`LambdaTest.callableKindsAreStorablePackFields`,
`LambdaTest.aReceiverIsSuppliedByUsingOrByAReceiverCall` and
`PropCallTest.anArrayEmptinessPropertyIsNotCallable`. The full run also includes
the closure and fixed-expansion additions made after that broader check.

**Final full verification:** **2,554 tests, 2,369 passed, 185 failed, 0 skipped**.
Compared by `(suite, test)` identity against the starting inventory,
`LoopTest.forArrayWithADeclaredRowType` now passes, all **109 new tests** pass,
no previously passing test fails, and no tests were removed. AZLS is **91/91**.
The dated inventory includes all test identities, remaining diagnostic messages,
the comparison and both focused qualifications:
`ECOSYSTEM_BASELINE_VARIADIC_SPREAD_2026_09_27.json` (removed 2026-12-08 with that suite).

**Remaining:** full compile-time type-pack expansion, element-wise conformance,
constraints whose spread cardinality is unresolved, fixed-parameter expansion,
non-array WASM iterators, labeled for-in metadata, iterator invalidation,
unbounded generic arithmetic and complete temporary-array lifetime qualification
remain open. Tasks 013, 025, 053 and 056 keep their broader acceptance gates.

## 2026-09-27 — 025.2 / 062.1: 34 spread-constraint roadmap checks

Continued from the 2,554-test / 185-failure inventory and the earlier request to
check at least ten things. This package checks **34 individually named
behaviors**, preserves existing workspace edits and advances narrow parts of
025 and 062. Their broader acceptance gates remain open.

The first twenty reproducers exposed thirteen failures. Six invalid size calls
compiled because any written spread suppressed the pack binding. Pack-wide
Hash predicates also requested a single descriptor for the heterogeneous pack,
giving an inference error instead of checking its elements. Follow-up cases
exposed stale array-size metadata after resizing and missing fixed-head witness
inference when a heterogeneous tail prevented `inferredTypeArgs` from being a
single list.

**Repairs:**

- Resolve each spread source once during argument checking and keep its element
  type separate from cardinality. Count scalars and stable spread segments,
  excluding fixed parameters. Canonical `.size`, grouped queries, `.length`,
  comparisons and range membership use the resulting count.
- Track stable immutable array bindings by symbol identity, including global
  bindings and immutable aliases. Fresh literals and simple fresh-literal
  function results have a known count. Mutable bindings, aliases of mutable or
  resized arrays, fields, casts, lazy storage and more complex producers remain
  undecided. A declared `Array<T, N>` alone is insufficient: existing resizing
  can retain N while the runtime header changes.
- Pack bindings carry known element types. Nominal bounds inspect every known
  member, use integer-family conformances for widths, and accept an empty pack
  vacuously. A known violation is retained beside an unresolved member. Unknown
  cardinality does not pretend to be the number of written arguments; an
  unresolved spread may be empty, so its nonconforming type alone does not
  disprove a universal bound.
- Pack-wide predicates do not request a singular runtime descriptor. Fixed
  arguments still pass their own descriptors, inferred from the already lowered
  arguments when necessary. Indexed and iterated heterogeneous pack elements
  explicitly diagnose unsupported Hash/Equal/Order witness dispatch. Loop
  lowering retains the declared element reference used for this check.
- Builtin array `add`, `insert`, `remove` and `fill` use the existing receiver
  mutability checker. A `fin` array cannot be resized through its binding.

**Individual checks:** I/L/W means interpreter, LLVM and WASM on raw and actual
optimized IR. Compiler diagnostics run in both compilation modes. The three
resizing rows execute on interpreter/LLVM and assert WASM's existing unsupported
`add` diagnostic; they are not counted as WASM executions.

| # | Check | Result / evidence |
|---|---|---|
| 1 | Stable local spread satisfies its size | `2`; I/L/W |
| 2 | Empty Double spread satisfies a universal Hash bound | `0`; I/L/W |
| 3 | Scalars and multiple spreads contribute expanded counts | `6`; I/L/W |
| 4 | Fresh literal function result is evaluated once | Trace `99`, then `3`; I/L/W |
| 5 | Grouped pack size supports range membership | `2`; I/L/W |
| 6 | Legacy `.length` uses expanded cardinality | `2`; I/L/W |
| 7 | Unknown-size array forwarding remains undecided | `2`; I/L/W |
| 8 | Int, Byte and String pack members satisfy Hash | `4`; I/L/W |
| 9 | Fixed prefix is excluded from tail size and bounds | Double head, Hash tail: `2`; I/L/W |
| 10 | A satisfied size disjunct admits non-Hash Double elements | `2`; I/L/W |
| 11 | Mutable resized source does not use its stale type size | `3`; I/L, W diagnostic |
| 12 | Immutable alias of resized source stays undecided | `3`; I/L, W diagnostic |
| 13 | Declared producer size alone does not prove its live count | Declared size 2, live count `3`; I/L, W diagnostic |
| 14 | Empty direct pack satisfies its universal bound | `0`; I/L/W |
| 15 | Fixed-head witness inference survives a heterogeneous tail | `true`, then `2`; I/L/W |
| 16 | Immutable global source retains its size | `2`; I/L/W |
| 17 | Immutable alias of a stable source retains its size | `2`; I/L/W |
| 18 | Short known spread is rejected | Located where diagnostic: `1 vs 2` |
| 19 | Long known spread is rejected | Located where diagnostic: `3 vs 2` |
| 20 | Empty spread contributes zero arguments | Located where diagnostic: `0 vs 0` for `> 0` |
| 21 | A scalar beside a spread increases cardinality | Located where diagnostic: `3 vs 2` |
| 22 | Multiple spreads add their lengths | Located where diagnostic: `4 vs 3` |
| 23 | Known fresh result size is checked | Located where diagnostic: `3 vs 2` |
| 24 | Every scalar member must conform | Double does not implement Hash |
| 25 | Every member of a known nonempty spread must conform | Double does not implement Hash |
| 26 | Empty good segment cannot hide a bad scalar | Double does not implement Hash |
| 27 | Unknown spread cannot hide a known bad scalar | Double does not implement Hash |
| 28 | Shadowed bindings retain independent sizes | Inner size `1 vs 2` rejected |
| 29 | Fixed-head violation is checked beside a spread tail | Double head does not implement Hash |
| 30 | Immutable array resizing is rejected | `add`, `insert`, `remove`, `fill`; located mutability diagnostics |
| 31 | Indexed pack Hash dispatch is explicitly unsupported | Located compiler diagnostic |
| 32 | Iterated pack Hash dispatch is explicitly unsupported | Located compiler diagnostic |
| 33 | Pack Equal dispatch is explicitly unsupported | Located compiler diagnostic |
| 34 | Pack Order dispatch is explicitly unsupported | Located compiler diagnostic |

`PackSpreadConstraintTest` has **34 tests**. `PackSpreadConstraintExecTest`
independently reports **68 native execution/diagnostic cases**: 62 executions
and six WASM resize diagnostics. Together with both interpreter modes, the
positive fixtures have **96 program executions** across available targets.
The focused qualification also runs existing `ArrayTest`,
`ConstGenericArrayTest`, `BindingMutabilityTest`, witness, pack-size and runtime
spread suites: **259 tests, 0 failures, 0 errors, 0 skipped**.

**Full verification:** **2,656 compiler tests, 2,471 passed, 185 failed, 0
errors, 0 skipped**. All **102 new tests** pass. Compared by `(suite, test)`
identity with the preceding 2,554-test inventory, the same 185 pre-existing
failures remain, no previously passing test fails and no tests were removed.
AZLS passes **91/91**, with no skips. The compiler task exits with failure
because those existing failures remain; this is not a clean full-suite gate.

Commands:

The previous test suite, filtered to `PackSpreadConstraint`, `ArrayTest`, `MutabilityTest`, `WitnessTest`, `WitnessExecTest`, `PackSizeConstraint`, `VariadicSpread`.
The full previous test suite.

```text
git diff --check
```

The full-suite comparison and remaining failure identities are recorded in
`ECOSYSTEM_BASELINE_SPREAD_CONSTRAINTS_2026_09_27.json` (removed 2026-12-08 with that suite).

**Remaining:** unknown-cardinality constraint obligations are deferred rather
than proved; complete type-pack expansion, per-element runtime descriptors,
fixed-parameter spread expansion, const-size preservation under mutable
resizing, comprehensive alias/cardinality tracking and WASM resize execution
remain open. Pack/spec specialization conformance still needs symbol-table
evaluation in the earlier expansion stages. This package qualifies stable
function-call predicates, not the complete 022/025/062 acceptance gates.

The previous test suite, filtered to `VariadicSpread`.
The previous test suite, filtered to `VariadicSpread`, `PackSizeConstraint`, `CollectionLiteralSyntaxTest`, `Callable`, `Lambda`.
The previous test suite, filtered to `VariadicSpread`, `FixedSpreadBackend`, `PackSizeConstraint`, `CollectionLiteralSyntaxTest`.
The full previous test suite.

## 2026-10-01 — Loop variables, `.Variant` shorthands, and the standard library they broke

Starts from `ad7b0af` plus the uncommitted 2026-09-27 work above. A fresh full
run reproduces that work's inventory exactly: **2,656 tests, 185 failed**.
Grouped by message, the 185 point to several shared defects. This package
fixes six of them, and the stale fixtures in front of them.

### 1. A `for` loop's variable accepted writes that did nothing

All three backends bind a loop variable afresh on every iteration. Writing it
never changed what the loop visits. The resolver nevertheless declared a
*range* loop's variable mutable, so `i += 2`, `i++` and `i = 0` compiled and
were ignored. (An array or iterator loop's row was already immutable.) Measured:
`for i in 0..6 { …; i += 2 }` visits all seven values on the interpreter, LLVM
and WASM.

The standard library had four loops written as if the write stepped them:

- *`sortBy`* (`std.algorithm`) stepped its merge windows with
  `lo += width * 2` inside `for lo in 0..count`. It merged every overlapping
  window instead. On 14 elements the old code printed `12 12 12 12 …`,
  duplicating some elements and dropping others.
- *`_decimalValue`* (`std.os`) used its loop variable as the accumulator and
  returned it after the loop, out of scope. That is the `undefined value
  'value'` behind the `OsStdlibTest` failures.
- *`Path.normalized`* (`std.filesystem`) ended its body with a leftover
  `index++`.
- *`mergeSort`* (`std.algorithm`, below) did not compile at all.

**Change.** Every loop's own row and `with` index is immutable, range loops
included. `=`, compound assignment, `++` and `--` on one are rejected:

```text
line 5: 'i' is the loop's variable, bound afresh on every iteration - writing it
would not change what the loop visits; step a 'while' loop by hand, or copy it into a 'var'
```

`sortBy` steps a `while` loop. `_decimalValue` keeps a `var value` and loops
over its indices.

### 2. Inclusive ranges one past the end

`..` includes its upper bound. Three `std.algorithm` loops used it as if it
were `..<`:

- `_insertionSortRange` iterated `start + 1..stop`, reading `values[stop]`.
  The `IndexOutOfBoundsException` in `SortStdlibTest` came from this, on
  every input whose last run ends at the array's end.
- `mergeSort` copied `0..mid` into a `mid`-element half and `0..arr.size` into
  the `arr.size - mid` right half.

### 4. A capture list read the next statement as its lambda

`isReceiverLambdaAhead` decides whether `[…]` opens a lambda's capture list
by what follows the `]`. It skipped line breaks, and after a name it took the
first `{` it met, even inside an argument list:

```azora
fin values: Array<Int> = [5, 3]
println(f(values, { x -> 0 - x }))   // [5, 3] read as captures of a receiver lambda
```

That failed with `Expected a capture name in a lambda bracket list, got '5'`
(`ForExpressionTest.itWalksWhateverForWalks`). Now a receiver name must stand on
the same line as the `]`, and a `{` counts only outside parentheses.

### 5. `.Variant` without its type, in two places

- *`when` patterns.* `.Flag(v) -> …` matched, but its binding was never defined
  (`undefined value 'v'`). The resolver and the IR generator bound payloads
  only for `Value.Flag(v)`. Both now read patterns through `SlotPatterns`, where
  `.Flag(v)` means a variant of the scrutinee's type. A `when` *expression*
  rejects `.Flag(v)` with the same message it gives `Value.Flag(v)`, instead of
  comparing against a construction.
- *`return .Variant` in a `T ?! E` function.* The parser wrote every such return
  as a throw, so returning a variant of the *success* type failed the function.
  `return .Nothing` from a `Value ?! ParseError` function ran the caller's
  `catch`. `std.serializer`'s parser returned `.Object(fields)` and so could not
  compile. The parser now marks these throws, and `ReturnedVariants` decides
  them once the program is complete:
  - a variant of the error set fails the function, as ERROR_HANDLING_DIP says;
  - otherwise a variant of the success type is returned;
  - a name both declare, or that no declared set has, is an error.

### 6. Serializer derivation and host bridges

- *Derived serializers named their helpers `std::serialFieldAt`*, a `std` scope
  that no longer reaches `std.serializer`'s declarations. They also imported
  `std.convert`, which does not exist, to call `convert::toString`. The
  `@Derive` metadata in `std/serializer.az` now names the helpers through their
  module (`std.serializer::serialFieldAt`), which a program's own declaration
  of that name cannot capture. Conversion uses the compiler's `toString`.
  `StdlibInjectionTest.serializerFixturesProduceGeneratedCodecMethods` asserted
  the `std.convert` import; it now asserts that it is absent. 20 failing tests
  were stopped here.
- *The interpreter's filesystem and process bridges never matched.* It looked
  up `fsRead`, `fsPathQuery`, `commandParts` and the rest by their local name.
  The library declares them `_fsRead`, … and a bridge keeps its declared name.
  Every interpreted file or process operation failed with `Undefined function`.
  LLVM strips the prefix itself (`substringAfterLast('_')`). The interpreter now
  uses the declared names; `symbolDenotes` is unchanged, so a program's own
  `_println` does not become the intrinsic.
- *Typo:* `Path.withExtension` declared `fin renamed: Bool` for a `String`.

### Smaller repairs

- A library that fails to parse is now reported to a program that selects a
  declaration from it (`import lib.vals::describe`). Before, the program saw
  014's `there is no module 'lib.vals.describe'`.
- Stale fixtures:
  - `Array::fill<T>(n)` was removed from std on 2026-08-17 and is now `.[n]`
    (`SortStdlibTest` ×4, `FilesystemStdlibTest` ×1);
  - `FilesystemStdlibTest.metadataReportsKindAndSize` imports the
    `std.time::Instant` it constructs.

### Decision needed: string index type

`std.string`'s `strCharAt` and `strSlice` take `UInt` indices since `46a372b`
(2026-08-26). Everything around them takes `Int`: `substring` and `charAt` in
`std.core`, `strLength`, `std.decimal`'s callers. So `strSlice` cannot compile,
and the six `DecimalStdlibTest` failures stop there. There are three options:

- revert the two functions to `Int`;
- convert at each call site;
- move string indices and lengths to `UInt` throughout.

The functions are unchanged.

### Not changed, recorded

- `.[n]` builds an array only in a binding. As a return value or an
  argument (`return .[3]` from a function returning `Array<Int>`) it reports
  `cannot tell what '.' belongs to`. Without `import std.container.array`, even
  `var a: Array<Int> = .[1]` reports a misleading
  `cannot infer element type of empty sequence literal`.
- The LLVM and WASM generators still carry `Array::fill` lowering that no
  library declaration reaches.
- `std.convert`: the serializer no longer needs it. CAST_DIP §1 still places
  `Into` and `From` there.

### Evidence

- `LoopVariableTest` (6), new: writes to range rows, array rows and `with`
  indices are rejected; reading, a `var` copy and a stepped `while` run.
- `AlgorithmStdlibTest` (3), new: `mergeSort` on 7 and 13 elements, `sortBy`
  across several passes, and `sortBy` stability. The two `sortBy` tests fail on
  the old `std/algorithm.az` with the old range-loop rule.
- `VariantReturnAndPatternTest` (7), new:
  - success and error variants returned from `if` and `when`;
  - an ambiguous name, and a name no set declares;
  - `.Flag(v)` bindings, in a program and in a library;
  - the `when`-expression rejection.
- Now pass: `SortStdlibTest` (6), `FilesystemStdlibTest` (15),
  `OsStdlibTest` (4), `TimeStdlibTest` (3), `ScopeQualifiedAccessTest` (4),
  `ThirdPartyFormatTest` (2), `CollectionCtorTest` (3), and the
  `StdlibInjectionTest` serializer tests, among others.
- Full compiler run: **2,672 tests, 2,528 passed, 144 failed, 0 skipped**, against
  2,656 / 185 measured on the same starting tree. 41 earlier failures pass, none
  newly fails, and all 16 added tests pass. Three still-failing tests lost their
  serializer errors; their remaining errors are unrelated (`tupleOf`, a
  missing `ArrayList` import).
- AZLS: 91/91.

The previous test suite, filtered to `LoopVariableTest`, `AlgorithmStdlibTest`, `VariantReturnAndPatternTest`, `SortStdlibTest`, `FilesystemStdlibTest`, `OsStdlibTest`.
The full previous test suite.
The full previous test suite.

## 2026-10-01 — String indices are `Int`; a failable `= expr` body is a return

Committed by the user as `0b25a97` on `0.1.0-dev`, which now carries all work.
The decision recorded above was taken: string indices are `Int`, as in
Java, C#, Swift and Go.

- `strCharAt` and `strSlice` take `Int` again. That matches `strLength`,
  `charAt` and `substring`, which they call and which their callers pass
  through. A negative index is out of bounds, like one past the end.
  `strSlice`'s precondition now states the whole range,
  `0 <= start <= end <= length`. `std.decimal` compiles.
- *Found by the new test:* `strCharAt` was written
  `= if … then .IndexOutOfBounds else charAt(…)`. A function's `= expr` body
  became a plain `return expr`, which skipped the parsing that recognizes
  `.Variant` in an `if` or `when` branch. In a function that declares `?!`,
  `= expr` is now read as `return expr`, so its branches fail or return as
  they would after `return` (`parseReturnTail`).

### Evidence

- `StdStringIndexTest` (2), new:
  - a length used as an index;
  - `-1`, `length` and an empty string are out of bounds.
- `VariantReturnAndPatternTest.anExpressionBodyFailsOrReturnsTheSameWay`, new.
- `DecimalStdlibTest` 6/6, previously 0/6. `StringIndexTest` 4/4.
- Full compiler run: **2,675 tests, 2,537 passed, 138 failed, 0 skipped**,
  against 2,672 / 144. The six decimal tests now pass, none newly fails, and
  the three added tests pass. AZLS: 91/91.

## 2026-10-01 — 008 assertion fixtures, `alloc [..]` literals, array `clone`

On `0.1.0-dev`, after the string-index entry above (2,675 / 138).

### 008: the removed `assert cond { "msg" }` form

33 failing tests did not reach what they test. Their programs still wrote the
message form step 004 removed (`Expected 'panic' after assert condition, got
'{'`). 46 assertions in 7 files became `assert cond panic "msg"`, inline ones
included. Every condition and message is kept, and the program around them
is unchanged:

- `TestAssertTraceTest`, `ContractsTest`, `TestMethodTest`, `TestScopeTest`;
- `WebsiteExamplesTest` and `PlaygroundExamplesTest`;
- `LlvmCodegenExecTest`.

`assert_messageMustBeString` keeps its non-`String` message (`panic 42`), which
is what it checks. Passing tests that check the old form is rejected were not
touched. All 33 now reach their own assertions and pass. The website and
playground pages these examples mirror may still show the removed form; they
live in other repositories.

### `alloc [10, 20, 30]` read its literal as one pointee

`var p: Int^ = alloc^ [10, 20, 30]` reported `type 'Int' does not define a
sequence literal factory`. The literal was seeded with the pointee type `Int`,
so 010.C3's factory lookup asked `Int` for a sequence factory.
`alloc .(a, b, c)` already treats its arguments as the run of slots the
pointer points at. A literal under `alloc` is now seeded the same way, as
`Array<pointee>`. Six pointer-arithmetic tests pass: `Tier3MemoryTest` ×4,
`PlaygroundExamplesTest.pointers` and `WebsiteExamplesTest.ch29_pointer_arithmetic`.

### `clone` on an array

A pack is clonable without an import when its fields are, and the compiler
supplies the body. `[1, 2, 3].clone()` reported `no method 'clone' on array`,
with or without `import std.container.array`. `Array`'s `derives Clone` sits on
the library declaration, which a program that never spells `Array` does not
pull in. An array, set, map or tuple is now clonable by what it holds
(`SymbolTable.isClonable`). That is the rule `SymbolCollector.fieldHasCapability`
applies to a pack's fields, and the resolver and the IR generator both use it.

That exposed the backends:

- *LLVM aliased.* Its copy (`__isolated`) passed an array's pointer through,
  so a clone shared its original's slots: `99|99` where `1|99` was meant. It
  now copies the buffer. Each element that is an array or a pack is copied in
  turn, matching the interpreter's deep copy on these programs. (The loop's
  phi learns its back-edge block after the body is emitted, since a nested copy
  opens blocks of its own.)
- *WebAssembly* has no `__isolated` lowering at all, for packs as for arrays.
  The assembler used to refuse a call to nothing. It now reports `WebAssembly
  cannot copy a … for 'clone' yet`.

### Not changed, recorded

- *Copy depth differs between targets.* LLVM copies a pack one level deep, so
  an array field stays shared with the original. The interpreter copies deep.
  OWNERSHIP_BORROWING_DIP promises that both values "own independent state"
  after `clone`. A pack's array field on LLVM does not keep that promise yet.
- *`std.parallelism.channel` is broken.* Its members read `queue`, `mutex` and
  `closed`, but its fields are `_queue`, `_mutex` and `_closed`.
  `WebsiteExamplesTest.ch31_channel` and
  `Tier4ConcurrencyTest.channelWithProducerTask` use an API that no longer
  exists (`channel()`, an unparameterized `Channel`). Both are 049 work.

### Evidence

- `ArrayCloneTest` (2) and `ArrayCloneExecTest` (2), new:
  - independent slots;
  - growth through `add`;
  - nested arrays and packs, on the interpreter and on LLVM, raw and optimized;
  - the WebAssembly diagnostic.
- Now pass:
  - all 33 assertion-form tests;
  - `Tier3MemoryTest`'s two `clone` tests and four pointer tests;
  - `WebsiteExamplesTest.ch29_clone` and `ch29_pointer_arithmetic`;
  - `PlaygroundExamplesTest.pointers`.
- Full compiler run: **2,679 tests, 2,583 passed, 96 failed, 0 skipped**,
  against 2,675 / 138. 42 earlier failures pass, none newly fails, and the four
  added tests pass. AZLS: 91/91.

## 2026-10-03 — Soundness: bounds, type arguments, shared borrows, receivers; std modules test themselves

Starts from `047f38c` on `0.1.0-dev`. A fresh full run measured **2,655 tests,
83 failing**. Every one of the 83 was already failing in the 2026-09-27
inventory, so the user's grouping and tuple-syntax commits regressed nothing.

### 1. A safe index names one of the array's own elements, on every target

- *LLVM read and wrote past the buffer.* `xs[i]` computed an address and
  never looked at the length header. It now compares unsigned against the
  size and calls `__azora_index_fail`, which prints
  `panic: index N out of bounds for size M` and stops.
- *WebAssembly* traps on the same comparison. The check is one folded `block`
  expression, so the array and the index are still evaluated where the source
  has them, and once.
- *The interpreter* surfaced the host's `IndexOutOfBoundsException`. It now
  panics with the same message.
- *LLVM lost a failing program's output.* `abort` does not flush stdio, so a
  program whose output was a pipe or a file lost everything it printed,
  including the panic's own message. Every stop now goes through
  `__azora_abort`, which flushes first.

### 2. `azora run` reports failure and keeps output

- Every failure exited with status 0. Statuses are now 1 for a program with
  errors, 2 for a wrong command line or file, and 101 for a program that ran
  and failed (`ExitStatus`, now in `driver/run_commands.h`).
- Output reaches the terminal as the program writes it (`IrInterpreter.outputSink`).
  It was buffered until the program ended, and lost when it failed.
- A runtime failure prints its message, not the host's stack trace.

### 3. Type arguments are checked

`IrType.Named` identity leaves type arguments out so that storage can stay
erased. Every check that compared types with `==` therefore accepted a
`Box<Int>` as a `Box<String>`. The interpreter printed the int; LLVM ran
`strlen` on it and crashed.

- `isCompatible` now rejects a value whose type arguments disagree with the
  declared ones (`typeArgumentsConflict`). Arguments are invariant. A type
  parameter nothing has bound, the erased `Any`, and a use written without
  arguments agree with anything.
- Spec conformance reads the spec's arguments through the impl:
  `impl List<T> for ArrayList<T>` makes an `ArrayList<Int>` a `List<Int>`, not
  a `List<String>`. `TraitConformance` now records the impl's type parameters
  for this.
- A spec-typed value is accepted where a spec it refines is expected
  (`MutableList<Int>` as `List<Int>`). This was rejected outright before. LLVM
  passes the box through, since type ids are per concrete type.
- Diagnostics name the arguments (`IrType.shown()`), so a mismatch no longer
  reads `expected Box, got Box`.
- Inference unifies structurally. `Box<T>` against `Box<Int>`,
  `MapEntry<K, V>` through each variadic entry, `T?`, tuples and function types
  all bind their parameters. Arguments typed by the call go first, so a literal
  does not decide `T`. `hashMapOf(1 to "a")` and `first(box)` now infer.
- A generic pack's construction infers its arguments from its fields
  (`Box(7)` is a `Box<Int>`) and checks each field against them. Before this,
  generic constructions checked no field at all. `StructField.typeRef` keeps
  the field as written for this.
- A literal whose expected element type is an unbound `T` (erased to `Any`)
  takes its type from its elements. Before, every element was rejected as
  "must have type Any".

### 4. Nothing changes through a shared borrow

Through a `p: T&` parameter, every write compiled: field assignment, compound
assignment, `p.data[0] = …`, and a call to a `!.` member. Through `self&` only a
direct field assignment was refused. A `fin` binding could call a `!.` member.
Method symbols recorded no borrow modes, so method arguments went unchecked
too.

- `VariableSymbol.sharedBorrow` marks `p&` parameters and `&.` receivers.
  `checkValueMutable` refuses a write through any path rooted in one, naming
  the fix. A write behind a pointer is exempt: it changes the pointee, which
  the pointer's own type governs.
- Calling a member that changes its receiver needs a receiver that may change,
  whether the member is concrete or dispatched through a spec. Method arguments
  get the borrow checks function arguments get.
- `sharedBorrowedNamesOf` counted a `T!`-typed parameter as shared. Fixed with
  `isSharedBorrow`.
- *Conformance checks receivers.* An `!.` member cannot implement a `&.`
  requirement: a caller holding the value as the spec through a shared borrow
  would see it change. A member of the type cannot implement a member of a
  value, nor the reverse. A receiver-free member of a spec impl is no longer
  callable on a value.
- *std broke these rules.* `MutableList`, `MutableSet`, `MutableMap` and
  `MutableSortedMap` declared their mutators `&.`, against their own
  documentation. `HashMap`'s `put`, `putAll`, `remove`, `_putValue` and
  `_ensureInsertCapacity` mutated through `&.`. So did `Random.nextInt`,
  `nextRange` and `nextBool`. All now take `!.`.

### 5. Subscripts are declared, on specs too

- `List`, `MutableList`, `Map` and `MutableMap` declare `oper[]` / `oper[]=`.
  `xs[i]` on a spec-typed value dispatches the spec's own `index` member. LLVM's
  convention of calling a member that happened to be named `get` is gone. It
  also returned an erased word the call site never converted, so
  `t += xs[i]` on a `List<Int>&` did not assemble.
- `m[k] = v` on a `MutableMap` was refused ("not an array"). It now works on
  every target. A `Map<Int, String>` read printed `<value>` on LLVM. It now
  prints the string.
- Any pack could be indexed with any key and was typed `Any`. Now a type with
  no subscript cannot be indexed, and a subscript's operands are checked
  against the operator's parameters.
- A map's `oper[]` returned `get`'s `V?` as a `V`. It now panics on a missing
  key; `get` remains the way to ask.

### 6. Expected types build values

- `return .()` and `return .[n]` never compiled, and neither did
  `Array<Int>()` or `fin x: Array<Int> = .()`. The owner of an inferred
  construction was read only off a `Named` type, and `Array(…)` dropped its
  type arguments. The whole expected type is now recorded
  (`SymbolTable.inferredConstructionCall`), and the resolver and IR read the
  same record.
- `fin s: V = .Text("x")` bound `V.Text` and left `("x")` behind as a
  statement of its own (`parseInitializer`). The parser now reads only
  `.(args)` there.
- A conditional whose branches are all literals takes the type it lands in.
  For example, a `when` of `1.0`/`2.0` can fill a `Double` field. This is what
  `std.quantum` needed.

### 7. Diagnostics

- *Decorators are validated against declarations.* `AstValidator` kept a fixed
  list of decorator names. It now takes the libraries' declared decorators. One
  from a module the program did not import names the import. A misspelling
  gets a suggestion, from a new edit-distance helper (`diagnostics/suggestions.cpp`).
- *Scope members are named with their scope.* An undefined bare name now reads
  `'five' is part of scope 'Const', use 'Const::five' instead`. A program's own
  scope member wins over a library provider.
- *Keywords used as names.* "got the keyword 'scope', which cannot be used as a
  name" replaces `got 'scope' (SCOPE)`.
- *Keyword-named free functions are rejected.* They could be declared and
  never called: `take(3)` is the ownership operator and returned `3`, and
  `alloc(1)` printed a pointer. `std.functional`'s `take` is now `takeFirst`.
- *Constructing a spec* says it is a spec and names its implementations,
  instead of "undefined function 'List' … add an import".
- *`arr[Int]`* gets its removed-syntax message again; the type-macro message
  had shadowed it.

### 8. Array members without an import

`[1].isEmpty`, `.isNotEmpty` and `unsafe xs.data` needed
`import std.container.array`, although a literal builds an `Array` without
one. `std.container.array` is now `exposed`, as `std.container.tuple` already
is, and a sequence literal references `Array` as a string literal references
`String`.

### 9. std modules test themselves

`StdlibSelfTest` compiles each of the 49 std modules on its own and runs its
`test` blocks, as `azora test std` does. A program reaches only the
declarations it names, so the rest of a module was never compiled. At the
start, only 3 tests passed and 25 modules did not compile.

Repaired:

- *Missing imports.* `Clone` was missing in `list`, `map`, `set` and
  `memory/*`; `Clone`/`Copy` in `traits.core` (a mutual import);
  `Serializable` in `reactive`.
- *`Double`s that were `Float`s.* The default real literal is `Float`
  (`Literals.DEFAULT_FLOAT`), so `ml` and `serializer` now state `Double`.
- *The serializer could not decode any object with two fields.* A `,` between
  fields returned `InvalidSyntax`; a refactor had inverted
  `if separator != ','`.
- *Capture lists.* Lambdas in `reactive`, `async` and `generators` reached
  outer locals without the capture lists LAMBDA_CONTEXT_CAPTURE_DIP requires.
- *`async`* functions dropped their obsolete "unused type tag" parameters.
- *`time`'s tests* annotated a `Duration` as a `MonotonicInstant`.
- *`gpu`* relied on overloading, which the language does not have. The bridge
  functions are renamed; `compile` takes a default `options` argument.
- *Reflection on library types.* A type's free-standing `oper[]` registered its
  reflection site under the type's own name. That hid the type's decorators,
  so `reflect<LinkedHashSet>.hasAnnot<Serializable>` was false. An operator's
  site is now `Type.index`.
- *An exposed module compiled on its own* had its always-injected blocks
  injected a second time (`StdlibInjector.alwaysInjectedFor`).

Still failing: `ai`, `allocator`, `container/tuple`, `parallelism/channel`,
`parallelism/sync`, `primitive`, `string` (see below).

### 10. Stale fixtures (008)

Each fixture keeps the invariant it tested and adopts the current form:

- `tupleOf` is still pending the tuple work below.
- `![…]` became a `Set<T>` context, and `Array::fill` became a literal.
- `impl oper… for` became `oper[] T&.(…)`, in `Tier1PolishTest` and the
  serializer-deriver fixture. That fixture also used `[].fill` and `panic { … }`.
- Collection annotations gained their imports (`TypeRefTest`, `Tier1PolishTest`).
- `(Int, String)` is now asserted to be the tuple type, not a removed spelling.
- `using` is no longer asserted to be reserved: it opens a receiver context.
- `scope` is now asserted to be a keyword that opens a namespace.
- Scope members are reached qualified (`std::abs`).
- `TraitsTest`'s impl members gained their `&.` receivers.
- The README's bracketed receivers became `func &.greet()`, and
  `ReadmeSnippetTest`'s context keys follow the README's current snippets.
- `@experiemntal` became `@Experiemntal`, since decorators are capitalised.
- `SymbolTest` reads `println(` in IR.

### Not changed, recorded

- **Decision needed: integer overflow.** `Int` is 32-bit (BASE_SYNTAX §2). The
  interpreter computes in 64 bits (`2147483647 + 1` is `2147483648`), while LLVM
  wraps `i32`. An out-of-range literal is accepted (`fin b: Int = 2147483648`).
  Options are to wrap, to trap, or to trap in debug and wrap in release.
- Inside a generic body `T` checks as `Any`, so returning a `T?` as `T` is
  accepted.
- LLVM still lowers `defer` and `yield` to comments. Several other paths
  (member, method, index, binary on some types) emit a default value, and
  WebAssembly emits `0` for variant literals. Each should be an explicit
  unsupported-target error until it is lowered.
- Two `[done.!]` exclusive captures of one binding are accepted
  (`std.concurrency.async.race`).
- `concurrency::cancel` has an empty body.
- Channels have two designs: the compiler's `channel()` builtin, which only
  the interpreter implements, and a `std.parallelism.channel` pack that does
  not compile. `std.parallelism.sync` names `Mutex` and `Atomic`, which do
  not exist. These belong to 048/049.
- GTC §6.3's identity of `(A, B)` with `Tuple<A, B>` is not implemented.
  `Tuple<…>` is still a monomorphised std pack, so `std/container/tuple.az`'s
  own tests and the `tupleOf` fixtures fail. *(Done in the follow-up entry.)*
- `primitive` and `string` cannot be compiled from their own source: the
  program's declarations take module identities that the compiler's
  primitive names do not match.
- An index write through a read-only `T*` is not refused.

### Evidence

- New tests:
  - `IndexBoundsTest` (4) and `IndexBoundsExecTest` (4);
  - `SharedBorrowWriteTest` (9) and `GenericSoundnessTest` (8);
  - `ExpectedTypeConstructionTest` (5);
  - `SpecSubscriptTest` (4) and `SpecSubscriptExecTest` (2);
  - `SuggestionsTest` (6);
  - `StdlibSelfTest` (one case per std module);
  - two more `StabilityDecoratorTest` cases and one more `ModulesTest` case.
- Full compiler run before the last three test files: **2,731 tests,
  62 failing**. 28 of the 83 starting failures pass, nothing that passed
  fails, and the 7 failures outside the starting set are `StdlibSelfTest`
  modules that still do not compile. The last three files, 19 tests, pass on
  their own. AZLS: 91/91.

The full previous test suite.
The full previous test suite.
The previous test suite, filtered to `StdlibSelfTest`.

## 2026-10-03 (continued) — Tuples are structural, errors reach WebAssembly, collections walk, programs carry only the library they reach

Continues the entry above. Full run before: 2,731 tests, 62 failing. Last full
run: **2,758 tests, 15 failing**; the three fixed after it pass on their own.

### 1. A tuple is its shape (GTC §6.3/§6.4)

- `(A, B)` and `Tuple<A, B>` are one type. `Tuple` is a `bridge pack` with
  no fields; `Tuple<A, B>` resolves to `IrType.Tuple`, and fewer than two
  elements is an error naming the rule.
- `impl … for Tuple<...T>` is held back and specialised per shape a program
  uses a member on (`VariadicMonomorphizer.specializeTuples`); `self` in a
  specialisation is the structural tuple.
- Display is the same on every backend: strings and primitives natively, enum
  values as their qualified case, aggregates rendered in IR (`__render_*`).
- `for (a, b) in pairs` destructures, nested too; `for [a, b]` names the new
  spelling.

### 2. Failures reach the fallback on every backend

- *WebAssembly had no error transport.* `throw` was `unreachable` and
  `expr catch fallback` evaluated only `expr`. Now a raised error sets a
  pending flag and an erased error slot (a flag, so no value can read as "no
  error"), every call to a failable function checks the flag, and a handler or
  `catch` expression is a block the failure branches out of. A failing literal
  factory now reaches its `catch` like a call does.
- *LLVM never bound the caught error.* `try { … } catch { e -> … }` referenced
  an undefined `@e`. The handler now binds it before clearing the slot. (`e`
  is typed `Any`, so natively it prints `<value>`; see the open items.)
- `std.result` was removed with this error model; `ResultUnwrapOrTest` became
  `FailableFallbackExecTest`, which runs `catch` on all three backends.

### 3. A program carries only the library it reaches

Mentioning a library type brought every member of it into IR, so every
program carried `Int_rank`, `Compare_isLess` and the like, and every backend
lowered them. A library function a target could not lower spoiled programs
that never called it.

- `IrFunction.isLibrary` marks injected functions and members of library
  impls. `IrOptimizer.shakeLibrary` removes the unreached ones in every build;
  the program's own code stays as written until release shaking.
- Reachability now follows the references IR leaves implicit: a member asked
  for by name (`x.m`, `x.m()`, `x[i]`, `x[i] = v`, an operator on a pack,
  `purge`) is paired with every type that can be the receiver, including types
  only known at run time.
- *Release builds deleted functions reached through an enum interpolated in a
  template* (`EnumToString` was skipped). The reference walk is now exhaustive
  over `IrExpr`, so a new expression kind cannot silently hide calls.
- LLVM declares an extern only when the module references it, so a bridge the
  compiler lowers itself (`println` → `puts`) no longer declares `@println`.

### 4. `for x in xs` over the standard collections

`List` and `Set` became packs behind specs, and `for` walked only ranges,
arrays and iterators, so neither could be looped over. `std` itself counted
`for i in 0..<xs.size`.

- `spec Indexed<T>` in `std.traits.core` (a `size` and a `get(index)`);
  `List` and `Set` refine it. A collection that is `Indexed` is walked by
  position: `size` is re-read before every row, so removing elements ends the
  walk rather than reading past it, and nested walks share no cursor.
- The protocol is a spec, not member names: a `Map<Int, V>` has the same
  spellings and is not walked.
- *`continue:outer` inside an inner loop repeated the outer row forever* when
  the outer loop kept an index (`rewriteContinuesForIndex` did not look inside
  nested loops). Fixed.
- *A label on `for x in array` named nothing.* `IrStmt.ForEach` had no label:
  WebAssembly threw and took the whole compilation down, LLVM left the wrong
  loop, and the interpreter's `break:outer` stopped only the inner loop. The
  label is now carried and honoured by all three, and IR prints loop labels.
- LLVM emitted a comment instead of a loop for a `for … in` it could not walk;
  it now says it cannot, as WebAssembly does.

### 5. Smaller fixes

- `scope vha` mangles to `__vha_sin`, the name of WebAssembly's own helper, so
  the module defined it twice. The runtime's routines are now `rt.…`: a `.`
  cannot appear in an Azora name.
- An undefined bare name that a scope of an *imported* module declares now
  reads `'area' is part of scope 'shapes', use 'shapes::area' instead`
  (`StdlibInjector.importedScopeMembers`, replacing an unused lookup that
  mapped the other way).
- `requires [A, B]` (the old spelling) says `write 'requires (A, B)'`.
- The filtered IR printer could not select a `fin` or `let` global.

### 6. Stale fixtures

Each keeps its subject and states the rule as it now stands: `std.result` →
failables; `import std.math::abs` is the item-import form and `std.*` the slip;
the collections live in `std.container.{list,map,set}` and need their imports;
`std.core` predefines `Target` (was `BridgeTarget`) and `@Derive`, and no
longer `HasDeco`/`DecoMetadata`; `std` is no longer a scope, so reflection and
`println` are bare; `requires (A, B)`; a library fixture replaces the
serializer's now-private one; the scalar LLVM golden gained checked
allocation, the 64-bit range step check and the flushing abort, and was
verified by running it; IR comparisons print only the file's own items.

### Open

- **Decision needed: anonymous `Var<A, B, C>`.** `CollectionCtorTest` uses it,
  `IrType.Variant` and `IrType.resolve` remnants exist, but no DIP describes it
  and the front end rejects it (failing since the 2026-09-10 baseline). Tagged
  unions are `variant enum`. Implement it or retire the test.
- The caught error in `catch { e -> … }` is typed `Any`. A typed binding (the
  error set) needs errors to travel as values of that set rather than as case
  names.
- `RoboticsEngineTest` reads `azora-engine/proposals/robotics.az`, which uses
  the pre-rename `realm` keyword; the fixture moved to the engine repository
  and needs migrating there.
- Still failing: `ai`, `allocator`, `primitive`, `string`, `parallelism/channel`
  and `parallelism/sync` self-tests; `AiMlStdlibTest`; the channel examples
  (048/049); `SerializationDeriverTest`'s primitive-codec fixture (rewrite
  against the real `std.serializer`).

### Evidence

- New tests: `FailableFallbackExecTest` (3), `IndexedWalkExecTest` (4),
  `LabelledArrayLoopExecTest` (3), one more `OwnershipTest` case, and the
  `StdlibInjectionTest`/`ScopeQualifiedAccessTest` migrations above.

The full previous test suite.

## 2026-11-06 — Builtins never replace a program's own functions; a returned construction owns its locals

Baseline (state of 2026-10-07, before any change): **2,871 tests, 6 failures**
(`FoundationAbiExecTest` ×2, `GpuStdlibTest`, `LiteralFactoryExecTest` WebAssembly
clone, `SemanticFactsTest` ×2). The offline build first failed: the build tool had
evicted its dependency cache after 30 idle days, so the baseline ran online.

### 1. A compiler builtin is matched by declaration, not by name alone

Every layer recognised builtins by spelling, so a program function named like
one was replaced, dropped or defined twice:

- *Interpreter:* `func contains(xs: Array<Int>, x: Int)` was intercepted as the
  string builtin and crashed casting the array to `String`. The same held for
  `isDigit`, `trim`, `split`, `toString` and the rest.
- *LLVM and WebAssembly:* a program's `isDigit` was emitted, then the runtime's
  `isDigit` under the same symbol (`invalid redefinition of function`,
  duplicate `$isDigit`).
- *IR generation and both native backends* dropped any function named exactly
  `toString` (meant for a library placeholder), so `@toString` was undefined.
- *Type checker:* `toString(x)` was typed `String` before the program's own
  `toString` was looked up.
- *Type checker and IR:* any function named `println`/`print` had its arguments
  rendered to text first, so `println(n: Int)` received a `String`.

Now a builtin stands in only for a `bridge` or a library declaration
(`IrFunction.isLibrary`; `FunctionSymbol.isBridge` for the print bridges).
`BuiltinNameShadowExecTest` (5) runs the program on the interpreter in debug and
release, LLVM optimized and not, and WebAssembly.

Found, not fixed: a program that defines `isDigit` *and* calls a library
function that uses std's `isDigit` bridge (`std.char::charIsDigit`) fails with
`line 485: Function 'isDigit' already defined`. Library bridges keep their
foreign name in the program's flat namespace (`StdlibInjector.isCompilerKnown`),
so they need an Azora identity separate from their link symbol
(`IrTopLevel.Extern` gains a `symbol`). The message also names no file.

### 2. `return Pack(local)` moves the local into the result

Automatic scope cleanup (2026-10-05) kept every owned local registered even
when a `return` stored it in a constructed value: the checker does not ask for
`take` on arrays, so `std.gpu.rowMajor`'s `return GpuLayout(shape, strides, …)`
freed `strides` as the function left and the caller read an empty array
(`GpuStdlibTest`, failing since that change). `OwnershipCleanup` now moves an
owned local that a returned construction stores in an owning field, nested
constructions included; a local named twice, or a returned expression the
pass cannot see into, keeps its cleanup. Two cases in
`FoundationArgumentOwnershipExecTest` run under ASan/UBSan.

Still open (F09): the same store outside a `return`
(`fin h = Holder(xs)` keeps `xs` registered), which the ownership DIP says must
be written `take xs`; the checker exempts arrays (`conformanceName`) and needs
the construction-position rule.

### Evidence

The full previous test suite.

Compiler: **2,878 tests, 5 failures**, all present in the baseline:
`FoundationAbiExecTest` ×2 (Homebrew clang ASan probe timeout),
`LiteralFactoryExecTest.factoryLiteralsRunOnWasm` (no deep clone on
WebAssembly), `SemanticFactsTest` ×2. AZLS: **91 tests, 0 failures**. CLI
distribution built.


## 2026-11-06 (continued) — A1: the suite has no failures

Roadmap step A1 ([ecosystem roadmap](ECOSYSTEM_ROADMAP_2026_11.md)). Each of the
five failures above was classified and repaired at its cause.

- **`FoundationAbiExecTest` ×2: environment.** The probes took the first `clang`
  on `PATH`, a Homebrew clang 21.1.4 whose AddressSanitizer runtime hangs before
  `main` on this macOS (a one-line C program built with `-fsanitize=address`
  never starts; Apple clang's runs). `SanitizerClang` now picks `AZORA_CLANG`
  when set (the Engine build's variable), then the platform `/usr/bin/clang`,
  then `PATH`; both sanitizer suites use it. The probes still compile and link
  every program with `-fsanitize=address,undefined`.
- **`LiteralFactoryExecTest.factoryLiteralsRunOnWasm`: defect.** WebAssembly's
  `__isolated` read the pack-layout cache directly; layouts are computed lazily,
  so a pack copied before any of its fields was read (`Holder(items[0])` in a
  literal factory) was reported as uncopyable. It now asks `layoutOf`. Copying a
  pack whose owning fields are packs, arrays, functions or pointers is still an
  explicit "cannot recursively copy … yet" diagnostic on WebAssembly.
- **`SemanticFactsTest.semanticFailureRetainsOnlySuccessfulTypesAndBindings`:
  stale fixture.** It wrote `fin value = 41; println(value); missing()` on one
  line. Azora ends a statement at the end of its line and no DIP defines `;` as a
  separator, so the parser stopped at the first `;` and the test exercised a
  parse failure, not the semantic failure it names. The statements are now on
  separate lines; every assertion is unchanged, and the snapshot is `PARTIAL`
  with `value`'s type and definition retained.
- **`SemanticFactsTest.importedCallDefinitionPointsAtItsActualModule`: defect.**
  Compile-time evaluation folded `plus(2, 3)` to `5` before type resolution, so
  tooling had no occurrence for the call and hover/definition returned nothing.
  Evaluation now records each replacement with the call it replaced
  (`SemanticFactRecorder.folded`, for evaluated calls and inline expansion), and
  resolution records the written call with its callee and resolved type when it
  resolves the replacement. Generated code is unchanged.

Evidence (native tools required, so nothing is skipped for a missing tool):

The full previous test suite with the native backends required.

Compiler: **2,878 tests, 0 failures, 0 skipped**. AZLS: **91 tests, 0 failures**.
CLI distribution built. A1 is closed.

## 2026-11-06 (continued) — A2: ownership across the World, templates, clones and constructions

Roadmap step A2. The gate was `owned-ecs` passing and the Engine probes and
Studio's scripted drag running clean under ASan/UBSan.

### 1. A dropped `World` destroys its components (Engine)

`owned-ecs` failed its last check, "world scope cleanup must destroy registered
owned components", since early October. Recursive field destruction already
worked for typed fields on every backend (a probe of nested packs and
`Array<Pack>` fields destroys each value once); what failed was
`World.storages: Array<Any>`. An array owns its elements only when its header
carries a drop callback, registered where the element type is known, and an
`Any` slot may hold a plain value as raw bits, so an `Array<Any>` cannot free
its elements. The world's storages are all storages, so the field is now
`Array<Storage<Any>>` (`azora-ecs/src/ecs.az`): a dropped world frees each
storage through the concrete drop its own call site registered, and
`registerStorageNamed` replacing a storage now destroys the old one, as its
comment already claimed. `World.resources` is still `Array<Any>`: resources of
owned types are not destroyed with their world on LLVM (open).

### 2. A template builds a string of its own

`"${text}"` with one `String` part was lowered to `text` itself. Inside Azora
that is invisible, but a `bridge` result can point into foreign memory: Studio's
asset listing read freed text after closing its buffer, and worked around it by
padding and slicing (`ownedText`). The single-part template now copies through a
new runtime helper, `__azora_str_copy` (Azora allocator, like
`__azora_str_concat`). `FoundationAbiExecTest.aTemplateOfOneForeignStringOwnsItsText`
links a C buffer that is freed after the template; the CLI built before this
change reports a heap-use-after-free on the same program. What a `bridge`
`String` result means in general is decision D-5 in the roadmap.

### 3. Storing an owned array, set or map local requires `take`

`Holder(xs)` with an owned `xs: Array<Int>` type-checked, and both the field and
the local freed the array (a native crash at scope exit). The checker asked this
of packs (`checkByValueTransfer`) but exempted arrays. A construction argument
naming a local that owns a new array, set or map (bound to a literal, a
construction, `.[n]`, `take x`, `x.clone()` or a non-borrowing call) is now
rejected with "transfer ownership with 'take xs', or create an independent
value with 'xs.clone()'", in a `return` too, as the DIP's own
`return App(database: take database)` writes it. Bindings that only read a
place are not reported. Migrated to the rule: `std.gpu` `rowMajor` and
`columnMajor` (`take strides`) and the robotics fixture in `RoboticsEngineTest`
(`take` on six locals none of which is read again). New:
`AggregateStoreOwnershipTest` (6). The cleanup pass's move of a returned
construction's locals stays as a backstop.

### 4. A derived `clone` copies the arrays a pack owns

Studio crashed on exit under ASan once the world destroyed its icon atlas:
`studio.icons` was `atlas.clone()`, and LLVM's pack copy duplicated nested packs
only, so both values shared the `names: Array<String>` buffer and both freed it.
`isolatedCopy` now duplicates every owned array, closure and pack field, and
keeps a field that was moved out (null) null. New exec tests in
`FoundationArgumentOwnershipExecTest` (sanitized, debug and release).

### 5. Engine probe and templates

- `dock-layout` printed its layouts and then its pass line, so
  `qualify-native.sh foundation` (which compares the whole output) failed on it
  since it was added. The probe now asserts both layouts instead of printing
  them; the expected text is the layout the probe's own comments describe.
- Four templates do not build, none because of this work: `game-racing` and
  `game-sidescroller-3d` use `scope "frame" { … }`, which the parser rejects and
  no DIP documents; `game-ecs` passes a `World` by value (the existing pack
  rule); `ui-compose` uses the removed `[receivers; captures]` lambda form.

### Still open from A2

- Decision D-6: by-value parameters of non-`Copy` types are borrows in the
  compiler but transfers in the DIP, so a callee that keeps one shares the
  caller's value.
- `World.resources` (above).

### Evidence

The full previous test suite with the native backends required.

```sh
azora-engine/tests/qualify-native.sh headless && azora-engine/tests/qualify-native.sh foundation
```

- Compiler: **2,886 tests, 0 failures, 0 skipped** (native tools required). AZLS:
  **91 tests, 0 failures**. CLI distribution built.
- Engine: `headless-ecs`, `owned-ecs`, `scheduled-ecs`, `constructor-ui`,
  `scene-io` and `dock-layout` pass, and each relinked with Apple clang
  `-fsanitize=address,undefined` reports nothing.
- Studio and the launcher build. Studio under ASan/UBSan: 104 frames, a
  screenshot and shutdown, then a 30-step scripted drag of the move gizmo
  (Ground to X = 2.217) and shutdown, with no reports.

## 2026-11-06 (continued) — D-6: by-value parameters transfer ownership, as the DIP says

Decision D-6 (user, 2026-11-06): follow OWNERSHIP_BORROWING_DIP §8/§10/§11.
Passing a non-`Copy` value by value gives it away; the callee owns it and
destroys it unless it moves it on; a function that only reads declares `T&`.

### Checker

- `checkByValueTransfer` covers a binding, a field (`h.res`) or an element
  (`xs[i]`) that owns the value - not only a bare name - and arrays, sets and
  maps (always non-`Copy`) as well as packs. Temporaries are never reported.
  Fixes offered: `take`, `.clone()` when the type can, `T&` on the parameter.
- Applied to free calls (before), method calls (their by-value parameters had
  no check at all), constructions, the storing members `add`/`insert` on
  arrays, `add` on sets, `put` on maps, and assignments into an owning field
  (`h.items = xs`), an element (`list[0] = r`) or an owning local (`ys = zs`).
  Re-pointing a borrow binding (`var x: T& = …`) moves nothing and is not
  reported.
- `Copy` derivation: a pack that writes a `dtor`, or holds an exclusive borrow
  (`T!`), is no longer `Copy` (§8, §12, §21). `Res` with a destructor had been
  passed by value freely.
- Type-argument witness inference reads through `take x` / `x.&`
  (`_linkedHashMapOf(take entries)` had lost `K`).

### Lowering

- A by-value parameter whose type the checker transfers (an array; a non-`Copy`
  pack once the capability lattice is in scope) is an owner of its callee:
  destroyed at every exit unless moved on, as locals are. Its call site no
  longer frees a temporary passed to it.
- Erased-generic and variadic parameters keep the call-site convention: an
  erased body copies `T` bit for bit, and a variadic's packed array holds a
  spread's elements, so neither may be destroyed by the callee yet.
- Compiler-generated functions declare the borrows they make: the array
  renderer (`println(xs)` emptied `xs` once its helper owned the array), trace
  helpers' captures, and constructor factories, which now forward each argument
  in the mode the ctor declared (`anchor: Anchor!`, `modifier: Modifier&`; the
  Engine's `constructor-ui` crashed when the factory destroyed the anchor).
- `print`/`println` borrow (`value: Any&`): printing a non-`Copy` pack had been
  rejected outright.

### Migration (no behaviour change intended)

- std: 47 read-only array parameters in `functional`, `math`, `ml`, `gpu`,
  `algorithm`, `search`, `sort`, `random`, `io.convert`, `quantum` and three
  `security` bridges became `&`; `_insertionSortRange`/`_mergeRange` write in
  place, so `!`; the list/set/map literal factories, `std.ml`'s tensor and
  dataset constructors and `std.gpu`'s layouts `take` what they keep; three
  `algorithm`/`functional` stores `take` their fresh locals; `fromChars` and
  `charsToString` borrow.
- Engine: `azora-app` `addStartupSystem`/`addUpdateSystem` `take` the system;
  the Tetris template borrows its masks and colours; the 2D sidescroller's
  platform helpers write their arrays in place (`!`).
- Studio needed no change.
- Fixtures: `BuiltinNameShadowExecTest` (`contains` borrows),
  `FoundationArgumentOwnershipExecTest` (`take shape`).

### Tests

`ByValueTransferTest` (8), and in `FoundationArgumentOwnershipExecTest`
(interpreter and LLVM under ASan/UBSan, debug and release)
`aByValueParameterOwnsWhatItIsGiven` - a destructor count of `1 1 1 6 3 2 2 4`:
the callee destroys what it consumed, a moved-on value survives, a temporary
is destroyed, a returned parameter is the caller's - and
`aParameterStoredWithTakeOutlivesTheCall`.

### Open

- D-7: a binding from a place (`var b = a`) is a non-owning alias.
- Erased-generic and variadic parameters (above); `World.resources`.

### Evidence

- the full previous test suite with the native backends required:
  compiler **2,896 tests, 0 failures, 0 skipped**; AZLS **91, 0 failures**; CLI built.
- std: every module checks, `azora test std` 16 passed. Engine: every probe and
  buildable template checks; `qualify-native.sh headless` and `foundation` pass
  (6/6) and each probe relinked with `-fsanitize=address,undefined` reports
  nothing. Studio and the launcher build; Studio under ASan/UBSan runs a 30-step
  scripted gizmo drag and shuts down with no reports.

## 2026-11-06 — Bracket literals call variadic constructors; no `literal` keyword

User decision: the `literal` keyword and declaration (added 2026-09-19 under
010.C3.4, never requested) are removed. A `[…]` calls its target type's
variadic constructor, the one `Type(a, b, c)` already calls; GTC_DIP §5.7 is
rewritten to match.

### Language

- `impl T { ctor .(...elements: E) { … } }` is what `[a, b]` calls where a `T`
  is expected; `ctor .(...entries: (K, V))` is what `[k: v]` calls. A type
  declares at most one such constructor; a constructor with fixed parameters
  before its variadic one, a conformance's ctor, `ctor*`, scope receivers or
  ctor type parameters do not make a literal target.
- A spec declares `ctor .(...elements: T): Self { … }` in its body, with an
  Azora body (no `bridge`: the user's correction). It runs only for a literal;
  `List<Int>(1, 2)` is still rejected with a pointer to `ArrayList`.
- Constructors may declare `where` clauses and `?! E` (user choice), so a
  literal keeps its target's constraints and failures.
- std: `ArrayList` already had its constructor; `LinkedHashSet`, `HashSet`,
  `TreeSet`, `HashMap`, `LinkedHashMap` and `TreeMap` gained theirs; the
  `List`, `MutableList`, `Set`, `MutableSet`, `Map` and `MutableMap` specs
  declare theirs. AZLS no longer
  highlights `literal`.

### Lowering

- A bounded pack's constructor with arguments gets its descriptors: the call
  site builds the value with them and the factory runs the ctor on it (022.1's
  open item).
- A variadic parameter's array belongs to the call. The IR now records which
  parameter is variadic (`IrFunction.variadicParam`) instead of finding it by a
  name that canonicalization had changed, so std functions, constructor
  factories and the bracket constructor agree. The default map literal had
  freed its entries twice on LLVM and WebAssembly.
- A tuple written at a call is built at the layout of the parameter it fills:
  a generic callee reads erased `(K, V)` components (`LinkedHashMap<Int, Int>((1, 10))`
  and `second((1, 10))` read `0`). Tuples held in variables or arrays remain
  under A3.

### Tests

`LiteralFactoryTest` (22, migrated to constructors, with new cases for a
missing, duplicate or wrongly shaped constructor), `FactoryDependencyTest`,
`LiteralFactoryExecTest`, and `VariadicPackExecTest` (3; interpreter, LLVM
debug and optimized, WebAssembly).

### Evidence

- the full previous test suite with the native backends required:
  compiler **2,898 tests, 0 failures, 0 skipped**; AZLS **91, 0 failures**; CLI built.
  (The run before the variadic-pack fix failed 12 LLVM/WebAssembly tests, all
  the default map literal.)
- std: all 49 modules check, `azora test std` 16 passed. Engine: every probe
  and buildable template checks; `qualify-native.sh headless` and `foundation`
  pass (6/6) and each probe relinked with `-fsanitize=address,undefined` reports
  nothing. Studio under ASan/UBSan runs the 30-step scripted gizmo drag and
  exits with no reports; Studio and the launcher rebuild without sanitizers.

## 2026-11-07 — A3: no known miscompiles

Roadmap step A3. Each item was reproduced on the interpreter, LLVM and
WebAssembly before it was changed, and each fix has a regression test that runs
the program on all three (LLVM debug and optimized).

### 1. One tuple layout for concrete and erased code

`func<K, V> second(p: (K, V)): V = p.1` with `fin q = (2, 20)` printed `0` on
LLVM and WebAssembly: `Int` is 32-bit, so `(Int, Int)` put its components at 0
and 4 where an erased `(Any, Any)` reads 0 and 8. Only a tuple written at the
call had been built at the callee's layout (`tupleAtSlot`). A tuple's components
now sit in erased eight-byte slots holding the bits an `Any` holds for them
(`tupleOffsets`, `erasedBits`/`fromErasedBits` in `LlvmCodegen`; `erase`/`unerase`
in `WasmCodegen`), so `(Int, Int)` and `(K, V)` are one layout wherever the
tuple is kept: a variable, an array, a generic function's result. A component
wider than a slot (`Cent`, `Quad`) takes its own width. `tupleAtSlot` remains
for a literal's own width (`1` filling a `Long` component).

### 2. A nullable whose value can be zero carries a presence flag

On LLVM a nullable was its value's bits in a pointer, and on WebAssembly the
value itself, so `0`, `false` and `0.0` were null: `LinkedHashMap<String, Int>`
answered `null` for a key holding `0`, and a concrete `Int? = 0`, `Bool? = false`
or `Double? = 0.0` printed `null` and compared equal to it. Now a `T?` whose
`T` is a reference (string, pack, array, tuple, closure, enum, pointer) keeps
address 0 as null; every other `T?` (a number, `Bool`, `Char`, an erased `V?`)
is a pair - `{ bits, i1 present }` on LLVM, a `v128` with the bits in lane 0
and the flag in lane 1 on WebAssembly - whose bits are those an erased slot
holds, so a concrete `Int?` and an erased `V?` share one form. Wrapping,
unwrapping a narrowed value, crossing between the flagged and address forms
(an erased `V?` returned as a `String?`), `== null`, `==` between nullables,
`??`, printing and templates read the flag.

Fixed on the way, each needed for a correct `Int?`:
- `if b then v else null` was typed by its then-branch (`Int`), so the null was
  converted to an `Int`; the IR now joins the branches (`branchJoin`).
- `x = 0` or `x = null` for an `x: Int?` carried no conversion (an IR
  assignment names only its target); the IR adds one (`intoNullable`).
- Arithmetic on a narrowed nullable (`if x != null { x + 1 }`) was "LLVM cannot
  apply ADD to Int? yet"; it now operates on the held value on both targets.

A flagged nullable cannot travel through an erased eight-byte slot (`T = Int?`
as a type argument): both native targets say so by name.

### 3. A template renders a nullable as its value or `null`

`"${map.get(k)}"` rendered the bits as a number on LLVM (null as `0`, a
`String?` as its address); WebAssembly had no rendering for a nullable and
printed a `String?` as an address. Both now render the held value, or `null`.

### 4. Erased arrays: a named diagnostic until calls are specialized

Found while reproducing item 1: an `Array<Int>` handed to erased
`func<T> at(xs: Array<T>&, i: Int): T` was read at eight-byte strides from
four-byte elements on LLVM and WebAssembly, and an array built by erased code
(`map`, `filter`) was read at four-byte strides by concrete code. 56 std
functions are generic over `Array<T>`. GENERICS_DIP §21.2 requires such calls
to be specialized; until the compiler does, a call or return that would share
an array whose element width differs from the erased slot is rejected
("cannot share Array<Int> as Array<Any> yet … (GENERICS_DIP §21.2)"). A callee
that only reads the length is accepted (`Array_isEmpty`): `ir/ElementReads`
proves which parameters' elements a function may read, conservatively. Neither
the Engine nor Studio reaches the diagnostic.

### 5. Derived `Equal`, `Order` and `Hash` check their fields

`pack Sample { var value: Double }` with `derive Order for Sample` was accepted,
so `sort` ordered NaN as if it were ordered. `ComparisonDeriver` refuses a
derivation whose field type does not state the capability (OPERATOR_OVERLOADING_DIP
§7.2): "cannot derive 'Order' for 'Sample': field 'value: Double' is not Order -
Double is PartialOrder: NaN does not relate to anything". Capabilities are read
from declarations (std's primitives state theirs), payload-free enums are
`Equal` and `Order`, and a pack's own type parameter is judged where a type is
chosen for it.

### 6. `hash` parity

The hash bits already agreed (strings hash their content on every backend);
the text did not. `hash` is a `ULong`, and the interpreter and WebAssembly
printed every unsigned value as signed (`ULong` 0 − 1 printed `-1`). The
interpreter now formats integers by their static type, and WebAssembly renders
unsigned values through `__ulong_to_str` (one digit loop shared with
`__long_to_str`).

### 7. The `Out` conflict rule

Two impls of one operator family for one type that differ only in `Out` both
matched `a + b` and one silently won. The second is now the error the DIP
gives ("two impls of 'Arithmetic' for 'V' differ only in Out …"); an omitted
argument is the spec's default and `Self` the implementing type.

### 8. Spec return types are adopted; written operand types are kept

`impl Order for Version { oper<=> &.(other: Version&) { … } }` failed at run
time ("no method 'isLess' on String") and LLVM refused it. Two causes: the
existing adoption (`specMemberReturnType`) compared `oper<=>` with the mangled
`oper<=>@Version` and never matched; and every operand of an operator in a spec
impl was typed as the spec (`Order`) even when written, so LLVM could not read
`other.major` - which also broke the documented `: Compare` workaround.
`SpecDefaults` now gives such a member its spec's declared return type in the
AST (with `Self`, the spec's type arguments or defaults, and associated types
bound), the lookup ignores the operand suffix, and a written operand keeps its
type (an untyped `by` operand still takes the spec's).

### 9. `T.typeName` behind an explicit type argument

Verified: every explicit-type-argument call shape Studio used (an inline
lookup as the argument of a `Clone`-bounded generic, two inline levels) names
the written type on all backends, and a generic body that forwards its erased
`T` to a name lookup is refused (since 2026-10-07). Neither was tested; both
are now.

### 10. Library bridges and a program's own names

A program that defines `isDigit` and calls `std.char::charIsDigit` (which uses
std's `isDigit` bridge) failed with "Function 'isDigit' already defined". A
compiler-provided bridge - every `bridge func` in std - now takes its module
identity when the program declares its name; every layer recognises compiler
builtins by local name, and WebAssembly now emits a string intrinsic under the
symbol each call used, as LLVM did. A foreign `bridge .C` symbol keeps its name;
no library bridge is foreign today (the Engine's are program modules).

### 11. Recursive `clone` on WebAssembly

WebAssembly copied a pack only when it owned nothing but plain fields, and
could not copy an array. It now generates one deep copy per type, as LLVM's
`isolatedCopy` does: a pack's bytes with each owned pack, array and closure
copied (a field moved out stays null), an array's slots with each owned element
copied, and a closure sharing its counted environment. A pack that owns a
pointer or a spec value is still an explicit diagnostic on WebAssembly.
`ArrayCloneExecTest`'s WebAssembly case now asserts the copy instead of the
diagnostic.

### Also

- `a?.b` is lowered only by the interpreter. LLVM and WebAssembly emitted a
  call to a symbol that does not exist, which failed in the assembler; they now
  name it. No std, Engine or Studio code uses `?.`.
- Open: specializing generic calls over arrays (item 4; part of A6's generics
  decision); std `sum`/`product` build invalid LLVM (an `Int` accumulator in an
  erased body), now stopped earlier by item 4 for narrow elements.

### Tests

New: `ErasedLayoutExecTest` (8), `UnsignedDisplayExecTest` (2),
`DerivationCapabilityTest` (5), `SpecReturnAdoptionExecTest` (2),
`GenericTypeNameExecTest` (2), `DeepCloneExecTest` (2). Added to:
`OperatorFamilyTest` (+3), `BuiltinNameShadowExecTest` (+1). Changed:
`ArrayCloneExecTest` (WebAssembly copies).

### Evidence

The full previous test suite with the native backends required.

```sh
azora-engine/tests/qualify-native.sh headless && azora-engine/tests/qualify-native.sh foundation
```

- Compiler: **2,923 tests, 0 failures, 0 skipped** (native tools required).
  AZLS: **91 tests, 0 failures**. CLI distribution built.
- std: all 49 modules check; `azora test std` 16 passed.
- Engine: `qualify-native.sh headless` and `foundation` pass (6/6) with the
  CLI from this run, and each probe relinked with Apple clang
  `-fsanitize=address,undefined` passes with no reports. No Engine source
  reaches the erased-array diagnostic (item 4).
- Studio under ASan/UBSan: a 30-step scripted drag of the move gizmo's X
  handle (from content point 798,471, 4 pt right and 1 pt down per step) takes
  Ground to X = 1.929 and exits with no reports. (The 2026-11-06 script was not
  recorded, so its X = 2.217 is not comparable.) Studio and the launcher rebuild
  without sanitizers.

## 2026-11-07 (continued) — A4: text on every backend, in code points

Roadmap step A4. User decision first: a `Char` is a Unicode code point and a
`String` is counted and indexed in code points on every backend (written into
BASE_SYNTAX_DIP §2). Before it, `"aé😀"` was 8 long natively (bytes), 4 in
the interpreter (UTF-16 units, the emoji two of them) and 3 nowhere; LLVM
stored a `Char` in one byte, so `'é'` printed as a broken byte.

### Characters are code points

- Lexer and AST/IR: a `Char` literal is an `Int` code point. A character above
  U+FFFF is written as itself; a surrogate (`'\uD800'`) is not a `Char`.
- LLVM: `Char` is `i32`. A UTF-8 runtime (`LlvmUtf8Runtime`) decodes and
  encodes, validating each sequence (an ill-formed byte reads as U+FFFD and
  advances one byte; a value that is not a scalar is written as U+FFFD) and
  never reading past the terminator. `stringLength`, `.length`, `charAt`,
  `s[i]`, `substring` and `indexOf` count code points; `charAt` and `s[i]`
  outside the string panic as an array index does, and so does a slice outside
  it (`substring` had no check at all). `toChars` and `fromChars` decode and
  encode; `fromChars` had allocated with `malloc` and was freed through
  Azora's allocator header, the native fault the Engine's `asciiChar` comment
  works around. Printing and interpolating a `Char` writes its UTF-8.
- WebAssembly: the same runtime in WAT (`WasmUtf8Runtime`), bounds-checked
  against the length prefix; `substring`, `indexOf`, `startsWith`, `endsWith`,
  `contains`, `toChars` and `fromChars` were refused and now run, and a `Char`
  prints as its text rather than its number.
- Interpreter: a `Char` is `AzoraChar(code)`; length, indexing, slicing and
  `indexOf` count code points, and strings order by code point (the host's
  `compareTo` ordered UTF-16 units, which differs above U+FFFF). `isAlpha` is
  ASCII, as std documents it (the interpreter had used Unicode `isLetter`).

### `trim`, `split`, `replace`, `toUpper`, `toLower` are Azora code

The five were `bridge` functions: the host's on the interpreter, refused on LLVM
and WebAssembly. They are now written in `std/core.az` over `toChars` /
`fromChars`, so every target runs one implementation:

- `trim` removes the White_Space property; `split` and `replace` keep the
  behaviour the interpreter had (an empty delimiter splits between every two
  characters with an empty part at each end; an empty pattern is replaced
  before every character and at the end).
- `toUpper` / `toLower` apply Unicode's full default case mapping with no
  locale (`ß` → `SS`, `ﬁ` → `FI`, `İ` → `i̇`) and the Final_Sigma rule
  (`ΌΣΟΣ Σ` → `όσος σ`).
- The data is `std/unicodedata.az`, generated by `UnicodeDataTest` from the
  JDK's Unicode tables (JDK 21, Unicode 15.0) and never edited by hand; the test
  fails when the file differs from what the running JDK generates. One-to-one
  mappings are runs `[start, end, stride, delta]`, multi-code-point mappings a
  key table, properties inclusive ranges; lookups are binary searches.

### Leaks

Measured with `leaks --atExit` on native probes: each of `trim`, `toUpper`,
`toLower` and `replace` leaves exactly one allocation per call - the `String`
it returns - and `toChars`' array is freed by its owner. Two language-wide gaps
remain, neither specific to text: a `String` value is never destroyed on LLVM
(a template or `a + b` result leaks the same way), and a new allocation passed
to a *bridge*'s borrowed parameter (`fromChars(toChars(s))`) is not freed after
the call, because externs do not record their borrows. Both are recorded as
open.

### Also

- `s.trim()` / `s.toUpperCase()` (the method forms) still run only in the
  interpreter; LLVM names them as unsupported.

### Tests

New: `TextCodePointExecTest` (5; interpreter, LLVM debug and optimized, LLVM
under ASan/UBSan debug and release, WebAssembly), `UnicodeDataTest`. Updated:
`LexerEscapeTest` (code points, +2), `BackendSupportIntegrityTest` (the text
transforms build for every target instead of being refused).

### Evidence

The full previous test suite with the native backends required.

- Compiler: **2,932 tests, 0 failures, 0 skipped** (native tools required).
  AZLS: **91 tests, 0 failures**. CLI distribution built.
- std: all 50 modules check (`std/unicodedata.az` is new); `azora test std` 16
  passed.
- Engine: `qualify-native.sh headless` and `foundation` pass (6/6) and each
  probe relinked with Apple clang `-fsanitize=address,undefined` reports
  nothing.
- Studio under ASan/UBSan: the same 30-step scripted drag takes Ground to
  X = 1.929 and exits with no reports; Studio and the launcher rebuild without
  sanitizers.

## 2026-11-07 (continued) — A5: the package manager

Roadmap step A5. User decision first: `azpm` - the package commands of the
`azora` CLI - and its tests may run git to clone repositories. The design is
written in [PACKAGES_DIP.MD](../DIPs/PACKAGES_DIP.MD), which FULLSTACK_DIP had
left the manifest's schema to.

### What exists

- **AZON** (`packages/azon.cpp`): an implicit top-level object, comments, JSON
  accepted, every value's position kept so the manifest can be edited in place.
- **Manifests** (`azora.azon`, and the Engine's `package.azon` /
  `workspace.azon`): projects, packages with a `module` prefix, workspaces with
  `members`, `path` and `git` (`rev` / `tag` / `branch`) dependencies, and
  `native` frameworks, libs and C sources.
- **Resolution**: transitive, dependencies before dependents; a cycle, a
  second package of one name, a dependency that is not the package it names,
  and a git package's path dependency leaving its repository are errors. Git
  repositories are cloned once into `$AZORA_HOME` (default `~/.azora`) and
  checked out once per commit; packages of one repository at one commit share
  a checkout.
- **`azora.lock`** (version 1): every package with its source and, for git, the
  reference asked for and the commit that answered. The locked commit is used
  while the manifest asks for the same thing; `--update` resolves anew.
- **Workspaces**: one lockfile at the root for every member (members must agree
  on a shared package); a command inside a member resolves the whole workspace
  and writes the root's lockfile.
- **Commands**: `azora new`, `build`, `run`, `test`, `add`, `remove`, with
  `--project <dir>`. `build` links a project into `build/<name>` through LLVM
  and clang with the graph's link set; for a package it checks every source,
  each compiled as the entry (one compile checks a library only as far as the
  entry uses it); at a workspace root it does this for each member. `add` and
  `remove` edit the manifest's text, keep comments, and put the old text back
  when the graph no longer resolves.
- **One reader**: resolution, lockfile and build plan are common code behind a
  `PackageHost` that each command line supplies. AZLS now reads manifests
  with the same parser; its regular-expression reader saw only the first of
  several dependencies (`objectBody` stopped at the first `}`).

### Found and fixed on the way

- **An entry module ignored its own `exposed import`s.** `module lib` with
  `exposed import lib.point` could not name `Point` when compiled as the entry
  (`azora check lib/lib.az`, a package's tests), though the same module as a
  library could. The injector skipped re-exported imports when seeding the
  entry's scope. `EntryReexportTest`.
- A failed git command named the cache directory instead of the subcommand.

### Measured: the Engine's packages, checked in full

`azora build` at the Engine root (on a copy) checks all 31 members in 9.5 s:
**8 check; 23 have sources that do not compile** (975 diagnostics), in code no
program reaches - which the compiler never checked, since a library is checked
only as far as a program uses it. Examples: calls to `Array::fill` (no longer
in std), `Float` fields assigned `Double` literals, by-value parameters without
`take` (D-6), `azora-objc` importing `engine.io` without depending on
`azora-io`, `engine.math.vec` importing the missing `std.convert`. The in-package
`test` blocks are mostly in those files (`azora test` at the root: 1 passed, 26
files do not compile). The probes and templates are unaffected. This is
delivery-plan item 072's measure; fixing it is Engine work.

### Open

- The native CLI (`macosMain`) has no `PackageHost`: only the other command
  line runs package commands.
- AZLS indexes path dependencies, not git ones (their checkouts are in the
  cache, outside the editor's workspace).
- `build-tool` (`azora-build`) still reads `azora.toml`; the `azora` CLI has
  its commands now. Convert or retire it.
- A library module's errors outside what the entry uses, and its imports of
  modules that do not exist, go unreported when it is compiled as a library
  (`azora build` on the package reports them).

### Tests

New: `ManifestTest` (13: AZON, manifests, edits that keep comments, the
lockfile, paths), `PackageResolverTest` (16: path graphs, cycles, duplicate
names, workspaces and their lockfile, build plans, native link sets; git
dependencies on repositories made by the test, with an empty cache - tags,
branches held by the lockfile until `--update`, a changed reference, a
workspace member in a repository, a path leaving a repository, git failures;
each built program run in the interpreter and on LLVM), `EntryReexportTest`
(2), `WorkspaceCatalogTest` (AZLS, 2).

### Evidence

The full previous test suite with the native backends required.

- Compiler: **2,963 tests, 0 failures, 0 skipped** (native tools required).
  AZLS: **93 tests, 0 failures**. CLI distribution built.
- std: all 50 modules check; `azora test std` 16 passed.
- The exit criterion, on a fresh `AZORA_HOME` with the Engine as a git
  repository (a copy of the working tree, tagged): `azora new ecs-game`,
  `azora add azora-ecs --git … --tag v0.1.0` (0.5 s, three packages locked),
  `azora build` (1.3 s), `azora run` prints `headless ecs passed`, `azora test`
  and `azora test --llvm` pass. The Engine's game template, depending on
  `azora-engine` the same way, builds and links Metal, QuartzCore, CoreText,
  CoreGraphics, Cocoa, AVFoundation, GameController and the C shim (2.6 s).
- Engine (its `azora-objc` manifest now lists its C shim under `native.sources`):
  `qualify-native.sh headless` and `foundation` pass (6/6), and each probe
  relinked with Apple clang `-fsanitize=address,undefined` reports nothing.
- Studio under ASan/UBSan: the 30-step scripted drag runs (the press lands on
  the gizmo of the selected entity) and exits 0 with no reports. Its screenshot
  could not be taken this time (`could not create image from window`), so the
  end position was not read. Studio and the launcher rebuild without
  sanitizers.

## 2026-11-07 (continued) — A6: decisions written down

Roadmap step A6. The owner decided the six open questions; each is recorded in
the roadmap's decision table and in the DIP it changes.

| # | Decision | Written in |
|---|---|---|
| D-1 | LLVM, clang, the system linker and vendor packagers stay build-time tools; nothing of them ships in a program. | TARGETS_DIP §2 |
| D-2 | TLS: the OS's where it has one (Apple, Windows); Azora's own TLS 1.3 on Linux and Android. | TARGETS_DIP §5, roadmap B11 |
| D-3 | DX12 shaders: the Azora shader compiler emits DXIL itself. | TARGETS_DIP §6, roadmap B7 |
| D-4 | Store purchases and ad networks stay out of the Engine; OS frameworks such as StoreKit may be bridged. | TARGETS_DIP §5 |
| D-5 | A `String` a bridge returns is copied into Azora memory at the call. | BRIDGE_DIP §6 |
| D-7 | A binding initialised from a place owns what it holds: a non-`Copy` value needs `take`, `.clone()` or a borrow. | OWNERSHIP_BORROWING_DIP (known gaps) |

Also written:

- **Stability** (STABILITY_DIP.MD): versions, the stable surface, the
  `@Stable` / `@Experimental` / `@Deprecated` / `@Since` decorators,
  deprecation in three releases (warn, refuse, remove), the 0.1.x
  compatibility suite and releases. The decorators are validated where
  written; reporting their uses, the surface listing and the suite's release
  job are 0.1 roadmap §11 items.
- **Targets** (TARGETS_DIP.MD): the nine triples, what "supported" means
  (CI runs on it), the web path (the in-house WebAssembly backend at parity
  with LLVM, browser glue generated by Azora). `arm64-apple-macosx` is the one
  qualified natively today; the LLVM module pins no triple, so `azora build`,
  `run` and `test` now refuse `--target` with a diagnostic instead of building
  for the host.
- **Generics** (GENERICS_DIP §21): erasure plus monomorphization where it pays
  - required specializations (arrays narrower than a slot, item 021.3) and
  measured hot paths.
- **Self-hosting** (roadmap Track E, 0.1 roadmap §12.1): accepted; the 0.1
  compiler is the one already written (the C++ one since 2026-12-08), and the Azora compiler follows in four
  differential stages.
- **The website's in-browser compiler**: it needs a compiler that runs on
  WebAssembly - the Azora compiler (Track E), or a WebAssembly build of this
  one, which nothing built then (TARGETS_DIP §4).

### Open

- **D-7 and D-5 are decided, not implemented.** The checker still accepts
  `var b = a` for a non-`Copy` `a` as a non-owning alias, and a bridge's
  `String` result still borrows foreign memory. Implementing D-7 is the larger
  one: code in std, the Engine and Studio that relies on aliasing becomes
  checker errors to fix, as D-6's did.
- ~~`World.resources` (`Array<Any>` of owned values) is still not destroyed on
  LLVM (open from A2)~~ - done the same day (entry below).

## 2026-11-07 (continued) — D-7: a binding from a place owns what it holds

Decision D-7 implemented. `var b = a`, `fin v = h.items` and `fin e = xs[i]`
with a non-`Copy` value are rejected as passing it by value is (D-6):

```text
line 11: cannot initialise 'b' from 'a' - 'Handle' is not Copy; transfer ownership with 'take a',
or create an independent value with 'a.clone()', or borrow it with 'a.&'
```

- The check is §8's by-value check (`checkByValueTransfer`) applied where a
  written `var`/`val`/`fin`/`let` is initialised; a binding declared with a
  borrow type (`let r: T& = a.&`) is the borrow and is not checked. A borrowed
  root (`h: Holder&`) is offered `.clone()` and a borrow, never `take`.
- **Not places**: temporaries, as before, and now **computed properties** - a
  member the target's pack does not store, or any member of a spec. Without
  that, `fin rev = list.reversed` was reported; it also sharpens D-6's check,
  which shares the definition.
- **Bindings the parser makes** - a contract's result (`out { it … }`) and a
  destructured loop row's parts - are marked `synthesized` on `Stmt.FinDecl`
  and keep their lowering.
- **Lexer**: `x.&` at the end of a line swallowed the newline (a trailing `&`
  meant "the line continues", for `a &\n b`), so `let r: T& = c.&` followed by
  `println(…)` parsed as one statement. `.&` now ends its line.

### What changed in programs

- std: one site, a real aliasing bug - `std.ai.ask` bound the global
  `conversation` (a top-level `prop` is a global `fin`) and then added messages
  to it, so every call changed the global. It now clones it.
- Test fixtures: `take` where a binding moves (the pack-spread size cases, whose
  `immutableAlias` case is now `immutableMove`), borrows where a `when` payload
  is read (`let field: SerialField& = fields[i].&`), and `.clone()` for the AI
  fixture's conversation.
- Engine: the `game-ecs` template builds again (2 D-7 sites, plus the D-6
  by-value parameters it already failed on: queries and systems now borrow
  their stores); `proposals/robotics.az` borrows its trajectory points.
- Studio and the launcher: nothing to change.
- Measured on the Engine's full package check (A5): D-7 adds 15 diagnostics,
  all in files that already failed (990 in all; still 8 of 31 members check).

### Open

- A nullable non-`Copy` value (`fin o = h.maybe`, `maybe: Handle?`) is not
  covered, by D-7 or by §8's by-value check.
- Pattern bindings (`when`, `if let`) are not checked, and a `when` payload of
  a borrowed scrutinee is not known to be a borrow, so the diagnostic can
  offer `take` there.
- ~~The ownership DIP writes `let m: User! = user.!`; the checker requires
  `var`~~ - decided for `let` and done the same day (entry below).

### Tests

New: `BindingFromPlaceTest` (7: a local, a field, an element, a borrowed
root, the accepted `take`/`.clone()`/borrow forms, `Copy` values and
temporaries, a type parameter), `BindingOwnershipExecTest` (moved, cloned and
borrowed bindings, a field moved out, an element borrowed and cloned, a
mutable borrow; interpreter, LLVM debug and release under ASan/UBSan).

### Evidence

The full previous test suite with the native backends required.

- Compiler: **2,971 tests, 0 failures, 0 skipped** (native tools required).
  AZLS: **93 tests, 0 failures**. CLI distribution built.
- std: all 50 modules check; `azora test std` 16 passed.
- Engine: `qualify-native.sh headless` and `foundation` pass (6/6), and each
  probe relinked with Apple clang `-fsanitize=address,undefined` reports
  nothing. Templates built through the package manager: `app`, `game`,
  `game-ecs`, `game-runner`, `game-shapes`, `game-sidescroller-2d`,
  `game-tetris`. `game-racing` and `game-sidescroller-3d` stop on an older
  `scope "frame"` form and `ui-compose` on the removed
  `[receivers; captures]` lambda form - both earlier syntax changes, not D-7.
- Studio under ASan/UBSan: the 30-step scripted drag takes Ground to
  X = 1.929 and exits with no reports; Studio and the launcher rebuild without
  sanitizers.

## 2026-11-07 (continued) — D-5: a bridge's `String` result is copied

Decision D-5 implemented. A `String` a foreign function returns is copied into
memory Azora owns where the call returns, so it outlives the foreign memory it
was read from:

```azora
fin t = bufferText(buffer)   // a C function returning a pointer into the buffer
closeBuffer(buffer)          // the C side frees it
println(t)                   // "azora text" - before, a heap use-after-free
```

- **LLVM**: every call to an externally linked bridge whose result is `String`
  copies it (`__azora_str_copy`). An Azora `String` is never null, so a NULL
  result stops the program by name: `panic: the bridge 'noText' returned a
  null String`. The compiler's own `envVar` copies too: it returned `getenv`'s
  pointer into the environment, which `setEnvVar` may replace.
- **WebAssembly**: every host import whose result is `String` is copied into a
  fresh length-prefixed string (`__str_own_foreign`); a host that answers 0
  traps. The test driver (`WasmExec`) can now be given extra host imports.
- **Interpreter**: no change; it has no foreign calls, and its strings are
  values.

### Open

- A `String` a C *callback* receives is still the caller's memory: an Azora
  callback that keeps it holds a pointer the C side may free.
- Native `String` values are still never freed (open from A4), so each copy is
  one more such allocation; the copy is what makes freeing them possible later.

### Tests

New: `FoundationAbiExecTest.aForeignStringResultIsCopiedAtTheCall` and
`aNullForeignStringStopsTheProgram` (C linked separately, debug and release,
ASan/UBSan; the first reported the use-after-free before the change),
`ForeignStringWasmExecTest` (2: a host that overwrites its text after
returning it, and a host that returns 0).

### Evidence

The full previous test suite with the native backends required.

- Compiler: **2,975 tests, 0 failures, 0 skipped** (native tools required).
  AZLS: **93 tests, 0 failures**. CLI distribution built.
- std: all 50 modules check; `azora test std` 16 passed.
- Engine: `qualify-native.sh headless` and `foundation` pass (6/6), and each
  probe relinked with Apple clang `-fsanitize=address,undefined` reports
  nothing.
- Studio under ASan/UBSan: the 30-step scripted drag takes Ground to
  X = 1.929 and exits with no reports; Studio and the launcher rebuild without
  sanitizers.

## 2026-11-07 (continued) — a borrow binding is never rebound

Owner's decision: a binding holding a mutable borrow is written `let`, as the
ownership DIP's own examples write it (`let m: User! = user.!`). The checker
(`AllocDropAnalyzer`) had required `var` ("mut ref requires a 'var' binding").

- `let m: T! = x.!` holds a mutable borrow; the value changes through it.
- `fin` or `let` holds a shared borrow, as before.
- `var` and `val` are rejected for both: `a mutable borrow binding ('Handle!')
  must use 'let': a borrow is not rebound`. `fin` is rejected for a mutable
  borrow, since `fin` fixes the value too.

Migrated, every one a binding that was never re-pointed: `std/reactive.az`
(1), the Engine's `azora-gpu` (3), `azora-ecs` (1) and `azora-platform` (2);
two test fixtures. Studio had none.

Tests: `OwnershipTest` (+3: a `let` changes through its borrow, `var` and
`fin` are refused); `OwnershipTaskTest` and `BindingOwnershipExecTest` use
`let`.

Evidence: compiler **2,978 tests, 0 failures, 0 skipped** (native tools
required), AZLS 93, 0 failures; std 50 modules check and 16 tests pass; Engine
`qualify-native.sh headless` and `foundation` 6/6 and clean under
ASan/UBSan; Studio's scripted drag under ASan/UBSan takes Ground to X = 1.929
with no reports, and Studio and the launcher rebuild without sanitizers.

## 2026-11-07 (continued) — the World owns its resources (open from A2)

`World.resources` was an `Array<Any>`, which cannot free what it holds (an
erased slot may hold a plain value). Measured on a project depending on
`azora-ecs`:

- inserting a resource twice and dropping the world leaked both values
  (`leaks`: 4 leaks, 160 bytes);
- worse, `resource<T>` returned the world's own value by value, so the
  reader's binding owned an alias: reading a resource twice freed it twice
  (natively, a jump through a garbage drop pointer; under ASan a BUS at
  `0x47`), and reading it once left the world holding freed memory.

### The change (Engine, `azora-ecs/src/ecs.az`)

The resources follow the discipline component storages already follow (A2):

- Each resource lives in a `ResourceSlot<T>`, built by `insertResource` /
  `insertResourceNamed`. Both are `inline`, so they expand where `T` is
  concrete and the slot is built knowing how to destroy its value. The world
  holds `Array<ResourceSlot<Any>>`: replacing a resource destroys the old one,
  and a dropped world destroys every resource.
- `resource`, `resourceNamed`, `resourceOr` and `resourceNamedOr` are `inline`
  and return a copy (`.clone()` where `T` is concrete) of the value they borrow
  through `resourceSlot<T>(world, name): ResourceSlot<T>&|world|` - the copy
  the API's documentation (`Res<T>`) already promised.
- `resourceStamp` is a per-resource write counter (`resourceStamps`,
  `resourceWrites`) instead of the position of the newest entry, since
  entries are now replaced rather than appended; `hasResourceNamed` is new.

After: the same program reports 0 leaks, and a program that inserts,
replaces, reads twice, reads with a fallback and drops runs clean under
ASan/UBSan with 0 leaks.

### Compiler: `T` inside an inline body's `(if … then … else …)`

An inline generic expands where `T` is known only when its body is one
returned expression (`CtfeEvaluator.inlineCallAsExpression`), and the
substitution of `T` (`T.typeName`, type arguments) did not descend into an
if-expression, an index or a `take`/borrow; `resourceOr` stopped with
`undefined value 'T'`. It does now (`ErasedTypeNameTest`, +1). Two limits are
recorded, not changed: `return if c then a else b` is the statement form, so an
inline body writes `return (if …)`, and an inline body of more than one
statement does not expand at all.

### Tests and evidence

- Engine `tests/owned-ecs` checks resources now: an insert transfers the value,
  a replace destroys the old one once, a read is a copy of the reader's own,
  and a dropped world destroys its resources. Against the old `ecs.az` it
  stops at "replacing a resource must destroy the previous one once".
- Engine `qualify-native.sh headless` and `foundation` 6/6, each probe clean
  under ASan/UBSan; the templates `app`, `game`, `game-ecs`, `game-runner`,
  `game-shapes`, `game-sidescroller-2d` and `game-tetris` build.
- Studio under ASan/UBSan: the 30-step scripted drag takes Ground to
  X = 1.929 with no reports; Studio and the launcher rebuild without
  sanitizers.
- Compiler: **2,979 tests, 0 failures, 0 skipped** (native tools required);
  AZLS 93, 0 failures; std 50 modules check and 16 tests pass.

## 2026-11-14 — §11: deprecated uses reported; std's stable surface listed

0.1 roadmap §11, STABILITY_DIP §2-§3. Before this, `@Deprecated` and
`@Experimental` were validated where written and then ignored.

### Reporting a use (`semantic/stability.cpp`)

Each use of a `@Deprecated` declaration in the compiled unit's own code is a
warning naming the version and the replacement:
`warning: line 6: 'stale' is deprecated since 0.1 - use 'fresh' instead`.

- **Uses written by name** - calls, constructions, types in every position,
  qualified cases, globals, decorators, `impl` heads - are read by
  `WrittenUses` from the program right after the first library injection,
  before macro expansion, variadic specialization and compile-time evaluation.
  A pure call CTCE folds into its value is still reported. The walk keeps
  lexical scopes, so a local that shadows a deprecated global is not a use.
- **Uses through a value** - `x.method()`, `x.prop`, `x.field`, a spec member
  on a spec-typed value, `.Case` where the position states the type, the `ctor`
  a construction calls - are recorded by `TypeResolver` as it resolves them
  (`table.stability`, a `StabilityRecorder`), only inside the unit's own
  declarations.
- **The unit's own code** is decided from the source as parsed (`UserCode`),
  so library code, a spec's provided members copied into an implementation,
  derived members and macro expansions are not reported.
- Not reported: a use inside something itself deprecated (or experimental), or
  its `impl` block, or the type that block implements; a use under
  `@Supress(kind: .Deprecated)` / `.Experimental` - new `SupressKind` cases -
  on the declaration or the `module` header.
- A decorator on an `impl` block applies to its members.

**Experimental uses are opt-in** (owner's decision, asked this session): std
carries 741 `@Experimental` markers (`ArrayList`, `List`, `listOf`, the maps)
and none `@Deprecated`, so warning on every experimental use would put
warnings on nearly every program. They are reported with
`azora check --experimental`, `Compiler.compile(reportExperimental = true)` or
`DiagnosticPolicy.reportExperimental`, and never inside std.

Found on the way:

- **The parser dropped decorators on `spec` declarations and on spec members**
  ("accepted and dropped"), so `@Experimental spec List<T>` was not
  experimental. `TopLevel.Spec` now has `annotations`, every `parseSpec` site
  passes them, spec members keep theirs, and `AstValidator` validates the
  stability decorators on specs and `impl` blocks.
- **`azora check` printed no warnings at all**; it now prints them to stderr
  (the native CLI's `check` too, and both take `--experimental`). `run`,
  `test` and `compile` still print none.

Open: uses the language makes implicitly rather than by name - operators,
indexing, iteration, string templates (`Display`), `as` conversions; a
variadic generic of the unit's own, which specialization renames, is not
checked for member uses.

### The stable surface (`stdlib/std_surface.cpp`, `std/STABLE_SURFACE.txt`)

A listing of every std declaration visible outside its module and not
`@Experimental`, with its signature, read from std's sources as parsed (536
lines today). `StdSurfaceTest` fails, showing the lines added and removed,
when the checked-in file differs from std; an intended change is committed
with the file regenerated (`AZORA_REGENERATE_SURFACE=1`).

The listing shows what nothing marks yet, some of which reads as internal
(recorded under the 0.1 roadmap's §4.2 marker audit, not changed here):
`std.testme`'s `main`, the `std.unicodedata` tables, `std.time`'s
`azoraTime…Nanoseconds` bridges, `std.serializer`'s `serialAs…` helpers and its
`WildcardDecoratorFixture` impl, `std.parallelism.sync`'s `atomicLoadWord`,
`atomicAddWord`, `Atomic` and `Mutex`.

### Tests

New: `StabilityUseTest` (19: a call with its replacement, nothing when nothing
is used, a folded call, uses inside deprecated declarations, `@Supress` on a
function and on the module header, a type in a parameter, binding and
construction, a method, property and field through a value, a mark on an
`impl` block, qualified and inferred cases, a global and a shadowing local, a
spec member through a spec-typed value, a decorator kept on a spec, a `ctor`,
`warningsAsErrors`, experimental only on request, experimental inside
experimental, std's `ArrayList` on request, std's own code never),
`StdSurfaceRenderTest` (4), `StdSurfaceTest` (the checked-in listing).

### Evidence

The full previous test suite with the native backends required.

- Compiler: **3,017 tests, 0 failures, 0 skipped** (native tools required);
  AZLS 93, 0 failures; `StdlibSelfTest` (every std module checks and passes
  its own tests) included. CLI distribution built; `azora check` on a probe
  prints the deprecated use, and with `--experimental` also `ArrayList` and the
  experimental `@Deprecated` decorator itself.
- The native CLI's `check` change is read-checked only: its toolchain is
  not in the offline cache.
- The Engine and Studio declare no stability decorator on a spec or `impl`
  and no `@Deprecated`, so neither is affected.

## 2026-11-14 (continued) — std's marker audit: internals out of the stable surface

0.1 roadmap §4.2, asked for by the owner after the listing above showed std
internals counted as stable. Each was marked `@Experimental(since: "0.1")`
rather than renamed `_private`: every one is reached from another module or by
the compiler (`core.az` reads the unicode tables, the interpreter binds the
clock bridges by name, derived codecs and the Engine call `serialAsInt`,
`syncshared.az` uses the atomic words), and a mark breaks no caller. Promising
less is the reversible direction; a declaration can be made `@Stable` later.

- **Plumbing:** the 11 `std.unicodedata` tables (`UnicodeDataTest`'s generator
  emits the mark; the file was edited to match rather than regenerated, which
  could have pulled another JDK's Unicode data), `std.time`'s host clock
  bridge block, `serialFieldAt`, `serialValueAt` and the nine `serialAs…`
  helpers that lacked a mark, `atomicLoadWord` / `atomicAddWord`.
- **Storage fields:** `Deque.data/head/tail`, `Queue.data`, `Pool.freeStack`,
  `Unique.active`, `StringBuilder.parts/count`, `Formatter.buffer`.
- **Undecided in §3.3:** `Atomic`, `Mutex` (unmarked, so stable by default),
  `Guard`, `CountDownLatch`, `SpinLock`, `Channel`, `channel()`.
- **Consistency:** `sharedOf` / `syncSharedOf` return experimental types;
  `Alloc`'s every member was already experimental; `std.testme`'s `main`
  (the module itself was then deleted, below).

Two compiler fixes the audit needed:

- **`AstValidator` pooled a pack's decorators with its fields'** (and an
  enum's with its cases'), so a `@Since` pack with one `@Experimental` field
  was "redundant". Each declaration is now validated on its own, spec members
  included (`StabilityDecoratorTest.eachDeclarationAnswersForItsOwnStabilityDecorators`).
- **The listing showed `impl SerialIgnore for WildcardDecoratorFixture.*`**, a
  `test scope` fixture: a `derive … for Pack::*` target escaped the test-scope
  check. An impl's member or wildcard target is now judged by its pack.

New rule, checked: **a stable declaration may not name an experimental type**
(STABILITY_DIP §2.1). `StdSurfaceTest.noStableDeclarationNamesAnExperimentalType`
found 25 such before the marks above (the serializer helpers, the unicode
tables and `StringBuilder.parts` name the experimental `Array`, `List`,
`SerialValue` and `SerializationError`) and none after.

The listing went from 536 to 455 lines. Open, for the owner: the review of
those 455 lines; public `var` fields a caller can corrupt (`Deque.size` and
`capacity`, `Queue`'s, the allocators' counters, `Slice.count`) - stable to
read, but writable. `std/testme.az`, a scratch module nothing referenced (a
`main` adding two numbers), is deleted at the owner's request. The Engine's `azora-navigation` and `azora-ui` call
`serialAsInt`, now experimental: they build as before and would see it only
under `--experimental`.

Evidence: compiler **3,019 tests, 0 failures, 0 skipped** (native tools
required), AZLS 93, 0 failures; `StdlibSelfTest`, `UnicodeDataTest`,
`ContainerStdlibTest` and the serializer tests among them. After deleting
`std/testme.az`: **3,018 tests, 0 failures, 0 skipped** (one module fewer for
`StdlibSelfTest`), AZLS 93, 0 failures.

## 2026-11-15 — 022.3 / §1.1: a bound is kept wherever it is written and checked wherever it is used

0.1 roadmap §1.1, the last open miscompile shape: "`<T: Spec>` in a
type-parameter list is parsed and discarded". Measured before the change:

- `pack Box<T: Shape>` accepted `Box<NoShape>(…)`; a member reading
  `self.item.area()` then failed at run time with `no method 'area' on map`.
  Only `func` kept an inline bound; `pack`, `enum`, `error`, `variant`,
  `spec`, `typealias` and every member but `func` dropped it.
- A method's own bound (`func<U: Shape> &.m(x: U&)`, either spelling) was kept
  in the AST but never reached its symbol, so no call checked it - the same
  run-time failure.
- The `where` clause of an `oper` (in an `impl` and at top level) and of a
  `prop` in an `impl` was parsed and thrown away.
- A `where` clause on a pack was checked only where the type was written with
  arguments inside a body: `Box(value)` (inferred), a parameter's or field's
  type and an `impl Spec<Arg>` head were not checked, and generic code could
  build `Box<U>` for any `U`.

### What changed

- **Parser / AST.** `<T: Spec>` becomes the same clause `where T: Spec` is, on
  every declaration that takes type parameters (`Pack`, `Enum`, `Fail`,
  `Slot`, `Spec`, `TypeAlias` gained `whereClause`; `prop`, `ctor`, `oper` and
  spec members keep theirs). A bound on a lambda's, a bridge declaration's or a
  member alias's type parameter is refused where it is written: no use binds
  those to a type a check could be made for. `DeclarationRenamer` carries the
  new clauses through std's module renaming.
- **`semantic/bound_checker.cpp`** (new, run after `TypeResolver`): every written
  generic type in any position and at any depth; `.(…)` against the type its
  position declares (a local's, a global's, a field default's); `impl
  Spec<Arg>` heads; and **pass-on**: generic code that builds a bounded type
  (`Box<U>(x)`, `Box(x)` with `x: U`, `.()`) or calls a bounded function
  (`twice(x)`, `twice<U>(x)`) must declare the bound itself - `'T' of 'Box'
  must be Shape, and 'U' is not declared to be; add 'where U: Shape'`, the
  wording 022.1's witness check already used. A declared bound brings its
  spec's parents and requirements (`U: Order` stands where `Equal` is asked).
  Naming `Box<U>` without building one asks nothing, so a generic that merely
  mentions a constrained type is unaffected. One combination is reported once.
- **`TypeResolver`**: an inferred construction (`Box(value)`) is checked
  against the pack's clause; a member's own bound is checked at the call for
  the types its arguments bind - on a concrete type, through a spec-typed value
  (the spec's declaration answers; `SpecMethodSig` now carries the member's
  type parameters and clause), and for an operator's operand (`a + b`,
  `a += b`, `a[k]`). `SymbolCollector` now gives a method's symbol its clause.
  The written-type check moved from `resolveDeclaredType` to `BoundChecker`.

Found on the way: the first pass-on draft rejected std's own `impl Clone for
HashMap` and `oper[:] HashMap<K, V>&.(…)` - members that write no parameter
list use the type's names, and a receiver-free member is lifted out of its
`impl` as `Type__member`. Both now see the type's parameters with the type's
bounds.

### Open (GENERICS_DIP §5.3)

- A type argument that is not a named type is accepted undecided:
  `Box<Sq?>`, `Box<(Sq, Sq)>` (the evaluator accepts what it cannot decide,
  DIP §1.2). `Box<Array<Sq>>` is rejected.
- An `impl` member may demand more than the spec member it implements.
- Pass-on through a local (`fin y = x`, then `Box(y)`) is not traced; only a
  function's own parameters are.
- A property's own bound is kept but unreachable: `f.pick<NoShape>` does not
  parse, so no use writes a property's type argument.
- §1.1's audit: a range operator's `by` step is still parsed and discarded
  ("declarative metadata" by its own comment); the rest of the parser is not
  audited.

The Engine and Studio are unaffected: their only bound outside the witness
specs is `composeChild<T: Compose>`, which nothing calls, and neither bounds a
pack, spec, enum or alias. A scratch-copy `azora build` of the Engine
workspace reports none of the new diagnostics (8 of 31 members build, as
before: item 072).

### Evidence

The full previous test suite with the native backends required.

- Compiler: **3,031 tests, 0 failures, 0 skipped** (3,018 before; the 13 new
  are `BoundCheckTest`: each declaration kind, every written position, inferred
  and `.(…)` constructions, pass-on by construction and by call, spec
  requirements counting as declared, method, spec-member and operator bounds
  (`+`, `+=`, `[]`), refused bounds, and the valid forms run on the
  interpreter). AZLS 93, 0 failures. `StdlibSelfTest`, `StdSurfaceTest` (std's
  stable listing unchanged), `WitnessTest` and `TypeFunctionTest` among them.
- An earlier full run reported 67 failures with `NoClassDefFoundError`: the
  CLI was rebuilt while its tests loaded classes. Discarded, and rerun with
  nothing else building.

## 2026-11-16 — 022.3 remainders: GENERICS_DIP §5.3's four open cases closed

The four cases yesterday's entry left open, each closed rather than listed.

### Compound type arguments are decided, not accepted

`Box<Sq?>` and `Box<(Sq, Sq)>` were accepted because the evaluator had no
binding for a type written with structure and accepted what it could not
decide. Measured first what the language gives such types: `(1, 2) == (1, 2)`
and `.hash` work on a tuple, `<` does not (`cannot compare (Int, Int) and
(Int, Int)`); a nullable compares and hashes when its value does; a pointer
compares and hashes by address. `HashSet<(Int, Int)>` and `HashSet<Int?>` run
today on the interpreter (LLVM refuses tuple equality by name), so rejecting
every compound type would have broken working programs.

`ConstraintEvaluator` now binds such a type (`Binding.Structural`) and decides
it by the rule the compiler already uses to derive a pack's `Clone` and
`Copy` (`fieldHasCapability`): equality and hashing part by part, `Clone` by
`SymbolTable.isClonable`, `Copy` only for a nullable of a `Copy` type, no
ordering, and for any other spec what `Tuple` declares (`PrettyPrint`) or
nothing. A type parameter inside one (`HashSet<(U, Int)>`) answers with its
declared bounds: the evaluator takes the asking code's type parameters and
what they imply (`assumed`). Found by it: `TreeSet<(Int, Int)>` compiled and
ordered tuples by an undefined comparison; it is refused now.

### An implementation keeps its spec member's promise

`impl Fold for Sq { func<U: Shape> &.fold(…) }` against `spec Fold { func<U>
&.fold(…) }` was accepted, and a caller through `Fold` could pass any `U`.
`SymbolCollector.boundMismatch`, beside `receiverMismatch`, refuses an
implementation that requires of its own type parameters more than the spec
member promises (implied specs included).

Found on the way: a spec's generic member called through a spec-typed value
was refused - `f.fold(Sq(2))` gave `arg 1 of 'fold': expected U, got Sq`,
because that path compared the argument with the member's unresolved type
parameter. It now binds the member's type parameters from the call, as the
concrete-member path already did.

### Pass-on is traced through every declared value

The resolver erases a type parameter to `Any`, so `fin y = x` then `Box(y)` in
`func<U>` reached no check. The resolver now records each binding's declared
type (`VariableSymbol.declaredRef`: a parameter's, the receiver's from its
`impl`, a local's or its initializer's) and follows it, as lowering's witness
code already did: borrows, `take`, `clone()`, fields and properties through
their owner's arguments, `xs[i]`, `pair.0`, a generic call's or member's
result, a call through a function-typed value, an `if` whose branches agree, `??`.
Inferred pass-on moved from `BoundChecker`'s syntactic parameter tracking
(deleted) into the resolver, at calls, constructions, member calls, spec-member
calls and operators. A bounded parameter filled only by an erased value no
declaration tells is refused: `cannot tell which type 'T' of 'twice' is here,
so its bound 'T: Shape' cannot be checked; write it, as in 'twice<…>(…)'` - the
rule lowering already applied to the four witness specs, which stay lowering's.

### A property's own type parameter takes no bound

A property is read without type arguments (`value.pick`; only the reflection
intrinsics `hasAnnot<D>` / `annotMeta<D>` / `withAnnot<D>` take them, by
name), so a bound on a property's own type parameter could never be checked.
Adding use-site syntax would be new syntax nobody asked for, so the bound is
refused where it is written - inline, in a `where` clause, in a spec - as for
lambdas and bridges. A `where` clause about the owner's parameters stays. No
property in std, the Engine or Studio bounds its own parameter.

Shared helpers: `semantic/constraints.cpp` (what a clause requires of a parameter,
what bounds imply), used by `BoundChecker`, `TypeResolver` and
`SymbolCollector`.

### Evidence

The full previous test suite with the native backends required.

- Compiler: **3,036 tests, 0 failures, 0 skipped** (3,031 before; the 5 new
  `BoundCheckTest` cases: compound type arguments rejected and accepted ones
  running, an implementation stricter than its spec member and a spec member
  called through a spec-typed value, pass-on through eight kinds of declared
  value with the bounded forms running, the "cannot tell" refusal and its
  written fix, a property's own bound). AZLS 93, 0 failures. `WitnessTest`,
  `StdlibSelfTest`, `StdSurfaceTest`, `TypeFunctionTest` and the pack-size and
  spread constraint suites among them.
- The Engine: a scratch-copy `azora build` gives output identical to
  2026-11-15's (8 of 31 members, item 072), none of the new diagnostics.

### Open, found on the way

The operations are looser than the bounds now are. `(P(1), 2) == (P(1), 2)`
and `(P(1), 2).hash` are accepted although `P` has no equality - `P(1) ==
P(1)` alone is refused - and the interpreter compares the `P`s field by field.
`2.5.hash` is accepted although `Double` is not `Hash`. A bound now refuses
`HashSet<(P, Int)>`; the expressions themselves should be refused the same
way (§1.1's audit). *Closed the same day, next entry.*

## 2026-11-16 (continued) — a tuple or array compares and hashes by its parts' own operations

The open item above, owner's go-ahead. Measured on the interpreter and LLVM
before the change:

- `P(1) == P(2)` is `true` under a `P` whose `oper==` compares parity, but
  `(P(1), 2) == (P(2), 2)` was `false` on the interpreter: a tuple compared
  its parts field by field, ignoring their declared `==` - a wrong answer.
  LLVM refused tuple equality outright (`cannot apply EQ to (Int, Int) yet`).
- `(P(1), 2) == (P(1), 2)`, `[P(1)] == [P(1)]` and their `.hash` compiled for
  a `P` with no equality or hash; `2.5.hash` compiled though no float is
  `Hash`.
- `derive Order for P` with a `(Int, Int)` field compiled, and `<` then failed
  at run time (`Cannot compare [1, 2] and [2, 1]`): the derivation rule let
  `Order` through tuple and array fields, which have no `<`.

What changed:

- **Resolver.** `==`/`!=` on a tuple or array (a nullable of one included)
  requires every part to be comparable by the rule `==` on that part alone
  uses, and names the part otherwise. `.hash` on anything but a pack is
  allowed exactly where the type is `Hash` by GENERICS_DIP §5.3's rule - so
  `x.hash` and `HashSet<T>` cannot disagree; a float's refusal says why.
- **The bound rule** treats an array as it does a tuple (equality and hashing
  element-wise, no order), as `derive` already did for array fields; an erased
  part (`Any`) is left undecided rather than refused.
- **`derive`** refuses `Order` through a tuple or array field.
- **Lowering.** A tuple's or array's `==` and `hash` call a generated helper
  (`__structural_equal_N` / `__structural_hash_N`, one per type, emitted after
  the witness dispatchers, which use them) built from each part's own `==` or
  `hash`, as ordinary code would write it: a declared `oper==` decides inside
  a tuple, nested tuples recurse, an array compares lengths and then elements,
  and a hash mixes parts in order with a derived `hash`'s formula
  (`17`, `* 31 +`). The helpers borrow their operands (`refParams`), as the
  generated array renderers do, so nothing is freed twice. Every backend runs
  the same code; LLVM and WebAssembly compare and hash tuples now.

Changed expectation: `WitnessTest`'s built-in parity program hashed `2.5` to
check that the float bit pattern hashed alike on every target (written for
A3's hash parity). A float has no `hash` now - `0.0` and `-0.0` are equal and
NaN is not equal to itself, which is why std declares no `Hash` on floats and
`derive Hash` already refused float fields - so the line moved to a refusal
in `StructuralEqualityTest`; the parity of the other built-ins is unchanged.

Evidence (the full previous test suite with the native backends required):
compiler **3,043 tests, 0 failures, 0 skipped** (3,036 before; new:
`StructuralEqualityTest` 5 - the three programs on the interpreter, parts
without equality refused at any depth, `.hash` refused for `(P, Int)`,
`Array<P>` and a float with the reason, `HashSet<Array<Int>>` accepted and
`TreeSet<Array<Int>>` refused, `derive Order` through a tuple or array field
refused; `StructuralEqualityExecTest` 2 - the same programs on LLVM and
WebAssembly, optimized and not, printing what the interpreter prints). AZLS
93, 0 failures. The Engine's scratch build is unchanged (8 of 31 members), and
neither the Engine nor Studio compares tuples or arrays or calls `.hash`.


## 2026-11-16 (continued) — §1.1 audit, the parser: bounds read and dropped

0.1 roadmap §1.1's last item, "anything parsed and dropped rather than
enforced". The parser was swept for every value it reads and does not keep
(`parseX()` results unused, `skip…` helpers, comments saying "discarded").
Three findings let a program compile and then fail or print the wrong thing,
measured on the interpreter before the change:

- **A bound's spec arguments were dropped.** `where T: Conv<Int>` (and
  `<T: Conv<Int>>`, and `T: [Conv<Int>]`) kept `Conv` and threw `<Int>` away,
  so a type implementing only `Conv<String>` satisfied it; `x.conv() +
  x.conv()` in a function declared `: Int` printed `aa`.
- **A member's `where` clause about its type's parameters was never decided
  for the receiver.** `impl Box<T> { func &.measure(): Int where T: Shape }`
  accepted `Box(NoShape(2)).measure()`, which failed at run time with
  `no method 'area' on map`.
- **`impl Box<T: Shape> { … }` parsed the bound and dropped it** ("the bound
  belongs to the type's own declaration; here it only has to parse"), with the
  same run-time failure. Every other type-argument list did the same: a
  `derive Spec<T: X>`, a decorator binding, `reflect<…>`, a static access.

### What changed

- **AST / parser.** `Expr.IsCheck` carries `typeArgs`; `parseSpecBounds` and
  `parseTypeParams` keep them. `parseGenericTypeArgsIfPresent(declaresParams)`
  keeps a bound only where an inherent impl head declares its parameters
  (`impl Box<T: Shape>`; `N: Int` there is a const parameter's kind), and
  refuses one anywhere else; a spec implementation's target (`impl Show for
  Box<T: Shape>`, which would make the spec hold for some `T` only) and a
  spec's arguments in an impl head are refused too. An inline bound that names
  no spec (`<T: (A, B)>`) is refused rather than ignored. The impl head's bound
  becomes every member's `where` clause, statics lifted out of the impl
  included.
- **`semantic/constraints.cpp`.** A bound is a `Bound(spec, args)`, not a name.
  `implied` passes a child spec's arguments to its parents (`MutableList<Int>`
  implies `List<Int>`); `withDefaults` fills unwritten arguments from the
  spec's defaults (`T: PartialEqual` is `PartialEqual<T>` by `Rhs = Self`,
  OPERATOR_OVERLOADING_DIP §7.4; `Index<K>` is `Index<K, Self>`), for which
  `SpecSymbol` now records `typeDefaults`; `sameArgs` compares arguments
  through aliases, primitive widths, borrows and module-qualified names.
- **`ConstraintEvaluator`.** A named binding keeps its arguments
  (`Binding.Type(name, args)`). A bound with arguments is satisfied by an
  `impl` of the spec whose arguments, read in the implementing type's own
  (`impl Indexed<T> for ArrayList<T>` makes `ArrayList<Int>` an
  `Indexed<Int>`), equal the bound's; a parameter of the declaration no
  binding fills leaves it undecided, as before. `T is Conv<Int>` on a type
  parameter of the asking code answers with its declared bounds, arguments
  included. A structured type has a language-given capability only with
  itself.
- **`TypeResolver`.** `checkOwnerBound`: a member's clause about its type's
  parameters is decided for the receiver's arguments at a method call, a
  property read, a binary operator, a compound assignment and a subscript; a
  receiver declared `Box<U>` in generic code passes the bound on (`add 'where
  U: Shape'`). Inside such a member, the bound holds (it joins the type's own
  bounds in scope, in the resolver and in `BoundChecker`). Pass-on compares
  arguments: `where U: Conv<String>` and a bare `where U: Conv` do not stand
  where `Conv<Int>` is asked.
- **`SymbolCollector.boundMismatch`.** An `impl` member may not demand other
  spec arguments than its spec member promises, and - since a spec member
  takes no `where` clause - may not bound the implementing type's parameters
  beyond what the type's declaration and the spec's own bounds promise, for a
  provided member it overrides as for a required one: through `Bag`, a
  `Pile<NoShape>` would reach the member unchecked.
- **Plumbing.** `IsCheck.typeArgs` are renamed by `DeclarationRenamer`,
  walked by `AstMapper`, `StdlibInjector`'s dependency discovery and the
  stability walk (a deprecated type in a bound's arguments is a use).

### Open, found by the sweep

- **An impl target's argument that names a type** - `impl Show for
  Box<Int>`, or the Engine's `impl ButtonInput<KeyCode>` - declares a type
  parameter *named* `Int` (or `KeyCode`), shadowing the type; the impl then
  applies to every `Box`, and `self.item + 1` on a `Box<String>` printed
  `int box text1`. Refusing it, or implementing per-instantiation impls
  (erased dispatch allows one per type), is the owner's decision. *Decided
  the same day (refused), next entry.*
- **The range operator's `by` step** is still discarded, and `a..b` itself
  works only over `Int` (`range start must be Int`), so every `oper..` /
  `oper>..` std or a program declares is never called. OPERATOR_OVERLOADING_DIP
  §17 Q8 (`Range<T>`) is the decision this waits on.
- An `inline prop` alias's written type is not compared with the member it
  aliases; a type function's visibility (`private deepinline …`) is parsed and
  dropped (`TypeFunctionDecl` has none); `@name[…]` in a compile-time list
  position reads the list whatever `name` is.
- Not drops: a spec member takes no `where` clause (a parse error), so a spec
  cannot bound its own parameter for one member; `T is Conv<Int>` in a clause
  does not parse.
- The `impl ctor(…) for` / `impl dtor for` branches in `parseImpl` follow an
  unconditional error and are unreachable.

### Evidence

The full previous test suite with the native backends required.

- Compiler: **3,053 tests, 0 failures, 0 skipped** (3,043 before; the 10 new
  are `BoundPlacementTest`: spec arguments kept in a `where` clause, inline,
  on a pack and in a bound list; pass-on with arguments, a bare bound and other
  arguments refused; unwritten arguments read as defaults, with the programs
  running; an implementation demanding other arguments; a member's bound on
  its type's parameter for a method, property, operator and subscript;
  generic code calling such a member; an implementing member bounding its
  type's parameter, required and provided, and the promised forms running;
  an impl head's bound on its members, arguments included; a bound refused on
  a spec implementation's target, in a spec's arguments and in a `derive`,
  with `N: Int` in an impl head still a const parameter; the bounds that
  hold, compiled and run). AZLS 93, 0 failures. `StdlibSelfTest`,
  `StdSurfaceTest` (std's stable listing unchanged), `WitnessTest`,
  `BoundCheckTest`, `StructuralEqualityTest` and the generic and stability
  suites among them. Afterwards one test more (a deprecated type named in a
  bound's arguments is reported as a use) and a simplification of the
  receiver check: those five classes again, 102 tests, 0 failures.
- No backend lowers anything differently. The programs that hold run on the
  interpreter; LLVM refuses them as it did before the change (`LLVM cannot
  call '.area' on Any yet` - a member call on an erased `T`, with or without
  a bound).
- The Engine: a scratch-copy `azora build` gives 8 of 31 members, as before
  (item 072), and none of the new diagnostics. Studio's 20 Azora sources write
  none of the affected forms.

## 2026-11-16 (continued) — an impl target declares parameters, not types

The first open item above, decided by the owner: refuse it. An
implementation's target declares its parameters (`impl Show for Box<T>`), so
`impl Show for Box<Int>` declared a parameter *called* `Int`, hiding the type in
every member, and the implementation held for every `Box`: `self.item + 1` on a
`Box<String>` printed `int box text1`. An inherent `impl Box<Int>` was worse:
`ImplParameterAligner` renamed the parameter `Int` to the pack's own `T`, and
every `Int` in its members with it.

- **Parser.** An impl target's `<…>` (inherent head, or after `for`) is read
  as declared parameters - `T`, `...T`, `N: Int` - and an argument written with
  structure (`Box<Array<T>>`, `Box<Int?>`, `Box<(T, Int)>`, `Box<3>`) is
  refused: an implementation for one kind of `Box` is not supported.
  `skipGenericTypeArgs`, which stepped over the list token by token, is
  replaced by `parseImplTargetParams`. The `impl ctor(…)
  for` / `impl dtor for` branches it served followed an unconditional error
  and are deleted.
- **Semantics.** `ImplParameterAligner.typesWrittenAsParameters`, run before
  anything is renamed, refuses a declared name that is a type - a primitive,
  `Array`/`Tuple`/`Task`, or any type the program declares (std's included):
  `'impl Show for Box<Int>': 'Int' is a type, but an implementation's target
  declares parameters, so this declares one called 'Int' that hides it and
  implements every 'Box'; write a parameter ('T') - an implementation for one
  instantiation is not supported, since generics are erased`.
- **GENERICS_DIP** §6.3 now says what is implemented (the `impl<T> …` spelling
  it showed was removed long ago), §20.3 that the overlapping form cannot be
  written.
- **The Engine.** `azora-input`'s `impl ButtonInput<KeyCode>` (keyboard
  members) now reads `impl ButtonInput<T>`; the members take a `KeyCode`, which
  is what makes them the keyboard's. No other impl in std, the Engine, Studio or
  the compiler's fixtures wrote a type there. `azora-input` failed before and
  still does, now with the real error: before, `KeyCode` there was the hidden
  parameter, which masked that a **receiver-free member of an impl inside a
  `scope` cannot name the scope's types** (`undefined type 'KeyCode'; ... use
  'engine::input::KeyCode'`) - a member with a receiver can, and a free
  function beside it can. A two-line probe shows it outside the Engine; it is a
  compiler defect of its own, not fixed here.

A first full run failed 5 tests: std's `impl Integer for Int<N>` (and its
siblings) were refused in programs that declare a `pack N` of their own. `N`
there is `Int`'s own parameter (`bridge pack Int<N: __uint = 32>`), and the
program's `N` is not visible in std's module. So a name equal to the target's
own parameter at that position is always a parameter, and a library's impl is
judged against primitives and its own module's packs only - the unit's own
impls against every type it sees (`declaringModule`, as the stability walk
decides "the unit's own"). A library is checked in full where it is compiled
itself.

### Evidence

The full previous test suite with the native backends required.

- Compiler: **3,055 tests, 0 failures, 0 skipped** (3,053 before; one more
  test since the last entry, `BoundPlacementTest.aTypeNamedInABoundsArgumentsIsAUseOfIt`,
  and `aTypeWrittenAsAnImplTargetsArgumentIsRefused`: a spec target, an
  inherent one and a declared pack refused, three structured arguments refused
  by the parser, a target's own parameter beside a program's type of that name
  accepted and running, a renamed parameter running). AZLS 93, 0 failures.
  `OperatorFamilyTest`, `RepeatedConstructionTest`, `SpecReturnAdoptionExecTest`
  (the five above), `StdlibSelfTest` and `StdSurfaceTest` among them.
- The Engine, scratch copy: 8 of 31 members, the same members failing as
  before, none of the new diagnostics; the original `impl ButtonInput<KeyCode>`
  checked against the new compiler gives the refusal above.

## 2026-11-17 — ranges are values of every ordered type (RANGE_DIP)

The owner approved RANGE_DIP on 2026-11-16 ("i just want everything to work
and cover all cases in a correct way"); it is implemented, delivery plan
022.6, and closes roadmap §1.1's "a range operator's `by` step is parsed and
discarded".

### What changed

- **`Range<T>` is a std value** (`std/range.az`, an exposed module): `a..b`,
  `a..<b` and `a>..b` build one for any `T: PartialOrder` wherever an
  expression stands. Members: `start`, `end`, `lower`, `upper`,
  `upperIncluded`, `descending`, `isEmpty`, `contains` (and `x in r`),
  `reversed`, `size where T: Step`, `==`, and `"$r"` (`0..<10`, `'a'..'z'`,
  `10>..0`). Every `Order` type is a `PartialOrder`; `String` and `Bool`
  compare with `<` as their declared order says; every primitive and `String`
  declares `Display`.
- **`Step<S>`** (`unit`, `offset`, provided `reaches`/`moved`) is implemented
  for the integer widths but `Cent`/`UCent`, `Float`, `Double` and `Char`
  (by `Int`, skipping the surrogates). A type implements it once.
- **`for` walks any `Step` range**, literal or value, concrete or generic:
  `by` checked against `S`, the step checked before any row (even of an empty
  range), a walk ending at its type's limit instead of wrapping, and a row that
  does not move past the one before failing the loop. `Int` keeps its native
  counter loop and needs no declaration.
- **Generic code** reaches `PartialOrder`, `Display` and `Step` through
  witnesses: `func<T: Step> rows(r: Range<T>)` counts rows of `Int`, `Double`,
  `Char` and user types alike; `by s` there needs `T: Step<S>`.
- **`oper..`, `oper..<` and `oper>..` are refused**, as is `by` after any
  operator declaration. std's 28 numeric declarations (14 types) and the Engine's two on
  `Vec` (`azora-math/src/vec.az`) are removed; the stable surface loses only
  those lines and gains `Range`, `Step`, its implementations and the
  `Display` declarations.
- **AZLS** hover shows the compiler's type for a local written without one
  (`fin digits: Range<Int>`), and a `for` row's completion detail no longer
  claims `Int`.

### Found and fixed on the way

Each compiled and then ran wrong on one backend: the interpreter's float
comparisons (not IEEE); `ULong` literals above `Long`'s maximum refused by
the interpreter and WebAssembly; a `T`-typed local truncating a `Double` on
WebAssembly; `fin x: Byte = small - 2` not assembling on LLVM; `take
o.require()`/`o.take()` of a pack freeing the moved value on LLVM, and
`return take o.require()` freeing what it returned; the optimizer turning
`var held: Int? = 7; held != null` into IR that did not assemble. Roadmap
§1.1 records each.

### Open, recorded in roadmap §1.1

An unbounded erased `T` interpolated (an address on LLVM); a generic
conditional return of temporaries freed on LLVM; `Cent`/`UCent` arithmetic;
mixed `Int` × `Double` arithmetic across backends; `ULong::maxValue - x`
refused; no `String` repeat in the interpreter; `dyn` thunks of a spec with a
type argument. `Half` and `Quad` are not `Step` until their arithmetic is
checked on every backend.

### Evidence

The full previous test suite with the native backends required.

- Compiler: **3,098 tests, 0 failures, 0 skipped** (3,055 at the last entry):
  `RangeValueTest` (19), `RangeLoopTest` (16), `RangeExecTest` (both maps on
  LLVM and WebAssembly, optimized and not), `KnownOptionalExecTest` (3),
  `BindingOwnershipExecTest` (2, AddressSanitizer), `StringOrderExecTest`,
  `WitnessTest`/`WitnessExecTest`, `BoundPlacementTest`, `StdSurfaceTest`.
  Two `MultiOperImplTest` tests that asserted range iteration gated on an
  `oper..` declaration were removed with the design they described. AZLS:
  **94, 0 failures**.
- The Engine, scratch copy (`azora build`): 8 of 31 members, as before; none
  of this work's diagnostics (`vec.az` fails only on the missing
  `std.convert`).

## 2026-11-18 — the owner's list after RANGE_DIP: eight fixes on every backend

The owner asked for every open item the RANGE_DIP work had recorded to be
fixed, and decided `x + 3 in r` means `(x + 3) in r`.

### What changed

- **`in` binds looser than arithmetic and ranges**, tighter than comparison
  and logic (OPERATOR_OVERLOADING_DIP §5.2).
- **Showing an unbounded `T`** - `"${x}"` or `println(x)`, directly or inside
  an array, tuple, optional or range - is refused with the bound to write
  (`where T: Display`). It printed an address on LLVM.
- **A generic function that hands back one of two temporaries** keeps the one
  it returns: the call site frees the other only.
- **`Cent`/`UCent` are 128 bits** on the interpreter (`WideInt`), LLVM (its own
  decimal text) and WebAssembly (`v128` and a runtime: carry-propagating add
  and subtract, products from 32-bit halves, shift-subtract division,
  once-rounded float conversion, decimal text). A 16-byte value crosses an
  erased slot in a cell. They are `Step`.
- **Integer × float arithmetic** converts the integer to the promoted float
  type; WebAssembly computes a float `%` exactly in the module.
- **`inline fin` constants keep their written type** (`Long::maxValue` is a
  `Long`; it printed `-1` on LLVM), and std's splice no longer folds a lone
  wide literal through a `Long` (`ULong::maxValue - x` is accepted).
- **String repetition** runs everywhere; a negative count fails everywhere.
- **`dyn` dispatch** hands the implementer its own operand types (LLVM).
- On the way: LLVM's float `!=` is IEEE (`NaN != NaN`), the interpreter reads
  a `Float` literal at `Float` precision, and every backend accepts a signed
  64-bit literal text such as `-9223372036854775808`.

### Open, recorded in roadmap §1.1

Two unsuffixed literals multiplied in a typed binding are read as `Int`
(`fin x: Cent = 4_611_686_018_427_387_904 * 8` is refused); a 16-byte value's
cell in an erased slot is never freed.

### Evidence

The full previous test suite with the native backends required.

- Compiler: **3,121 tests, 0 failures, 0 skipped** (3,098 at the last entry):
  `WideIntegerExecTest` (4), `MixedArithmeticExecTest` (4),
  `StringRepeatExecTest` (4), `PrimitiveLimitsExecTest` (3),
  `DynStepExecTest` (3), `BindingOwnershipExecTest` (3, AddressSanitizer),
  `DisplaySpecTest` (+2), `RangeValueTest` (+1: membership), `RangeLoopTest`
  (+1: the widest integers walk), all on the interpreter, LLVM and WebAssembly
  where they run programs. One `BoundPlacementTest` program interpolated an
  unbounded `T`; it now prints without doing so. AZLS: **94, 0 failures**.
- The Engine, scratch copy (`azora build`): 8 of 31 members, diagnostics
  identical to the last entry's.

## 2026-11-18 — fixed enum case values; bridge target lists in parentheses

The owner rewrote the Engine's input module around enums that carry their
platform codes and asked the compiler to accept it as written: `enum KeyCode:
Int { Backspace(8) … }`, `key.value`, and (their choice among three) `raw as?
PointerKind ?? .Mouse` back. They also chose `bridge (.C, .WebAssembly)` over
the bracketed list, and asked for no `scope engine::…` blocks in the Engine.

### What changed

- **`enum Name: Type { Case(value) }`** (ENUMS_DIP §6). A tuple type takes one
  value per element (`enum Planet: (Int, String) { Venus(2, "Two") }`). The
  checker requires every case's value, one literal per element, of the type and
  fitting it, distinct across the enum (`W(87)` and `Up(0x57)` collide), and a
  value type a literal is written in (a number type, `Bool`, `Char`, `String`
  or a tuple of them). Without `: Type`, `Case(…)` is still a payload, and the
  diagnostic now names both forms.
- **`key.value`** is the case's value: written out where the case is named in
  place (`KeyCode.W.value`), otherwise read through one generated
  `__enum_value_N` function per enum.
- **`raw as? Key`** is `Key?`, through a generated `__enum_case_N` that
  compares `raw` with each case's value (tuples by the structural `==`).
  `raw as Key` is refused (a value may name no case), and so is `Key.W as Int`
  (an enum case is not a number; it printed the case name on the interpreter).
- **`bridge (.C, .WebAssembly)`**; `bridge [ … ]` is refused naming the new
  form. `std/time.az` and the Engine's `webgl.az` moved.
- **The Engine** (outside this repo): the five `scope` blocks (`engine`,
  `engine::physics`, `engine::audio`, `azora::engine`) are gone and their
  callers use the plain names; the platform layer, render, UI, the templates and
  Studio take `KeyCode`/`MouseButton`/`GamepadButton`/`GamepadAxis` instead of
  the removed `fin key…` constants.

### Found on the way, recorded in roadmap §1.1

Real literal arithmetic in a `Double` function is typed `Float` (`(if a then
1.0 else 0.0) - …`), the same shape as integer literal arithmetic; a `fin`
optional does not narrow after `!= null`; `Long(53) ->` in a `when` is read as
a payload pattern. From the investigation of the two §1.1 items the owner
listed earlier today: generic code can store one `T` in two owners (a pack is
then freed twice on LLVM), `b ?? 0` with `b: Cent?` gives `0` on LLVM, and a
wide literal where nothing types it is not checked against `Int`.

### Evidence

The full previous test suite with the native backends required.

- Compiler: **3,136 tests, 0 failures, 0 skipped** (3,121 at the last entry);
  AZLS **94, 0 failures**. New: `EnumValueTest` (12), `EnumValueExecTest` (3: the
  interpreter in debug and release, LLVM optimized and not, WebAssembly).
- The Engine, scratch copy (`azora build`): 8 of 31 members (7 before this
  work, which had refused `webgl.az`'s bracketed bridge). Every remaining
  diagnostic was already reported before, by this or another member; the
  input-constant and scope errors are gone. Templates checked with
  `tools/build.sh … check`: `app`, `game`, `game-ecs` clean (they were not);
  `game-runner`, `game-shapes`, `game-sidescroller-2d`, `game-tetris` now stop
  at the physics package's existing `Float`/`Double` and ownership errors;
  `game-racing`, `game-sidescroller-3d` (`scope "frame" {` in a function) and
  `ui-compose` (the removed `[receivers; captures]` lambda form) fail as before.
  Studio and the Launcher (`tools/build-window.sh`) compile and link.

## 2026-11-18 — literal arithmetic takes the declared type; lent 16-byte cells are freed

The owner asked for the two roadmap §1.1 items recorded after the RANGE_DIP
fixes: literal-only arithmetic ignoring the declared type, and the heap cell
that carries a 128-bit value through generic code never being freed.

### What changed

- **Arithmetic on literals alone is read as a lone literal is**: at the type of
  the place it lands in, every literal in it included. Integer arithmetic
  (`+ - * / %`, bitwise, shifts) takes an integer width (`fin x: Cent =
  4_611_686_018_427_387_904 * 8`, `fin c: Byte = 100 + 27`); real arithmetic,
  an `if` choosing between real literals included, takes a float type
  (`func f(a: Bool, b: Bool): Double = (if a then 1.0 else 0.0) - (if b then
  1.0 else 0.0)`). The resolver records the width where the expected type is
  seeded (bindings, globals, defaults, arguments, returns, assignments, a
  compound assignment's target, the other operand of a binary), checks every
  literal against it, and the IR reads each literal and operation at it. Where
  nothing names a type the literals are `Int`s, as before, so
  `println(4_611_686_018_427_387_904 * 8)` is still refused; integer arithmetic
  never becomes a float (`fin d: Double = 7 / 2` is refused, as before).
- **Compile-time evaluation** folds integer arithmetic only while it is exact in
  a `Long` (a `Cent` global of literal arithmetic folded to `0`), and a folded
  call keeps its declared numeric return type, as an `inline fin` keeps its
  own (`println(half())` with `half(): Long` was refused: the call folded into a
  bare literal an `Int` had to hold - also for `return x * 3 / 2` with a `Long`
  `x`, before this work).
- **A global's initializer is lowered at its declared integer width**, as a
  local's is: the interpreter held `fin big: Long = 3_000_000_000` as an `Int`,
  so `big * 3` printed `-3884901888`.
- **`b ?? 0` with `b: Cent?`** reads the fallback at `Cent`; LLVM printed `0`.
- **A 16-byte value lent to an erased `T` is freed.** The ownership pass makes
  the cell explicit (`__temporary((x as Any))`) for an argument the callee does
  not keep, or `__temporaryUnlessReturned` for one it may hand back; LLVM frees
  it after the call through its existing temporaries, after the result has been
  read; WebAssembly, which frees no other temporary yet, frees these cells.
  The interpreter's cast to `Any` kept only the low 64 bits; it keeps the value.
- **Kept, for the call-site convention**: a parameter a closure names (a
  lambda's `return x` had read as the function returning `x`, so the caller
  would have freed what the closure holds) and one passed to a function value.

### Found on the way, recorded in roadmap §1.1

A closure with a 16-byte parameter or result called through a generic function
type is wrong on LLVM and traps on WebAssembly; the backends print a `Double`
differently (`0.30000000000000004`, `0.3`, `0.3`); a cell a callee keeps is
still never freed (a pack, a closure, WebAssembly's `Cent?` - the cell lent to
`func<T> maybe(x: T): T?` is the optional it returns).

### Evidence

The full previous test suite with the native backends required.

- Compiler: **3,146 tests, 0 failures, 0 skipped** (3,136 at the last entry);
  AZLS **94, 0 failures**. New: `LiteralArithmeticExecTest` (2: the interpreter
  in debug and release, LLVM optimized and not, WebAssembly),
  `LiteralArithmeticTypingTest` (4), `WideCellOwnershipExecTest` (4: values on
  every backend, which arguments are lent, LLVM under AddressSanitizer and
  `leaks --atExit`, WebAssembly heap pages).
- `leaks --atExit` on 1,000 iterations of `id`, `first` and an ignoring generic
  function: 4,000 leaked cells before, 0 now. WebAssembly, 100,000 iterations
  of five crossings: 16 pages, as at start.
- The Engine, scratch copy (`azora build`): 8 of 31 members, as before; no
  literal-width diagnostic among the remaining ones.

## 2026-11-19 — 0.1 status re-measured; the release plan; value patterns; narrowing

The owner asked for the 0.1 roadmap brought up to date, a plan for the rest of
0.1, and work to continue on it.

### Status, measured

- The suite: 3,146 compiler tests and 94 AZLS tests, none failing (the
  2026-11-18 run; the build found both test tasks up to date with the sources).
  `VERSION_0_1_ROADMAP.MD`'s table said 1,519 tests with 75 failing; §9.1 is
  closed with the evidence, and the exit gate "zero failing tests" is marked
  met, held only while it holds on every platform (CI, §9.2).
- Every entry that looked stale was checked against the code and with probe
  programs on the interpreter, LLVM (`lli`) and WebAssembly (node), and marked
  *(re-checked 2026-11-19)*. Stale and now corrected: WebAssembly's `ForEach`
  runs; a variant or method WebAssembly cannot lower is a target error, not
  `(i32.const 0)` or the receiver; LLVM runs closures, `defer`, tuples and
  pointers; `Mutex`/`Atomic` exist (interpreter and LLVM; WebAssembly refuses
  them); one channel is left (std's `Channel<T>`, whose `receive` still
  asserts); `azora new` exists; AZLS has no `../Internal/Std` and no failing
  test; `AZLS_DIP.MD` is 1,899 lines. Still true: `launch { }` does not parse,
  `thread.az` only sleeps, `build-tool` reads TOML.
- New, found by the probes: the interpreter computes `Float` at `Double`
  precision (an untyped real literal is a `Float`); LLVM prints a real with
  `%g` in `println(x)` and `%.17g` in `"$x"`; WebAssembly's real text drops a
  small exponent (`0.1 / 1e10` prints `0.1`) and traps on an infinity; LLVM
  prints `<value>` for a type its printer does not know; `as?` from `Any` to an
  enum is `null` on the interpreter and does not assemble on LLVM or
  WebAssembly (`__dynCast` undefined); `Int? + Int` type-checks.
- §1.2's "generics: erasure or monomorphisation" was already decided (§12.2,
  A6). The three §1.1 items blamed on it are its consequences, and the first is
  OWNERSHIP_BORROWING_DIP §20's move rule, which the checker never applied to a
  type parameter.

### The release plan

§13 of the roadmap is now the plan: M1 no known miscompiles (eight ordered
items), M2 backend parity (a conformance suite, every degradation a target
error), M3 memory and ownership, M4 concurrency scope, M5 packages, M6 tooling
and documentation, M7 release mechanics (CI, the Engine 31 of 31, a release
candidate with the stable surface frozen), each with an exit check, and the
decisions it needs (R-1 to R-9). The owner decided R-8 and R-9 the same day.

### What changed

- **A plain call in a `when` expression is a value**, as it always was in a
  statement `when` (`SlotPatterns`): `Long(53) ->` and `UByte(255) ->` compare
  the converted literal. The parser had decided that any call with arguments
  destructures a payload. `Slot.Variant(x)` and `.Variant(x)` still
  destructure, and stay refused in an expression.
- **A function value has no text**: printing or interpolating one is refused
  (`cannot print a function value - a function has no text; call it and show
  what it returns`). It showed a host object on the interpreter, `<value>` or
  an address on LLVM, a table index on WebAssembly.
- **Optional narrowing (R-9, TYPE_DIP §2.1).** A `fin` or `let` local, or a
  parameter that is not an exclusive borrow, of type `T?` reads as `T` where a
  test proved it non-null: `if`/`else` branches, `&&`/`||` right operands, `if`
  expressions (and so guard `when`s), `while` bodies, and the rest of a block
  after an `if` one of whose branches cannot fall through. Tests are `x != null`
  / `x == null` under `&&`, `||`, `!`, parentheses. `var` and `val` (rebindable
  names) never narrow; a lambda body starts unnarrowed. One rule,
  `semantic/optional_narrowing.cpp`, applied by `TypeResolver` and `IrGenerator`
  at the same places; a narrowed read lowers as `.require()` does, without the
  guard; `take x` on a narrowed `x` empties the optional as `take
  x.require()` does; `x.require()`/`x.take()` still ask the optional itself
  (`KnownOptionalExecTest` keeps passing). A write through a narrowed copy (an
  `Int` lent as `a!`) is refused, since it would be lost; through a narrowed
  pack it reaches the optional's value. No optional narrowed before: an `Int?`
  only seemed to because compile-time evaluation had folded its producer into
  a literal.
- **Measured, then reverted:** enforcing §20 on type parameters stops 179
  std sites compiling (190 reports; some are one site seen from several
  importers). See R-8 below.

### Evidence

The full previous test suite with the native backends required.

- Compiler **3,151 tests, 0 failures, 0 skipped**; AZLS **94, 0 failures**.
  New: `WhenValuePatternExecTest` (interpreter debug and release, LLVM
  optimized and not, WebAssembly), `DisplaySpecTest.showingAFunctionValueIsAnError`,
  `OptionalNarrowingExecTest` (every backend: enum, pack, `String`, `Int`,
  early return, `||`, `else`, `!`, `if` expression, `while`, shadowing,
  `take`, a parameter, a write through a narrowed pack; refused: `var`, `val`,
  a capture, a fall-through `if`, a write through a narrowed `Int`).
- `azora test std`: 16 passed, 0 failed.

### R-8: started, then blocked on R-10

The owner chose the std policy for §20 (R-8): `take` where a value is
consumed, a `Clone` bound and `.clone()` where a new collection is made from a
borrowed one, `where T: Copy` only where a copy must be implicit.

- Done and kept: `where T: Copy` gives the `Clone` witness
  (`Witnesses.COPY`), and `IrGenerator.withImplicitCopy` clones an erased `T`
  that has it, so `Pair<T>(x, x)` under `where T: Copy` holds two values
  (`FoundationArgumentOwnershipExecTest.aCopyBoundTypeParameterDuplicatesThroughItsClone`:
  interpreter, LLVM under AddressSanitizer, WebAssembly). List and set
  literals and variadic constructors move their elements (`take
  elements[i]`); `Set`'s `has`/`contains` borrow (`T&`), as `Map`'s lookups
  already did (both experimental, so the stable listing is unchanged).
- Reverted again: the check itself. `Map.keys()`, `values()`, `entries()`,
  `putAll`, `getOrPut` and the sorted views copy out of a borrowed map, so
  they need `where K: Clone` / `V: Clone` - and they are spec members, which
  take no `where` clause, while an impl member may not demand more than its
  spec member. That is decision R-10 (roadmap §13).
- Found: the check cannot see a `T` reached through `self.field[i]`
  (`_entrySnapshot` builds entries that alias the map's keys and values,
  unflagged), and a `return` of a place the function does not own is not
  checked at all (`getOrPut` hands back `self.values[index]`). The 179 sites
  are a lower bound.
- WebAssembly cannot clone a `String` through the witness yet (a target
  error), so `where T: Copy` code given a `String` does not build there.

### Evidence (final)

- Compiler **3,152 tests, 0 failures, 0 skipped**; AZLS **94, 0 failures**;
  `azora test std` 16 passed.

## 2026-11-20 — R-10: a spec member may bound its spec's parameters; R-8's real size

The owner chose R-10: a spec member may carry a `where` clause.

### What changed

- **The parser reads a `where` clause on a spec member** (after its return
  type, before a provided body), joined with inline bounds on the member's own
  parameters: `spec Bag<E> { func &.firstArea(): Int where E: Shape }`.
- **An implementation may restate it and rely on it.** `boundMismatch`
  (`SymbolCollector`) counts the spec member's clause about the spec parameter
  an owner parameter is passed as, so `func &.firstArea(): Int where T: Shape`
  in `impl Bag<T> for Pile<T>` is accepted; demanding more is still refused,
  and the message now names bounding the spec member as a fix.
- **A call through a spec-typed value is decided for the receiver**
  (`checkSpecOwnerBound`, the spec counterpart of `checkOwnerBound`):
  `b.firstArea()` with `b: Bag<NoShape>&` is refused (`'E is Shape': NoShape
  does not implement Shape`), and generic code holding a `Bag<U>` must declare
  `U: Shape`.
- GENERICS_DIP §5.3 states the rule.

### R-8, re-measured with R-10

Re-applying §20's check shows R-8 is a std ownership redesign rather than a
sweep. Beyond the 179 hand-offs, about 90 accessors return a place they do not
own (`Map.get`, `getOrDefault`, `getOrPut`, list indexing, `first()`) - each
aliases a `T` as `Pair<T>(x, x)` did - and reads through `self.field[i]` are
not seen by the check (`_entrySnapshot` builds entries that alias the map's
keys and values). The accessors need decision R-11 (a borrow of the stored
value, or a clone under `Clone`). The check is reverted again; std is
unchanged from 2026-11-19.

Probing R-11: a borrowed accessor (`func &.at(i: Int): T&|self| =
self.items[i].&`) runs on the interpreter and LLVM. Found: on LLVM a generic
pack holding an array of a pack narrower than a slot (`Store<Pt>`, `Array<T>`
field) crashes under `lli` when read by value or through a borrowed optional
(`T&|self|?`); WebAssembly refuses the same program with GENERICS_DIP §21.2's
diagnostic (021.3). Recorded in roadmap §1.1.

### Evidence

The full previous test suite with the native backends required.

- Compiler **3,153 tests, 0 failures, 0 skipped**; AZLS **94, 0 failures**.
  New: `BoundPlacementTest.aSpecMemberMayBoundItsSpecsParameters` (a restated
  bound relied on; a concrete receiver, a spec-typed receiver and generic code
  refused). `anImplementationMayNotBoundItsTypesParameterBeyondTheSpec` expects
  the new message.

## 2026-11-20 (continued) — R-11: container accessors return borrows

The owner chose R-11: an accessor of a generic container returns a borrow of
the value it stores.

### What changed

- **Accessors borrow** (std): `Map.get` (`V&|self|?`), map `[]` (`V&|self|`),
  `SortedMap`'s `firstKey`, `lastKey`, `lowerKey`, `floorKey`, `ceilingKey`,
  `higherKey` (`K&|self|?`), `List` and `Set` `get` and `[]`, `Indexed.get`,
  `Deque.peekFront`/`peekBack`, `Slice` `[]` (`T&|self|`) - specs and every
  implementation. A borrowed `Int` or `String` reads as one in arithmetic,
  calls, bindings, `+=` and `??`, on every backend.
- **A borrowed optional result is a borrow** (`IrGenerator.borrowedRef`): a
  declared `V&|self|?` (as `T&` and `T& ?! E` already were) is not owned by
  the binding that receives it, for calls, spec method calls and
  `OwnershipCleanup`'s fresh-result analysis.
- **Fixed on the way, found by the first probe:** `HashMap<String, Pt>.get`
  crashed on LLVM. `get` returned the map's own `Pt` as a value the caller's
  binding owned, and the binding freed it (`__azora_free` read a drop function
  from a pointer into the map's storage). Both changes above are needed.

### Not done, and why

`getOrDefault`, `getOrPut` and `Guard.get` copy a stored value, so they need
`where V: Clone` (or `K: Clone`) on the member. Tried and restored: a member's
bound on its type's parameter gets no witness descriptor - a pack carries
descriptors only for its own declaration's bounds - so the clone panics `no
Clone witness` for a `K` and is refused on WebAssembly for a `V`. The
descriptor has to be passed at the member's call site from the receiver's
type (and through spec dispatch), as a function's own bounds are. That is the
next step of R-8, with the `Clone` copy-outs (`keys()`, `values()`,
`entries()`, `putAll`) after it. `getOrPut` still both stores and returns its
value until then.

### Evidence

The full previous test suite with the native backends required.

- Compiler **3,154 tests, 0 failures, 0 skipped**; AZLS **94, 0 failures**;
  `azora test std` 16 passed. New: `ContainerBorrowExecTest` (every backend,
  and LLVM under AddressSanitizer: `HashMap`/`LinkedHashMap`/`TreeMap` `get`
  of a pack, a borrowed `Int` in arithmetic and calls, `??`, `ArrayList`
  `get`/`[]` of a pack, map `[]`, `firstKey`, `floorKey`, `LinkedHashSet`
  `get`/`[]`, `Deque` peeks).

## 2026-11-20 (continued) — a member's bound on its type's parameter is described at the call site

The owner asked for the call-site witness descriptors R-8's `Clone`
copy-outs need.

### What changed

- **A member's bound on its type's parameter takes its descriptor from the
  call** (`IrGenerator.initMemberWitnesses`, `memberDescriptorArgs`,
  `specDescriptorArgs`). A pack carries descriptor fields only for its own
  declaration's bounds; a member asking more of a parameter the pack does not
  describe (`HashMap`'s `V`) now takes one hidden `Int` per such bound after
  its written parameters, read at each call from the receiver's declared type
  (generic code passes its own descriptors) or its resolved one. A bound on a
  parameter the pack does describe (`K: Hash`) keeps the pack's field, and the
  call records the extra need for the concrete type, so the dispatch has its
  operation. A member that implements a spec member with bounds on the spec's
  parameters (R-10) takes exactly the descriptors a call through the spec
  passes, in the spec's order, whether or not it restates them; the spec
  tables' signatures carry them, so the interpreter, LLVM and WebAssembly
  dispatchers forward them unchanged.
- **std:** `getOrDefault` (`where V: Clone`: a clone of the stored value or the
  default moved in), `getOrPut` (`where K: Clone`: stores, then returns a
  borrow of what it stored - it used to store and return the same value) and
  `Guard.get` (`where T: Clone`: a clone under the lock).
- **WebAssembly copies a `String` and a scalar through a clone**: a string is
  one block (its length, then its bytes); a number or `Bool` or `Char` is its
  own copy.
- **Found and fixed:** a generic function bounded `V: Clone` taking a
  `HashMap<K, V>` failed with `parenthesized tuple types were removed with
  'macro .Type'; write 'Tuple<K, V>'` - the variadic monomorphizer refused
  the maps' `(K, V)` constructor type (a valid tuple type) and named a type
  that does not exist; it rewrites the elements now.
- **Found, recorded (roadmap §1.1, the closure item):** on WebAssembly a
  generic member calling a `() -> T` closure given one with a pack result
  traps (`function signature mismatch`) - broader than the 16-byte case. It
  keeps `getOrPut` off WebAssembly.

### Evidence

The full previous test suite with the native backends required.

- Compiler **3,161 tests, 0 failures, 0 skipped** (with another session's
  `--export` library mode and its tests in the same tree); AZLS **94, 0
  failures**. New: `MemberWitnessExecTest` (`getOrDefault` of a pack and of
  `Int`/`String` values, through a `Map` value and from generic code, on every
  backend; `getOrPut` on the interpreter and LLVM).
- A run in between failed with dozens of missing-class errors: the other
  session rebuilt during it. Coordinated; not a defect.

## 2026-11-20 — Studio plugins: library builds, foreign function values, syntax

Studio loads plugins while it runs (no restart): a plugin is a package of
Azora sources that Studio compiles into a shared library and calls through
the address the loader gives - all in Azora, the OS's own `dlopen` and
`posix_spawn` included. The language work it needed, and what the owner asked
for along the way:

- `azora compile llvm --export=a,b` builds a library: no `main`, the exports
  keep their names (an alias when one comes from a sibling module), the
  loader runs the global initializers (`llvm.global_ctors`). Exports must have
  C signatures (`LibraryExportTest`). The native CLI's `compile` takes `-o`.
- `foreign (String) -> Int`: a C function at an address, made with
  `address as* foreign (…) -> R` and called like any function - the C ABI, no
  environment, never owned (`ForeignFunctionValueTest`).
- `scope = expr` after contracts; `using value then statement`; `impl pack Name`
  in a file with no `Name` declares the empty pack, its annotations on it
  (refused for an imported name); `::name(args)` calls a static of the expected
  type, as `.Name` names its member (PACK_IMPL_DIP §1, §2.4;
  LAMBDA_CONTEXT_CAPTURE_DIP §11; `Feature003SyntaxTest`, `UsingContextTest`).
  `:name` passes the binding of the same name (FUNCTIONS_DIP §1.3).
- **Found and fixed:** a library global only ever assigned was not injected
  (the injector ignored assignment targets); a `.Name` in one module and one at
  the same line and column in another shared their resolved type (roadmap §6.3);
  `if c then 0 else address` joined at the literal's `Int` and truncated a
  `Long`; `Array.add` copied the whole array each time (O(n²) - now `realloc`
  to power-of-two sizes: 200k appends 4.6 s → 0.3 s); std's `StringBuilder`
  held 16 parts at most and joined quadratically.
- **Found and fixed (roadmap §1.1):** a `Copy` place stored into a field or an
  element in a sibling module was not copied, and dangled - which is also what
  made assigning a pack-typed `threadlocal` look like a crash; a sibling
  module's method named like a string intrinsic was lowered as the intrinsic.

### Evidence

The full previous test suite with the native backends required.

- Compiler **3,178 tests, 0 failures, 0 skipped**; AZLS **94, 0 failures**.

## 2026-12-09 — numbers mean one thing on every backend; SIMD vectors; literals through generic calls

The owner asked for the language to behave identically, and be fast, on the
interpreter, LLVM and WebAssembly, and for a `std.simd` module like D's.

### What changed

- **`std.simd`** (SIMD_DIP.MD): `Byte16` … `Double4`, each a `bridge pack`
  the compiler knows by name; lane-wise operators, masks and `select`, `sum`
  and `dot` adding halves first, `min`/`max` keeping `self` on a tie or NaN,
  `sqrt`/`floor`/`ceil`/`trunc`, lane-by-lane `as`, `as*`. LLVM vectors,
  WebAssembly `v128` (256-bit shapes refused there), the interpreter lane by
  lane. Every shape derives `Clone` and `Copy`.
- **Real text** is one Azora function in std.core (`_doubleText`,
  `_floatText`: shortest round-trip, Burger–Dybvig) that LLVM and WebAssembly
  call; it is injected only into a compilation that has a backend, and kept
  only where a real is reached. The declarations a compilation injects belong
  to it, not to the injector all compilations in a process share.
- **Casts and arithmetic** (CAST_DIP §1.1, §1.3): real-to-integer `as`
  saturates (NaN `0`), `as*` checks sizes and reads bits, `Float` arithmetic is
  single precision on the interpreter, a shift count outside the width panics
  (traps on WebAssembly), `log`/`log2`/`exp2`/`fmod` follow C on the
  interpreter.
- **Literals through generic calls:** a type parameter only literal
  arguments bind takes its type from where the result lands -
  `fin d: Double = same(1.0 / 3.0)` is `same<Double>`, as is
  `n < same(5000000000)` with `n: Long` - and a literal argument is computed
  at the type parameter's bound width (`same<Double>(1.0 / 3.0)` divided
  `Float`s before). A literal still states no width of its own: no suffixes.
- **Found and fixed:** `List`'s `[]` returned the stored element by
  ownership from generic code (`func<T> first(values: List<T>&): T =
  values[0]` compiled and double-freed a 16-byte cell natively); it is
  refused unless `T: Copy` (then copied) or the result is a borrow
  (`T&|values|`). Sibling `for` loops whose variables share a name but not a
  type shared one WebAssembly local (validation failed). `toString(x)` was
  missing on WebAssembly; `"sum " + 3.75` did not compile there; `Long? = 5`
  and `Double? = 2.5` were refused.
- **Found and fixed:** a tuple component wider than an erased slot (`Cent`,
  `UCent`, `Quad`, a vector) sat in place in a concrete tuple but in a cell in
  a generic one, so `func<T> both(a: T, b: T): (T, T) = (a, b)` with `Cent`
  printed garbage natively and on WebAssembly. Every tuple now holds such a
  component in a cell, as any erased slot does (and its optional as an `Any?`
  natively), so concrete and erased code share one layout again (A3).

### Not done

- `std.math`'s unbounded `max`/`min` with `Double` or `Long` arguments is
  refused on LLVM ("cannot apply GT to Any").
- WebAssembly exports every function, not only the program's entry.
- A tuple literal does not copy a lent `Copy` value it stores through an `if`:
  `func<T: Copy> f(a: T, p: Bool): (T?, Int) = (if p { a } else { null }, 7)`
  keeps the caller's temporary, which the caller frees after the call (a pack
  field gets `__witness_clone` there). Natively the tuple then reads freed
  memory, for a `Copy` pack as for a `Cent`.
- Native tuples are never freed, nor now the cells of their wide components.

### Evidence

`tools/run-tests.sh`: **143 unit tests, 3,844 cases (also together in one
process), 19 programs on all three backends, `azora test std` 17 passed - 0
failures.** New: `tests/runs/reals`, `nullables`, `shifts`;
`InferredGenericCallExecTest/aLiteralArgumentTakesTheWidthTheResultLandsIn`,
`LiteralArithmeticTypingTest/aGenericCallReadsItsLiteralsAtTheResultWidth`
(and `-2`), `everyLiteralMustFitTheWidth-4`/`-5`,
`ContainerBorrowExecTest/aListElementLeavesByCopyOrByBorrow` (and `-2`).
The tuple fix: `tests/runs/tuples` (`Cent`, `UCent`, `Double2` and `Float4`
through `(T, T)`, a `List<T>` element, a tuple given to and kept by generic
code, `T?` components), the same on all three backends; 20 programs, 0
failures.

## 2026-12-09 (continued) — sin, cos, tan, exp, log, pow and atan2 correctly rounded on every backend

On WebAssembly `cos(0.5)` printed 0.8775825618903734, while `azora run` and a
native build printed the correctly rounded 0.8775825618903728. WebAssembly had
its own Taylor series, and the other two used the C library, whose results
also differ from platform to platform. The owner chose one correctly rounded
routine on every backend in place of libm, starting with these seven
functions.

### What changed

- **One routine, three backends** (COMPILER_INTRINSIC_DIP §2.2):
  - The routines are written once in a small kernel language
    (`backend/rounded_math_kernels.cpp`): f64/i64/bool locals, `if`, `while`,
    tables and multi-value returns.
  - `backend/rounded_math.cpp` parses it once. The interpreter evaluates it.
    WebAssembly and LLVM get it translated operation for operation, with no
    fused multiply-add and no reassociation, so all three compute the same
    bits.
  - Each routine has a table-driven fast path in double-double with a proven
    error bound, then a rounding test, and an exact double-double path
    (about 100 bits) for the arguments the test cannot decide.
  - Reduction is a four-part π/2 below 2^20 and Payne-Hanek above. Subnormal
    results are rounded once. Whole-number powers are computed exactly where
    they fit, so `pow(3, 34)`, a tie, rounds to even.
  - The tables and constants come from `tools/rounded-math-tables.py`
    (Python's `Decimal` at 520 digits, no libraries).
- **Interpreter:** `Machine::callExtern` sends `sin`, `cos`, `tan`, `exp`,
  `log`, `pow`/`powr` and `atan2`, mangled or not, to
  `RoundedMath::evaluate`.
- **WebAssembly:**
  - The seven call `$rm.<name>`. Their tables are a data segment after the
    string constants, below the heap.
  - `rt.soft_sin`, `soft_cos`, `soft_tan`, `soft_atan2`, `soft_pow` and the
    `rt.vha_*` series are gone.
  - `rt.soft_exp` and `rt.soft_log` remain for the functions built on them.
- **LLVM:**
  - Calls go to `@rm.<name>`, defined in the module, and libm is not
    declared for them.
  - The mangled `__vha_sin` and `powr` call the same routine.
  - A `bridge .C func cos(…)` gets it too, as it already did in the
    interpreter's table, so a program prints the same digits however it runs.
- **`std.math`:** the seven are documented as correctly rounded. `scope vha`
  says that both tiers name the same routines today.
  `WasmCodegenExecTest/vhaTrigIsMoreAccurateThanTheDefault` checked something
  that is no longer true, and is now `vhaTrigNamesTheCorrectlyRoundedRoutine`.

### Cost against libm, measured

Nanoseconds a call, on this machine. Native is `clang -O1` against the system
libm; WebAssembly runs under node against `Math.*` where one exists.

| function | native | libm | WebAssembly | `Math.*` |
|---|---|---|---|---|
| `sin` | 20.8 | 2.8 | 22.5 | 19.4 |
| `cos` | 20.9 | 2.8 | 34.1 | — |
| `tan` | 27.1 | 3.4 | 44.1 | — |
| `exp` | 12.7 | 2.4 | 31.9 | 21.5 |
| `log` | 14.7 | 2.8 | 30.5 | — |
| `pow` | 47.8 | 7.8 | 44.5 | — |
| `atan2` | 25.5 | 6.5 | 52.0 | — |
| `sin` near 10^6 (Payne-Hanek) | 81 | 5.7 | | |
| `sin(1e300)` | 86 | 6.5 | | |

Natively the routines cost 4 to 8 times libm, and 13 to 14 times for huge
arguments. On WebAssembly they cost 1.2 to 1.5 times node's `Math`, where node
has the function. The interpreter walks the kernel's tree, at 1 to 2.5 µs a
call: `sin` 1.6, `exp` 0.95, `log` 1.2, `pow` 2.5, `atan2` 1.7.

### Not done

- **The other eleven functions:** `asin`, `acos`, `atan`, `sinh`, `cosh`,
  `tanh`, `cbrt`, `log2`, `log10`, `exp2` and `hypot` still use the C library
  natively and interpreted, and approximations on WebAssembly. They are the
  next step.
- **Proof of rounding:** correct rounding is proven to the exact path's
  precision only. A result within about 2^-100 of a rounding boundary is not
  decided by the proof. The hardest double-precision arguments known lie
  closer than that, so a few may round the wrong way, though the same way on
  every backend. A third, triple-double level would close it.
- **`pow` ties:** `pow` does not detect an exact tie for a fractional
  exponent, such as `(z·z)^1.5`.
- **Interpreter speed:** the interpreter would be several times faster with
  the kernel compiled to flat code instead of walked.
- **Found, not fixed here:** a `Double!` or `Int!` parameter does not write
  back on WebAssembly. `func setTo(target: Double!, value: Double) { target =
  value }` called with `var x = 1.0` and `2.0` prints 2.0 interpreted and
  natively, and 1.0 on WebAssembly.

### Evidence

`tools/run-tests.sh`: **144 unit tests, 3,873 cases (also together in one
process), 21 programs on all three backends, `azora test std` 17 passed - 0
failures.** Eleven cases were re-recorded:

- Their calls now go to `rm.<name>`, and their tables are added.
- `pow` is no longer imported from the WebAssembly host in
  `Tier3FfiTest/bridgePowTwoArgs` and `WebsiteExamplesTest/ch33_bridge_pow`.
- What every case prints interpreted is unchanged.

- **`tests/runs/math`:** 214 results print the same on all three backends,
  and every one matches a 1,200-digit reference (Machin's π, `Decimal`
  series, exact `Fraction` powers). The arguments are small, next to π/2,
  huge (to 1.8e308), negative, subnormal and special, plus results that
  overflow or turn subnormal, `pow`'s C99 cases and `atan2`'s quadrants.
- **Before the integration:**
  - The evaluator matched the prototype on 4 million arguments a function.
  - 21,000 random arguments and 2,400 that reach the exact path were
    correctly rounded against `bc` and `Decimal`.
  - 4,092 special values agreed with C99 Annex F.
  - Over 1.4 million mixed arguments, the LLVM build at `-O1`, WebAssembly
    under node and the evaluator agreed bit for bit.

## 2026-12-10 — all eighteen math functions correctly rounded on every backend; pow ties

The other eleven now run the shared routine too: `asin`, `acos`, `atan`,
`sinh`, `cosh`, `tanh`, `cbrt`, `log2`, `log10`, `exp2` and `hypot`. Before,
they used the C library natively and interpreted, and approximations on
WebAssembly. Checking them turned up two defects in the first seven.

### What changed

- **Eleven routines** in the kernel language (COMPILER_INTRINSIC_DIP §2.2):
  - `asin` and `acos` are arc tangents of `x / sqrt(1 - x^2)`, with the root
    in double-double.
  - `atan` is `atan2(x, 1)`.
  - `sinh`, `cosh` and `tanh` come from `e^|x|`, with their own series below
    1/8.
  - `exp2`, `log2` and `log10` reuse the `exp` and `log` paths, times ln 2,
    1/ln 2 or 1/ln 10 in double-double.
  - `cbrt` starts from a degree-4 guess, takes two Newton steps and a third in
    double-double.
  - `hypot` takes a double-double square root. Near a midpoint it decides
    exactly with Shewchuk's expansion arithmetic, so the tie
    `hypot(2^27 + 1, 2^53 + 2^27)` rounds to even.
- **The kernel language has `sqrt`:** IEEE's correctly rounded square root,
  `std::sqrt` in the interpreter, `f64.sqrt` and `@llvm.sqrt.f64`. LLVM
  declares the intrinsic once when a routine uses it.
- **Interpreter:** the C library calls for the eleven are gone.
- **WebAssembly:** `rt.soft_exp`, `rt.soft_log` and the inverse-trigonometry
  and `hypot` approximations are gone, and no software math is left besides
  the shared routine. All eighteen call `$rm.<name>`.
- **LLVM:** all eighteen call `@rm.<name>`, and none of them declares libm.
- **The exact paths were shorter than documented.** Measured, they carried
  2^-84.4 (`atan`), 2^-85.3 (`exp`), 2^-86.9 (`cos`), 2^-91.6 (`log`) and
  2^-91.9 (`sin`), not the ~2^-100 claimed: their series stopped too early.
  They now run to r^27 (`sin`), r^26 (`cos`), r^22 (`exp`), t^25 (`atan`) and
  s^41 (`log`). Every exact kernel now measures 2^-104 or better (`log`
  2^-103.9).
- **`pow` defects fixed:**
  - `pow(MAX, 0.5)` rounded the wrong way. It lies 2^-109 from a midpoint,
    past the exact path. `pow(x, 0.5)` is now `sqrt(x)`.
  - Exact ties for a fractional exponent rounded at random:
    `(t^2)^1.5 = t^3` came out wrong for 580 of 1,176 odd `t` near 2^18. A tie
    `x^(n/2^k)` needs `x = c^(2^k)` for a `Double` `c`. The exact path now
    takes exact square roots while they stay exact, and rounds `c^n` as a
    whole-number power.
- **Tests:**
  - `tests/runs/math` gains 38 arguments for the ten one-argument functions,
    eleven hypotenuses (one a tie) and seven `pow` ties. That is 612 results,
    printed identically by all three backends. Each is checked against an
    exact value or a 1,300-digit one.
  - Eleven recorded cases were re-recorded:
    - `WasmCodegenExecTest/softwareExpAndLog`;
    - `WasmCodegenExecTest/softwareInverseTrigAndHypot`;
    - nine whose embedded runtime changed.

    The printed results are the same. The two `software…` cases now call
    `$rm.*` and no longer declare libm.
- **Docs:** the `std.math` functions, `scope vha`, COMPILER_INTRINSIC_DIP §2.2
  and BRIDGE_DIP §5.

### Evidence

- **Random arguments:** 1,728,000 results, half of them through the exact path
  forced on, every function, 4 seeds; an earlier run of 1.76 million for the
  eleven; 120,000 more of `pow` after the tie fix. None wrong.
  - Ties and near ties were drawn on purpose: thresholds, Pythagorean
    midpoints, subnormals, `pow` of perfect powers.
  - The references are exact fractions where the value is algebraic, and
    `Decimal` precision raised until the rounding settles otherwise.
  - The checker flagged all 1,940 planted one-ulp errors.
- **Ties:** 3,873 constructed `x^(n/2^k)` cases, 1,299 of them exact
  midpoints, some subnormal: all right, against 533 wrong before the fix.
  20,000 near ties `(1 + j·2^-52)^y` were right before and after.
- **Bit for bit:** 475,873 results were identical between the interpreter's
  evaluator, native code at `-O1` and `-O3`, and WebAssembly under node.

### Cost against libm, measured

Nanoseconds a call, on this machine. Native is `clang -O1` against the system
libm, each called through a function pointer. WebAssembly runs under node
against `Math.*` (`2 ** x` for `exp2`), each called from JavaScript. The
interpreter column is the evaluator alone, in µs.

| function | native | libm | × | WebAssembly | `Math` | × | interpreter |
|---|---|---|---|---|---|---|---|
| `sin` | 20.8 | 2.8 | 7.5 | 22.6 | 15.4 | 1.5 | 1.3 |
| `cos` | 20.9 | 2.8 | 7.4 | 34.3 | 20.3 | 1.7 | 1.4 |
| `tan` | 27.2 | 3.4 | 8.0 | 44.4 | 23.1 | 1.9 | 1.9 |
| `asin` | 41.2 | 4.3 | 9.6 | 60.1 | 16.8 | 3.6 | 2.4 |
| `acos` | 45.1 | 3.7 | 12.3 | 61.9 | 16.3 | 3.8 | 2.4 |
| `atan` | 22.0 | 3.9 | 5.6 | 41.6 | 17.9 | 2.3 | 1.7 |
| `atan2` | 25.5 | 6.5 | 3.9 | 52.2 | 28.1 | 1.9 | 1.8 |
| `sinh` | 28.1 | 3.9 | 7.1 | 56.1 | 34.7 | 1.6 | 1.7 |
| `cosh` | 26.2 | 3.8 | 6.9 | 54.0 | 29.0 | 1.9 | 1.6 |
| `tanh` | 29.4 | 4.0 | 7.3 | 54.6 | 34.1 | 1.6 | 1.8 |
| `exp` | 12.7 | 2.4 | 5.3 | 35.4 | 26.2 | 1.3 | 1.0 |
| `exp2` | 17.0 | 2.2 | 7.8 | 40.6 | 60.2 | 0.7 | 1.2 |
| `log` | 14.7 | 2.8 | 5.3 | 34.8 | 25.2 | 1.4 | 1.2 |
| `log2` | 20.3 | 2.8 | 7.3 | 43.5 | 27.0 | 1.6 | 1.6 |
| `log10` | 20.3 | 2.8 | 7.3 | 44.7 | 32.6 | 1.4 | 1.6 |
| `pow` | 39.8 | 7.8 | 5.1 | 72.2 | 62.9 | 1.1 | 2.6 |
| `cbrt` | 12.4 | 2.3 | 5.3 | 38.5 | 27.1 | 1.4 | 0.9 |
| `hypot` | 9.3 | 1.9 | 5.0 | 39.2 | 22.9 | 1.7 | 1.1 |
| `sin` near 10^6 | 81.0 | 5.7 | 14.2 | | | | |

Natively the routines cost 4 to 12 times libm, and 14 times for huge
arguments. On WebAssembly they cost 1.1 to 1.9 times node's `Math`, 2.3 to 3.8
times for `atan`, `asin` and `acos`, and `exp2` is faster than `2 ** x`. The
interpreter walks the kernel's tree, at 0.9 to 2.6 µs a call.

### Not done

- **Proof of rounding:** correct rounding is proven to the exact path's
  precision, about 2^-104. A result closer than that to a rounding boundary,
  and not exactly on it, is not decided by the proof. The hardest
  double-precision arguments known lie closer, so a few may round the wrong
  way, though the same way on every backend. A triple-double level would
  close it.
- **Hyperbolic functions:** `std.math` does not declare `sinh`, `cosh` or
  `tanh`. Only a `bridge .C` reaches them.
- **`vha`** names the same routines as the default tier. Its accuracy promise
  is now the default's.
- **`round`, `fmin` and `fmax`** under a `bridge .C` disagree between
  backends. `round(2.5)`, `round(-0.5)` and `fmin(NaN, 1)` print
  `2.0 -0.0 NaN` interpreted and on WebAssembly, but C's `3.0 -1.0 1.0`
  natively. WebAssembly maps them to `f64.nearest` and `f64.min`.
