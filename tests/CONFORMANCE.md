# Backend conformance

Run `tools/run-programs.sh` for the whole suite, or name directories below
`tests/runs`. Pass `--errors-only` first to check just target diagnostics.
An external compiler or adapter can run the same fixtures without building
this repository.

```sh
AZORA_TEST_COMPILER=/path/to/adapter tools/run-programs.sh numbers shifts erased-text
AZORA_TEST_COMPILER=/path/to/adapter tools/run-programs.sh --errors-only
```

The runner calls the executable from `tests/runs`. A third-party adapter
can translate its own command names, target diagnostics and exit codes to
this interface. Each directory provides `main.az` and `stdout.txt`.

| Invocation | Contract |
|---|---|
| `run main.az [args…]` | Execute, writing program output to stdout. |
| `check main.az` | Return success for valid programs, including those that fail at runtime. |
| `compile llvm main.az -o out.ll` | Write LLVM IR for clang. |
| `compile wasm main.az -o out.wasm` | Write the module and `out.host.js` for the Node harness in the runner. |

A default case runs all three ways. `ways.txt` selects applicable executions.
`parts` also requires `--parts=8` and a directory of LLVM files. Native host
libraries use `--export=...`. The optional macOS `leaks` check runs native code.
See the runner header for foreign functions and arguments. Host-only cases
such as C exports and browser heap probes need their corresponding host.
For fixtures that require a native C host, `wasm-validate` requires a
generated binary, a host script and successful module validation in Node.
It does not execute the binary. Select portable programs when testing a subset.

For a successful execution, stdout must match byte for byte and the exit
status must be zero. A `fails` file expects the recorded prefix followed by
a runtime failure. A compile or link failure cannot meet this expectation.

A `wasm.error` or `llvm.error` file always adds a compilation check for
that target, independent of `ways.txt`. The compiler must exit 1, match
the file exactly on stderr, leave stdout empty and write no output module
or host. A crash, unrelated error, placeholder output or silent success
fails the check. When a target gains support, replace its error file with
the execution in `ways.txt` and verify the shared output.
