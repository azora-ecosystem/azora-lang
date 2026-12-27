# Azora Compile-Time Code Evaluation (CTCE) - DIP Implementation Profile

CTCE (a.k.a. CTFE) folds constants, evaluates `inline` constructs, runs `type`
functions, and specializes generics/variadics before backend lowering.

## Grammar

```
CONST     ::= inline (var | val | fin | let) NAME [: Type] = EXPR
INLINE_IF ::= (inline | deepinline) if COND { DECLS/STMTS } [else { … }]
INLINE_FN ::= (inline | deepinline) func NAME(…): Ret { … }
INLINE_FOR::= inline for NAME in ...PACK { … }        // compile-time unroll
INLINE_BLK::= inline { … } | deepinline { … }
TYPE_FN   ::= type NAME(PARAM: Type, PACK: ...Type) [where CLAUSE] { TYPE_STMTS; return TYPE }
SPLICE    ::= inline "source string"          // splice a string as source
```

- `inline` - evaluated at compile time; results are kept in the program.
- `deepinline` - like `inline` but recurses into nested inline constructs and
  folds them away entirely (nothing remains if the branch is not taken).

---

## 1. Compile-time constants

```azora
inline fin SIZE = 8
inline fin AREA = SIZE * SIZE      // folded to 64
var buf = Array<Int, SIZE>          // used in a dependent type
```

Constants (Bool/Int/etc.) are visible both at compile time (`inline if DEBUG`)
and at run time (`fin d = DEBUG`).

## 2. Inline functions

```azora
inline func square(x: Int): Int = x * x
println(square(5))            // folded to 25 at the call site
```

With arguments known at compile time an inline function is worked out then, its
loops, bit operations and comparisons of enum values included:

```azora
inline func bits(count: Int): Int {
    var all = 0
    for i: Int in 0..<count then all |= 1 << i
    return all
}
inline fin mask: Int = bits(5)      // 31
```

With other arguments it stands in the call's place or is called; which of the two
changes nothing a program can see (FUNCTIONS_DIP §1.7). A constant with a stated
type is folded as that type: `inline fin top: UByte = 255`.

## 3. Conditional compilation

```azora
inline if DEBUG {
    func debugHook() { … }         // present in the IR iff DEBUG
}
deepinline if RELEASE {
    // fully removed when RELEASE is false
}
```

## 4. Compile-time control forms in 0.1

| Context | Branch | Repeat |
|---|---|---|
| Top-level declarations and statements | `inline if`, `deepinline if` | `inline for` |
| Pack fields | `inline if`, `inline when` | `inline for` |

An unroll needs a finite range, list or pack so the compiler knows how many
copies to generate. The parser rejects `inline while`, `inline loop` and
their deep forms. A single conditional field uses `inline if`. A choice
of fields by a constant parameter can use `inline when`.

`deepinline` controls evaluation within a selected branch or block.
It adds no second way to unroll a sequence. Use `inline for` for the
iteration and `deepinline if` inside a statement body when needed.
There is no `deepinline for` or `deepinline when`. These rules concern
explicit prefixes. Ordinary control flow inside a function evaluated
at compile time follows the evaluator's rules.

```azora
inline for Field in ...T {
    // unrolled once per pack element at compile time
}

inline for Ty in ...T with index then let store$index: Storage<Ty>! = storageIn<Ty>(world, index)
```

`with index` counts the turns, and `$index` in a name written in the body makes a
name for each: `store0`, `store1`. A turn of one statement takes `then`. In a
turn over types `inline if Ty is Spec then … else …` keeps one branch, and the
other need not make sense for that type.

## 5. Type properties (`deepinline prop`)

A declaration that computes **a type from types**, evaluated entirely by CTCE:

```azora
@Since("0.1")
deepinline prop promote<...T>: Type where T.length >= 2 && T is Number {
    var result: Type = T.0
    for candidate: Type in T[1...] {
        if candidate::rank > result::rank {
            result = candidate
        }
    }
    return result
}

func<A, B> add(a: A, b: B): promote<A, B> { … }   // used as a type
```

- The name is capitalized, because a use site reads it as the type it produces.
- The result type is always `Type`; returning anything else is an error.
- `...T` is a variadic type pack; `T.length`, `T.0`, `T[1...]` and `Type::rank`
  inspect the pack and its type metadata.
- `where … is Spec` bounds every pack member to a spec.
- Every binding is written out (`var result: Type = …`): nothing is inferred.
- All four binding keywords apply - `var`/`val` rebind, `let`/`fin` do not.
- The body may branch with a statement `if`, loop with `for`, and call another
  type property by name (`NumericResult<A, B>`).
- A use site spells it exactly like a generic type: `promote<Int, Double>`.
  There is no separate call syntax - the older `@promote(…)` form was removed.

## 6. Source splicing (`inline "…"`)

```azora
inline "func generated() { return 1 }"    // parse a string as source and splice it
```

Constant strings are expanded at compile time; `$var` interpolation requires an
`inline for … with index` context. (The `mixin` keyword was removed - use
`inline "…"`.)

## 7. Runtime intrinsics

Certain functions (`println`, `toString`, `channel`, `async`, `cancel`) are
runtime intrinsics that CTCE never folds - see the Compiler Intrinsic DIP.
