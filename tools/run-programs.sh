#!/bin/sh
# run-programs.sh [--errors-only] [program below tests/runs]…
# Set AZORA_TEST_COMPILER to an executable implementing the CLI contract
# in tests/CONFORMANCE.md. A target.error file requires a compile refusal.
# Runs the whole programs in tests/runs the three ways a program can run -
# `azora run`, linked natively with clang, and as WebAssembly under node - and
# compares what each writes to stdout with the program's stdout.txt. The
# recorded cases already hold the generated code; this checks that it assembles,
# links and runs.
#
# A program's ways.txt names the ways it runs when the language does not support
# it in all three, and arguments.txt holds an argument per line. One with a
# `fails` file must end with a failure, after writing at least stdout.txt; any
# other must succeed. BUILD=debug or BUILD=asan picks another build.
#
# Three more ways are named only in a ways.txt: `parts` links the program
# natively from modules compiled on their own, as builds of large programs do;
# `leaks` links it natively and runs it under macOS's leak checker, which must
# find every allocation freed at exit - each of them the C library's own, so
# that the checker sees it; and under `wasm` a program may import `heapPages(): Int`, its memory's size in
# 64 KiB pages, to show the heap stays put.
#
# A program with an exports.txt is a library for a C host: the file names the
# functions it exports, separated by commas, and its foreign.c has the main()
# that calls them.
#
# A program's own foreign functions are in its foreign.c, linked natively, and
# its foreign.js, `(memory) => ({ name: function, … })` with memory() the
# program's memory, which provides them under `wasm`.
here=$(cd "$(dirname "$0")/.." && pwd)
build=${BUILD:-release}
if [ -n "${AZORA_TEST_COMPILER:-}" ]; then
    case "$AZORA_TEST_COMPILER" in
        /*) azora="$AZORA_TEST_COMPILER" ;;
        *) azora="$PWD/$AZORA_TEST_COMPILER" ;;
    esac
    [ -x "$azora" ] || { echo "Compiler not executable: $azora" >&2; exit 1; }
else
    "$here/build.sh" "$build" >/dev/null || exit 1
    azora="$here/build/$build/azora"
fi
errors_only=false
if [ "${1:-}" = --errors-only ]; then errors_only=true; shift; fi
work=$(mktemp -d) || exit 1
trap 'rm -rf "$work"' EXIT
cat > "$work/host.js" <<'JS'
const fs = require('fs')
const [wasm, host, foreign, ...args] = process.argv.slice(2)
let memory = null
const provided = { heapPages: () => memory.buffer.byteLength / 65536 }
if (foreign) Object.assign(provided, eval(fs.readFileSync(foreign, 'utf8'))(() => memory))
const created = eval(fs.readFileSync(host, 'utf8'))((text) => process.stdout.write(text), provided, args)
WebAssembly.instantiate(fs.readFileSync(wasm), created.imports).then(({ instance }) => {
  memory = instance.exports.memory
  created.attach(instance)
  instance.exports.main()
}).catch((error) => { console.error(String(error)); process.exit(1) })
JS
cd "$here/tests/runs" || exit 1
[ $# -gt 0 ] || set -- *
programs=0
failed=0
refusals=0

# A compiler crash, frontend error, successful build, or partial artifact
# cannot satisfy an expected target diagnostic.
check_refusal() {
    target=$1
    expected="$program/$target.error"
    [ -f "$expected" ] || return 0
    refusals=$((refusals + 1))
    output="$work/refusal-$refusals.$target"
    status=0
    "$azora" compile "$target" ${exports:+"--export=$exports"} "$source" -o "$output" > "$work/stdout" 2> "$work/stderr" || status=$?
    if [ "$status" -eq 1 ] && [ -s "$expected" ] && cmp -s "$expected" "$work/stderr" &&
       [ ! -s "$work/stdout" ] && [ ! -e "$output" ] && [ ! -e "${output%.*}.host.js" ]; then
        return 0
    fi
    failed=$((failed + 1))
    echo "FAIL $program ($target): expected compile refusal without output, got status $status"
    diff "$expected" "$work/stderr" | head -10
}

# check <program> <way> <status>: what the program wrote is in $work/stdout.
check() {
    problem=
    if [ -e "$1/fails" ]; then
        head -c "$(wc -c < "$1/stdout.txt")" "$work/stdout" > "$work/start"
        mv "$work/start" "$work/stdout"
    fi
    cmp -s "$1/stdout.txt" "$work/stdout" || problem="wrote something else"
    if [ -e "$1/fails" ]; then
        [ "$3" -ne 0 ] || problem="succeeded"
    else
        [ "$3" -eq 0 ] || problem="ended with status $3"
    fi
    [ -n "$problem" ] || return 0
    failed=$((failed + 1))
    echo "FAIL $1 ($2): $problem"
    diff "$1/stdout.txt" "$work/stdout" | head -10
    head -5 "$work/stderr"
}

for program in "$@"; do
    source="$program/main.az"
    [ -f "$source" ] || { echo "No program at $source" >&2; exit 1; }
    ways=$(cat "$program/ways.txt" 2>/dev/null || echo run native wasm)
    c=$(ls "$program/foreign.c" 2>/dev/null)
    js=$(ls "$program/foreign.js" 2>/dev/null)
    exports=$(cat "$program/exports.txt" 2>/dev/null)
    check_refusal llvm
    check_refusal wasm
    if "$errors_only"; then continue; fi
    programs=$((programs + 1))
    set --
    if [ -e "$program/arguments.txt" ]; then
        while IFS= read -r argument; do set -- "$@" "$argument"; done < "$program/arguments.txt"
    fi
    for way in $ways; do
        : > "$work/stdout"
        # A failure during compilation/linking is never a runtime failure.
        built=false
        rm -f "$work/program.ll" "$work/program.wasm" "$work/program.host.js" "$work/program"
        case "$way" in
            run)
                if [ -e "$program/fails" ] && ! "$azora" check "$source" > /dev/null 2> "$work/stderr"; then
                    echo "FAIL $program (check)"
                    head -5 "$work/stderr"
                    failed=$((failed + 1))
                    continue
                fi
                built=true
                "$azora" run "$source" "$@" > "$work/stdout" 2> "$work/stderr" ;;
            native)
                "$azora" compile llvm ${exports:+"--export=$exports"} "$source" -o "$work/program.ll" 2> "$work/stderr" \
                    && clang -w -O1 "$work/program.ll" ${c:+"$c"} -o "$work/program" 2>> "$work/stderr" \
                    && built=true && (exec "$work/program" "$@") > "$work/stdout" 2> "$work/stderr" ;;
            parts)
                rm -rf "$work/parts"
                "$azora" compile llvm --parts=8 ${exports:+"--export=$exports"} "$source" -o "$work/parts" 2> "$work/stderr" \
                    && clang -w -O1 "$work/parts"/*.ll ${c:+"$c"} -o "$work/program" 2>> "$work/stderr" \
                    && built=true && (exec "$work/program" "$@") > "$work/stdout" 2> "$work/stderr" ;;
            # Native integration fixtures can import C services unavailable in
            # the JS host. Still require real code generation and validation.
            wasm-validate)
                if "$azora" compile wasm "$source" -o "$work/program.wasm" 2> "$work/stderr" \
                    && test -s "$work/program.host.js" \
                    && node -e 'new WebAssembly.Module(require("fs").readFileSync(process.argv[1]))' "$work/program.wasm" 2>> "$work/stderr"; then
                    continue
                fi ;;
            wasm)
                "$azora" compile wasm "$source" -o "$work/program.wasm" 2> "$work/stderr" \
                    && test -s "$work/program.wasm" && test -s "$work/program.host.js" \
                    && built=true && node "$work/host.js" "$work/program.wasm" "$work/program.host.js" "$js" "$@" > "$work/stdout" 2> "$work/stderr" ;;
            leaks)
                # The checker's report follows the program's output, from a
                # `Process:` line on; it ends with status 1 when it finds a leak.
                command -v leaks > /dev/null || { echo "SKIP $program (leaks): no leak checker here"; continue; }
                : > "$work/report"
                "$azora" compile llvm ${exports:+"--export=$exports"} "$source" -o "$work/program.ll" 2> "$work/stderr" \
                    && clang -w -O1 "$work/program.ll" ${c:+"$c"} -o "$work/program" 2>> "$work/stderr" \
                    && built=true && (AZORA_ALLOCATOR=system exec leaks --atExit -- "$work/program" "$@") > "$work/report" 2> "$work/stderr"
                status=$?
                awk '/^Process: /{exit} {print}' "$work/report" > "$work/stdout"
                { grep -E '^Process [0-9]+: [0-9]+ leaks? for' "$work/report"; cat "$work/stderr"; } > "$work/why"
                mv "$work/why" "$work/stderr"
                (exit $status) ;;
        esac 2> /dev/null
        status=$?
        if ! "$built"; then
            failed=$((failed + 1))
            echo "FAIL $program ($way): did not build"
            head -5 "$work/stderr"
            continue
        fi
        check "$program" "$way" "$status"
    done
done
if "$errors_only" && [ "$refusals" -eq 0 ]; then echo "No compile refusals selected" >&2; exit 1; fi
echo "$programs programs, $failed failures, $refusals expected target errors"
[ "$failed" -eq 0 ]
