#!/bin/sh
# run-programs.sh [program below tests/runs]…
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
"$here/build.sh" "$build" >/dev/null || exit 1
azora="$here/build/$build/azora"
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
    programs=$((programs + 1))
    source="$program/main.az"
    ways=$(cat "$program/ways.txt" 2>/dev/null || echo run native wasm)
    c=$(ls "$program/foreign.c" 2>/dev/null)
    js=$(ls "$program/foreign.js" 2>/dev/null)
    exports=$(cat "$program/exports.txt" 2>/dev/null)
    set --
    if [ -e "$program/arguments.txt" ]; then
        while IFS= read -r argument; do set -- "$@" "$argument"; done < "$program/arguments.txt"
    fi
    for way in $ways; do
        : > "$work/stdout"
        case "$way" in
            run) "$azora" run "$source" "$@" > "$work/stdout" 2> "$work/stderr" ;;
            native)
                "$azora" compile llvm ${exports:+"--export=$exports"} "$source" -o "$work/program.ll" 2> "$work/stderr" \
                    && clang -w -O1 "$work/program.ll" ${c:+"$c"} -o "$work/program" 2>> "$work/stderr" \
                    && (exec "$work/program" "$@") > "$work/stdout" 2> "$work/stderr" ;;
            parts)
                rm -rf "$work/parts"
                "$azora" compile llvm --parts=8 ${exports:+"--export=$exports"} "$source" -o "$work/parts" 2> "$work/stderr" \
                    && clang -w -O1 "$work/parts"/*.ll ${c:+"$c"} -o "$work/program" 2>> "$work/stderr" \
                    && (exec "$work/program" "$@") > "$work/stdout" 2> "$work/stderr" ;;
            wasm)
                "$azora" compile wasm "$source" -o "$work/program.wasm" 2> "$work/stderr" \
                    && node "$work/host.js" "$work/program.wasm" "$work/program.host.js" "$js" "$@" > "$work/stdout" 2> "$work/stderr" ;;
            leaks)
                # The checker's report follows the program's output, from a
                # `Process:` line on; it ends with status 1 when it finds a leak.
                command -v leaks > /dev/null || { echo "SKIP $program (leaks): no leak checker here"; continue; }
                : > "$work/report"
                "$azora" compile llvm ${exports:+"--export=$exports"} "$source" -o "$work/program.ll" 2> "$work/stderr" \
                    && clang -w -O1 "$work/program.ll" ${c:+"$c"} -o "$work/program" 2>> "$work/stderr" \
                    && (AZORA_ALLOCATOR=system exec leaks --atExit -- "$work/program" "$@") > "$work/report" 2> "$work/stderr"
                status=$?
                awk '/^Process: /{exit} {print}' "$work/report" > "$work/stdout"
                { grep -E '^Process [0-9]+: [0-9]+ leaks? for' "$work/report"; cat "$work/stderr"; } > "$work/why"
                mv "$work/why" "$work/stderr"
                (exit $status) ;;
        esac 2> /dev/null
        check "$program" "$way" $?
    done
done
echo "$programs programs, $failed failures"
[ "$failed" -eq 0 ]
