#!/bin/sh
# run-tests.sh: every test of the compiler - the unit tests, the recorded cases
# (each in a process of its own, then many in one), the whole programs, and the
# standard library's own tests. BUILD=debug or BUILD=asan picks another build.
here=$(cd "$(dirname "$0")/.." && pwd)
build=${BUILD:-release}
export BUILD="$build"
"$here/build.sh" "$build" >/dev/null || exit 1
failed=
/bin/sh "$here/tools/test-cli.sh" || failed="$failed cli"
/bin/sh "$here/tools/test-bindgen.sh" || failed="$failed bindgen"
/bin/sh "$here/tools/test-streams.sh" || failed="$failed streams"
python3 "$here/tools/test-hot-reload.py" || failed="$failed hot-reload"
python3 "$here/tools/test-incremental.py" || failed="$failed incremental"
/usr/bin/make -s -C "$here" BUILD="$build" unit || failed="$failed unit"
"$here/tools/run-cases.sh" || failed="$failed cases"
"$here/tools/run-cases.sh" --together || failed="$failed cases-together"
"$here/tools/run-programs.sh" || failed="$failed programs"
"$here/build/$build/azora" test "$here/std" --strict --check-leaks | tail -1 | grep ' 0 failed$' || failed="$failed std"
[ -z "$failed" ] || { echo "failed:$failed"; exit 1; }
