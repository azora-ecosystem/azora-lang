# Azora Control Flow - DIP Implementation Profile

Conditionals, loops, pattern matching.

## Grammar

```
IF     ::= if COND { … } [else if COND { … }] [else { … }]
IFEXPR ::= if COND { EXPR } else { EXPR }              // as an expression
WHILE  ::= while COND { … }
FOR    ::= for NAME in ITERABLE { … }
LOOP   ::= loop { … }                                  // infinite; exit via break
WHEN   ::= when [SCRUTINEE] { BRANCH … [ELSE] }          // without a SCRUTINEE, a PATTERN is a condition
BRANCH ::= PATTERN [, PATTERN …] (then STMT | { … })
ELSE   ::= [PATTERN, …] else (STMT | { … })
JUMP   ::= break [:label] | continue [:label]
LABEL  ::= label: (for … | while … | loop …)
```

---

## 1. Conditionals

A leading `(name = expression)` in an `if` condition evaluates the expression once.
It binds the result like a `fin` in the rest of the condition and both branches.
The name goes out of scope at the end of the `if`. This works in a statement,
a return and an expression body.

```azora
func !.playNamed(name: String)
scope if (index = self.animation.indexOf(name)) >= 0 then self.playAnimation(index)

func distance(a: Int, b: Int): Int =
    if (delta = a - b) >= 0 then delta else -delta
```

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

It runs before the statement it stands in, also when it is written after other
parts of it: in `total(f(), for …)` and in `"${f()} ${for …}"` the loop comes
first. What stands outside a function has no statement for it to run before: it
is refused in a global and in the default of a field or a parameter.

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
    Shape.Circle(r) then return r * r * 3
    Shape.Rect(w, h) {
        trace "a rectangle"
        return w * h
    }
    else return 0
}
```

A branch is written one of two ways, in every `when` - a statement, a value, a
`return when`, an `inline when` over a pack's fields and a `when` in a type
computation:

```
condition then expression
condition { statements }

else expression
else { statements }
```

- Where the `when` is a value, the last expression of a block is the block's
  (§3.1).
- `then` takes no block, and a block no `then`; `else` takes no `then`.
- The `{` after a condition always opens the branch's block. A condition that
  ends in a trailing lambda is written in parentheses:
  `(xs.any { it > 1 }) then …`.
- An `else` that opens a line of a `when` is the `when`'s own. An `if` in a
  branch that has an `else` writes it before the line ends, or stands in
  braces. After the `when`'s `else` no other can follow, so an `if` there may
  go on over several lines.
- A line that opens with a dot is the next branch when it is `.Case then`,
  `.Case {` or `.Case, …`, and otherwise goes on with the value above it. Since
  a member can take a trailing lambda, `.name {` in lower case is a member:
  after a value on the line above, a case in lower case is written with `then`.

- Matches enum variants, variant cases (with destructuring), and value patterns.
- A whole number written as a pattern takes the type of what is matched: `0 then`
  stands for a `Long`, a `UByte` or a `Double` as it does for an `Int`.
- Multiple patterns per arm are comma-separated.
- Exhaustive over a slot/enum, or ends with `else`.

Boolean guard expressions use the following form, or `when true { ... }`:

```azora
fin chosen = when {
    condition then value
    else fallback
}
```

Conditions may be calls
with arguments. They are checked as `Bool` and evaluated in written order until
the first match. Comma-separated guards use short-circuit logical OR, and only
the selected value is evaluated. Guard expressions require `else`: an arbitrary
last condition cannot prove exhaustiveness or become an unconditional fallback.

A guard `when` knows what its conditions proved, as an `if` does - written as a
statement, a value or a `return when`:

```azora
when {
    name == null then return 0
}
return name.size             // it is there from here on
```

### 3.1 A `when` used as a value

A `when` gives a value wherever one is written - to a binding, a place that is
assigned, an argument, a `return`, a function's body after `=`. Its branches do
all they do in a statement: they run statements and name the parts of a case.

```azora
fin area = when shape {
    .Circle(r) then r * r * 3
    .Rect(w, h) {
        trace "a rectangle"
        w * h
    }
    .Empty then 0
}

for order in orders {
    total += when order.state {
        .Paid(amount) then amount
        .Refused { continue }
        .Broken(why) { return -1 }
    }
}
```

- The last expression of a block is its value. A block may end in what leaves
  instead - `return`, `break`, `continue`, `throw`, `panic` - and so may a
  branch after `then`; at least one branch gives a value.
- One branch is always taken: every case is covered, or there is an `else`. An
  optional has one case more, `null`; `true` and `false` cover a `Bool`; what is
  matched by number, text or `is` needs an `else`.
- What it asks about is worked out once, before its branches are compared. A name,
  a field, a property or an element is read where it is compared.
- A local the block made and ends in goes out with the value, as one a function
  returns does. Anything else follows the rules of an assignment: a value that
  is not `Copy` is given with `take` or copied with `.clone()`.
- A branch may lend, with `.&`, what is still there after it; then all of them
  lend. What the block made, a part of a case and `.!` are not lent.
- The type is the one the place names, and otherwise the one the branches meet
  at, as for an `if`: a number written plainly takes the type of the others, and
  `null` makes it optional. A `.Case` needs one of the two:
  `fin color: Color = when …`.

A `when` whose branches only choose one of several values, naming no parts, is
the same as the chain of `if`s it stands for. One that does more, or that
compares what a call gives with more than one value, runs before the statement it
stands in, and is refused where a loop used as a value is (§2): in the condition
of a `while`, after `??`, `?=` or `catch`, in a global and in the default of a
field or a parameter. There, name what the call gives first:
`fin side = next()`, then `when side { … }`.

## 6. Deferred execution

```azora
defer { cleanup() }          // runs as the function ends
```

A `defer` runs as its function ends, however it does, the last one reached first.
One in a loop runs once for each turn that reached it, and each looks at what the
variables of its own turn held as that turn ended:

```azora
for i in 0..<3 {
    let file = open(i)
    defer { println(file.name) }     // three names, the last file's first
}
```

A local that a `defer` in its block may look at is destroyed after the `defer`
ran. Any other is destroyed where its block ends, and one of a block that a
failure leaves before the `catch` around it runs.

See also the Error Handling DIP (`try`/`catch`/`throw`) and the Concurrency DIP (`await`).

## 7. Single-statement unsafe scopes

`unsafe statement` creates the same safety boundary as `unsafe { statement }`.
The following statement is outside that boundary. Multiple statements require
the braced form; neither form changes ownership or permits a borrow to outlive
its owner.
