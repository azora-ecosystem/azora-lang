# Azora Base Syntax - DIP Implementation Profile

Bindings, literals, operators, string interpolation, and comments - the lexical
and expression foundation shared by every other construct.

## Grammar

```
BINDING          ::= (var | let | val | fin) NAME [: Type] = EXPRESSION
LAZY_BINDING     ::= lazy (let | fin) NAME [: Type] = EXPRESSION
REACTIVE_BINDING ::= (remember | retain | preserve) (var | let | val | fin) NAME [: Type] = EXPRESSION
CONST            ::= (inline | deepinline) (var | let | val | fin) NAME [: Type] = EXPRESSION   (compile-time)
ASSIGN           ::= LVALUE (= | += | -= | *= | /= | %= | ~=) EXPRESSION
LVALUE           ::= NAME | expr.field | expr[index] | *pointer
```

Four keywords vary two independent axes - whether the **name** can be rebound,
and whether the **value** can be mutated through it:

| keyword | rebind the name | mutate the value | `&` (shared borrow) | `!` (mutable borrow) |
|---------|-----------------|------------------|---------------------|----------------------|
| `var`   | yes             | yes              | yes                 | yes                  |
| `let`   | no              | yes              | yes                 | yes                  |
| `val`   | yes             | no               | yes                 | no                   |
| `fin`   | no              | no               | yes                 | no                   |

- `remember` / `retain` / `preserve` - a reactive lifetime written in front of
  one of the four bindings (see the Reactive DIP).
- `lazy fin` / `lazy let` evaluate their initializer on first read. Inside a
  reactive owner they are cached derived values and are invalidated by reactive
  inputs. `lazy var` and `lazy val` are rejected.
- All four work in a runtime scope and in a compile-time one: `inline var`,
  `inline let`, `inline val`, `inline fin` are folded at compile time, and
  `deepinline …` recurses through nested inline constructs (see the CTCE DIP).
- Only `fin` may appear at top level. A global is shared, and what makes sharing
  unsafe is the name being rebindable - so `var`, `let` and `val` are all
  rejected there; use `fin`, `threadlocal`, or the `inline …` forms.

---

## 1. Bindings

```azora
var count = 0            // rebindable, mutable value
let buffer = alloc Int[8]  // fixed name, writable buffer
val config = loadConfig()  // rebindable name, frozen value
fin name = "Azora"       // fixed name, frozen value
var total: Int = 0       // explicit type
```

The two axes are independent, so each keyword rejects exactly one thing:

```azora
var p = Point(1, 2)
p = Point(3, 4)          // ok - var rebinds
p.x = 10                 // ok - var mutates

let q = Point(1, 2)
q = Point(3, 4)          // error: cannot reassign immutable binding 'q'
q.x = 10                 // ok

val r = Point(1, 2)
r = Point(3, 4)          // ok
r.x = 10                 // error: cannot assign to member 'x' through 'r'

fin s = Point(1, 2)
s = Point(3, 4)          // error
s.x = 10                 // error
```

Immutability of the value reaches through a whole access chain, and covers
index writes and mutable borrows as well as field writes:

```azora
fin o = Outer(Inner(1))
o.inner.v = 2            // error - the write lands on `o`

func bump(n: Int!) { n = n + 1 }
val c = 1
bump(c!)                 // error: cannot borrow mutably … through 'c'
```

Reassignment and compound assignment (only for `var` and `val`):

```azora
count = count + 1
count += 5
count -= 2
count *= 2
count /= 3
count %= 4
text ~= suffix           // ~= appends a stringified value
```

## 2. Primitive types

| Type | Meaning |
|------|---------|
| `Int` / `UInt` | 32-bit signed / unsigned |
| `Byte` / `UByte` | 8-bit |
| `Short` / `UShort` | 16-bit |
| `Long` / `ULong` | 64-bit |
| `Cent` / `UCent` | 128-bit |
| `Float` / `Double` / `Quad` | 32-bit / 64-bit / 128-bit floating point |
| `Bool` | `true` / `false` |
| `Char` | one Unicode code point (a scalar value: U+0000..U+10FFFF, never a surrogate) |
| `String` | UTF-8 text, counted and indexed in code points |
| `Unit` | no meaningful value (void) |
| `Any` | dynamic / erased |

**Characters and text** (decided 2026-11-07). A `Char` is a Unicode code
point, on every target: `'😀'` is one `Char`, and `ord('😀')` is 128512. A
`String` holds UTF-8, and everything that counts or positions characters counts
code points: `stringLength`, `.length`, `charAt`, `s[i]`, `substring` and
`indexOf` agree on every backend (`"aé😀".length` is 3). Indexing a string is
therefore linear in the index; code that walks a long string reads it once
with `toChars` and indexes the `Array<Char>`. Comparison and ordering of
strings are by code point. A byte that is not well-formed UTF-8 reads as
U+FFFD, and a code point that is not a scalar value is written as U+FFFD.
`toUpper` and `toLower` apply Unicode's full default case mapping (`ß` →
`SS`; a word-final `Σ` lowercases to `ς`) with no locale; `trim` removes the
White_Space property; the data is generated into `std/unicodedata.az`.

## 3. Literals

```azora
255            // Int
0xFF           // hex Int
3.14           // Double
1500.0f        // Float (suffix)
100L           // Long (suffix)
true / false   // Bool
'a'            // Char: one code point, '😀' included
"hello"        // String
null           // null literal (for nullable types)
```

A collection is written in brackets, and is the kind of collection its place
asks for; an array where nothing says otherwise:

```azora
fin row = [1, 2, 3]                          // Array<Int>
fin names: List<String> = ["a", "b"]
var seen: MutableSet<Int> = [1, 2, 2]        // two elements
fin ages: Map<String, Int> = ["ann": 31, "bo": 28]
fin gaps: Array<Int?> = [1, null, 3]
fin shapes: Array<Shape> = [Disc(2), Box(3)] // packs of several types behind one spec
```

## 4. Operators

```azora
a + b   a - b   a * b   a / b   a % b        // arithmetic
-a                                            // negation
a == b  a != b  a < b  a <= b  a > b  a >= b  // comparison
a && b  a || b  !a                            // logical
a & b   a | b   a ^ b   ~a                    // bitwise
a << b  a >> b  a >>> b                       // shifts
a ?? b                                        // null-coalescing (a if non-null else b)
a?.field                                      // safe member access
a @to b                                       // universal infix pair
"ab" * 3                                      // string repetition
```

### 4.1 Shifts

`a >> b` divides by a power of two and keeps the sign: the bits that open at the
top are copies of it. `a >>> b` opens zeros instead, so it reads `a` as nothing
but bits: `-1 >> 28` is `-1`, `-1 >>> 28` is `15`. On an unsigned type the two
are the same. `a >>>= b` stores the result, as `<<=` and `>>=` do.

- A shift is done at the width of what it shifts, whatever the count's type is:
  `b >>> 1` of the `Byte` `-2` is `127`, and `int << long` is an `Int`.
- A count below zero, or not below that width, stops the program. It is judged
  before it is narrowed: a `Byte` shifted by `256` stops too.
- `>>>` binds as `<<` and `>>` do. Where a type argument list ends, it closes
  three of them: `Box<Box<Box<Int>>>`.

## 5. String interpolation

```azora
fin name = "Azora"
fin n = 3
println("Hello, ${name}!")        // braces
println("Hello, $name!")          // bare identifier
println("${n} x ${n} = ${n * n}") // expression
```

## 6. Ranges

```azora
for i in 1..10 { … }      // inclusive 1..10
for i in 0..<10 { … }     // half-open 0..9
```

## 7. Comments

```azora
// line comment
/* block comment */
/** doc comment (attached to the following declaration) */
```

## 8. Blocks and scopes

```azora
scope {
    var x = 2            // shadows outer x
    println(x)
    println(::x)    // ::name reaches the enclosing scope
}
```

A bare `scope { … }` introduces a nested lexical scope. `::name` accesses the
same name in the parent scope. (See the Modules & Scopes DIP for named scopes.)
