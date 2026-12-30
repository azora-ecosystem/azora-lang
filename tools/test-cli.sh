#!/bin/sh
# Exercise the installed command surface against a disposable project.
set -eu
root=$(cd "$(dirname "$0")/.." && pwd)
azora="$root/build/${BUILD:-release}/azora"
work=$(mktemp -d "${TMPDIR:-/tmp}/azora-cli.XXXXXX")
trap 'rm -rf "$work"' EXIT
cd "$work"
export AZORA_HOME="$work/home"
expect_status() {
    expected=$1
    shift
    status=0
    "$@" >out 2>err || status=$?
    if [ "$status" != "$expected" ]; then
        cat out err >&2
        echo "expected $expected, got $status from $*" >&2
        exit 1
    fi
}

# The first library indexed must not hide a different imported declaration.
mkdir -p shadow/local
cat >shadow/local/slot.az <<'AZ'
module local.slot
pack Storage<T> { var item: T }
AZ
cat >shadow/main.az <<'AZ'
import local.slot
import std.io
func read(s: Storage<Int>&): Int = s.item
func main() { println(read(Storage<Int>(17))) }
AZ
expect_status 0 "$azora" run shadow/main.az
grep -qx '17' out
for option in --llvm --native --wasm --browser --target=host; do
    expect_status 2 "$azora" run "$option" shadow/main.az
    grep -q 'requires --watch' err
    test ! -s out
    expect_status 2 "$azora" run shadow/main.az "$option"
    expect_status 0 "$azora" run shadow/main.az -- "$option"
    grep -qx '17' out
done
sed '/^import local.slot/d' shadow/main.az >missing.az
expect_status 1 "$azora" check missing.az
cat out err | grep -q 'std.allocator'

mkdir overloads
cp "$root/tests/runs/import-overloads/one.az" "$root/tests/runs/import-overloads/two.az" overloads/
for name in 'size()' 'limit'; do
    for order in 'one two' 'two one'; do
        {
            echo 'import std.io::println'
            for module in $order; do echo "import $module"; done
            echo "func main() { println($name) }"
        } >overloads/main.az
        expect_status 1 "$azora" run overloads/main.az
        grep 'is ambiguous' err | grep one | grep -q two
        test ! -s out
    done
done
cat >overloads/main.az <<'AZ'
import std.io::println
import one
import two::size
func main() { println(size()) }
AZ
expect_status 0 "$azora" run overloads/main.az
grep -qx '2' out

cat >overloads/via.az <<'AZ'
module via
import one
import two
exposed func broken(): Int = size()
AZ
cat >overloads/main.az <<'AZ'
import via
import std.io
func main() { println(broken()) }
AZ
expect_status 1 "$azora" check overloads/main.az
grep 'via.az:4:.*is ambiguous' err | grep one | grep -q two

mkdir imported
cat >imported/lib.az <<'AZ'
module lib
exposed func broken(): Int = "text"
AZ
cat >imported/main.az <<'AZ'
import std.io::println
import lib
func main() { println(broken()) }
AZ
for command in run check; do
    expect_status 1 "$azora" "$command" imported/main.az
    grep -q 'lib.az:2:.*return type mismatch' err
    grep -q '2 | exposed func broken()' err
    ! grep -q '2 | import lib' err
done

cat >imported/lib.az <<'AZ'
module lib
exposed func broken<T>(x: T): T = x
AZ
expect_status 1 "$azora" check imported/main.az
grep -q 'lib.az:2:.*function type parameters' err
grep -q '2 | exposed func broken<T>' err

"$azora" new sample
file=sample/src/main.az
cat >"$file" <<'AZ'
func main(){}
test "skip me" { assert false panic "not meant to run" }
test "selected" { assert 2+3==5 panic "sum" }
AZ
cp "$file" original
expect_status 1 "$azora" fmt --check sample
cmp original "$file"
"$azora" fmt "$file" >preview
"$azora" fmt --write sample
cmp preview "$file"
"$azora" fmt - <original >formatted
cmp preview formatted
"$azora" fmt --check - <formatted
"$azora" fmt --check sample

backends="--llvm"
if command -v "${AZORA_NODE:-node}" >/dev/null 2>&1; then
    backends="$backends --wasm"
else
    echo "Skipping WASM execution checks (install Node.js or set AZORA_NODE)" >&2
fi
for backend in '' $backends; do
    expect_status 0 "$azora" test --project sample --list --azon --release $backend
    grep -q '^listed: 2$' out
    grep -q 'name: "skip me"' out
    expect_status 0 "$azora" test --filter selected --release --strict "$file" $backend
    grep -q '^1 passed, 0 failed$' out
    expect_status 0 "$azora" test --project sample --filter selected --release --azon $backend
    grep -q '^passed: 1$' out
    expect_status 1 "$azora" test "$file" --filter=skip --release $backend
    grep -q '^0 passed, 1 failed$' out
done
# A discarded library use can contribute a type to the shared equality
# dispatcher. Its arm must leave with its operator, even without --release.
mkdir -p witness
cat >witness/stamps.az <<'AZ'
module stamps
import std.traits
pack Stamp { var number: Int }
impl PartialEqual for Stamp {
    oper== &.(rhs: Stamp&): Bool = self.number % 10 == rhs.number % 10
}
func<T: PartialEqual> matchStamp(a: T, b: T): Bool = a == b
func matchDigits(): Bool = matchStamp(Stamp(1), Stamp(11))
AZ
cat >witness/check.az <<'AZ'
import std.traits
import stamps::matchDigits
func<T: PartialEqual> same(a: T, b: T): Bool = a == b
test "shared equality dispatcher" {
    assert same("az", "az") panic "text equality"
    inline if RELEASE { assert matchDigits() panic "custom equality" }
}
AZ
for mode in --debug --release; do
    expect_status 0 "$azora" test --strict --llvm "$mode" witness/check.az
    grep -q '^1 passed, 0 failed$' out
done

# Profiles drive both the optimizer and the constants seen by the program and tests.
mkdir -p flags/src
cat >flags/azora.azon <<'AZON'
project: { name: "flags" }
features: { fast: false log: true }
profiles: { ci: { release: true features: ["fast"] } }
AZON
cat >flags/src/main.az <<'AZ'
import std.io::println
func main() {
    inline if DEBUG then println("debug") else println("release")
    inline if featureFast then println("fast")
    inline if featureLog then println("log")
}
test "flags" {
    inline if !RELEASE then panic "expected release"
    inline if !featureFast then panic "missing fast"
    inline if featureLog then panic "unexpected log"
}
AZ
"$azora" build --project flags --profile debug
printf 'debug\nlog\n' >wanted
flags/build/flags >out
cmp wanted out
printf 'release\nfast\n' >wanted
(cd flags && "$azora" run --features fast --no-default-features -- --debug) >out
cmp wanted out
for backend in '' $backends; do
    (cd flags && "$azora" test --strict --profile=ci --no-default-features --locked $backend)
done
expect_status 2 "$azora" build --project flags --profile ci --debug
expect_status 1 "$azora" test --project flags --features bogus
grep -q "unknown feature 'bogus'" err
expect_status 1 "$azora" run --project flags --profile bogus
grep -q "unknown profile 'bogus'" err
# A failure shows the values as compared. Each operand runs once, left to right.
cat >comparison.az <<'AZ'
threadlocal var calls: Int = 0
func next(): Int {
    calls += 1
    return calls
}
func message(): String = "calls ${calls}"
test "capture" { assert next() == next() panic message() }
test "quoted" { assert "left" == "right" panic "text" }
test "order" { assert 8 < 3 panic "order" }
test "lazy" {
    assert next() != next() panic "${next()}"
    assert calls == 2 panic "unexpected evaluation"
}
AZ
for backend in '' $backends; do
    expect_status 1 "$azora" test comparison.az --release --strict $backend
    grep -Fq 'calls 2 (1 == 2)' out
    grep -Fq 'text ("left" == "right")' out
    grep -Fq 'order (8 < 3)' out
    grep -q '^1 passed, 3 failed$' out
done
# Keep one aggregate result, attributing failures even inside a helper.
cat >aggregate.az <<'AZ'
func checkValue(n: Int) { assert n == 7 panic "unexpected value" }
test "before" { checkValue(7) }
test "bad row" { checkValue(8) }
test "after" { panic "must stop" }
test .All "table"
AZ
for backend in '' $backends; do
    for mode in --debug --release; do
        expect_status 1 "$azora" test aggregate.az "$mode" --filter table --azon $backend
        grep -q '^failed: 1$' out
        grep -q 'name: "table"' out
        grep -q 'failed child: bad row' out
        grep -q 'unexpected value (8 == 7)' out
        if grep -Eq 'failed child: before|must stop' out; then exit 1; fi
    done
done
# Level filtering skips message evaluation and leaves ordinary output alone.
mkdir -p traces/src
echo 'project: { name: "traces" }' >traces/azora.azon
cat >traces/src/main.az <<'AZ'
import std.io::println
func message(): String {
    println("evaluated")
    return "details"
}
func log(level: LogLevel) {
    trace level { "runtime" }
}
func main() {
    trace "debug"
    trace .Info message()
    trace .Warn "warning"
    log(.Debug)
    log(.Error)
    println("done")
}
AZ
printf 'done\n' >normal
printf '[WARN] warning\n[ERROR] runtime\n' >diagnostics
expect_status 0 "$azora" run traces/src/main.az --trace-level off
cmp normal out
test ! -s err
expect_status 2 "$azora" run traces/src/main.az --trace-level=bogus
expect_status 2 "$azora" build --project traces --trace-sink nowhere
for target in traces/src/main.az '--project traces'; do
    expect_status 0 "$azora" run $target --trace-level warn --trace-sink stderr
    cmp normal out
    cmp diagnostics err
done
"$azora" compile ir traces/src/main.az --trace-level off >disabled
if grep -q 'trace ' disabled; then exit 1; fi
if command -v "${AZORA_NODE:-node}" >/dev/null 2>&1; then
    "$azora" compile wasm traces/src/main.az --trace-level=warn --trace-sink=stderr -o p.wasm
    cat >host.cjs <<'JS'
const fs = require('fs')
const host = eval(fs.readFileSync('p.host.js', 'utf8'))(text => process.stdout.write(text), {}, [])
const instance = new WebAssembly.Instance(new WebAssembly.Module(fs.readFileSync('p.wasm')), host.imports)
host.attach(instance)
instance.exports.main()
JS
    expect_status 0 "${AZORA_NODE:-node}" host.cjs
    cmp normal out
    cmp diagnostics err
fi
# A test reads the values a program makes before its main starts.
cat >constants.az <<'AZ'
pack Pair {
    var a: Int = 0
    var b: Int = 0
}
fin origin: Pair = Pair(3, 4)
threadlocal var several: Array<Int> = [1, 2, 3]
test "constants" { assert origin.a + origin.b == 7 && several[2] == 3 panic "not made" }
AZ
for backend in '' $backends; do
    expect_status 0 "$azora" test constants.az --strict $backend
done
expect_status 1 "$azora" test "$file" --filter=absent --list
expect_status 2 "$azora" test "$file" --debug --release
# A faulty user destructor deliberately loses its raw allocation. The next
# test must still start with an empty ledger, even in the same source file.
cat >leak.az <<'AZ'
pack Unclosed { var data: Int^ }
impl Unclosed {
    dtor .() { assert self.data[0] >= 0 panic "unexpected value" }
}

test "lost blocks" {
    for i: Int in 0..<3 {
        let handle = Unclosed(alloc^ i)
        assert handle.data[0] == i panic "read"
    }
}

test "released" {
    let a = alloc^ [1,2,3]
    assert a[1] == 2 panic "second"
    let b = alloc^ 2
    purge b
}
AZ
expect_status 0 "$azora" test leak.az
for mode in --debug --release; do
    expect_status 1 "$azora" test leak.az --check-leaks --azon "$mode"
    grep -q 'name: "lost blocks" passed: false.*memory leak: 3 unreleased allocations, 3 slots' out
    grep -q 'name: "released" passed: true' out
    expect_status 0 "$azora" test leak.az --check-leaks --filter released "$mode"
done
expect_status 2 "$azora" test leak.az --check-leaks --wasm
expect_status 2 "$azora" test leak.az --check-leaks --llvm
expect_status 2 "$azora" test "$file" --wasm --llvm
expect_status 2 "$azora" fmt "$file" --width 0
printf 'call(123456,234567,345678)\n' | "$azora" fmt --width 20 - >wrapped
"$azora" fmt --check --width=20 - <wrapped
grep -q '^    123456,$' wrapped
# Each test is a program of its own: none sees what another changed, or ends with it.
cat >isolated.az <<'AZ'
solo pack Kept { var n: Int = 0 }
threadlocal var counter: Int = 0
async func failing(): Int { panic "failed in a task" }
test "initial" {
    counter = 42
    inject Kept.n = 42
}
test "trap" { assert false panic "intentional failure" }
test "task" { assert await failing() == 1 panic "not reached" }
test "after trap" { assert counter == 0 && inject Kept.n == 0 panic "state leaked" }
AZ
for backend in '' $backends; do
    expect_status 1 "$azora" test isolated.az --azon $backend
    grep -q '^passed: 2$' out
    grep -q '^failed: 2$' out
    grep -q 'intentional failure' out
    grep -q 'failed in a task' out
done
if command -v "${AZORA_NODE:-node}" >/dev/null 2>&1; then
    # The test runner emits Wasm after wrapping tests. Both ways of loading
    # a test must bring in the core Float and Double formatters before that.
    mkdir -p reals/src
    echo 'project: { name: "reals" }' >reals/azora.azon
    cat >reals/src/main.az <<'AZ'
func render(small: Float, wide: Double): String = "$small / $wide"
test "format floating point values" {
    assert render(Float(12.25), 0.125) == "12.25 / 0.125" panic "incorrect formatting"
}
AZ
    for mode in --debug --release; do
        expect_status 0 "$azora" test --strict --wasm "$mode" reals/src/main.az
        grep -q '^1 passed, 0 failed$' out
        expect_status 0 "$azora" test --strict --wasm "$mode" --project reals
        grep -q '^1 passed, 0 failed$' out
    done
    # The first shadowed t becomes __t0. A temporary emitted before the
    # binding must not occupy the payload's local or change its type.
    cat >shadowed-slot.az <<'AZ'
variant enum Hit {
    At(time: Double)
    Miss
}
test "a shadowed payload keeps its type" {
    fin t = 0
    when Hit.At(0.5) {
        .At(t) { assert t == 0.5 panic "payload" }
        .Miss() { panic "unexpected" }
    }
    assert t == 0 panic "shadow"
}
AZ
    expect_status 0 "$azora" test --strict --wasm shadowed-slot.az
    grep -q '^1 passed, 0 failed$' out
    cat >hosted.az <<'AZ'
bridge .C { func countPages(): Int }
test "uses a host service" { assert countPages() > 0 panic "missing linear memory" }
AZ
    echo 'module.exports = memory => ({countPages: () => memory().buffer.byteLength / 65536})' >services.cjs
    AZORA_WASM_TEST_HOST=./services.cjs expect_status 0 "$azora" test --strict --wasm hosted.az
    grep -q '^1 passed, 0 failed$' out
    AZORA_WASM_TEST_HOST= expect_status 1 "$azora" test --strict --wasm hosted.az
    grep -q "host provides no 'countPages'" out
    AZORA_NODE="$work/missing" expect_status 1 "$azora" test isolated.az --wasm --filter initial
fi

cat >sample/src/api.az <<'AZ'
/** A small sum.
 * @param n Number to add.
 * @return The result.
 */
func sum(n: Int): Int = n + 2
AZ
"$azora" doc sample --validate -o api.md
printf '/** @param wrong Invalid */ func f(n: Int) {}\n' >bad-doc.az
expect_status 1 "$azora" doc bad-doc.az --validate
grep -q '@param wrong' err
printf '/** Adds one. */\nfunc inc(x: Int): Int = x + 1\nfunc main() { fin n = inc(2) }\n' >hover.az
"$azora" hover hover.az --line=2 --byte=23 >out
grep -Fq '"documentation":"Adds one."' out
grep -Fq '**Parameter** `n`' api.md
"$azora" doc sample --check -o api.md
printf '\nstale\n' >>api.md
expect_status 1 "$azora" doc sample --check -o api.md
grep -q stale api.md
expect_status 2 "$azora" doc sample -o "$file"

"$azora" new other
expect_status 1 "$azora" fetch --project other --locked
test ! -e other/azora.lock
printf '%s\n' 'workspace: { name: "tools" }' 'members: [ "sample" "other" ]' >workspace.azon
"$azora" fetch --offline
test -f azora.lock
printf '\n// keep this line\n' >>azora.lock
cp azora.lock saved.lock
"$azora" fetch --locked --offline --project other
"$azora" test --project sample --list --locked --offline
cmp saved.lock azora.lock
"$azora" vendor --project other --locked
"$azora" test --project sample --vendored --list
cmp saved.lock azora.lock
expect_status 2 "$azora" fetch --offline --update
expect_status 2 "$azora" build --locked --update
printf '%s\n' 'version: 1' 'packages: [{ name: "stale" source: "path" path: "missing" }]' >azora.lock
cp azora.lock saved.lock
expect_status 1 "$azora" fetch --locked
cmp saved.lock azora.lock
mkdir -p path/app/src path/helper/src
echo 'package: { name: "helper" module: "lib.helper" }' >path/helper/azora.azon
printf 'module lib.helper\nfunc answer(): Int = 42\n' >path/helper/src/helper.az
printf 'project: { name: "demo" }\ndependencies: { helper: { path: "../helper" } }\n' >path/app/azora.azon
printf 'import lib.helper\nfunc main() {}\ntest "vendored" { assert answer() == 42 panic "missing" }\n' >path/app/src/main.az
"$azora" vendor --project path/app
mv path/helper path/unavailable
"$azora" test --project path/app --vendored
echo 'edited' >>path/app/vendor/packages/helper/src/helper.az
expect_status 1 "$azora" build --vendored --project path/app
grep -q 'vendored files have changed' err

# A target that has no text for a value refuses the program; it does not write something else.
cat >erased.az <<'AZ'
import std.io::println
func apply(f: (Any) -> Any, x: Any): Any = f(x)
func main() { println(apply({ it }, "text")) }
AZ
expect_status 0 "$azora" run erased.az
grep -q '^text$' out
expect_status 1 "$azora" compile llvm erased.az -o erased.ll
grep -q 'the LLVM target cannot write a value of type Any as text' err
expect_status 1 "$azora" compile wasm erased.az -o erased.wasm
grep -q 'the WebAssembly target cannot write a value of type Any as text' err
# Rebuild from a lock in a new directory and empty cache after the branch moves.
mkdir -p origin/src first/src second/src
git init -q -b main origin
echo 'package: { name: "helper" module: "lib.helper" }' >origin/package.azon
commit_helper() {
    printf 'module lib.helper\nfunc answer(): Int = %s\n' "$1" >origin/src/helper.az
    git -C origin add .
    git -C origin -c user.name=Test -c user.email=test@example.org -c commit.gpgsign=false commit -qm "Return $1"
}
commit_helper 42
cat >first/azora.azon <<AZON
project: { name: "repeat" }
dependencies: { helper: { git: "$work/origin" branch: "main" } }
AZON
cat >first/src/main.az <<'AZ'
// module std.io
import std.io::println
import lib.helper
func main() { println(answer()) }
AZ
"$azora" build --project first
commit_helper 99
cp first/azora.azon first/azora.lock second/
cp first/src/main.az second/src/
AZORA_HOME="$work/empty" "$azora" build --project second --locked
cmp first/azora.lock second/azora.lock
cmp first/build/repeat.ll second/build/repeat.ll
cmp first/build/repeat second/build/repeat
test "$(second/build/repeat)" = 42
printf 'exposed module /* reserved */ std.io\n' >second/src/shadow.az
expect_status 1 "$azora" build --project second --locked
grep -q 'reserved for the standard library' err
echo 'package: { name: "helper" module: "std.io" }' >origin/package.azon
expect_status 1 "$azora" build --project origin
grep -q 'reserved for the standard library' err

# An overload needs one matching source or an explicit conversion target.
mkdir conversions
cat >conversions/port.txt <<'AZ'
pack Port { var n: Int }
impl From<Int> for Port { func from(value: Int): Self = Port(value) }
impl From<String> for Port { func from(value: String): Self = Port(80) }
impl Into<Int> for Port { prop &.into: Int = self.n }
impl Into<String> for Port { prop &.into: String = "port" }
AZ
check_conversion_error() {
    cp conversions/port.txt conversions/main.az
    echo "func main() { fin value = $1 }" >>conversions/main.az
    expect_status 1 "$azora" check conversions/main.az
    grep -Fq "$2" err
}
check_conversion_error 'Port::from(true)' "no implementation of 'Port::from' takes Bool"
check_conversion_error 'Port(1).into' "ambiguous property 'into'"
check_conversion_error 'Port(1).into<Bool>' "no implementation of 'into<Bool>'"

# The published index is the registry the executable uses.
"$azora" diagnostics >codes
cmp "$root/DIAGNOSTICS.md" codes
mkdir -p warnings/src
echo 'project: { name: "warnings" }' >warnings/azora.azon
warning=warnings/src/main.az
cat >"$warning" <<'AZ'
func main() { fin unused = 42 }
test "ok" { assert true panic "bad" }
AZ
expect_status 0 "$azora" check "$warning"
grep -q "is never used" err
for command in check run 'compile ir' test; do
    expect_status 1 "$azora" $command "$warning" --warnings-as-errors
    grep -q 'warning:' err out
done
for command in build run test; do
    expect_status 1 "$azora" "$command" --project warnings --warnings-as-errors
    grep -q 'warning:' err out
done
expect_status 0 "$azora" analyze "$warning"
expect_status 1 "$azora" analyze --warnings-as-errors "$warning"
grep -q '"code":"AZ-SEM-0001","severity":"warning"' out
cat >"$warning" <<'AZ'
enum Color { Red }
func main() { fin x: Color = Color.Red
    assert x == .Red panic "not red"
}
AZ
expect_status 0 "$azora" analyze "$warning" --warnings-as-errors
grep -q '"severity":"hint"' out

# 0.1 permits experimental uses. Only requested reports can fail a strict check.
cat >"$warning" <<'AZ'
@Experimental(since: "0.1")
func preview(): Int = 42
func main() {
    assert preview() == 42 panic "unexpected result"
}
AZ
expect_status 0 "$azora" check --warnings-as-errors "$warning"
test ! -s err
expect_status 0 "$azora" analyze --warnings-as-errors "$warning"
grep -Fq '"diagnostics":[]' out
expect_status 0 "$azora" check --experimental "$warning"
grep -Fq "[AZ-SEM-0004] 'preview' is experimental" err
expect_status 1 "$azora" check --experimental --warnings-as-errors "$warning"
grep -Fq "warning: [AZ-SEM-0004]" err
expect_status 1 "$azora" analyze --experimental --warnings-as-errors "$warning"
grep -Fq '"code":"AZ-SEM-0004","severity":"warning"' out

# The CLI and editor must locate the actual occurrence, even after a comment.
mkdir excerpts
printf 'func main() {\n    /* prinln */ prinln(1)\n}\n' >excerpts/main.az
expect_status 1 "$azora" check excerpts/main.az
grep -Fq 'main.az:2:18: error: [AZ-SYM-0001]' err
grep -Fxq '2 |     /* prinln */ prinln(1)' err
grep -Fxq '  |                  ^~~~~~' err
printf 'func main() {\n    fin x = """first\nsecond' >excerpts/main.az
expect_status 1 "$azora" check excerpts/main.az
grep -Fq 'main.az:2:13: error: [AZ-LEX-0002]' err
grep -Fxq '3 | second' err
grep -Fxq '  | ^~~~~~' err

# The two calls may have the same spelling. The CLI counts columns and
# the analysis protocol counts UTF-8 bytes, including the comment between calls.
cat >excerpts/main.az <<'AZ'
pack Part { var n: Int }
pack Pair { var a: Part, var b: Part }
func left(p: Pair!): Part! = p.a
func right(p: Pair!): Part! = p.b
func set(to: Part!, from: Part&) { to.n = from.n }
func main() {
    var p = Pair(Part(1), Part(2))
    set(left(p), right(p))
    set(left(p), /* λ */ left(p))
    set(left(p),
        left(p))
    run [!] {
        set(left(p), right(p))
        set(left(p), left(p))
    }
}
func run(body: () -> Unit) { body() }
AZ
expect_status 1 "$azora" check excerpts/main.az
test "$(grep -Fc '[AZ-BOR-0001]' err)" = 3
grep -Fq 'main.az:9:26: error: [AZ-BOR-0001]' err
grep -Fq 'loans at 9:9 and 9:26' err
grep -Fxq '  |                          ^~~~' err
grep -Fq 'main.az:11:9: error: [AZ-BOR-0001]' err
grep -Fq 'loans at 10:9 and 11:9' err
grep -Fq 'loans at 14:13 and 14:22' err
expect_status 0 "$azora" analyze excerpts/main.az
test "$(grep -o 'AZ-BOR-0001' out | wc -l)" -eq 3
grep -Fq '"startLine":8,"startByte":26,"endLine":8,"endByte":30,"related":[{"message":"first borrow here"' out
grep -Fq '"startLine":8,"startByte":8,"endLine":8,"endByte":12' out
grep -Fq '"startLine":10,"startByte":8,"endLine":10,"endByte":12,"related":[{"message":"first borrow here"' out
grep -Fq '"startLine":9,"startByte":8,"endLine":9,"endByte":12' out

# A bad dereference points at the star before any backend runs.
mkdir pointers
for type in Int Float Double; do
    echo "func f(x: $type): $type = *x" >pointers/main.az
    echo 'func main() {}' >>pointers/main.az
    expect_status 1 "$azora" check pointers/main.az
    grep -Fq "cannot dereference '$type' as a raw pointer" err
    if grep -q 'power operator' err; then exit 1; fi
done
printf 'func main() {\n    fin x = 3 ** 2\n}\n' >pointers/main.az
expect_status 1 "$azora" run pointers/main.az
grep -Fq 'main.az:2:16: error: [AZ-TYP-0006]' err
grep -Fq "no '**' power operator" err
grep -Fq "import 'pow' for an Int exponent or 'powr' for a Double exponent" err
expect_status 0 "$azora" analyze pointers/main.az
grep -q '"code":"AZ-TYP-0006"' out
cat >pointers/main.az <<'AZ'
import std.io
func main() {
    fin p = alloc^ 4
    println(3 * *p)
    purge p
}
AZ
expect_status 0 "$azora" run pointers/main.az
grep -qx '12' out

# Binding the width of a collection still checks every element at that width.
mkdir widths
cat >widths/main.az <<'AZ'
func<T> count(other: T, values: Array<T>): Int = values.size
func main() {
    fin small: Byte = 1
    count(small, [128])
}
AZ
expect_status 1 "$azora" check widths/main.az
grep -q '128 does not fit Byte' err

echo 'CLI checks passed'
