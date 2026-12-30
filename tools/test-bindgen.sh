#!/bin/sh
# Exercise the generated ABI at the native linker and run the actual calls.
set -eu
root=$(cd "$(dirname "$0")/.." && pwd)
azora="$root/build/${BUILD:-release}/azora"
clang=${AZORA_CLANG:-clang}
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cd "$work"
mkdir includes
cat >includes/types.h <<'C'
#include <stdint.h>
#include <stddef.h>
int unrelated(int n);
C
cat >points.h <<'C'
#include <types.h>
#define POINT_LIMIT (0x10U)
enum { POINT_DEFAULT = 1 << 2 };
#define POINT_TITLE "Points"
#define POINT_SKIP(n) ((n) + 1)
typedef struct Handle Handle;
typedef enum { FIRST = -2, SECOND, THIRD = 8 } State;
typedef struct { uint8_t x; int32_t y; } Point;
typedef union Number { int i; double d; } Number;
typedef int (*Visitor)(int);
extern Point point_add(Point a, Point b);
int point_apply(Visitor v, int x);
int point_number(Number n);
#ifdef WITH_NAME
size_t point_length(const char *text);
#endif
void process(Handle *s, int data[], void (*notify)(int), const unsigned char *x);
C
cat >impl.c <<'C'
#include "points.h"
#include <string.h>
Point point_add(Point a, Point b) { return (Point){a.x+b.x,a.y+b.y}; }
int point_apply(Visitor v,int x) { return v(x); }
int point_number(Number n) { return n.i; }
size_t point_length(const char *text) { return strlen(text); }
C
printf 'Point.y=height\npoint_apply=callVisitor\n' >names
generate() {
    "$azora" bindgen points.h --strip-prefix point_ -I includes -DWITH_NAME -o points.az --rename names
}
generate
cp points.az first
cp points.bindgen.c companion
generate
cmp first points.az
cmp companion points.bindgen.c
grep -Fq 'func process(s: Handle^, data: Int^, notify: (Int) -> Unit, x: UByte^)' points.az
grep -Fq 'fin pointDefault: Int = 4' points.az
grep -Fq 'offsetof(Point, y) == 4' points.bindgen.c
grep -Fq 'sizeof(Point) == 8' points.bindgen.c
if grep -E 'pointSkip|unrelated' points.az; then exit 1; fi
cat >main.az <<'AZ'
import std.io
import points
func main() { unsafe {
    fin a = alloc^ Point(1, 2)
    fin b = alloc^ Point(3, 4)
    fin r = alloc^ Point(0, 0)
    add(a, b, r)
    println(r.*.x)
    println(r.*.height)
    println(callVisitor({n -> n + 2}, 1))
    fin q = alloc^ Number(i: 55)
    println(number(q))
    println(length("hello"))
    println(SECOND)
    println(pointLimit)
    println(pointTitle)
    purge a
    purge b
    purge r
    purge q
} }
AZ
"$azora" compile llvm main.az -o main.ll
"$clang" -w -Iincludes -DWITH_NAME main.ll points.bindgen.c impl.c -o main
./main >actual
printf '4\n6\n3\n55\n5\n-1\n16\nPoints\n' >expected
diff expected actual

cat >table.h <<'C'
#include <stdint.h>
#include <stddef.h>
void numbers(int8_t a, uint8_t b, int16_t c, uint16_t d, int32_t e, uint32_t f, int64_t g, uint64_t h);
ptrdiff_t lengths(size_t n, char *p, const char *q, uint8_t *r, float a, double b);
C
"$azora" bindgen table.h --module mappings >mappings.az
grep -Fq 'func numbers(a: Byte, b: UByte, c: Short, d: UShort, e: Int, f: UInt, g: Long, h: ULong)' mappings.az
grep -Fq 'func lengths(n: USize, p: Byte^, q: String, r: UByte^, a: Float, b: Double): ISize' mappings.az
"$azora" check mappings.az >/dev/null

refuse() {
    printf '%s\n' "$1" >bad.h
    if "$azora" bindgen bad.h >partial 2>err; then exit 1; fi
    test ! -s partial
    grep -Fq "$2" err
}
refuse 'struct Mode { unsigned bits:3; };' 'Mode.bits'
refuse 'struct Entry { union { int x; float y; }; };' 'Entry: anonymous member'
refuse 'void printall(int n, ...);' 'printall: variadic'
refuse '#include <stdarg.h>
void render(va_list args);' 'render'
refuse 'struct __attribute__((packed)) Wrong { char x; int y; };' 'Wrong.y offset'

# The platform zlib header has its own typedefs and macro-expanded prototypes.
sdk=/usr
if [ "$(uname)" = Darwin ]; then sdk="$(xcrun --show-sdk-path)/usr"; fi
"$azora" bindgen "$sdk/include/zlib.h" --module zapi --only adler32,Z_OK -o zapi.az
cat >main.az <<'AZ'
import zapi
import std.io
func main() { unsafe {
    fin a: UByte^ = alloc^ UByte(65)
    println(adler32(1, a, 1))
    println(zOk)
    purge a
} }
AZ
"$azora" compile llvm main.az -o main.ll
"$clang" -w main.ll -lz -o main
./main >actual
printf '4325442\n0\n' >expected
diff expected actual
echo 'C bindings, layout and zlib passed'
