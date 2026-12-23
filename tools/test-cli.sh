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

for backend in '' '--llvm'; do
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
expect_status 1 "$azora" test "$file" --filter=absent --list
expect_status 2 "$azora" test "$file" --debug --release

cat >sample/src/api.az <<'AZ'
/** A small sum.
 * @param n Number to add.
 * @return The result.
 */
func sum(n: Int): Int = n + 2
AZ
"$azora" doc sample -o api.md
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
expect_status 2 "$azora" fetch --offline --update
expect_status 2 "$azora" build --locked --update
printf '%s\n' 'version: 1' 'packages: [{ name: "stale" source: "path" path: "missing" }]' >azora.lock
cp azora.lock saved.lock
expect_status 1 "$azora" fetch --locked
cmp saved.lock azora.lock
echo 'CLI checks passed'
