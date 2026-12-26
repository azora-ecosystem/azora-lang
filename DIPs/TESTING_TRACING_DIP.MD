# Azora Testing and Tracing - DIP Implementation Profile

> Status: **implemented**, except where marked. Tests run under the interpreter
> and natively; §6 is what stands between this and a runner you would depend on.

A test is a named block in the file it tests. There is no test framework, no
registration, no separate test source root, and no assertion library - a test is
a block, and `assert` is the language's own statement.

```azora
test "duration normalizes overflow" {
    fin value = duration(2, 1500000000)
    assert value.seconds == 3 panic "overflow must carry into seconds"
}
```

The standard library relies on this heavily: `std/serializer.az` alone carries
56 of them, beside the code they test.

---

## 1. `test`

```azora
test "name" { … }
```

A top-level declaration. The name is a **string literal**, not an identifier, so
it can say what it means rather than what an identifier permits.

A test body is an ordinary block: any statement, any declaration in scope. It
fails when an assertion inside it fails, and passes otherwise - there is no
"expected" mechanism and nothing to return.

### 1.1 `.This` and `.All`

```azora
test "a" { … }              // .This, the default
test "b" { … }
test .All "everything"      // runs a and b as one test
```

`.This` runs only that body. `.All` aggregates **every `This` test in the same
source file** into a single test, in declaration order.

`.All` is the only form allowed to omit its body - an aggregate usually has
nothing of its own to do. When one is present the individual tests **disappear
from the run**: `IrGenerator` emits the aggregate and drops the `This` tests
rather than emitting both, so a file with an `.All` reports one result.

A failure stops the aggregate. Its result keeps the aggregate name and
includes `failed child: <name>` alongside the failure message, even when a
helper called by the child fails. An error in the aggregate's own body has
no child label. Filtering and result counts use the aggregate name.

### 1.2 `test scope` - declarations only tests may use

A fixture is code the tests need and the program must not reach. `test scope`
is the visibility rule that says so:

```azora
test scope {
    func fixture(): Int { return 7 }
}

test "the fixture is reachable from a test" {
    assert fixture() == 7 panic "fixture should be usable from a test"
}
```

Whatever is declared inside is ordinary code - packs, enums, specs, functions,
values, `impl`s - with annotations and all. It exists only while the tests are
compiled: `azora test` and `azora check` see it, `azora run`, `azora compile` and
`azora build` leave it out together with the tests themselves, so a fixture costs
a build nothing and an `@Component` written for a test is no component of the
program. It is not a namespace either: the names stay unmangled, so a test calls
`fixture()` and not `test__fixture()`.

Reaching one from the program is an error, in a build and in the tests' own
compile alike - a function, a value, a type, a static member of a type, and a
method the scope adds to a type of the program:

```
func main() { fin unused = fixture() }
// 'fixture' is declared in a 'test scope' and can only be used from a test in this file
```

A test-scope member may use its siblings, since it is already test-only: a
function, a method, the default of a field and the initializer of a value. So may
generic code of the program that a test calls with a type of its own.

#### Reach

The ordinary `exposed` / `protected` / `confined` ladder bounds which tests can see
it, and a bare `test scope` is file-local rather than public - the opposite
default to an ordinary declaration, because a fixture is local until it says
otherwise:

| form                   | visible to               |
|------------------------|--------------------------|
| `test scope`           | tests in this file       |
| `confined test scope`  | tests in this file       |
| `protected test scope` | tests in this folder     |
| `exposed test scope`   | tests in any file        |

A file imported by another gives its tests and its file-local fixtures to nobody:
two files may both declare a `TestBody`. One that declares fixtures for others
says so, and their tests import it like anything else:

```azora
// solids.az
exposed test scope {
    func testBox(center: Vec3, half: Vec3): Solid = …
}
```

A `test scope` may not nest inside another - the inner one would say nothing the
outer has not already said.

- ⬜ **The folder is not checked.** `protected test scope` reaches the tests of any
  file, as `exposed` does; "this folder" waits on the same module-system check
  that `protected` waits on (`MODULES_REALMS_DIP.MD` §5.1)

---

## 2. `assert`

Covered in full by `CONTRACTS_ASSERTION_DIP.MD`; what matters here is that the
test framework **is** the assert statement:

```azora
assert condition panic message
```

A failing assertion raises, the runner catches it, and the message becomes the
test's failure text. That is the whole protocol - which is why there is no
`assertEquals`, no matcher vocabulary, and nothing to learn beyond the language.

For a direct comparison of numbers, strings, characters, booleans or simple
enums, the failure includes the compared values. For example, a failed
`assert count == 3 panic "wrong count"` can say `wrong count (2 == 3)`.
The operands are evaluated once, left to right. The message and formatting
run only on failure. Compound conditions and user-defined comparisons keep
the supplied message.

---

## 3. Running them

```
azora test <file.az>
azora test <directory>
azora test <file.az> --llvm
azora test <directory> --filter "duration" --strict
azora test --project <directory> --filter=greeting --llvm --azon
```

A directory is walked recursively for `.az` files, in sorted path order.

All three engines accept `--filter <text>` or `--filter=<text>` for files,
directories, projects and workspaces. The filter is a case-sensitive substring
of the declared test name. Compilation still checks the entire file. Only
matching blocks run, in declaration order. An aggregate is selected by its
own name and runs all its children together.

The default output gives one line per test.

```
✓ std/time.az :: duration normalizes positive nanosecond overflow
✗ std/time.az :: instant serializer uses canonical ISO text
    Assertion failed: Instant serializer wire form changed

12 passed, 1 failed
```

With `--azon`, stdout carries a single AZON document. The test records are
in execution order. Each file error includes the file, reason and a list of
diagnostics. An example with one passing test follows.

```azon
version: 1
passed: 1
failed: 0
filesFailed: 0
tests: [
  { file: "src/main.az" name: "greeting" passed: true message: null }
]
fileErrors: []
```

`--list` compiles through IR discovery and prints the matching names without
running test bodies or invoking the native linker. An AZON listing contains
`listed`, `filesFailed`, `tests` and `fileErrors` alongside the version.
Each test record contains only `file` and `name`. Filtering and the exit
rules for compile errors apply to discovery too.

### 3.1 Execution backends

| flag      | runs                                        |
|-----------|---------------------------------------------|
| (default) | the interpreter                             |
| `--llvm`  | compiled natively through `clang`, per test |
| `--wasm`  | compiled to WebAssembly, per-test Node.js process |

`--llvm` is what makes the test suite a parity check rather than an interpreter
check: the same `test` block, the same assertions, a different backend. If no
`clang` is present, or the IR carries no test symbols, that file is reported as
unrunnable rather than silently skipped.

`--wasm` exports the selected IR blocks as functions, assembles one module
per file and starts each test with fresh memory and globals. A trap fails
that test. Other selected tests still run. An unavailable runtime, an
unsupported operation, or an assembly error fails the selected tests with
the reason. Node.js is found as `node` on PATH or via `AZORA_NODE`. The
runtime limit is 120 seconds per test. `--llvm` and `--link` conflict with
`--wasm`. The `--list` path uses no external runtime.

### 3.2 Exit codes

A failing assertion always fails the run. A compile error fails a project
or workspace run and fails a file or directory run under `--strict`.
A filter that selects no tests exits with status 1. An empty, missing or
repeated filter is a usage error (status 2).

That asymmetry is deliberate and worth knowing: many test files exercise
features that do not compile yet, so a plain `azora test` over the tree reports
them without turning the whole run red. `--strict` is what CI should use.

- ⬜ CI does not currently use it, because there is no CI (§9.2 of the roadmap)

### 3.3 Compilation mode

Tests use the default lowering unless `--release` is requested. In release
mode, all three engines consume the optimized IR and the LLVM runner also passes
`-O2` to clang. The file, directory, project and workspace runners accept
the same selection and reporting options. Combining `--debug` with
`--release` is a usage error.

---

## 4. `trace`

```azora
trace "reached here"                 // [DEBUG] reached here
trace .Warn "falling back"           // [WARN] falling back
trace { "computed: ${value}" }       // [DEBUG] computed: 42
```

A diagnostic print carrying a `LogLevel`. Output defaults to
`[LEVEL] message` on stdout. The block form binds the level as its receiver.

```sh
azora run main.az --trace-level warn --trace-sink stderr
azora build --release --trace-level off
```

`build`, `compile`, `run` and `test` accept both options. The minimum
level follows declaration order, from `debug` (default) through `info`,
`warn`, `error`, `critical` and `todo`. A trace without a level is Debug.
`off` removes runtime traces, including evaluation of their levels.
A threshold evaluates a computed level once and skips the message when
the level is too low. Type checking still applies.

The sink is `stdout` or `stderr` (the generated WebAssembly host uses
`console.error` for stderr). It leaves ordinary output, assertion failures
and compile-time `inline trace` diagnostics alone.

- ⬜ **No structured output.** The message is a string; nothing carries fields,
  a timestamp, or the source location

### 4.1 `inline trace`

```azora
inline trace "specialising for ${Ty}"
```

The compile-time form: it prints while the compiler runs, which is how a
metaprogram reports what it is generating. It disappears from the output
program.

---

## 5. `panic`

```azora
panic "unrecoverable"
inline panic "unreachable at compile time"
```

`panic` aborts. It is not catchable and not an error in the `T ?! E` sense - the
distinction between "this program is wrong" and "this operation failed" is the
distinction between `panic` and an error set.

`inline panic` fails the compile.

---

## 6. What is missing

The gap between this and a runner worth depending on.

- ⬜ **No assertion diagnostics.** `assert a == b` reports the author's message,
  never the operand values (§2). This is the first thing to fix - everything
  else here is convenience by comparison
- ⬜ **No setup or teardown**, and no fixtures. A test that needs a prepared
  world builds it inline, every time
- ⬜ **No parametrised tests.** `inline for` over a compile-time list could
  generate them, and nothing tries
- ⬜ **No timing.** Nothing reports how long a test took, so a slow suite has no
  way to be diagnosed
- ⬜ **No skip or expected-failure marker.** A test for an unimplemented feature
  can only be commented out
- ⬜ **Tests are not isolated.** They share one interpreter and one global
  scope, in declaration order, so one test's globals are visible to the next
- ⬜ **No coverage.** Nothing measures which code the suite reaches
- 🟨 **WASM parity** is tracked in the [test report](../ROADMAPs/WASM_TESTS.md).

---

## 7. Rules

1. A `test` is a top-level declaration whose name is a string literal.
2. A test passes unless an assertion in it fails.
3. `.This` is the default and runs its own body. `.All` aggregates every `This`
   test in the same file and suppresses them individually.
4. `.All` is the only form that may omit its body.
5. `assert` is the whole assertion mechanism; the runner turns a raised
   assertion into a failure with its message.
6. `azora test` runs the interpreter by default and native code under `--llvm`.
7. The exit status follows the rules in §3.2, including for AZON reports.
8. `trace` prints `[LEVEL] message` unconditionally. `inline trace` prints at
   compile time and leaves nothing behind.

---

## 8. Related

- `CONTRACTS_ASSERTION_DIP.MD` - `assert`, `inline assert`, and contracts
- `CTCE_DIP.MD` - `inline trace` and `inline panic`
- `ROADMAPs/VERSION_0_1_ROADMAP.MD` §9 - the 75 failing tests and the CI gap
