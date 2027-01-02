// Small pieces of the language's front half on their own: the symbols
// constructors are emitted under, how a reference is spelled, the values a
// descending range spans, and a compilation a program stops itself.
#include "unit.h"

#include "base/arena.h"
#include "driver/compiler.h"
#include "frontend/ast_util.h"
#include "ir/mangling.h"
#include "semantic/constraints.h"

#include <cstdint>

using namespace azora;

namespace {

Arena arena;

template <class T>
T* node(T value) {
    return make(arena, std::move(value));
}

TypeRef named(const std::string& name) {
    TypeRefNamed ref;
    ref.name = name;
    return node(std::move(ref));
}

Expr integer(int64_t value) {
    ExprIntLiteral literal;
    literal.value = value;
    literal.line = 1;
    return node(std::move(literal));
}

using Values = std::vector<int64_t>;

}  // namespace

TEST(ifBindingsAreImmutableAndScoped) {
    auto error = [](const std::string& body) {
        Arena own;
        CompileResult result = Compiler().compile(own, "func main() {\n" + body + "\n}\n", false);
        return result.errors.empty() ? std::string{} : result.errors.front();
    };
    EXPECT_IN("immutable", error("if (x = 1) > 0 then x++"));
    EXPECT_IN("undefined value 'x'", error("if (x = 1) > 0 then return\nfin y = x"));
    EXPECT_IN("undefined value 'x'", error("fin result = if (x = 1) > 0 then x else 0\nfin y = x"));
}

TEST(aRepeatedConstructorIsNotAPlainOneOfTheSameArity) {
    // `.[count]` and `(initial: Int)` are both one written argument.
    EXPECT(ctorSymbol("Buffer", 1, true, true) != ctorSymbol("Buffer", 1, false, true));
    EXPECT(ctorSymbol("Buffer", 1, true, true) != ctorSymbol("Buffer", 2, true, true));
}

TEST(aTypesOnlyConstructorHasThePlainSymbol) {
    EXPECT_EQ("Buffer_ctor", ctorSymbol("Buffer", 1, false, false));
    EXPECT_EQ("Buffer_ctor", ctorSymbol("Buffer", 2, true, false));
}

TEST(aBackendRecognisesEitherSpellingOfAnIntrinsic) {
    EXPECT(symbolDenotes("println", "println"));
    EXPECT(symbolDenotes("__a_println", "println"));
    EXPECT(symbolDenotes("a__println", "println"));
    // A method symbol is `Type_member` and must not be mistaken for one.
    EXPECT(!symbolDenotes("Compare_isLess", "isLess"));
}

TEST(aBorrowsOriginsStandBetweenBars) {
    EXPECT_EQ("String&|self|", toString(TypeRef(node(TypeRefReference{RefKind::BORROWED, named("String"), {"self"}}))));
    EXPECT_EQ("Buffer!|source, fallback|", toString(TypeRef(node(TypeRefReference{RefKind::MUTABLE, named("Buffer"), {"source", "fallback"}}))));
}

TEST(descendingRangesAndConstraintsShareTheirBounds) {
    ExprRange range;
    range.from = integer(3);
    range.to = integer(0);
    range.inclusive = true;
    range.line = 1;
    range.descending = true;
    EXPECT_EQ((Values{2, 1, 0}), constantProgression(range, 3, 0));
    EXPECT_EQ(Values{}, constantProgression(range, INT64_MIN, INT64_MIN));
    EXPECT_EQ(Values{INT64_MIN}, constantProgression(range, INT64_MIN + 1, INT64_MIN));
    ExprRange* written = node(range);
    for (int64_t value = 0; value <= 3; value++) {
        ExprInCheck check;
        check.value = integer(value);
        check.collection = written;
        check.line = 1;
        ConstraintEvaluator::Outcome outcome = ConstraintEvaluator::evaluate(arena, node(check), {}, nullptr);
        EXPECT(outcome.kind == (value < 3 ? ConstraintEvaluator::Outcome::Kind::Satisfied : ConstraintEvaluator::Outcome::Kind::Violated));
    }
}

TEST(anInlinePanicStopsTheCompilation) {
    std::optional<std::string> message = unit::failureOf([] {
        Arena own;
        Compiler().compile(own, "import std.io\nfunc main() {\n    inline {\n        inline panic \"compile-time boom\"\n    }\n}", false);
    });
    EXPECT_IN("inline panic", message.value_or(""));
    EXPECT_IN("compile-time boom", message.value_or(""));
}

namespace {

/** What compiling [source] refuses, or nothing. */
std::string refusalOfProgram(const std::string& source) {
    Arena own;
    CompileResult result = Compiler().compile(own, source, false);
    std::string out;
    for (const std::string& error : result.errors) out += error + "\n";
    return out;
}

/** What compiling [body] as `main` over an array `xs` and a pack that holds one refuses, or nothing. */
std::string refusalOf(const std::string& body) {
    return refusalOfProgram("pack Box {\n    var items: Array<Int> = []\n}\nfunc main() {\n    var xs: Array<Int> = [1, 2]\n    var box: Box = .()\n" + body + "\n}\n");
}

}  // namespace

TEST(repetitionRequiresBracketsAndOneCount) {
    for (const char* old : {".() * 4", ".(5) * 4"})
        EXPECT_IN(".[args; count]", refusalOfProgram(std::string("func main() { fin x: Array<Int> = ") + old + " }"));
    for (const char* malformed : {".[]", ".[; 3]", ".[1, 2]", ".[1;]", ".[1; 2; 3]", ".[1,; 3]", ".[1; 2, 3]"})
        EXPECT(!refusalOfProgram(std::string("func main() { fin x: Array<Int> = ") + malformed + " }").empty());
    EXPECT_IN("repetition count", refusalOf("xs = .[false]"));
    EXPECT_IN("expected Int", refusalOf("xs = .[true; 3]"));
    EXPECT_IN("expected collection", refusalOf("fin unknown = .[4]"));
}

TEST(compileTimeControlNamesTheSupportedForm) {
    for (const std::string prefix : {"inline ", "deepinline "}) {
        for (const std::string loop : {"while true", "loop", "for i in 0..<2"}) {
            if (prefix == "inline " && startsWith(loop, "for")) continue;
            const std::string form = prefix + loop;
            EXPECT_IN("use 'inline for'", refusalOfProgram(form + " {}\nfunc main() {}"));
            EXPECT_IN("use 'inline for'", refusalOfProgram("func main() { " + form + " {} }"));
            EXPECT_IN("use 'inline for'", refusalOfProgram("pack P { " + form + " then var x: Int }\nfunc main() {}"));
        }
        const std::string branch = prefix + "when true {}";
        const std::string hint = "use '" + prefix + "if'";
        EXPECT_IN(hint, refusalOfProgram(branch + "\nfunc main() {}"));
        EXPECT_IN(hint, refusalOfProgram("func main() { " + branch + " }"));
    }
    EXPECT_IN("use 'inline when'", refusalOfProgram("pack P { deepinline when true {} }\nfunc main() {}"));
    EXPECT_EQ("", refusalOfProgram(R"az(
enum Layout { Small
    Large }
pack Buffer<L: Layout> {
    inline when L {
        .Small then var low: Int
        .Large then var high: Long
    }
}
func main() {
    fin a: Buffer<.Small> = .(1)
    fin b: Buffer<.Large> = .(2)
    assert a.low == 1 && b.high == 2 panic "wrong layout"
    inline for i in 0..<2 then inline if i > 2 then panic "bad index"
    deepinline if false then panic "unreachable"
}
)az"));
}

TEST(anInferredStaticPackCannotBecomeAnotherOwner) {
    Arena own;
    CompileResult result = Compiler().compile(own, R"(
import std.io
pack Mesh {
    var n: Int
    var data: Array<Int> = []
}
impl Mesh { fin none: Mesh = .(1) }
func main() {
    var best: Mesh = ::none
    best.n = 5
    println(Mesh::none.n)
}
)", false);
    EXPECT(!result.errors.empty());
    EXPECT_IN("cannot initialise 'best' from 'Mesh::none'", result.errors.front());
    EXPECT_IN("Mesh::none.clone()", result.errors.front());
}

TEST(optionalOperandsNeedAProofOrAnExplicitUnwrap) {
    std::string start = "var x: Int? = 1\n";
    for (const char* expr : {"x + 1", "1 - x", "x < 2", "x & 1", "x * x"}) {
        EXPECT_IN("without unwrapping", refusalOf(start + "fin y = " + expr));
    }
    EXPECT_IN("without unwrapping", refusalOf(start + "x ?+= x"));
    EXPECT(!refusalOf(start + "fin y: Int = x ?? x").empty());
    EXPECT_EQ("", refusalOf(start + "x ?+= 1\nfin y = x == 2\nfin z = (x ?? 0) + 1"));
}

// A cast converts the value an optional holds, so there has to be one.
TEST(aCastNeedsAProofThatAnOptionalHoldsAValue) {
    std::string start = "fin x: Int? = 1\nfin b: Box? = null\n";
    for (const char* cast : {"x as Int", "x as Long", "x as Double", "x as Bool", "x as* Float", "b as Box", "null as Int"}) {
        EXPECT_IN("it may be null", refusalOf(start + "fin y = " + cast));
    }
    EXPECT_EQ("", refusalOf(start + "fin y = x as Long?\nfin z = (x ?? 0) as Long\nif x != null { fin w = x as Long }"));
}

// Each owned part of a tuple literal, and a default nobody lends, has one owner.
TEST(aTupleLiteralAndADefaultAskForWhatTheyOwn) {
    std::string start = "import std.traits\npack Mesh derives Clone {\n    var n: Int\n    var data: Array<Int>\n}\nimpl Mesh { fin none: Mesh = .(1, []) }\n"
                        "func eat(pair: (Mesh, Int)): Int = pair.1\n";
    std::string body = start + "func main() {\n    var a = Mesh(1, [])\n    ";
    for (const char* use : {"var b: (Mesh, Int) = (a, 1)", "fin b = (a, 1)", "eat((a, 1))", "fin all: Array<(Mesh, Int)> = [(a, 1)]", "fin b: (Mesh, Int)? = (a, 1)"}) {
        EXPECT_IN("'Mesh' is not Copy; transfer ownership with 'take a'", refusalOfProgram(body + use + "\n}\n"));
    }
    std::string constant = refusalOfProgram(body + "fin b: (Mesh, Int) = (Mesh::none, 1)\n}\n");
    EXPECT_IN("'Mesh' is not Copy; create an independent value with 'Mesh::none.clone()'", constant);
    for (const char* use : {"fin b = (take a, 1)", "fin b = (a.clone(), 1)", "fin b = (a.&, 1)", "fin b: (Mesh&, Int) = (a.&, 1)", "fin b = (a.n, 1)"}) {
        EXPECT_EQ("", refusalOfProgram(body + use + "\n}\n"));
    }
    std::string end = "\nfunc main() {}\n";
    for (const char* declared : {"func keep(m: Mesh = ::none): Int = m.n", "func keep(m: Mesh = Mesh::none): Int = m.n", "pack Hold { var m: Mesh = ::none }"}) {
        EXPECT_IN("cannot pass 'Mesh::none' by ownership", refusalOfProgram(start + declared + end));
    }
    for (const char* declared : {"func look(m: Mesh& = ::none): Int = m.n", "func keep(m: Mesh = Mesh::none.clone()): Int = m.n", "func keep(m: Mesh = .(1, [])): Int = m.n"}) {
        EXPECT_EQ("", refusalOfProgram(start + declared + end));
    }
}

// An operator owns what it takes by value, so it asks for it as a call does.
TEST(anOperatorAsksForTheOperandItTakes) {
    std::string start = "import std.traits\npack Name { var letters: Array<Int> }\npack Bag { var n: Int }\n"
                        "impl Arithmetic<Name, Int> for Bag {\n    oper+ &.(o: Name): Int = o.letters.size\n    oper- &.(o: Name&): Int = o.letters.size\n"
                        "    oper+= !.(o: Name) { self.n += o.letters.size }\n}\nimpl Index<Name, Int> for Bag { oper[] &.(o: Name): Int = o.letters.size }\n"
                        "impl PartialEqual<Name> for Bag { oper== &.(o: Name): Bool = self.n == o.letters.size }\nfunc main() {\n    var b = Bag(1)\n    fin n = Name([1])\n    ";
    for (const char* use : {"fin y = b + n", "b += n", "fin y = b[n]", "fin y = b == n"}) {
        EXPECT_IN("cannot pass 'n' by ownership", refusalOfProgram(start + use + "\n}\n"));
    }
    for (const char* use : {"fin y = b - n", "fin y = b + take n", "fin y = b + n.clone()", "fin y = b + Name([1])"}) {
        EXPECT_EQ("", refusalOfProgram(start + use + "\n}\n"));
    }
}

TEST(anArrayKeepsItsSizeWhileALoopWalksIt) {
    EXPECT_IN("line 7: cannot add to 'xs' inside the 'for' that walks it", refusalOf("for x in xs then xs.add(x)"));
    EXPECT_IN("cannot remove from 'xs'", refusalOf("for x in xs with i { if x == 1 then xs.removeAt(i) }"));
    EXPECT_IN("cannot clear 'box.items'", refusalOf("for x in box.items { for y in xs then box.items.clear() }"));
    EXPECT_IN("cannot replace 'box'", refusalOf("for x in box.items then box = .()"));
    EXPECT_IN("cannot replace 'xs'", refusalOf("for x in xs then xs = [x]"));
}

TEST(aLoopMayChangeWhatItDoesNotWalkAgain) {
    EXPECT_EQ("", refusalOf("for x in xs with i { if x == 1 { xs.removeAt(i)\nbreak } }"));
    EXPECT_EQ("", refusalOf("for x in xs then box.items.add(x)"));
    EXPECT_EQ("", refusalOf("for x in xs.clone() then xs.add(x)"));
    EXPECT_EQ("", refusalOf("for x in xs then xs[0] += x"));
    EXPECT_EQ("", refusalOf("for i: Int in 0..<xs.size then xs.add(i)"));
}

namespace {

/** What compiling [body] as a function over `one: Crate`, `more: Array<Crate>`, `rack: Rack!` and `now: Bool` refuses, or nothing. */
std::string moveRefusalOf(const std::string& body) {
    Arena own;
    std::string source = "pack Crate {\n    var label: String\n}\npack Rack {\n    var crates: Array<Crate> = []\n}\n"
                         "func keep(crate: Crate) {}\nfunc work(one: Crate, more: Array<Crate>, rack: Rack!, now: Bool) {\n" + body + "\n}\nfunc main() {}\n";
    CompileResult result = Compiler().compile(own, source, false);
    std::string out;
    for (const std::string& error : result.errors) out += error + "\n";
    return out;
}

}  // namespace

TEST(useAfterMoveForEveryBindingKind) {
    for (const std::string kind : {"var", "val", "fin", "let"}) {
        const std::string bind = kind + " item = Crate(\"first\")\n";
        const std::string taken = bind + "keep(take item)\n";
        EXPECT_EQ("", moveRefusalOf(taken));
        EXPECT_EQ("", moveRefusalOf(bind + "keep(item.clone())\nkeep(take item)"));
        for (const char* use : {"fin read = item.label == \"first\"", "keep(take item)", "fin other = item.clone()"}) {
            EXPECT_IN("use of taken value 'item'", moveRefusalOf(taken + use));
        }
        EXPECT_IN("use of taken value 'item'", moveRefusalOf(bind + "if now then keep(take item)\nfin read = item.label == \"first\""));

        const std::string rebound = taken + "item = Crate(\"second\")\n";
        if (kind == "var" || kind == "val") {
            EXPECT_EQ("", moveRefusalOf(rebound + "fin read = item.label == \"first\"\nkeep(take item)"));
            EXPECT_IN("use of taken value 'item'", moveRefusalOf(taken + "item = item.clone()"));
            EXPECT_IN("use of taken value 'item'", moveRefusalOf(taken + "if now then item = Crate(\"second\")\nfin read = item.label == \"first\""));
        } else {
            EXPECT_IN("cannot reassign immutable binding 'item'", moveRefusalOf(rebound));
        }
    }
}

TEST(whatAnyWayTookIsGone) {
    EXPECT_IN("use of taken value 'one'", moveRefusalOf("if now then keep(take one)\nkeep(one)"));
    EXPECT_IN("use of taken value 'one'", moveRefusalOf("when now {\n    true then keep(take one)\n    else {}\n}\nkeep(one)"));
    EXPECT_IN("use of taken value 'one'", moveRefusalOf("for i in 0..<2 {\n    keep(take one)\n    break\n}\nkeep(one)"));
    EXPECT_IN("'one' is moved inside a loop", moveRefusalOf("for i in 0..<2 {\n    if now {\n        keep(take one)\n        continue\n    }\n}"));
}

TEST(aWayThatEndsTakesNothingFromWhatFollows) {
    EXPECT_EQ("", moveRefusalOf("if now {\n    keep(take one)\n    return\n}\nkeep(one)"));
    EXPECT_EQ("", moveRefusalOf("if now then keep(take one) else keep(one)"));
    EXPECT_EQ("", moveRefusalOf("fin kept = if now then take one else one.clone()\nkeep(kept)"));
    EXPECT_EQ("", moveRefusalOf("for i in 0..<2 {\n    if now {\n        keep(take one)\n        break\n    }\n    keep(one)\n}"));
}

TEST(anArrayWhoseElementsALoopTookIsNotRead) {
    EXPECT_IN("took the elements of 'more'", moveRefusalOf("for each in more then keep(take each)\nkeep(more[0])"));
    EXPECT_IN("'rack.crates', which this function only borrows", moveRefusalOf("for each in rack.crates then keep(take each)"));
    EXPECT_IN("may return before it is whole again", moveRefusalOf("for each in rack.crates {\n    keep(take each)\n    if now then return\n}"));
    EXPECT_EQ("", moveRefusalOf("for each in rack.crates then keep(take each)\nrack.crates.clear()"));
    EXPECT_EQ("", moveRefusalOf("for each in rack.crates then keep(take each)\nrack.crates = []\nkeep(one)"));
    EXPECT_EQ("", moveRefusalOf("for each in rack.crates with i {\n    if now then continue\n    keep(take each)\n    rack.crates.removeAt(i)\n    break\n}"));
}

namespace {

/** What compiling [body] as `main`, over closures that write to their parameters, refuses, or nothing. */
std::string lendingRefusalOf(const std::string& body) {
    Arena own;
    std::string source = "spec Shape {\n    func &.area(): Int\n}\npack Tile {\n    var side: Int\n}\nimpl Shape for Tile {\n"
                         "    func &.area(): Int = self.side\n}\nfunc keep(tile: Tile) {}\nfunc main() {\n"
                         "    fin set: (Int!) -> Unit = { x -> x = 2 }\n    fin both: (Int!, Int!) -> Unit = { x, y -> x = y }\n"
                         "    fin turn: (Tile!) -> Unit = { t -> t.side = 2 }\n    var n = 1\n    var tile = Tile(1)\n" + body + "\n}\n";
    CompileResult result = Compiler().compile(own, source, false);
    std::string out;
    for (const std::string& error : result.errors) out += error + "\n";
    return out;
}

}  // namespace

TEST(whatAClosureWritesToIsGivenAsToAFunction) {
    EXPECT_EQ("", lendingRefusalOf("set(n!)\nset(n)\nturn(tile!)"));
    EXPECT_IN("its value is immutable", lendingRefusalOf("fin fixed = 1\nset(fixed)"));
    EXPECT_IN("cannot pass 'n' to '1' and 'n' to '2' of 'both' in one call", lendingRefusalOf("both(n, n)"));
    EXPECT_IN("the parameter borrows, so it never takes ownership", lendingRefusalOf("turn(take tile)"));
}

TEST(aClosureBorrowsTheParametersItWritesTo) {
    EXPECT_IN("cannot take 't' - 't' is borrowed", lendingRefusalOf("fin give: (Tile!) -> Unit = { t -> keep(take t) }"));
    EXPECT_IN("cannot replace 's' - it is some pack that implements 'Shape'", lendingRefusalOf("fin swap: (Shape!) -> Unit = { s -> s = Tile(5) }"));
    // One of a name of its own hides the parameter of the closure around it.
    EXPECT_EQ("", lendingRefusalOf("fin outer: (Tile!) -> Unit = { t ->\n    fin inner: (Tile) -> Unit = { t: Tile -> keep(take t) }\n    inner(t.clone())\n}"));
}

TEST(aClosureThatWritesToItsParameterIsNotOneThatDoesNot) {
    EXPECT_IN("declared (Int) -> Unit but initializer is (Int!) -> Unit", lendingRefusalOf("fin plain: (Int) -> Unit = set"));
    EXPECT_IN("declared (Int) -> Unit but initializer is (Int!) -> Unit", lendingRefusalOf("fin plain: (Int) -> Unit = { x: Int! -> x = 1 }"));
    EXPECT_EQ("", lendingRefusalOf("fin same: (Int!) -> Unit = set\nfin said: (Int!) -> Unit = { x: Int -> fin y = x }"));
}

TEST(aTupleCannotGiveAwayWhatItBorrows) {
    Arena own;
    CompileResult result = Compiler().compile(own, R"(
pack Box { var n: Int }
impl Box { dtor .() {} }
pack Store { var boxes: Array<Box> }
impl Store { func !.flat(): (Int, Box!) = (1, self.boxes[0]) }
func<T> same(t: T): T = t
func keep(box: Box) {}
func own(store: Store!): (Int, Box) = store.flat()
func made(): (Int, Box&) = (1, Box(3))
func named(): Tuple<Int, Box!> = Tuple(1, Box(4))
func use(store: Store!) {
    let owned: (Int, Box) = same(store.flat())
    let nested: (Int, (Int, Box)) = (1, store.flat())
    let choice = if store.boxes.size > 1 then (1, Box(1)) else store.flat()
    keep(store.flat().1)
    keep(take store.flat().1)
    let pair = store.flat()
    keep(take pair.1)
    let (number, box) = store.flat()
    keep(take box)
}
func main() {}
)", false);
    std::string errors;
    for (const std::string& error : result.errors) errors += error + "\n";
    EXPECT_IN("expected (Int, Box) but got (Int, Box!)", errors);
    EXPECT_IN("tuple part .1 of (Int, Box&) must borrow", errors);
    EXPECT_IN("tuple part .1 of (Int, Box!) must borrow", errors);
    EXPECT_IN("declared (Int, Box) but initializer is (Int, Box!)", errors);
    EXPECT_IN("declared (Int, (Int, Box)) but initializer is (Int, (Int, Box!))", errors);
    EXPECT_IN("incompatible tuple types in 'if'", errors);
    EXPECT_IN("cannot pass 'store.flat().1' by ownership", errors);
    EXPECT_IN("cannot take 'store.flat().1'", errors);
    EXPECT_IN("cannot take 'pair.1'", errors);
    EXPECT_IN("cannot take 'box'", errors);
}

TEST(aClosureCannotOwnOrChangeWhatItIsShown) {
    Arena own;
    CompileResult result = Compiler().compile(own, R"(
pack Place { var id: Int }
impl Place { dtor .() {} }
func eat(p: Place) {}
func shown(f: (Place&) -> Unit) {
    let place = Place(3)
    f(place.&)
}
func given(f: (Place&) -> Place) {
    let place = Place(4)
    let other = f(place.&)
}
func<T> same(t: T): T = t
func main() {
    fin owns: (Place) -> Unit = { p -> eat(take p) }
    shown(owns)
    given { p -> p }
    given { other -> return (other) }
    shown { p -> p.id = 5 }
    fin read: (Place&) -> Unit = { p -> fin n = p.id }
    let takeIt: (Place) -> Unit = same(read)
}
)", false);
    std::string errors;
    for (const std::string& error : result.errors) errors += error + "\n";
    EXPECT_IN("expected (Place&) -> Unit, got (Place) -> Unit", errors);
    EXPECT_IN("cannot return 'p' by ownership", errors);
    EXPECT_IN("cannot return 'other' by ownership", errors);
    EXPECT_IN("'p' is a shared borrow", errors);
    EXPECT_IN("declared (Place) -> Unit but initializer is (Place&) -> Unit", errors);
}

TEST(aTaskCannotKeepAParameterPastItsCall) {
    Arena own;
    CompileResult result = Compiler().compile(own, R"(
func later(n: Int!) {
    async [n.!] {
        delay 5
        n += 1
    }
}
func stored(value: Int&) {
    fin handle = async [value.&] { value }
}
func indirect(count: Int!) {
    fin bump = [count.!] { count += 1 }
    async [bump] { bump() }
}
func joined(x: Int!) {
    await async [x.!] { x += 1 }
    async [x] { x + 1 }
}
func main() {}
)", false);
    std::string errors;
    for (const std::string& error : result.errors) errors += error + "\n";
    EXPECT_IN("a task cannot keep a borrow of parameter 'n'", errors);
    EXPECT_IN("a task cannot keep a borrow of parameter 'value'", errors);
    EXPECT_IN("a task cannot keep a borrow of parameter 'count'", errors);
    EXPECT_EQ((size_t)3, result.errors.size());
}

TEST(anAsyncCallCannotKeepAnExclusiveArgument) {
    Arena own;
    CompileResult result = Compiler().compile(own, R"(
async func add(n: Int!) { n += 4 }
func main() {
    var n = 1
    fin later = add(n)
    await later
}
)", false);
    EXPECT_EQ((size_t)1, result.errors.size());
    EXPECT_IN("directly so its exclusive borrow ends", result.errors.front());
}

TEST(temporariesCannotLendBeyondTheirOwnerOrLoseADestructorsField) {
    std::string source = R"az(
import std.io
pack Mesh { var n: Int }
impl Mesh { dtor .() {} }
pack Shown { var at: Mesh& }
pack Loud { var mesh: Mesh }
impl Loud { dtor .() {} }
func made(n: Int): Mesh = Mesh(n)
func shelf(): Loud = Loud(made(1))
func first(l: Loud&): Mesh& = l.mesh
func eat(m: Mesh) {}
)az";
    auto errors = [&](const std::string& code) {
        Arena own;
        CompileResult result = Compiler().compile(own, source + code, false);
        std::string messages;
        for (const std::string& error : result.errors) messages += error + "\n";
        return messages;
    };
    EXPECT_IN("cannot return a borrow of a temporary", errors("func shown(): Shown = .(made(5))\nfunc main() {}"));
    EXPECT_IN("cannot return a borrow of a temporary", errors("func bad(): Mesh& = first(shelf())\nfunc main() {}"));
    EXPECT_IN("cannot store a borrow of a temporary", errors("func main() { var all: Array<Shown> = []\nall.add(Shown(made(2))) }"));
    EXPECT_IN("cannot store a borrow of a temporary", errors("func main() { var v = Shown(made(4))\nv.at = made(6) }"));
    EXPECT_IN("temporary with a destructor", errors("func main() { eat(shelf().mesh) }"));
    EXPECT_EQ("", errors("func main() { fin local = Shown(made(3))\nprintln(local.at.n) }"));
}

// What a borrowed part shows is not the temporary's: it is as good as what the call was lent.
TEST(aBorrowedPartOfATemporaryIsAsGoodAsWhatTheCallWasLent) {
    std::string source = R"az(
import std.io
pack Mesh { var n: Int }
impl Mesh { dtor .() {} }
pack Store { var meshes: Array<Mesh> }
pack View { var at: Mesh& }
pack Outer { var view: View }
func made(): Store = Store([Mesh(1)])
func row(store: Store&, n: Int): (Int, Mesh&) = (n, store.meshes[0])
func owned(store: Store&): (Int, Mesh) = (1, Mesh(store.meshes[0].n))
func view(store: Store&): View = View(store.meshes[0])
func outer(store: Store&): Outer = Outer(View(store.meshes[0]))
func through(v: View): (Int, Mesh&) = (1, v.at)
func count(): Int = 2
)az";
    auto errors = [&](const std::string& code) {
        Arena own;
        CompileResult result = Compiler().compile(own, source + code, false);
        std::string messages;
        for (const std::string& error : result.errors) messages += error + "\n";
        return messages;
    };
    auto returned = [&](const std::string& value) { return errors("func seen(store: Store&): Mesh& = " + value + "\nfunc main() {}"); };
    EXPECT_EQ("", returned("row(store, 1).1"));
    EXPECT_EQ("", returned("row(store, count()).1"));
    EXPECT_EQ("", returned("view(store).at"));
    EXPECT_EQ("", returned("outer(store).view.at"));
    EXPECT_EQ("", returned("View(store.meshes[0]).at"));
    EXPECT_EQ("", returned("through(view(store)).1"));
    EXPECT_EQ("", errors("func main() { fin store = made()\nvar all: Array<View> = []\nall.add(View(row(store, 1).1)) }"));
    EXPECT_EQ("", errors("func main() { fin store = made()\nvar v = view(store)\nv.at = row(store, 1).1 }"));

    for (const std::string& value : {"row(made(), 1).1", "view(made()).at", "outer(made()).view.at", "View(made().meshes[0]).at", "through(view(made())).1",
                                     "owned(store).1"}) {
        EXPECT_IN("cannot return a borrow of a temporary", returned(value));
    }
    EXPECT_IN("cannot store a borrow of a temporary", errors("func main() { var all: Array<View> = []\nall.add(View(row(made(), 1).1)) }"));
}

// A function owns its locals, so what it answers cannot borrow one, however the borrow got there.
TEST(whatAPointerLeadsToHasOneOwner) {
    std::string source = R"az(
import std.io
import std.memory.unique::*
pack Item { var parts: Array<Int> }
pack Box { var item: Item }
func keep(item: Item) {}
)az";
    auto errors = [&](const std::string& code) {
        Arena own;
        CompileResult result = Compiler().compile(own, code + "\nfunc main() {}", false);
        std::string messages;
        for (const std::string& error : result.errors) messages += error + "\n";
        return messages;
    };
    std::string places = "transfer ownership with 'take q.*', or ";
    EXPECT_IN("cannot pass 'q.*' by ownership - 'Item' is not Copy; " + places, errors(source + "func f(q: Item^) { keep(q.*) }"));
    EXPECT_IN("cannot pass 'q.*' by ownership - 'Item' is not Copy; " + places, errors(source + "func f(q: Item^): Box = Box(q.*)"));
    EXPECT_IN("cannot return 'q.*' by ownership - 'Item' is not Copy; " + places, errors(source + "func f(q: Item^): Item = q.*"));
    EXPECT_IN("cannot initialise 'item' from 'q.*' - 'Item' is not Copy; " + places, errors(source + "func f(q: Item^) { fin item = q.* }"));
    EXPECT_IN("cannot return 'q.*' by ownership - 'T' is not Copy; " + places, errors(source + "func<T> f(q: T^): T = q.*"));
    EXPECT_IN("transfer ownership with 'take item'", errors(source + "func f() { let item: Item = .([1])\n fin q = alloc^ item }"));
    EXPECT_IN("cannot pass 'one.get' by ownership", errors(source + "func f(one: Unique<Item>&) { keep(one.get) }"));
    EXPECT_IN("cannot pass 'one.*' by ownership", errors(source + "func f(one: Unique<Item>&) { keep(one.*) }"));
    EXPECT_EQ("", errors(source + "func f(q: Item^): Int { fin item = q.*.&\n keep(take q.*)\n return 1 }\nfunc g(q: Item^): Int = q.*.parts.size"));
}

TEST(aBorrowOfALocalStaysInsideTheFunction) {
    std::string source = R"az(
import std.io
import std.container.list::*
pack Mesh { var n: Int }
impl Mesh { dtor .() {} }
pack Store { var meshes: Array<Mesh> }
pack View { var at: Mesh& }
pack Outer { var view: View }
variant enum Shown { Of(Mesh&)
    Nothing }
variant enum Owner { Has(Mesh)
    Nothing }
impl Store {
    prop &.top: Mesh& = self.meshes[0]
    func &.shown(): View { fin v = View(self.meshes[0])
        return v }
}
func made(): Store = Store([Mesh(1)])
func first(store: Store&): Mesh& = store.meshes[0]
func pick(store: Store&, other: Mesh&, n: Int&): Mesh& = if n > 0 then store.meshes[0] else other
func row(store: Store&): (Int, Mesh&) = (1, store.meshes[0])
func view(store: Store&): View = View(store.meshes[0])
func shown(store: Store&): Shown = Shown.Of(store.meshes[0])
func at(view: View&): Mesh& = view.at
func<T> same(x: T): T = take x
)az";
    auto errors = [&](const std::string& code) {
        Arena own;
        CompileResult result = Compiler().compile(own, source + code, false);
        std::string messages;
        for (const std::string& error : result.errors) messages += error + "\n";
        return messages;
    };
    // [body] runs in a function lent [store] and [mesh], where `s` and `m` are its own.
    auto answers = [&](const std::string& type, const std::string& body) {
        return errors("func seen(store: Store&, mesh: Mesh&): " + type + " {\nlet s = made()\nlet m = Mesh(2)\nlet n = 1\n" + body + "\n}\nfunc main() {}");
    };
    for (const std::string& body : {"return s.meshes[0]", "return m", "return m.&", "return first(s)", "return row(s).1", "fin r = row(s)\nreturn r.1", "return view(s).at",
                                    "return s.top", "return at(View(m))", "return if n > 0 then store.meshes[0] else m", "return pick(store, m, n)",
                                    "for each in s.meshes { return each }\nreturn mesh", "let t = s.&\nreturn first(t)",
                                    "let e = Owner.Has(Mesh(1))\nwhen e { .Has(p) { return p }\n.Nothing { } }\nreturn mesh"}) {
        EXPECT_IN("cannot return a borrow of '", answers("Mesh&", body));
    }
    EXPECT_IN("cannot return a borrow of 's'", answers("Mesh&?", "var best: Mesh&? = null\nfor i: Int in 0..<3 { best = s.meshes[i].& }\nreturn best"));
    EXPECT_IN("cannot return a borrow of 'm'", answers("(Int, Mesh&)", "return (1, m)"));
    EXPECT_IN("cannot return a borrow of 'm'", answers("Array<Mesh&>", "return [m.&]"));
    EXPECT_IN("cannot return a borrow of 'm'", answers("Outer", "return Outer(View(m))"));
    for (const std::string& body : {"fin w = View(m)\nreturn w", "return .(m)", "return view(s)", "return s.shown()", "return same(View(m))",
                                    "var w = View(mesh)\nif n > 0 { w = View(m) }\nreturn w"}) {
        EXPECT_IN("cannot return a borrow of '", answers("View", body));
    }
    for (const std::string& body : {"return Shown.Of(m)", "return .Of(m)", "fin w = shown(s)\nreturn w"}) EXPECT_IN("cannot return a borrow of '", answers("Shown", body));
    EXPECT_IN("cannot return a borrow of 'm'", answers("ArrayList<View>", "let all: ArrayList<View> = .()\nall.add(View(m))\nreturn all"));
    EXPECT_IN("cannot return a borrow of 'own'", errors("func seen(own: Store): Mesh& = own.meshes[0]\nfunc main() {}"));

    // What the caller lent is there after the call, and a value read off a local is nobody else's.
    for (const std::string& body : {"return store.meshes[0]", "return first(store)", "fin r = row(store)\nreturn r.1", "return store.top", "return pick(store, mesh, n)",
                                    "let v = View(mesh)\nreturn at(v)", "for each in store.meshes { return each }\nreturn mesh", "let t = store.&\nreturn first(t)"}) {
        EXPECT_EQ("", answers("Mesh&", body));
    }
    for (const std::string& body : {"fin w = View(mesh)\nreturn w", "return view(store)", "return store.shown()", "return same(View(mesh))",
                                    "var w = View(m)\nw = View(mesh)\nreturn w"}) {
        EXPECT_EQ("", answers("View", body));
    }
    EXPECT_EQ("", answers("Int", "let t = n.&\nreturn t"));

    // Nor may a place that is there afterwards keep one, or a name read one after the block that owned it.
    EXPECT_IN("cannot store a borrow of 'm' in 'v'", errors("func fill(v: View!) { let m = Mesh(1)\nv.at = m }\nfunc main() {}"));
    EXPECT_IN("cannot store a borrow of 'm' in 'o'", errors("func fill(o: Outer!) { let m = Mesh(1)\no.view = View(m) }\nfunc main() {}"));
    EXPECT_IN("cannot store a borrow of 'm' in 'all'", errors("func fill(all: ArrayList<View>!) { let m = Mesh(1)\nall.add(View(m)) }\nfunc main() {}"));
    EXPECT_IN("'w' borrows 'm', which ended with the block", errors("func main() { let k = Mesh(1)\nvar w = View(k)\nif k.n > 0 { let m = Mesh(2)\nw = View(m) }\nprintln(w.at.n) }"));
    EXPECT_EQ("", errors("func main() { let k = Mesh(1)\nlet m = Mesh(2)\nvar w = View(k)\nif k.n > 0 { w = View(m) }\nprintln(w.at.n) }"));

    // What is shown stays where it is meanwhile, and a borrow is not its holder's to give away.
    for (const std::string& shows : {"View(m)", "Shown.Of(m)"}) {
        EXPECT_IN("takes 'm'", errors("func eat(m: Mesh) {}\nfunc<T> keep(x: T&) {}\nfunc main() { let m = Mesh(1)\nfin v = " + shows + "\neat(take m)\nkeep(v) }"));
    }
    EXPECT_IN("cannot take 'v.at'", errors("func main() { let m = Mesh(1)\nvar v = View(m)\nfin c = take v.at\nprintln(c.n) }"));

    // A temporary goes the same ways.
    EXPECT_IN("cannot return a borrow of a temporary", errors("func seen(): View = view(made())\nfunc main() {}"));
    EXPECT_IN("cannot return a borrow of a temporary", errors("func seen(): Shown = shown(made())\nfunc main() {}"));
    EXPECT_IN("cannot return a borrow of a temporary", errors("func seen(): Mesh& = made().top\nfunc main() {}"));
    EXPECT_IN("cannot return a borrow of a temporary", errors("func seen(): Mesh& { fin r = row(made())\nreturn r.1 }\nfunc main() {}"));
    EXPECT_IN("cannot store a borrow of a temporary", errors("func main() { var all: Array<View> = []\nall.add(view(made())) }"));
    // A lambda answers for itself, whatever the function around it answers.
    EXPECT_EQ("", answers("Mesh&", "let make = { x: Int -> Mesh(x) }\nprintln(make(1).n)\nreturn mesh"));
    EXPECT_IN("cannot return a borrow of 'own'", errors("func main() { let g = { x: Int ->\nlet own = Mesh(x)\nView(own) }\nprintln(g(1).at.n) }"));
}

// A whole number is an `Int` unless its place says otherwise, and one an `Int` cannot hold is never cut down to its low bits.
TEST(aLiteralNothingTypesHasToFitAnInt) {
    auto errors = [&](const std::string& code) {
        Arena own;
        CompileResult result = Compiler().compile(own, "import std.io\nfunc<T> id(x: T): T = x\nfunc<T: Display> show(v: T) = println(v)\nfunc main() {\n" + code + "\n}", false);
        std::string messages;
        for (const std::string& error : result.errors) messages += error + "\n";
        return messages;
    };
    for (const std::string& code : {"println(4_611_686_018_427_387_904)", "println(id(4_611_686_018_427_387_904))", "fin t = (4_611_686_018_427_387_904, 1)",
                                    "fin say = { println(4_611_686_018_427_387_904) }\nsay()", "show(4_611_686_018_427_387_904)"}) {
        EXPECT_IN("integer literal 4611686018427387904 does not fit Int", errors(code));
    }
    EXPECT_IN("integer literal -5000000000 does not fit Int", errors("println(-5_000_000_000)"));
    EXPECT_IN("integer literal 340282366920938463463374607431768211455 does not fit Int", errors("println(340_282_366_920_938_463_463_374_607_431_768_211_455)"));
    EXPECT_EQ("", errors("println(-2_147_483_648)\nprintln(id<Long>(5_000_000_000))\nfin d: Double = 5_000_000_000\nprintln(d * 5_000_000_000)"));
}

// A payload declared `T&` shows somebody else's value: the branch that names it may read it, not give it away or write to it.
TEST(aBorrowedPayloadIsNotTheEnumsToGiveAway) {
    auto errors = [&](const std::string& payload, const std::string& code) {
        Arena own;
        CompileResult result = Compiler().compile(own, "import std.io\nimport std.traits::*\npack Own { var x: Int }\nvariant enum View { Of(" + payload + ") }\n" +
                                                           "func main() { var o = Own(1)\nfin v = View.Of(o)\nwhen v { .Of(it) { " + code + " } } }", false);
        std::string messages;
        for (const std::string& error : result.errors) messages += error + "\n";
        return messages;
    };
    EXPECT_EQ("", errors("Own&", "println(it.x)"));
    EXPECT_EQ("", errors("Own!", "it.x = 2"));
    EXPECT_IN("cannot take 'it' - 'it' is a borrow", errors("Own&", "fin c = take it"));
    EXPECT_IN("cannot take 'it' - 'it' is a borrow", errors("Own!", "fin c = take it"));
    EXPECT_IN("'it' is a shared borrow, which may not be changed", errors("Own&", "it.x = 2"));
}

TEST(enumCaseNamesAreReadOnly) {
    Arena own;
    CompileResult result = Compiler().compile(own, R"(
enum Phase { Startup, Update }
func main() {
    var phase: Phase = .Startup
    phase.name = "Update"
}
)", false);
    EXPECT_EQ((size_t)1, result.errors.size());
    if (!result.errors.empty()) EXPECT_IN("enum case property 'name' is read-only", result.errors.front());
}

// A case of a generic enum is checked against the enum it is built for, and its payload is still the enum's to give away.
TEST(aGenericCaseHoldsWhatItsEnumSays) {
    auto errors = [&](const std::string& code) {
        Arena own;
        CompileResult result = Compiler().compile(own, "import std.io\nimport std.traits::*\npack Own { var kept: Array<Array<Int>> }\n"
                                                       "variant enum Maybe<T> { Some(value: T)\nNothing }\n" + code, false);
        std::string messages;
        for (const std::string& error : result.errors) messages += error + "\n";
        return messages;
    };
    EXPECT_EQ("", errors("func main() { fin m: Maybe<Long> = .Some(3)\nwhen m { .Some(v) { println(v + 1) }\n.Nothing { } } }"));
    EXPECT_IN("payload 1 of 'Some': expected Int, got String", errors("func main() { fin m: Maybe<Int> = Maybe.Some(\"a\") }"));
    const std::string body = "{ when m { .Some(v) { return take v }\n.Nothing { return take d } } }\nfunc main() { }";
    EXPECT_EQ("", errors("func<T> unwrap(m: Maybe<T>, d: T): T " + body));
    EXPECT_IN("cannot take 'v' - 'v' shows 'm', which it does not own", errors("func<T> unwrap(m: Maybe<T>&, d: T): T " + body));
    EXPECT_IN("cannot take 'v' - 'v' shows 'm', which it does not own", errors("func unwrap(m: Maybe<Own>&, d: Own): Own " + body));
    EXPECT_IN("use of taken value 'm'", errors("func<T> both(m: Maybe<T>, d: T): (T, Maybe<T>) { when m { .Some(v) { return (take v, take m) }\n"
                                               ".Nothing { return (take d, .Nothing) } } }\nfunc main() { }"));
}

// A cast to String writes what `"${…}"` writes, so it needs what that needs: a generic value has to be bounded by `Display`.
TEST(aGenericValueIsTextOnlyThroughDisplay) {
    auto errors = [&](const std::string& code) {
        Arena own;
        CompileResult result = Compiler().compile(own, "import std.format::*\nimport std.container.list::*\n" + code + "\nfunc main() { }", false);
        std::string messages;
        for (const std::string& error : result.errors) messages += error + "\n";
        return messages;
    };
    EXPECT_EQ("", errors("func<T> shown(x: T): String where T: Display = x as String"));
    EXPECT_IN("cannot write as text a 'T' - 'T' is not bounded by 'Display'", errors("func<T> shown(x: T): String = x as String"));
    EXPECT_IN("cannot write as text a 'T' - 'T' is not bounded by 'Display'", errors("func<T> shown(xs: Array<T>&): String = xs[0] as String"));
    EXPECT_EQ("", errors("func shown(xs: ArrayList<Int>): String = xs.into"));
}

// What answers each `inject` is known when the program is checked: nothing, several answers and a ring are refused there.
TEST(everyInjectionHasOneAnswer) {
    auto errors = [&](const std::string& code) {
        Arena own;
        CompileResult result = Compiler().compile(own, "import std.io\nimport std.traits::*\npack Db { var n: Int = 0 }\npack File { var kept: Array<Int> }\n"
                                                       "spec Api { func &.name(): String }\n" + code, false);
        std::string messages;
        for (const std::string& error : result.errors) messages += error + "\n";
        return messages;
    };
    const std::string use = "\nfunc main() { fin d = inject Db\nprintln(d.n) }";
    EXPECT_EQ("", errors("graph App { solo Db(1) }" + use));
    EXPECT_EQ("", errors("graph App { factory Db(1) }" + use));
    EXPECT_IN("line 7: nothing answers 'inject Db': declare it a 'solo pack', or give a graph an entry for it: 'solo Db()'", errors(use));
    EXPECT_IN("nothing answers 'inject Api': bind it to an entry of a graph", errors("func main() { fin a = inject Api }"));
    EXPECT_IN("unknown type 'Nope'", errors("func main() { fin a = inject Nope }"));
    // A library may leave the answer to the program that uses it.
    EXPECT_EQ("", errors("func count(): Int = inject Db.n"));
    EXPECT_IN("'inject Db' has 2 answers: 'Db' in graph 'App' at line 6 and 'Db' in graph 'Other' at line 7",
              errors("graph App { solo Db(1) }\ngraph Other { factory Db(2) }" + use));
    EXPECT_IN("'Db' is 'scoped' in graph 'App', one for each active scope, and nothing opens such a scope yet", errors("graph App { scoped Db(1) }" + use));
    EXPECT_IN("line 6: 'Db' cannot answer 'inject Api' - it does not implement 'Api'", errors("graph App { solo Db(1) binds Api }" + use));
    EXPECT_IN("line 6: 'Db' cannot answer 'inject File' - 'File' is not a spec", errors("graph App { solo Db(1) binds File }" + use));
    EXPECT_IN("line 6: field 'n' of 'Db': expected Int, got String", errors("graph App { solo Db(\"one\") }" + use));
    EXPECT_IN("nothing says what 'Clock.start' is", errors("solo pack Clock { var start: Int }\nfunc main() { println(inject Clock.start) }"));

    EXPECT_IN("line 6: 'A' cannot be built: it injects 'B', which injects 'A'",
              errors("solo pack A { let b: B& = inject B }\nsolo pack B { let a: A& = inject A }\nfunc main() { }"));
    EXPECT_IN("line 6: 'A' cannot be built: it injects itself", errors("solo pack A { let a: A&? = inject A }\nfunc main() { }"));
    EXPECT_IN("'A' cannot be built: it injects 'B', which injects 'A'",
              errors("pack A { var b: B = B() }\npack B { let a: A& = inject A }\ngraph App { solo A(inject B)\nfactory B() }\nfunc main() { }"));
    // The entry gives the field another value, so its default is not asked for.
    EXPECT_EQ("", errors("pack A { let d: Db& = inject Db }\nsolo pack B { var n: Int = 1 }\ngraph App { solo Db(inject B.n)\nfactory A() }\nfunc main() { }"));

    // The program keeps its one instance, by whatever name.
    const std::string file = "graph App { solo File([1]) }\nfunc keep(f: File) { }\nfunc main() { ";
    EXPECT_IN("cannot take 'inject File' - the program keeps its one 'File'", errors(file + "keep(take inject File) }"));
    EXPECT_IN("cannot pass 'inject File' by ownership", errors(file + "keep(inject File) }"));
    EXPECT_IN("cannot take 'f' - 'f' shows 'inject File', which it does not own", errors(file + "var f = inject File\nkeep(take f) }"));
    EXPECT_IN("cannot replace 'f' - it names the program's one 'File'", errors(file + "var f = inject File\nf = File([2]) }"));
    EXPECT_EQ("", errors("graph App { factory File([1]) }\nfunc keep(f: File) { }\nfunc main() { var f = inject File\nkeep(take f)\nf = inject File\nkeep(inject File) }"));
}

TEST(staticGraphSelection) {
    auto errors = [&](const std::string& code) {
        Arena own;
        CompileResult result = Compiler().compile(own, "import std.io\npack Db { var n: Int }\n" + code, false);
        std::string messages;
        for (const std::string& error : result.errors) messages += error + "\n";
        return messages;
    };
    const std::string use = "\nfunc main() { using App { println(inject Db.n) } }";
    const std::string other = "graph Other { solo Db(2) }\n";
    EXPECT_EQ("", errors(other + "graph App { factory Db(1) }" + use));
    EXPECT_EQ("", errors("graph Other { solo Db(inject Db.n) }\ngraph App { solo Db(1) }" + use));
    EXPECT_IN("nothing answers 'inject Db'", errors(other + "graph App {}" + use));
    EXPECT_IN("nothing answers 'inject Db'", errors(other + "graph App {}\nfunc ask(): Int = inject Db.n\nfunc main() { using App { println(ask()) } }"));
    EXPECT_IN("'inject Db' has 2 answers", errors(other + "graph App includes Other { solo Db(1) }" + use));
    EXPECT_IN("'Db' cannot be built: it injects itself", errors(other + "graph App { solo Db(inject Db.n) }" + use));
    EXPECT_IN("includes unknown graph 'Gone'", errors("graph App includes Gone {}" + use));
    EXPECT_IN("graph inclusion cycle: App -> Inner -> App", errors("graph App includes Inner {}\ngraph Inner includes App {}" + use));
    EXPECT_IN("main already selects graph 'Other'", errors(other + "graph App {}\nfunc main() { using Other {}\nusing App {} }"));
    EXPECT_IN("duplicate graph 'App'", errors("graph App {}\ngraph App {}" + use));
    // The block remains a scope. An ordinary context receiver still introduces a value.
    EXPECT_EQ("", errors("graph App { solo Db(3) }\nfunc main() { fin outer = 1\nusing App { fin inner = inject Db.n\nprintln(inner) }\nprintln(outer) }"));
    EXPECT_EQ("", errors("graph App { solo Db(3) }\nfunc main() { fin db = Db(4)\nusing db { println(inject Db.n) } }"));
}

// What `as?` finds is its owner's: it is lent, as by a function that answers a `T&?`, and a spec's value is asked rather than read as a pack.
TEST(aCheckedCastLendsWhatItFinds) {
    auto errors = [&](const std::string& code) {
        Arena own;
        CompileResult result = Compiler().compile(own, "import std.io\nimport std.traits::*\npack Own { var n: Int\nvar held: Array<Int> }\n"
                                                       "spec Shape { func &.area(): Int }\nimpl Shape for Own { func &.area(): Int = self.n }\n"
                                                       "pack Hold { var own: Own? }\nfunc eat(o: Own): Int = o.n\nfunc give(s: Shape) { }\n" + code, false);
        std::string messages;
        for (const std::string& error : result.errors) messages += error + "\n";
        return messages;
    };
    const std::string made = "func main() { let s: Shape = Own(1, [])\n";
    EXPECT_EQ("", errors(made + "let o = s as? Own\nif o != null then println(o.n) }"));
    EXPECT_IN("line 11: 'Shape' cannot be cast to 'Own' with 'as' - it may show another type; write 'as? Own', which is 'Own?'",
              errors(made + "println((s as Own).n) }"));
    EXPECT_IN("cannot take 'o' - 'o' shows '(s as? Own)', which it does not own", errors(made + "let o = s as? Own\nif o != null then println(eat(take o)) }"));
    EXPECT_IN("cannot pass '(s as? Own)' by ownership - 'Own' is not Copy", errors(made + "let h = Hold(s as? Own) }"));
    EXPECT_IN("'o' borrows something that may be gone - line 12 takes 's'", errors(made + "let o = s as? Own\ngive(take s)\nif o != null then println(o.n) }"));
    EXPECT_IN("cannot return a borrow of 's', which ends with the function", errors("func bad(): Own&? { let s: Shape = Own(1, [])\nreturn s as? Own }"));
    EXPECT_EQ("", errors("func good(s: Shape&): Own&? = s as? Own"));
}
