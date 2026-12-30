#!/bin/sh
# Compare the two descriptors byte for byte, including NUL and non-UTF-8 data.
set -eu
root=$(cd "$(dirname "$0")/.." && pwd)
azora="$root/build/${BUILD:-release}/azora"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cd "$work"
cat >main.az <<'AZ'
import std.io
func copy(): Unit ?! StreamError {
    fin bytes = try stdin.readBytes(3)
    try stdout.writeBytes(bytes)
    fin one = try stdin.readLine()
    try stdout.writeLine(one ?? "eof")
    try stderr.writeLine("err")
    try stderr.flush()
    fin blank = try stdin.readLine()
    try stdout.writeLine(blank ?? "eof")
    fin text = try stdin.readText()
    try stdout.write(text)
    fin end = try stdin.readLine()
    try stdout.writeLine(end ?? "eof")
    println(try stdin.readByte())
    try stdout.flush()
}
func main() {
    stdout.writeByte(256) catch println("byte")
    Writer(3).flush() catch println("channel")
    try {
        fin bad = try stdin.readBytes(-1)
        println(bad.size)
    } catch { println("count") }
    try { try copy() } catch { e ->
        when e {
            StreamError.InvalidUtf8 then println("invalid")
            StreamError.ReadFailed then println("read failed")
            StreamError.WriteFailed then println("write failed")
            else println("other")
        }
    }
}
AZ
"$azora" compile llvm main.az -o main.ll
clang -w main.ll -o main
"$azora" compile llvm --parts=8 main.az -o parts
clang -w -O1 parts/*.ll -o linked
"$azora" compile wasm main.az -o main.wasm
check() {
    "$@" <input >out 2>err
    cmp expected out
    cmp errors err
}
sample() {
    printf '%b' "$1" >input
    printf 'byte\nchannel\ncount\n%b' "$2" >expected
    printf '%b' "$3" >errors
    check "$azora" run main.az
    check ./main
    check ./linked
    check node "$root/tools/run-wasm.cjs" main.wasm main.host.js
}
sample '\000\0377\0200Hi 🌿\r\n\né中\r\n' '\000\0377\0200Hi 🌿\n\né中\r\neof\n-1\n' 'err\n'
sample '' 'eof\neof\neof\n-1\n' 'err\n'
sample 'abcd\re\r' 'abcd\re\r\neof\neof\n-1\n' 'err\n'
sample 'ab' 'abeof\neof\neof\n-1\n' 'err\n'
for invalid in '\000' '\0300\0200' '\0340\0200\0200' '\0355\0240\0200' '\0364\0220\0200\0200' '\0360\0237'; do
    sample "abc$invalid" 'abcinvalid\n' ''
done
# Host I/O failures use the typed error path, separate from normal EOF.
printf abc >input
: >errors
printf 'byte\nchannel\ncount\nread failed\n' >expected
echo '() => ({readByte: () => -2})' >failure.cjs
check node "$root/tools/run-wasm.cjs" main.wasm main.host.js failure.cjs
printf 'byte\nchannel\ncount\nwrite failed\n' >expected
echo '() => ({writeByte: () => 0})' >failure.cjs
check node "$root/tools/run-wasm.cjs" main.wasm main.host.js failure.cjs
echo 'std.io: binary streams, UTF-8, EOF, errors and separate outputs passed'
