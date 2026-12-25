# Azora Error Handling - DIP Implementation Profile

Typed, recoverable errors via error sets (`error`), failable return types
(`T ?! E`), and the `return .Variant` / `try` / `catch` / `rescue` machinery.

The IR type of `T ?! E` is just `T` - errors travel on the existing exception
transport, so failable functions have no representational overhead on success.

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
PROPAGATE::= try EXPRESSION                     // re-raise on failure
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
  "function declares '!E' but returns an error from 'Other'".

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

## 4. Propagation with `try`

`try expr` re-raises the error to the caller (the enclosing function must itself
be failable):

```azora
func outer(): Int ?! E {
    return try inner()        // if inner() fails, outer() fails with the same error
}
```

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
