# Azora Types - DIP Implementation Profile

The type grammar: named types, generics, nullability, borrows, error types,
collections, functions, pointers, tuples, `typealias`, and casts.

## Grammar

```
TYPE ::= NAME
       | NAME < TYPE, … >             // generic instantiation
       | NAME < TYPE, N >             // const-generic (value) argument
       | TYPE ?                        // nullable
       | TYPE & ORIGIN_FENCE?          // immutable borrow, optionally rooted
       | TYPE ! ORIGIN_FENCE?          // mutable borrow, optionally rooted
       | TYPE *                        // pointer
       | TYPE ?! ERRSET                // failable (ERRSET = E | [E1, E2])
       | ...T                          // variadic pack (prefix)
       | ( TYPE, … ) -> TYPE           // function type
       | Array<T> | Array<T, N>        // arrays (sized / unsized)
       | List<T> | Set<T> | Map<K, V>  // collections
       | Tuple<A, B, …>                // tuple
       | TYPE with FILTER              // type-filter composition (ECS)
       | TYPE without FILTER

TYPEALIAS ::= typealias NAME <...GENERICS>? = TYPE
ORIGIN_FENCE ::= '|' ORIGIN (',' ORIGIN)* '|'
ORIGIN ::= NAME | self (. INTEGER)? | ...NAME
```

---

## 1. Named & generic types

```azora
var a: Int
var xs: List<Int>
var m: Map<String, Int>
var b: Box<Double>
```

Const-generic (value) arguments:

```azora
var fixed: Array<Int, 3>      // 3 is a compile-time value parameter
```

## 2. Nullable types

```azora
var maybe: Int? = null
fin v = maybe ?? 0            // null-coalescing
fin x = obj?.field           // safe access → T?
```

### 2.1 Narrowing

*(Decided by the owner 2026-11-19, roadmap R-9; implemented on every backend.)*

A binding of type `T?` whose name cannot be rebound - a `fin` or `let` local,
or a parameter that is not an exclusive borrow - reads as `T` wherever a test
has proven it is not null:

```azora
fin key = keyFor(code)
if key != null && pressed(key) { … }      // right operand of `&&`
if key == null || !pressed(key) { … }     // right operand of `||`
if key != null { use(key) } else { … }    // the branch the test selects
fin n = if key != null then rank(key) else 0
while key != null && n < 3 { … }          // a loop body
if key == null { return }                 // the rest of the block, after an
use(key)                                  // `if` whose other branch cannot
                                          // fall through (return, throw,
                                          // break, continue)
```

The tests are `x != null` and `x == null` (either side may be `null`),
combined with `&&`, `||`, `!` and parentheses.

- A `var` or `val` never narrows: its name can be rebound, so anything between
  the test and the read could set it back to null.
- A lambda's body starts with nothing narrowed; a capture is a binding of its
  own.
- A nested declaration of the same name is a new binding and is not narrowed.
- `take x` on a narrowed `x` moves the value out and leaves the optional
  empty, as `take x.require()` does. `x.require()` and `x.take()` still ask
  the optional itself, so code written before narrowing keeps its meaning.
- A narrowed pack or array reads as the value the optional holds, so writing
  through it (`b.v = 1`, lending it as `b!`) reaches that value. Any other
  narrowed read is a copy, and writing through it is refused.

### 2.2 Equality

Two optional values are equal when both are absent, or when both are present
and what they hold is equal by its own `==`: a pack by the `==` it declares, a
tuple or an array part by part.

```azora
fin a: (Int, String)? = (1, "x")
fin b: (Int, String)? = (1, "x")
a == b              // true
a == (1, "y")       // false
a == null           // false
```

A `when` over a pack or a tuple matches a pattern that is a value by the same
`==`.

## 3. Borrows

```azora
func read(x: Int&)  { … }    // immutable borrow
func write(x: Int!) { x = 1 } // mutable borrow (propagates back)
fin borrowed: Buffer& = owned
var exclusive: Buffer! = owned

func &.name(): String&|self| = self.name.&
func choose(a: Node&, b: Node&): Node&|a, b| { … }
```

An origin fence names the input storage from which a returned borrow may be
derived. It is written without spaces, cannot be empty, and precedes trailing
nullability: `Node&|source|?`. It is not a collection, union, pipe expression,
or user-declared lifetime.

(`shared`/`weak` reference kinds are planned via `std.memory`.)

## 4. Error (failable) types

```azora
func parse(s: String): Int ?! ParseError { … }
func decode(b: Bytes): Value ?! [ParseError, IoError] { … }
```

See the Error Handling DIP.

## 5. Collections

```azora
Array<T>           // fixed/unsized array (Array<T> == Array<T, *>)
Array<T, 4>        // sized array
List<T>            // immutable list (spec)
MutableList<T>     // mutable list
Set<T> / MutableSet<T>
Map<K, V> / MutableMap<K, V>
Tuple<A, B>
```

## 6. Function types

```azora
Func(Int) -> Int
Func(String, Int) -> Bool
Func() -> Unit
```

## 7. Pointers

```azora
var p: Int* = alloc 42
println(*p)             // deref
*p = 99
```

See the Allocators & Memory DIP.

## 8. `typealias`

```azora
typealias Vector3 = Vec3
typealias Array<T> = Array<T, *>
typealias Handler = Func(Event) -> Unit
```

## 9. Casts

```azora
x as T       // static / converting cast (e.g. 5 as String)
x as? T      // dynamic (checked) downcast → T?
x as* T      // reinterpret (bit) cast
```

- `x as String` stringifies; numeric `as` converts.
- `x as? T` yields the value if it is a `T`, otherwise `null`.
- These desugar to `cast<T>(x)` / `dyncast<T>(x)` / `bitcast<T>(x)`.

A type says how it converts by declaring the matching operator:

```azora
oper as     // converting / static conversion
oper as?    // checked runtime conversion
oper as*    // bit reinterpretation
```

```azora
impl Celsius {
    oper as<U> &. = Fahrenheit(self.degrees * 1.8 + 32.0)
    oper as?<U> &. = if self.valid { Fahrenheit(…) } else { null }
    oper as*<U> &. = Fahrenheit(self.degrees)
}
```

Each form is its own member, so a type may define any subset and the others keep
the built-in behaviour. Because the surface syntax and the `` intrinsics are
the same expression, an overload answers both spellings: with `oper as?` declared,
`c as? Fahrenheit` and `dyncast<Fahrenheit>(c)` both call it. A checked cast
with no overload still falls back to the runtime type test, yielding `null` when
the value is not a `T`.

## 10. Type checks

```azora
if x is Int { … }
fin ok = value is Serializer
```

## 11. Type-level functions

Compile-time `type` functions are covered in the CTCE DIP.

Type macros are gone: a library can no longer invent type syntax, so a type is
written with generics and always means the same thing regardless of what is
imported. `List<T>` rather than `[T]`, `Map<K, V>` rather than `[K: V]`,
`Tuple<A, B>` rather than `(A, B)`. See the Macro DIP for the full mapping.

## Fixed-width integer execution (2026-10-04 repair)

Integer arithmetic wraps modulo 2^width; signed results use two's complement.
For example, `Int` maximum plus one is `-2147483648`, and `Byte(127) + Byte(1)`
is `-128`. Interpreter evaluation, typed IR folding, LLVM, and WASM use this
rule. Integer literals must fit the width of their declared position, including
wide literals whose exact digits exceed a signed `Long`.

Runtime integer arithmetic is folded after type resolution so an AST fold
cannot turn a wrapping `Int` expression into a widened integer literal.
Numeric casts retain their explicit conversion semantics. The test coverage
for this repair qualifies 8/32-bit overflow, increments, minimum negation,
64-bit unsigned division, and 128-bit literal preservation; it does not qualify
all 128-bit execution, division edge cases, shift counts, or compile-time
arithmetic across every width.
