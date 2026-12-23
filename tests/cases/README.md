# Test cases

One directory per case, run by `tools/run-cases.sh` (the hidden command `azora __case`).
A case holds what the compiler is given and, in `expected/`, everything it answers. It
passes only when every output is byte for byte the recorded one.

    tools/run-cases.sh                           every case
    tools/run-cases.sh codegen/TestMethodTest    one suite, or one case
    tools/run-cases.sh --show …                  also the first differing line of each output
    tools/run-cases.sh --update …                write the answers as the expected ones
    tools/run-cases.sh --together …              many cases in one process, to show state
                                                 one compilation leaves for the next
                                                 (under BUILD=asan, with no allocation
                                                 stacks: see run-cases.sh)

`expected/` is generated and not in git, which holds only what we wrote: the sources,
the options and the libraries. So a fresh clone has nothing to compare with. Run
`tools/run-cases.sh --update` once **before** changing the compiler, and again after
pulling a change to it.

After an intended change, read what differs with `--show`, then run with `--update`.

## Inputs

`input.az` is the source. `options.txt` says what is asked of it: one option per line, its
values after tabs. Without the file the case is a release compile of `input.az` alone.

| Option | Meaning |
|---|---|
| `kind` `compile` | Compile `input.az` for both targets (the default). |
| `kind` `parse` | The source alone, without a library: its tree and what the validator says of it. |
| `kind` `analyze` | Analyze source snapshots as an editor does. |
| `release` `false` | Do not optimize. |
| `debug` `true` | Instrument statements for a debugger. |
| `warnings-as-errors` `true` | |
| `report-experimental` `true` | |
| `define` *name* *value* | A `-D` build flag. |
| `export` *name* | A function the library build exports. |
| `library` *path* | A library source: `libraries/1.az` is the first, and so on. `library-unchecked` leaves out the check that the path agrees with the module. |
| `run` `ir`\|`optimized` *arguments…* | Interpret the program, and its tests, before or after optimization. |
| `run-order` `any` | The program's tasks write as they are scheduled: compare the lines of `run.txt` in any order. |
| `ir-backend` `llvm`\|`wasm` | Also generate that target from the IR before optimization. |
| `analyze` `true` | For `parse`: go on to semantic analysis and IR, still without a library. |
| `source` *id* *uri* *path* *version* *kind* | For `analyze`: a snapshot; `sources/1.az` is the first. |
| `root` *id*, `mode` `BUILD`, `maximum-diagnostics` *n* | For `analyze`: the rest of the request. |

`tests.txt` names the test a case was first recorded from, in the compiler's
earlier test suite; a case written by hand has none. A change is made with `--update`
and reviewed, and a case whose verdict changes on purpose loses its `tests.txt` and is
renamed for what it checks.

## Outputs

| File | What it holds |
|---|---|
| `result.txt` | Success or failure, errors, warnings, every diagnostic with its fixes, why a target has no output, and SHA-256 digests of what is derived or long: the full dump of each tree, and the WebAssembly host and binary. |
| `ir.txt`, `optimized-ir.txt` | The IR as `azora compile ir` prints it. |
| `llvm.ll`, `wasm.wat` | The targets' text. |
| `ir-llvm.ll`, `ir-wasm.wat` | The same from the IR before optimization, when asked for. |
| `run.txt` | What the interpreted program wrote and how it ended, and each `test` block's result. |
| `ast.txt`, `analyzed.txt` | For `parse`: the tree as parsed, and after semantic analysis, as `azora compile ast` prints one; or why it does not parse. |
| `analysis.txt` | For `analyze`: the protocol line, the hover, definition and completions at each identifier, and every semantic fact. |

## Adding a case

Make the directory with `input.az` (and `options.txt` when it needs one), run
`tools/run-cases.sh --update <directory>`, and read the outputs: they are what the case
checks from then on. Commit the case without them.

The files of `std/` are not cases, since a copy of one would go stale: `azora test std
--strict` compiles each and runs its tests. Whole programs that are assembled, linked and
run are in `tests/runs` (`tools/run-programs.sh`), and tests of the compiler's parts in
`tests/unit` (`make unit`). `tools/run-tests.sh` runs all four.
