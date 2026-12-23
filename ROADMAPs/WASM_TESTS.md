# WebAssembly test runner and parity

The runner uses the in-tree WASM generator, assembler and host glue. Node.js
executes each test in a separate process. Select its path with `AZORA_NODE`.

## Reproduce

Run from the Azora Lang root with a built compiler on PATH.

```sh
azora test std --wasm --list
azora test std --wasm --strict --azon
azora test std --wasm --release --strict --azon
azora test std/container/array.az --wasm --filter array
```

## Baseline on 23 December 2026

On macOS arm64 with a debug compiler, the default and optimized IR runs
each reported 10 passing and 7 failing test entries. An aggregate declared
with `test .All` counts once. Both runs exited with status 1.

| Reproducer under `std/` | Observation | Next verification |
|---|---|---|
| `concurrency/generators.az`, `reactive.az` | Node reports a null function or signature mismatch on an indirect call. In reduced examples the call expects an erased i64 argument and the closure takes i32. | Check closure adaptation for generic calls, including a callback with a captured value. |
| `memory/syncshared.az`, `parallelism/channel.az`, `parallelism/sync.az` | Lowering rejects synchronization on the current memory model. | Validate shared memory and atomics before enabling these operations. |
| `serializer.az`, `time.az` | The WASM backend lacks a layout for the tagged variant `SerialValue`. | Verify construction, pattern matching and payloads, then rerun both aggregates. |

The passing entries cover sort, array, deque, list, map, queue, set, tuple,
shared owner counting and SIMD. The command reports every selected failure.
It never falls back to another backend. The CLI regression suite covers
success, a failed assertion, a subsequent independent test, a missing runtime
and flag conflicts. Full backend parity remains open.
