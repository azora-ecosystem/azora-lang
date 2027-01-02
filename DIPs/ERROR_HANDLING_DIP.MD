# Azora Error Handling - DIP Implementation Profile

Typed, recoverable errors via error sets (`error`), failable return types
(`T ?! E`), and the `return .Variant` / `try` / `catch` / `rescue` machinery.

The IR type of `T ?! E` is just `T` - errors travel on the existing exception
transport, so failable functions have no representational overhead on success.

`?!` is the one way an Azora function says that it can fail (§7). There is no
`Result` in std, and none is planned.

## Grammar

```
ERRSET   ::= DECORATORS* VISIBILITY fail NAME { Variant, Variant, … }
FAILABLE ::= … : RETURN_TYPE ?! E             // one error set
           | … : RETURN_TYPE ?! [E1, E2]      // several
RAISE    ::= return .Variant                   // fail the current function
           | return .Variant(PAYLOAD)          // a `variant error` case
           | return ErrSet.Variant             // the same, naming the set
           | return ErrSet.Variant(PAYLOAD)
           | BRANCH -> .Variant                // a branch of a failable `= when` / `= if` body
           | throw EXPRESSION
PROPAGATE::= try EXPRESSION                     // inside a failable function or handler
STATUS   ::= try EXPRESSION                     // otherwise, true on success
           | try! EXPRESSION                    // true on failure
HANDLE   ::= try { … } catch { … }              // block form
           | EXPRESSION catch FALLBACK          // expression form (value on failure)
           | rescue { … }                       // suppress error, run block, continue
```

---

## 1. Declaring an error set

```azora
error SerializationError {
    InvalidSyntax
    InvalidNumber
    UnexpectedEnd
    DuplicateField
}
```

## 2. Failable functions

The preferred form is an expression body: a branch that is a variant of the
declared error set fails the function, any other branch is the success value.

```azora
variant error Fault {
    Over(Int)
    Missing(Int?)
}

func check(i: Int): Int ?! Fault = when {
    i > 100 then .Over(i - 100)
    i < 0 then .Missing(if i == -1 then null else i)
    else i
}
```

The statement form fails with `return`:

```azora
func check(i: Int): Int ?! Fault {
    if i > 100 { return Fault.Over(i - 100) }
    if i < 0 { return .Missing(if i == -1 then null else i) }
    return i
}

func parse(text: String): Int ?! ParseError {
    if !valid(text) {
        return .Invalid        // fails with ParseError.Invalid
    }
    return 0                   // success value
}

func decode(b: Bytes): Value ?! [ParseError, IoError] { … }
```

- `return .Variant` / `return .Variant(payload)` **fails** the function with that
  variant; `return Set.Variant` is the same, naming the set (needed when the
  function declares several sets and the variant carries a payload).
- In a `= when` / `= if` body each branch is a `return`, so `then .Variant` fails.
- `return value` yields the success value.
- In code made for several types, only some of which can fail, the error set is
  written as a fragment under an `inline if`, before the `where`:

  ```azora
  oper/ &.(rhs: Self&): Self
  inline if T is Integer then inline "?! MathError"
  where N in 2..4 { … }
  ```

  Whole vectors divide with `MathError`, real ones without.
- `return Other.X` for a set the signature does not declare is an error:
  "function declares '!E' but returns an error from 'Other'". Methods and
  properties are held to it as functions are.
- What follows `?!` is an error set, or a type parameter that stands for one:
  `'String' is no error set: a function fails with one ('error Name { … }')`.
- A member fails only as its spec says it may. `func &.read(): Int ?! B` in an
  implementation of a spec whose `read` declares `?! A`, or no failure at all,
  is refused: whoever calls it through the spec looks for nothing else. One that
  never fails keeps every promise, so `Int` implements `Int ?! A`.
- Operators are the exception. An index out of range or a whole number's
  division fails for some types only, and the operator's spec does not say so.
  Called on the type itself the failure is handled as any other; called through
  a view of the spec it ends the program, as an undeclared failure does (§4).

## 3. Raising

A function fails only through `return`. `error` declares an error set (and
`error defer { … }`); it is not a statement, and `error Set.Variant` is refused
with "a function fails with 'return', not 'error'".

```azora
return ParseError.Invalid     // fail the current function
throw someError               // throw an error value
```

A signature fragment counts too: in
`oper/ &.(rhs: T&): Self inline if T is Integer { inline "?! MathError" } { … }`
the body's `return MathError.DivisionByZero` fails the operator.

## 4. Propagation and status with `try`

In a function declaring `?! E`, `try expr` passes a failure to the caller.
Inside a `try` block the nearest handler gets the failure. In both cases the
expression yields the original value on success. An explicit `catch fallback`
also keeps the original value on success.

Elsewhere `try expr` yields a `Bool`. Success gives `true` even if the payload
was `false`, zero or Unit. A recoverable failure gives `false`. The operand
runs once and any owned payload is released. `try! expr` checks for failure
in any context. Neither form handles a panic.

```azora
fin accepted = try addBone(parent)
fin rejected = try! addBone(invalidParent)
```

A function can propagate the original value or error as follows.

```azora
func outer(): Int ?! E {
    return try inner()        // if inner() fails, outer() fails with the same error
}
```

The signature then says everything the function may fail with, so a set it
passes on and does not declare is refused:

```
line 7: this may fail with 'IoError', and the function declares '!ParseError' - add 'IoError' to it, or handle the failure with 'catch'
line 7: this may fail with 'IoError', and a closure cannot pass a failure on - handle it with 'catch'
```

- A closure's type has no place for a failure, and it may run when the function
  that wrote it is long over. A block given to an `inline` callable is the
  function's own code, and passes failures on as the function does.
- A call that may fail, written without `try` or `catch`, says that it does not
  fail here. If it does, the program ends where the failure would leave the
  function; a `catch` further out never sees it. The three targets agree on
  this (`tests/runs/undeclared-failures`).

## 5. Handling

### 5.1 Block form

```azora
try {
    fin v = risky()
    use(v)
} catch {
    println("failed")
}
```

### 5.2 Expression form (fallback value)

```azora
fin days = daysInMonth(2024, 13) catch -1
fin date = localDate(2024, 2, 29) catch LocalDate(0, 1, 1)
```

`expr catch fallback` evaluates to `expr` on success or `fallback` on failure.

### 5.3 `rescue`

```azora
func step() {
    risky()
    rescue { println("rescued!") }   // on failure, run block and continue
    println("ok")
}
```

## 6. Panics vs. failures

- `panic "message"` / `panic(cond)` - unrecoverable programmer error (see the
  Contracts & Assertions DIP).
- `return .Variant` / `?!` - recoverable, typed errors handled by callers.

## 7. Why `?!` and not `Result`

Two answers to "what if this fails" would split every library in two, with
adapters between them. Azora keeps the one that is part of the signature:

- **It costs nothing on success.** `T ?! E` is a `T` where the program runs. A
  `Result<T, E>` is a value of its own, built and taken apart at every call,
  and owns what it holds when `T` does.
- **It cannot be dropped by accident.** A `Result` nobody looks at is a failure
  nobody sees. A failure that is not handled ends the program.
- **Several sets need no wrapper.** `?! [ParseError, IoError]` is written where
  a `Result` needs a third type that holds both, and a conversion into it.
- **Success stays plain.** `return value` returns the value, and
  `try a() + try b()` reads as the sum it is, with no `Ok(…)` around it.

What a `Result` is better at is *keeping* an outcome: a list of them, one per
file. A `variant enum` written for the purpose says that better than a general
one, since it names what happened (`Loaded(Texture)`, `Missing(Path)`), and
`T?` serves where the reason does not matter.

## 8. Conversions that may fail

`Into` and `From` always succeed. The two that may not are `TryInto<T, E>` and
`TryFrom<T, E>` in `std.core`, with the error set as their second argument:

```azora
error PortError {
    Negative
    TooLarge
}

impl TryFrom<Int, PortError> for Port {
    func tryFrom(value: Int): Self ?! PortError {
        if value < 0 then return .Negative
        if value > 65535 then return .TooLarge
        return Port(value)
    }
}

fin port = Port::tryFrom(input) catch Port(80)
```

`TryInto`'s member is the property `tryInto`, and `label.tryToInt` its name for
`TryInto<Int, …>` (CAST_DIP §1.6).
