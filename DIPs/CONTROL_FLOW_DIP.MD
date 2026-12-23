# Azora Control Flow - DIP Implementation Profile

Conditionals, loops, pattern matching.

## Grammar

```
IF     ::= if COND { … } [else if COND { … }] [else { … }]
IFEXPR ::= if COND { EXPR } else { EXPR }              // as an expression
WHILE  ::= while COND { … }
FOR    ::= for NAME in ITERABLE { … }
LOOP   ::= loop { … }                                  // infinite; exit via break
WHEN   ::= when SCRUTINEE { PATTERN -> { … } … [else -> { … }] }
JUMP   ::= break [:label] | continue [:label]
LABEL  ::= label: (for … | while … | loop …)
```

---

## 1. Conditionals

```azora
if n <= 1 {
    return 1
} else if n < 10 {
    return n
} else {
    return 10
}
```

As an expression:

```azora
fin sign = if x >= 0 { 1 } else { -1 }
```

A one-statement branch uses `then`; an expression branch uses `then` followed
by its value. The marker may start on the next line after the condition.

```azora
if ready then start()
fin sign = if x >= 0
then 1
else -1
```

## 2. Loops

```azora
for i in 1..10 { sum += i }        // inclusive range
for i in 0..<10 { … }              // half-open range
for item in collection { … }        // iterable

var i = 0
while i < 7 { i += 1 }

loop {                              // infinite loop
    i += 1
    if i == 7 { break }
}
```

### Descending ranges

`for i in size>..0` visits `size - 1, size - 2, …, 0`. The left
bound is excluded and the right bound is included. Equal bounds or a left bound
below the right bound produce an empty range. `5>..0 by 2` visits `4, 2, 0`:
stepping starts at the first included value, not at an ascending-range alignment.

The two bounds and optional step are evaluated once, left to right, before the
loop starts. A step must move the range forward; a step that does not (`by 0`,
a negative one) fails even for an empty range: `the step 'by 0' does not move
the range forward`. `continue` advances normally; `with index` counts visited
rows from zero. A walk ends at its type's limit instead of wrapping into a new
row.

As directed on 2026-09-09, `reverse` is an ordinary identifier, not a keyword.
The former loop modifier and `reverse..` operator are removed; `>..` is the
descending form. Ordinary library functions named `reverse` remain legal.

### Ranges are values (RANGE_DIP)

`a..b`, `a..<b` and `a>..b` build a `Range<T>` for any ordered `T`, wherever an
expression may stand: `fin r = 0..<n`, a parameter, a field, `x in r`. `for`
walks a range - a literal or a value - of every integer width, `Char`
(skipping the surrogates), `Float`, `Double` and any type that
implements `Step`; `by s` steps by `s`, which has the type the range steps by
(`Int` for `Char`). `for i in a..b` over `Int` stays the counter loop it always
was. The step rules, the rows and the messages are RANGE_DIP §6's; ranges in a
`where` clause and an `inline for` are still compile-time integer ranges.

### An array is walked as it was when the loop began

`for x in xs` goes over the elements `xs` has when the loop starts. The body may
change an element (`xs[0] += x`), and any other array; a change of how many there
are, or of which array it is, is refused where it is written - `add`, `insert`,
`remove…`, `pop`, `clear`, `xs = …`, and an assignment to what holds the array:

```azora
for x in xs then xs.add(x)
// cannot add to 'xs' inside the 'for' that walks it (line 1): the loop goes over
// the elements it began with; walk it by position, or make the change after the loop
```

The last change before leaving the loop is fine, since nothing is walked after it:

```azora
for x in xs with i {
    if x != wanted then continue
    xs.removeAt(i)
    break
}
```

`for x in xs.clone()` walks a copy, and `for i: Int in 0..<xs.size` counts
positions; both may change `xs` freely. What a called function changes is not
seen here: the interpreter stops such a walk with an error of its own.

### A loop used as a value

A `for` with an `else` is a value: what the turn that finds it ends in, or the
`else` when none does.

```azora
func firstOver(xs: Array<Int>&, limit: Int): Int = for x in xs { if x > limit then break x } else -1

fin row = for i: Int in 0..<names.size { if names[i] == wanted then break i } else names.size
```

It runs where it is reached and only there: in a branch of an `if`, or after
`&&` and `||`, it runs when that branch is taken.

```azora
fin at = if few then 0 else for i: Int in 0..<rows.size { if rows[i].free then break i } else rows.size
```

Where a value may be passed over in a way a loop cannot follow - the condition of
a `while`, what follows `??`, `?=` or `catch` - the loop is refused, and the
message says what to do: name what it finds first, or `return` it from a function.

The `else` value is worked out before the loop begins, also when the loop goes
on to find something: keep it cheap, and free of effects.

### 2.1 break / continue

```azora
for n in 0..<10 {
    if n % 2 != 0 then continue
    if n == 8 then break
}
```

### 2.2 Labeled loops

```azora
outer: for i in 0..<3 {
    for j in 0..<3 {
        if i + j == 2 then break:outer
    }
}
```

## 3. Pattern matching (`when`)

```azora
when value {
    Shape.Circle(r)  -> { return r * r * 3 }
    Shape.Rect(w, h) -> { return w * h }
    Shape.Empty      -> { return 0 }
    else             -> { return -1 }
}
```

- Matches enum variants, variant cases (with destructuring), and value patterns.
- A whole number written as a pattern takes the type of what is matched: `0 ->`
  stands for a `Long`, a `UByte` or a `Double` as it does for an `Int`.
- Multiple patterns per arm are comma-separated.
- Exhaustive over a slot/enum, or ends with `else`.

Boolean guard expressions use the following form, or `when true { ... }`:

```azora
fin chosen = when {
    condition -> value
    else -> fallback
}
```

Conditions may be calls
with arguments. They are checked as `Bool` and evaluated in written order until
the first match. Comma-separated guards use short-circuit logical OR, and only
the selected value is evaluated. Guard expressions require `else`: an arbitrary
last condition cannot prove exhaustiveness or become an unconditional fallback.

## 6. Deferred execution

```azora
defer { cleanup() }          // runs at scope exit
```

See also the Error Handling DIP (`try`/`catch`/`throw`) and the Concurrency DIP (`await`).

## 7. Single-statement unsafe scopes

`unsafe statement` creates the same safety boundary as `unsafe { statement }`.
The following statement is outside that boundary. Multiple statements require
the braced form; neither form changes ownership or permits a borrow to outlive
its owner.
