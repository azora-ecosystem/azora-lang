# Azora Ownership, Borrowing, Copying, Cloning, and Moving - DIP Implementation Profile

> Status: partly implemented in Azora `0.0.5`.

## Implementation status

| Section | State |
|---------|-------|
| §1 capability specs (`Clone`, `Copy requires Clone`) | **done** - specs in `std/traits/traits.az`, with implementations generated in `std/traits/core.az`. There is no third capability for moving: every value can be given away, so `take` asks nothing of its operand |
| §2–§6, §24 the four binding modes | **done** |
| §7 binding mutability vs ownership capability | **done** |
| §8 implicit copying | **done** - a non-`Copy` value that a binding, field or element owns is rejected without `take` or `.clone()` when it is passed by value (to a function, a method, a constructor, a collection's `add`/`insert`/`put`), stored by assignment in a field, an element or an owning local, or used to initialise a new binding (D-7, 2026-11-07; a borrow `x.&` is the third answer there); arrays are never `Copy`. An optional is given away as what it holds is, and each side of an `if`, a `??` or a `catch` is judged as if it stood there alone (2026-12-23, §17). A pack that writes a `dtor`, or holds an exclusive borrow (`T!`), is never `Copy` (2026-11-06, decision D-6) |
| §9 `.clone()` | **done** - a `bridge spec Clone` member; the compiler supplies a field-wise clone, and a written `impl` overrides it |
| §10 `take` | **done** - move recorded, use-after-take reported, including across control flow: a move inside a loop is rejected (the next iteration would use it), and a move every branch makes outlives the branch |
| §11 moving a field out | **done** - a field is spent on its own (`take a.db` leaves the rest of `a` usable and only `a.db` unreadable), and moving one out asks the same access a write does, so a shared borrow of the owner is rejected |
| §12 borrows, including the exclusivity rules | **done** - a mutable borrow is exclusive for its lifetime, the owner cannot be read or moved while one is live, shared borrows coexist, and a borrow cannot give the value away: `take`/`lend` on a borrowed parameter, receiver or binding is rejected. Within one call, an argument that borrows mutably (by its parameter, its field or `.!`; the receiver and an in-place operator's operand included) reaches nothing another argument borrows, and one the callee is given (`take`, `lend`) reaches nothing another argument borrows or is given; an argument borrowed mutably without `.!` meets a live shared borrow as `.!` does; what a call lends counts as its origin against the call's other, unlent arguments (2026-12-09) |
| §13 borrow origins `T&|a|` | **done** - an origin must name a borrowed parameter or the receiver, and a `return` rooted in a binding must be one of them. Lifetimes themselves stay inferred |
| §13 lending (`a: lend T` / `lend a`) | **done** - ownership goes to the callee and comes back, so a non-`Copy` value can be passed in more than once; the declaration and the call both say `lend`. The caller keeps the value: the callee does not free it, and may not give it, a field or an element of it away (2026-12-10) |
| §20 capabilities as generic constraints | **done** |
| §21 derivation rules | **done** for packs, enums and tagged unions |
| §22 diagnostics | **done** for the take / implicit-copy / rebind / mutate cases |
| §17 optional `take` | **done** - `take opt.require()` and the `opt.take()` shorthand yield the value and leave the optional `null`; taking out of an empty optional is caught. An optional started as `null` owns what it is given, and what a `T&?` shows is neither kept nor taken (2026-12-24) |
| §18 smart pointers | **partial** - shared counter storage and atomic reference operations are implemented; automatic scope cleanup, owned pointee destruction and safe weak promotion remain unqualified |
| §15 async ownership | **done** - a borrowed parameter still read after an `await` or `delay` is rejected, with the three fixes named; a borrow that ends before the suspension is an ordinary borrow |
| §16 closure captures | **done** for what a body shows - borrow and clone captures are accepted, and a `take` inside a closure moves the outer binding, in an `async` closure as much as a plain one. Which closures *escape* is not analysed, so an escaping capture is not yet required to be explicit |
| §14 destruction | **partial** - owners are destroyed on every scope exit, with recursive field destruction; a by-value parameter owns what it receives and is destroyed by its callee unless moved on (2026-11-06). Not yet: failed partial construction, and erased-generic and variadic parameters, which keep the older convention (the call site frees a temporary the callee does not keep) |
| §19 non-movable types | **removed** - every value is movable |

Enforced today: which values may be duplicated, which may be given away, which
may not be used after being given away, **borrow exclusivity** - a mutable
borrow is the only live path to its owner for as long as it lasts - and that a
borrow does not outlive the call it was made for, whether it is named as the
origin of a returned borrow or held across a suspension.

A borrow's lifetime is its holder's scope: `let m: User! = user.!` lasts until
`m` goes out of scope, while `rename(user.!)` ends with the statement. That is
enough for §12's rules without a region analysis. Across a function boundary
(§13) and across a suspension (§15) the check is on the signature rather than on
a region: an origin must name something the call borrows, and a borrow still
read after an `await` is rejected outright.

Three places where the implementation deliberately differs from the text below:

- **`String` is `Copy`.** §8's list of primitives leaves it out, but Azora
  strings are immutable values rather than owned buffers, so treating them as
  copyable is sound and is what every existing program assumes.
- **`Unit` has no capabilities.** It carries nothing, so there is no value to
  move, clone or copy - and a `clone` taking one would need a `void` parameter.
- **`clone` is compiler-supplied.** `Clone` is a `bridge spec`, so a conforming
  type gets a field-wise clone for free and only writes an `impl` when its
  duplication needs saying - that one then wins.
- **The capabilities are named `Clone` and `Copy`.** There is no third one for
  moving: every value can be given away with `take`.
- **A binding initialised from a place owns what it holds** (decision D-7,
  2026-11-07). `var b = a`, `fin v = h.items` and `fin e = xs[i]` with a
  non-`Copy` value are rejected, as passing it by value is (§8, D-6): write
  `take a` to move it, `a.clone()` for an independent value, or a borrow -
  `let r: T& = a.&`, `let m: T! = a.!` - to read or change it in place. A
  binding never silently aliases. A temporary (a call, a construction, a
  literal) and a computed property (a member the pack does not store, any
  member of a spec) are not places, so they bind as before. Bindings the
  parser makes - a contract's result, a destructured loop row - keep reading
  the value they name. Implemented 2026-11-07 (`BindingFromPlaceTest`,
  `BindingOwnershipExecTest`). Not yet covered: a nullable non-`Copy` value
  (`fin o = h.maybe` where `maybe: Handle?`), which §8's by-value check does
  not cover either, and pattern bindings (`when`, `if let`).
- **A borrow binding is never rebound** (decided 2026-11-07). A mutable borrow
  is held by `let` - a fixed name through which the value changes:
  `let m: User! = user.!`. A shared borrow is held by `fin` or `let`. `var` and
  `val` are rejected for both ("a borrow is not rebound"), and so is `fin` for
  a mutable borrow, since `fin` fixes the value too. (The checker had required
  `var` for a mutable borrow, against this document's own examples.)
- **A call that returns a borrow lends it** (2026-12-08). `func view(): Box&`
  hands back a borrow of a value someone else owns, so `fin a = view()` and
  `let a = view()` hold that borrow and `let a: Box& = view()` declares it.
  Through a shared one nothing changes: not by assignment (`a.n = 2`,
  `view().n = 2`), not as a `!` argument, not by a mutating method. `var` and
  `val`, or a declared owning type (`var a: Box = view()`), need a value of
  their own - `view().clone()`, or the copy a `Copy` type makes by itself.
  The same holds for a method that returns a borrow (`holder.peek()`) and a
  static cast to a borrow type (`x as Box&`)
  (`SharedBorrowWriteTest`). A mutable borrow a call lends
  (`func counterOf(b: Bag!): Counter!`) is held by `let` alone, as any mutable
  borrow is: `var`, `val` and `fin` are refused for every type, a `Copy` one
  too, since copying it quietly would turn a write meant for the bag into a
  write to a copy. `let c = counterOf(bag)` changes the bag through `c`;
  `counterOf(bag).clone()` or a declared owning type
  (`var c: Counter = counterOf(bag)`) is a copy
  (`OwnershipTest.aMutableBorrowACallLendsIsHeldOnlyByLet`,
  `aLetHoldsTheMutableBorrowACallLends`).

An `impl` of a spec member may omit its return type and take the one the spec
declared. That is what makes `func &.clone()` in §21 legal without
contradicting "return types are never inferred" (`DO_NOT_INFER_RETURN_TYPE.MD`):
the type *is* declared, once, on the contract.

Azora uses ownership and borrowing to provide deterministic destruction and memory safety without exposing Rust-style lifetime parameters in ordinary code.

The model is built around:

- four binding/value mutability modes: `var`, `let`, `val`, and `fin`;
- implicit copying for `Copy` types;
- explicit duplication with `.clone()`;
- explicit ownership transfer with `take`;
- shared borrows with `T&`;
- mutable borrows with `T!`;
- compiler-inferred lifetimes;
- concrete borrow-origin fences such as `T&|source|` or `T&|...sources|`
  (required on public/spec borrow returns, inferable in private implementations
  with one proven source);
- ownership-safe asynchronous functions.

### Lifecycle ownership is never borrowed

Lifecycle declarations have only static and owned-instance forms:

```azora
ctor () { /* static startup */ }
ctor .(value: T) { /* initialize owned self */ }

dtor () { /* static shutdown */ }
dtor .() { /* destroy owned self */ }
```

`ctor .(...)` receives a special, compiler-checked initialization privilege. It
may initialize each previously uninitialized `fin` field exactly once and may
initialize `var` fields; this does not make the constructor a `Self!` borrow.
Every required field must be initialized on every successful exit, and no field
may be read before initialization. Moving a named owned argument into owned
storage is explicit (`self.value = take value`), while literals and temporaries
are already owned rvalues.

`dtor .()` consumes the lifetime of one owned `self` and runs exactly once.
It cannot move, return, store, or otherwise resurrect `self`. Fields remaining
initialized after its body are destroyed exactly once by the compiler. A failed
partial construction cleans up only fields proven initialized; it never calls
the full instance destructor on an incompletely constructed value.

`ctor ()` and `dtor ()` have no receiver or parameters. They are type-level
startup and shutdown hooks, ordered by dependencies and torn down in reverse
successful-initialization order.

#### Destruction order

On normal fallthrough, return, propagated failure, break and continue, exit
the innermost scope first. Release live local owners in reverse acquisition
order. A defer runs in last-in-first-out order at its designated exit, before
the captured owners are released. Error defers run only on failure. Evaluate
the result and transfer its ownership before cleaning up the source scope.
Replacing an initialized value releases the displaced owner at replacement.
An explicit purge consumes the owner there. A moved or purged slot has no
remaining destructor.

Run the instance destructor while its fields are still accessible, then
release the fields it left initialized in reverse declaration order. Visit
owned tuple components and array elements from last to first. An allocated
pointer buffer instead visits initialized slots from low to high address,
skipping slots emptied by a move. Borrowed slots never own the referent.
These are observable requirements for the interpreter, native and WebAssembly
targets. See `tests/runs/destruction-order` and `tests/runs/behind-a-pointer`.

The forms `ctor &.`, `ctor !.`, `dtor &.`, and `dtor !.` are invalid. Creating
or ending a borrow must not invoke user lifecycle code. Reference behavior is an
ordinary `func &.` or `func !.` method; scoped cleanup that needs user code is
modeled by an owned guard pack with `dtor .()`.

---

## 1. Core capability specifications

```azora
bridge spec Clone {
    func &.clone(): Self
}

bridge spec Copy requires Clone
```

There are two capabilities, not three. **Every value can be given away**, so
`take` asks nothing of its operand and there is no capability to ask for.

### `Copy`

A `Copy` value is duplicated implicitly when used by value.

```azora
var x: Int = 10
var y: Int = x
```

Both `x` and `y` remain valid.

Implicit duplication has to be cheap and has to be safe, so `Copy` **requires**
`Clone`. It does not grant it: `requires` is a precondition checked at the
`impl`, so a type states every capability it has and none is inferred from a
sibling.

```azora
pack Vec2 derives (Clone, Copy)  // both, in one declaration
```

### `Clone`

A `Clone` value may be duplicated explicitly with `.clone()`.

```azora
var original: String = "Azora"
var duplicate: String = original.clone()
```

Both values remain valid and own independent state.

`Clone` is a `bridge spec`: the compiler supplies a field-wise `clone` for any
conforming type, so a plain data type states the capability and writes nothing.
A type whose duplication needs saying writes its own `clone`, and that one wins:

```azora
impl Clone for UserProfile {
    func &.clone() {          // the result type comes from the spec
        return UserProfile(
            name: self.name.clone(),
            tags: self.tags.clone()
        )
    }
}
```

An `impl` of a spec member may omit its return type and take the one the spec
declared - the type is still *declared*, once, on the contract, so this does not
contradict `DO_NOT_INFER_RETURN_TYPE.MD`.

---

## 2. The four declaration modes

Azora separates two independent properties:

1. **Binding mutability** - may the name be rebound to another value?
2. **Value mutability** - may the value be mutated through this owner?

| Keyword | Binding | Value | Reassignment | Value mutation |
|---|---|---|---:|---:|
| `var` | Mutable | Mutable | Yes | Yes |
| `let` | Immutable | Mutable | No | Yes |
| `val` | Mutable | Immutable | Yes | No |
| `fin` | Immutable | Immutable | No | No |

The complete matrix is:

| | Mutable value | Immutable value |
|---|---|---|
| Mutable binding | `var` | `val` |
| Immutable binding | `let` | `fin` |

---

## 3. `var`: mutable binding, mutable value

```azora
var user: User = User("Ana")

user.name = "Maria"       // Allowed
user = User("Gabriel")    // Allowed
```

`var` is the least restrictive declaration.

A mutable borrow may be created when the borrow checker allows it:

```azora
func rename(user: User!) {
    user.name = "Updated"
}

var user: User = User("Ana")
rename(user.!)
```

---

## 4. `let`: immutable binding, mutable value

```azora
let user: User = User("Ana")

user.name = "Maria"       // Allowed
user = User("Gabriel")    // Error: `user` cannot be rebound
```

`let` fixes the owner name but does not freeze the owned value.

This is useful when an object should remain the same logical object while its internal state changes:

```azora
let connection: Connection = Connection.open()

connection.send("hello")  // Allowed
connection.close()        // Allowed

connection = Connection.open() // Error
```

A mutable borrow may be created:

```azora
modify(user.!)
```

The binding itself remains immutable.

---

## 5. `val`: mutable binding, immutable value

```azora
val config: Config = Config.production()

config.enableDebug()          // Error: current value is immutable
config = Config.development() // Allowed
```

`val` is useful for replaceable snapshots, configurations, states, or handles whose current value must not be mutated in place.

```azora
val state: AppState = AppState.loading()

state = AppState.ready(data)  // Allowed
state.items.add(item)         // Error
```

A shared borrow is allowed:

```azora
inspect(config.&)
```

A mutable borrow is not allowed:

```azora
modify(config.!) // Error
```

---

## 6. `fin`: immutable binding, immutable value

```azora
fin settings: Settings = Settings.default()

settings.theme = .Dark       // Error
settings = Settings.other()  // Error
```

`fin` is the strongest declaration mode.

It is useful for values that should remain fixed for the rest of their ownership lifetime:

```azora
fin appName: String = "Azora"
fin origin: Vec3 = Vec3(0.0, 0.0, 0.0)
```

Only shared borrows may be created:

```azora
inspect(settings.&) // Allowed
modify(settings.!)  // Error
```

---

## 7. Binding mutability is separate from ownership capability

The declaration keyword does not decide whether a value can be copied, cloned, or moved.

The type capabilities decide that.

| Declaration | Copy | Clone | Take |
|---|---:|---:|---:|
| `var` | If `Copy` | If `Clone` | Always |
| `let` | If `Copy` | If `Clone` | Always |
| `val` | If `Copy` | If `Clone` | Always |
| `fin` | If `Copy` | If `Clone` | Always |

For example, an immutable binding may still transfer ownership:

```azora
let file: File = File.open("data.txt")
process(take file)

file.read() // Error: value was taken
```

Moving is an ownership operation, not value mutation.

Because `let` cannot be rebound, the binding remains permanently unusable after the move.

```azora
let file: File = File.open("data.txt")
process(take file)

file = File.open("other.txt") // Error: `let` cannot be rebound
```

A `var` or `val` binding may receive another value after its previous value was taken:

```azora
var file: File = File.open("first.txt")
process(take file)

file = File.open("second.txt") // Allowed
```

```azora
val config: Config = Config.production()
start(take config)

config = Config.development() // Allowed
```

---

## 8. Implicit copying

Azora has no `copy` keyword.

Copying happens automatically when a value implements `Copy`.

```azora
var a: Int = 42
var b: Int = a

a += 1

trace a // 43
trace b // 42
```

Passing a `Copy` value by value also copies it:

```azora
func printNumber(value: Int) {
    trace value
}

var number: Int = 42
printNumber(number)

trace number // Still valid
```

The parameter is the callee's own, so what the callee changes in it is never
seen by the caller:

```azora
pack Point derives Copy { var x: Int }

func moved(p: Point): Point {
    p.x += 1
    return p
}

func move(p: Point!) scope p.x += 1

var a = Point(1)
trace moved(a).x // 2
trace a.x        // Still 1
move(a)
trace a.x        // 2
```

The compiler makes the copy only in a callee that changes the parameter; one
that only reads it is lent the caller's value. A change to a parameter
that the callee never reads is a warning, since it does nothing: the
parameter was meant to be `Point!`.

Returning a `Copy` local copies it:

```azora
func answer(): Int {
    let value: Int = 42
    return value
}
```

### Generic values and callbacks

A pack that owns a `T` can be implicitly copied only when that `T` can
be copied too. For example, `Box<Int>` can be copied below. Assigning a
`Box<Array<Int>>` to a second owner requires a move or an explicit clone.

```azora
pack Box<T> { var item: T }

func<T> visit(xs: Array<T>&, action: (T&) -> Unit) {
    for i in 0..<xs.size then action(xs[i])
}
```

Calls through function values and elements in array literals follow the
same ownership rules as direct calls. For example, `[xs[0], xs[0]]` needs
`T: Copy` to duplicate the element. A callback that takes `T` by value
would also need a copy, a clone, or a value the caller can give away.

The array and list `forEach`, `map` and `filter` callbacks receive a
shared borrow. In `std.functional.reduce` and `fold`, the callback owns
the accumulator and borrows the next element. A named callback must
declare these modes too.

An `ArrayList<T&>` can store `value.&` while the owner lives. Destroying
the list frees its storage and leaves the borrowed values with their
owners. An `ArrayList<T>` requires an owned element for a non-`Copy` type.
The repeated initializer `.[fill; count]` clones the fill value into each
slot. Cloning a `Map<K, V>` requires both `K: Clone` and `V: Clone`.

### Typical `Copy` types

Likely examples include:

```text
Bool
Char
Byte
Short
Int
Long
UByte
UShort
UInt
ULong
Float
Double
Quad
small value packs containing only Copy fields
```

A user-defined type may implement or derive `Copy`:

```azora
pack Vec2 derives Copy {
    var x: Float
    var y: Float
}
```

The compiler should derive `Copy` only when:

- every field is `Copy`;
- bytewise or fieldwise copying cannot duplicate exclusive resource ownership;
- the type does not require a stable address;
- the type has no incompatible destruction behavior.

---

## 9. Explicit cloning

`clone` creates another independently owned value.

```azora
var text: String = "Hello"
var other: String = text.clone()

text.append("!")

trace text  // Hello!
trace other // Hello
```

### Collections

```azora
var original: List<Int> = listOf(1, 2, 3)
var duplicate: List<Int> = original.clone()

original.add(4)

trace original  // [1, 2, 3, 4]
trace duplicate // [1, 2, 3]
```

### Function parameters

Use `clone` when both caller and callee require independent ownership:

```azora
func cache(config: Config) {
    // Owns its independent Config
}

var config: Config = Config.production()
cache(config.clone())

config.enableDebug() // Original remains available
```

### Clone is explicit because it may be expensive

A clone may:

- allocate memory;
- duplicate an object graph;
- increment reference counts;
- copy buffers;
- duplicate user-defined state.

That cost should remain visible in source code.

---

## 10. Explicit ownership transfer with `take`

`take` transfers ownership without cloning.

```azora
var file: File = File.open("data.txt")
var owned: File = take file

file.read() // Error: value was taken
```

`take` requires nothing of its operand: every value can be given away.

No copy or duplicate resource is created.

### Assignment

```azora
var source: String = "Azora"
var destination: String = take source

trace destination // Azora
trace source      // Error
```

### Function arguments

```azora
func process(file: File) {
    // Owns file
}

var file: File = File.open("data.txt")
process(take file)

file.read() // Error
```

Without `take`, passing a non-`Copy` value by ownership is rejected:

```azora
process(file)
// Error: File is not Copy.
// Use `take file` to transfer ownership.
```

When cloning is supported, the diagnostic may also suggest:

```text
Use `file.clone()` to create an independent value.
```

### Moving into fields

```azora
pack App {
    var database: Database
}

func createApp(database: Database): App {
    return App(
        database: take database
    )
}
```

After assigning with `take`, the parameter no longer owns the database.

### Moving into an existing mutable field

```azora
func App!.replaceDatabase(database: Database) {
    self.database = take database
}
```

The previous field value is destroyed before or during replacement according to Azora's assignment rules.

### Moving out of fields

Moving a field out of an owner should require exclusive access to the owner:

```azora
func App!.detachDatabase(): Database {
    return take self.database
}
```

After the move, the field must enter a compiler-defined empty, uninitialized, or replacement-required state.

A safer alternative is to require the field to be optional:

```azora
pack App {
    var database: Database?
}

func App!.detachDatabase(): Database {
    return take self.database.require()
}
```

The compiler may set the optional field to `null` after the take.

### Moving values from collections

A collection API may return owned values directly:

```azora
var jobs: Queue<Job> = Queue()
var job: Job = jobs.pop()
```

If an API exposes a mutable element reference, ownership may be transferred explicitly:

```azora
var job: Job = take jobs[index]
```

This must also remove or replace the collection element so that the collection never retains an invalid value.

A loop over an array may take its elements, one at a time:

```azora
for crate in crates then kept.add(take crate)
```

The array is then as long as it was, with nothing where they stood, so it cannot
be used before `crates.clear()` or a new value; a function that only borrows it
has to do one of the two, for its caller goes on using it. A loop that takes one
out and leaves may do both itself:

```azora
for crate in self.crates with i {
    if crate.label != wanted then continue
    fin found = take crate
    self.crates.removeAt(i)
    return take found
}
```

A list, a set or a map lends its elements to a loop and keeps them: they are
removed from it, or copied with `.clone()`, not taken.

### Ways through the code

After an `if`, a `when` or a loop a value is gone when any way that leads there
took it, since nobody knows which one ran. A way that returns or fails leads
nowhere, `break` leads behind its loop, and `continue` to its next turn, where a
value taken would be used again:

```azora
if now then show(take crate)
println(crate.label)        // error: taken on the line above, or not

if now {
    show(take crate)
    return
}
println(crate.label)        // fine: whoever took it is gone
```

Giving the name a new value makes it usable again.

A tuple is taken apart the same way: `fin (left, right) = both()` names its parts,
each to be taken once.

So is a variant enum, by the branches of a `when`. A payload belongs to the enum;
`take` moves it out, and the enum is not whole afterwards:

```azora
when event {
    .Loaded(mesh) { kept.add(take mesh) }
    .Moved(at) { println("${at}") }
    .Gone {}
}
see(event)                  // error: taken in the first branch, or not
event = .Gone               // fine: it has a value again
```

Only the enum's owner can give a payload away. Where the enum is a shared borrow,
or what a call lends, its payloads can be read, lent on and cloned.

### Writing a whole value through a borrow

`name = .("renamed")` for a `name: Name!` replaces what the caller owns: the old
value is destroyed and the new one takes its place.

---

## 11. Returning ownership

### Returning a fresh temporary

A newly constructed temporary already has no other owner, so `take` is unnecessary:

```azora
func openLog(): File {
    return File.open("log.txt")
}
```

### Returning an owned local

For a non-`Copy` named local, use `take` to make the transfer explicit:

```azora
func openConfiguredLog(): File {
    var file: File = File.open("log.txt")
    configure(file.!)

    return take file
}
```

After the return, the caller owns the file.

### Returning a field of an owned parameter

A direct return of an owned field can transfer it out of a by-value
parameter. The other fields are still destroyed when the function exits.

```azora
pack Pair<T> {
    var a: T
    var b: T
}
func<T> last(p: Pair<T>): T = p.b
```

The same restrictions as for `take p.b` apply. A borrower cannot move a
field out of its owner, and a pack with a custom destructor must stay whole.

### Returning a clone

```azora
func duplicateConfig(config: Config&): Config {
    return config.clone()
}
```

The caller receives a new independent value while the borrowed source remains valid.

### Returning a copyable value

```azora
func originX(): Float {
    let x: Float = 0.0
    return x
}
```

The value is copied automatically.

### Conditional ownership returns

```azora
func select(primary: File, fallback: File, usePrimary: Bool): File {
    return if usePrimary {
        take primary
    } else {
        take fallback
    }
}
```

Only the selected value is moved.

The unselected parameter remains owned by the current function and is destroyed when the function exits.

---

## 12. Borrowing

Azora supports two safe borrowed-reference forms.

```azora
T& // Shared, read-only borrow
T! // Exclusive, mutable borrow
```

Borrows never own the referenced value.

### Shared borrow

```azora
func inspect(user: User&) {
    trace user.name
}

var user: User = User("Ana")
inspect(user.&)

trace user.name // Still valid
```

Multiple shared borrows may coexist:

```azora
let a: User& = user.&
let b: User& = user.&
```

### Mutable borrow

```azora
func rename(user: User!) {
    user.name = "Maria"
}

var user: User = User("Ana")
rename(user.!)
```

A mutable borrow must be exclusive for its active lifetime.

### Borrowing rules

While a mutable borrow is active:

- no other mutable borrow may exist;
- no shared borrow may be used;
- the owner may not be moved;
- the owner may not be destroyed.

While shared borrows are active:

- additional shared borrows may exist;
- no mutable borrow may be created;
- the owner may not be moved or destroyed if the borrow would outlive the operation.

### A borrow of an element ends when its array changes

*(Implemented 2026-12-24.)* An array holds the elements of a plain pack beside
one another, so growing it moves them. While a borrowed element is still used,
its array may not be added to, removed from, cleared, replaced, or given to a
call that may change it:

```azora
let first = points[0].!
points.add(Point(1, 2))
first.x = 5              // refused: 'first' borrows something that may be gone
```

The message names what ended the borrow and the ways out: use the borrow
before that, borrow again after it, or keep a copy made with `.clone()`. The
rule is the same for every pack, whichever way its elements are stored. It
follows borrows through calls that lend, tuples, packs and closures that hold
them, and both ways through an `if` or a loop
(`tests/cases/semantic/HeldBorrowTest`).

Two ways of changing an array are not seen: through another value that holds
the same array, and from inside a walk over a value that lends its rows (an
ECS world changed directly while a query walks it; `Commands` is the way
there).

---

## 13. Borrow origins and inferred lifetimes

Azora internally tracks lifetimes but avoids Rust-style lifetime names such as `'a`.

Most borrow relationships are inferred automatically.

When a public API must state the origin of a returned borrow, the return type may name its source:

```azora
func &.name(): String&|self| {
    return self.name.&
}
```

`String&|a|` means that the returned borrow originates from `a`.

The canonical grammar is:

```text
BORROW_TYPE   ::= TYPE ('&' | '!') ORIGIN_FENCE? '?'?
ORIGIN_FENCE  ::= '|' ORIGIN (',' ORIGIN)* '|'
ORIGIN        ::= NAME | 'self' ('.' INTEGER)? | '...' NAME
```

The fence is written without surrounding spaces: `T&|source|`. It is not a
runtime pipe expression and it is not a lifetime parameter. An empty fence
`T&||` is rejected, so it cannot be confused with logical `||`. For a nullable
borrow, nullability follows the origin fence: `T&|source|?`.

### Lending: ownership that comes back

`take` spends a value. Sometimes a function needs to *own* its argument while it
runs - to write through it freely, to hand it on, to hold it in a structure it
builds - without the caller losing it for good. Writing that with `take` costs
the caller the value; writing it with a borrow costs the callee the ownership.

A parameter marked `lend` says the ownership comes home:

```azora
func add(x: lend Int, y: lend Int): Int {
    return x + y
}

func main() {
    var x = 4
    var y = 8
    var sum = add(lend x, lend y)
    trace x   // 4 - ownership came back, so `x` is usable again
}
```

`lend` at the call and `lend` at the declaration are one contract seen from
its two ends, and the compiler requires both. A `lend` to a parameter that does
not give ownership back is a move written as a loan; a lent parameter fed by
anything else never received ownership to return. Each is reported against the
other:

```
line 4: cannot lend to parameter 'a' of 'f' - it does not give ownership back;
        declare it 'a: lend …' to lend to it, or write 'take' to give the
        value away

line 4: parameter 'a' of 'f' gives ownership back, so its argument is lent;
        write 'lend' before it
```

What this buys is the case `take` cannot express - a value that is not `Copy`
going into a function more than once:

```azora
var handle = Handle(listOf<String>())

fin a = inspect(lend handle)
fin b = inspect(lend handle)   // fine: the first call gave it back
```

Any number of parameters may be marked, and each is independent - a function may
take three values on loan and return all three.

A borrow may not be marked `lend`. A borrow already leaves the caller owning
the value for the whole call, so there is no ownership to give back, and the
marker would describe something that never happened:

```
line 1: 'a' is a borrow, so 'f' never takes ownership of it and has none to
        give back; drop the 'lend', or drop the borrow to take ownership
```

`lend` is a contextual keyword: it means the ownership operation only when a
name follows it, and marks a parameter only when a type follows it, so
`var lend = 5` keeps working.

A lent value never leaves the caller. The callee works on the caller's value in
place - it reads it, writes through it and lends it on - and does not free it
when it returns; whatever it left there is what the caller has afterwards. So
it may not give the value away, nor a field or an element of it: nothing would
be left to come back.

```azora
func relay(h: lend Handle): Int {
    return sink(take h)
    // line 2: cannot take 'h' - 'h' is lent to this function, which gives it
    //         back when the call ends; lend it on with 'lend h', borrow it
    //         with 'h.&', or give away a copy with 'h.clone()'
}
```

### Only an owner may give a value away

`take` and `lend` both hand a value to someone else, so both ask the same thing
of their operand: that it is the operand's to give. A borrow is not.

```azora
func relay(h: Handle&): Int {
    return sink(take h)
    // line 2: cannot take 'h' - 'h' is borrowed, so this function does not own
    //         it; take the owner instead, or declare 'h' by ownership so there
    //         is something to give away
}
```

The same applies to an exclusive borrow, to a borrowed receiver (`take self` in
a `func &.method()`), and to a binding that holds a borrow - that last one
names the owner it is standing in for:

```
line 6: cannot take 'b' - 'b' is a borrow of 'h', which owns nothing
```

Without this, a borrow could be spent: the callee gives the caller's value away
for good, and the owner is never told. It is the check that makes `&` mean what
§12 says it means, and the reason a borrow may not be marked `lend` - both
come down to a borrow having no ownership to pass on.

The rule has a mirror: a parameter that *borrows* never takes ownership, so
handing it some costs the caller the value and buys the callee nothing.

```azora
func look(v: Handle&): Int { return 1 }

fin a = look(take h)
// line 3: cannot take 'h' to parameter 'v' of 'look' - the parameter borrows,
//         so it never takes ownership and the value would be given away for
//         nothing; write 'h.&' to borrow it for the call
```

Between the two, every ownership operation now has to reach something that can
receive it: `take` and `lend` need an owner to come from, and a parameter that
can take ownership to go to.

### Method receiver origin

```azora
func &.value(): Int&|self| {
    return self.value.&
}
```

### A borrow that may originate from multiple inputs

```azora
func choose(
    a: String&,
    b: String&,
    chooseA: Bool
): String&|a, b| {
    return if chooseA { a } else { b }
}
```

The returned borrow is valid only while every possible source required by the API contract remains valid.

### Returning multiple independent borrows

```azora
func pair(
    a: String&,
    b: String&
): Tuple(String&|a|, String&|b|) {
    return tupleOf(a, b)
}
```

Each tuple element keeps its own borrow origin.

### Slices and views

```azora
func slice(
    text: String&,
    start: Int,
    end: Int
): StringView&|text| {
    ...
}
```

The returned view may not outlive `text`.

---

## 14. Destruction and scope exit

**Implementation note (2026-11-06):** owned values are destroyed on every exit
from their scope (since 2026-10-05), fields recursively, and a by-value parameter
by its callee unless it was moved on. `purge` still destroys a value explicitly;
the compiler rejects purging borrowed or already-consumed values. Not yet
implemented: cleanup of a failed partial construction. Purging an allocated
buffer destroys its remaining owned elements before releasing storage.

Owned values are destroyed automatically when their ownership scope ends.

```azora
func readFile() {
    var file: File = File.open("data.txt")
    // use file
} // file is destroyed here
```

This is deterministic RAII-style destruction.

### Early return

```azora
func read(enabled: Bool) {
    var file: File = File.open("data.txt")

    if !enabled {
        return
    }
}
```

`file` is destroyed on every control-flow path that leaves its scope.

### `defer`

```azora
func process() {
    var file: File = File.open("data.txt")
    defer trace "Leaving process"

    // ...
}
```

`defer` actions run at scope exit according to Azora's defined ordering.

### Values without a name

A value a call makes and nobody keeps is destroyed as soon as nothing looks at it:

```azora
load("a.mesh")                      // dropped: destroyed at once
println(sizeOf(load("a.mesh")))     // lent: destroyed when `sizeOf` returns
println(shelf().first().name)       // read in part: destroyed after the statement
fin first = shelf().first()         // shown by a name: destroyed with the block
```

A part given away, `let mesh = shelf().mesh`, is moved out of the value first, and
the rest is destroyed.

---

## 15. Async ownership

An `async func` may suspend and resume later.

```azora
async func fetch(): Response {
    await networkRequest()
}
```

Suspension changes the lifetime requirements because local state may need to live inside the generated async state machine.

### Moving resources into async functions

```azora
async func serve(socket: Socket) {
    await socket.listen()
}

var socket: Socket = Socket.open(8080)
serve(take socket)

socket.close() // Error: socket was taken
```

The async operation owns the socket for as long as needed.

### Passing copyable values

```azora
async func retry(count: Int) {
    delay 1000
    trace count
}

var attempts: Int = 3
retry(attempts)

attempts += 1 // Still valid
```

`count` receives an implicit copy.

### Cloning for async ownership

```azora
async func process(config: Config) {
    await run(config.&)
}

var config: Config = Config.production()
process(config.clone())

config.enableDebug() // Original remains available
```

### Borrowing in async functions

```azora
async func inspect(data: Data&) {
    trace data
}
```

A borrow that does not cross suspension may be accepted normally.

```azora
async func inspect(data: Data&) {
    trace data
    delay 100
    trace data
}
```

Here the borrow crosses an `await`.

The compiler must prove that `data` remains alive and unmoved for the entire suspended lifetime.

When this cannot be proven, the compiler should reject the code and suggest:

- transfer ownership with `take`;
- create an independent value with `clone`;
- shorten the borrow so it ends before `await`.

### Borrow ending before `await`

```azora
async func process(data: Data&) {
    scope {
        let name: String&|data| = data.name.&
        trace name
    }

    delay 100
}
```

The borrow ends before suspension.

### Async return ownership

```azora
async func download(): Buffer {
    var buffer: Buffer = await network.download()
    validate(buffer.&)

    return take buffer
}
```

The caller receives ownership after the async operation completes.

### Async return borrow

Returning a borrow from an async function should normally be disallowed unless Azora can prove that the borrow source outlives the future and the returned reference.

Owned return values are safer and should be preferred:

```azora
async func readName(user: User&): String {
    return user.name.clone()
}
```

---

## 16. Closures and captures

A closure may capture a value by borrow, copy, clone, or ownership transfer.

### Shared borrow capture

```azora
let printName = {
    trace user.name
}
```

The compiler may infer a shared borrow when the closure does not escape the borrow lifetime.

### Mutable borrow capture

```azora
let increment = {
    counter += 1
}
```

The compiler may infer an exclusive borrow of `counter`.

### Copy capture

```azora
var count: Int = 5

let callback = {
    trace count
}
```

A `Copy` value may be copied into an escaping closure.

### Clone capture

```azora
var message: String = "Hello"

let callback = {
    let owned: String = message.clone()
    trace owned
}
```

A future dedicated capture syntax could make this more concise, but `clone` remains the semantic operation.

### Move capture with `take`

```azora
var socket: Socket = Socket.open(8080)

let worker = {
    let owned: Socket = take socket
    // closure owns socket
}
```

For an escaping or asynchronous closure, ownership transfer should be explicit.

After capture, the outer binding no longer owns the value.

---

## 17. Optional values and `take`

Moving from an optional should leave a valid empty state.

```azora
var file: File? = File.open("data.txt")

let owned: File = take file.require()
```

Afterward:

```azora
file == null // true
```

This rule prevents an optional from containing an invalid moved-from value.

A standard library helper may provide the same behavior:

```azora
let owned: File = file.take()
```

The keyword form remains the primitive ownership operation.

An optional owns what it holds, so storing, passing or returning one gives that
value away, as doing so with the value itself would. A `T?` of a `Copy` type is
copied; any other is taken, or cloned where it is known to be there:

```azora
var best: Mesh? = null
for each in meshes() then best = take each
for each in shared then best = if each != null then each.clone() else null
```

A name bound to an optional (`fin mesh = holder.mesh`) views it where it is, and
a parameter `mesh: Mesh&?` borrows what it holds, so neither asks for either.
Neither owns the value, so neither can give it away: `take mesh` is refused. A
`var` is given other values later, so it owns what it starts with, unless it is
declared to show it:

```azora
var best: Mesh? = null       // owns what it is given, and destroys it
best = made(5)
best = shelf.find(1)         // error: `find` lends a `Mesh&?`

var seen: Mesh&? = null      // shows a value where it is
seen = shelf.find(1)
seen = made(5)               // error: nothing would own it
```

---

## 18. Smart pointers

### `Unique<T>`

`Unique<T>` is move-only by default.

```azora
var image: Unique<Image> = uniqueOf(Image())
renderer.upload(take image)

trace image // Error
```

It should not be `Copy`.

It may or may not be `Clone`, depending on whether cloning duplicates the pointed-to value:

```azora
var duplicate: Unique<Image> = image.clone()
```

### `Shared<T>`

`Shared<T>` may be `Clone` by incrementing a reference count.

It may also be `Copy` only if Azora intentionally considers reference-count increments cheap and implicit. A safer design is:

```azora
var second: Shared<Image> = first.clone()
```

This keeps reference-count changes explicit.

### `Atomic<T>`

An atomic shared owner should follow the same principle as `Shared<T>`, with thread-safe reference counting.

### `Weak<T>`

Cloning a weak reference duplicates the non-owning handle, not the object.

---

## 19. Non-movable types

**Removed.** Every value in Azora can be given away, so there is no capability to
withhold and nothing for a type to opt out of.

A type that genuinely requires a stable address - pinned async state,
self-referential data, an object registered with a native API by pointer - should
be held behind a handle that owns it, rather than being made unmovable itself.

---

## 20. Generic constraints

Capabilities may be used as generic constraints.

```azora
func<T> transfer(value: T): T {
    return take value          // no constraint: every value can be given away
}
```

```azora
func<T> duplicate(value: T&): T
where T: Clone {
    return value.clone()
}
```

```azora
func<T> repeat(value: T, count: Int): List<T>
where T: Copy {
    var result: List<T> = listOf()

    for _ in 0..<count {
        result.add(value)
    }

    return take result
}
```

For type varargs:

```azora
deepinline prop<...T> AllCopy: Bool
where T: Copy {
    return true
}
```

Here `T: Copy` means every type in the type varargs satisfies `Copy`.

---

## 21. Derivation rules

A pack, enum or tagged union that says nothing about its capabilities gets the
ones its contents allow, computed to a fixed point so a nested type is judged
before whatever holds it. An explicit `impl` always wins.

A field typed by the pack's *own* type parameter never withholds a capability:
`pack Store<T> { var value: T }` says nothing until it is instantiated. A
`union` derives nothing - it reinterprets its storage, so nothing about it can be
copied field-wise.

### `Copy`

Automatically derive only when:

- every field is `Copy`;
- implicit duplication is cheap enough for the language's policy;
- copying cannot duplicate exclusive ownership;
- the type has no incompatible destructor;
- the type does not depend on object identity.

### `Clone`

Automatically derive when:

- every field is `Clone`;
- fieldwise cloning produces an independent valid value;
- custom invariants do not require a manual implementation.

A raw pointer in a pack counts as `Clone`, for the pack owns the block its `T^`
leads to: the block is freed with the pack. A derived copy therefore has a block
of its own, with as many slots, holding copies of what the first one's hold, and
its pointer differs from the original's. The same goes for a pack that writes
`derives Copy` over a pointer: each implicit copy allocates. Two packs that
should lead to the same block hold it through a counted owner (§18), or an index
into storage somebody else owns. No block is copied where the pack does not own
one: behind the pointers of a pack that writes a `dtor`, which settles what
becomes of them and should write its `clone` too, and behind the pointers in an
array. See `tests/runs/pointer-clones`.

`Clone` is the permissive one and `Copy` the strict one, and the difference is
the point of the model. A field that is a list or a buffer does not block
`Clone` - a deep copy duplicates the whole value. It does block `Copy`, because
`Copy` makes duplication *implicit*, so a pack holding a collection is left out
and handing it over asks for `take` or `.clone()` in writing.

Example:

```azora
pack UserProfile {
    var name: String
    var tags: List<String>
}

impl Clone for UserProfile {
    func &.clone() {
        return UserProfile(
            name: self.name.clone(),
            tags: self.tags.clone()
        )
    }
}
```

---

## 22. Diagnostics

Clear diagnostics are essential. These are what the compiler emits today.

### Missing `take`

```text
line 11: cannot pass 'file' by ownership - 'File' is not Copy;
         transfer ownership with 'take file',
         or create an independent value with 'file.clone()'
```

The `.clone()` half is offered only when the type is `Clone`; the `take` half
always is, because every value can be given away.

### Use after take

```text
line 6: use of taken value 'file' - its ownership transferred at line 5;
        use 'file.clone()' instead when both owners need a value
```

### Missing capability for `.clone()`

```text
line 7: no method 'clone' on Raw
```

### Invalid mutable borrow

```text
line 9: cannot borrow mutably for parameter 'n' through 'config'  - 
        its value is immutable; declare it 'var' (or 'let' to fix only the name)
```

### Rebinding `let`

```text
line 8: cannot reassign immutable binding 'user'
```

### Mutating `fin`

```text
line 7: cannot assign to member 'theme' through 'settings' - its value is
        immutable; declare it 'var' (or 'let' to fix only the name)
```

### Borrow across `await`

Not implemented - borrows are erased at call sites and lifetimes are not yet
checked. The intended shape:

```text
error: borrow of `data` may outlive its owner across `await`

help: transfer ownership with `take data`
help: clone the required value before awaiting
help: end the borrow before the suspension point
```

---

## 23. Complete operation table

| Operation | Syntax          | Required capability | Source remains valid | Usually allocates |
|---|-----------------|---|---:|---:|
| Implicit copy | `b = a`         | `Copy` | Yes | No |
| Explicit clone | `b = a.clone()` | `Clone` | Yes | Possibly |
| Ownership transfer | `b = take a`    | none | No | No |
| Shared borrow | `a.&`           | Borrowable value | Yes | No |
| Mutable borrow | `a.!`           | Mutable value and exclusive access | Yes | No |

---

## 24. Complete declaration table

| Keyword | Rebind | Mutate current value | Shared borrow | Mutable borrow |
|---|---:|---:|---:|---:|
| `var` | Yes | Yes | Yes | Yes |
| `let` | No | Yes | Yes | Yes |
| `val` | Yes | No | Yes | No |
| `fin` | No | No | Yes | No |

Copying and cloning still depend on `Copy` and `Clone`. Taking depends on
nothing: every value can be given away.

---

## 25. Compact examples

### Copy

```azora
var a: Int = 5
var b: Int = a
```

Both remain valid.

### Clone

```azora
var a: String = "Azora"
var b: String = a.clone()
```

Both remain valid and own independent values.

### Take

```azora
var a: String = "Azora"
var b: String = take a
```

Only `b` remains valid.

### Borrow

```azora
inspect(a.&)
modify(a.!)
```

Ownership stays with `a`.

### Borrowed return

```azora
func front(list: List<T>&): T&|list|
```

The returned reference may not outlive `list`.

### Async ownership

```azora
async func upload(image: Image) {
    await server.send(image.&)
}

var image: Image = loadImage()
upload(take image)
```

The async operation owns `image`.

---

## 26. Design summary

Azora's ownership vocabulary is intentionally small:

```azora
other = value        // implicit copy; requires Copy
other = value.clone()  // explicit duplication; requires Clone
other = take value   // explicit ownership transfer; always available

value.&               // shared borrow
value.!               // mutable borrow
```

The declaration vocabulary independently controls binding and value mutability:

```azora
var // mutable binding, mutable value
let // immutable binding, mutable value
val // mutable binding, immutable value
fin // immutable binding, immutable value
```

The design goals are:

- deterministic destruction;
- safe ownership by default;
- no implicit expensive cloning;
- no implicit transfer of move-only values;
- implicit copies only for explicitly `Copy` types;
- explicit `take` when ownership changes;
- explicit `.clone()` when a second owner needs independent state;
- compiler-inferred lifetimes;
- borrow-origin contracts instead of lifetime variables;
- safe behavior across functions, closures, collections, fields, and `await`.

```azora
impl Clone for Int {
    func &.clone() {
        return self
    }
}
```
