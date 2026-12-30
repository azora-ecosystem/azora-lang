// A `Copy` parameter given by value is the callee's own once it changes it: what the caller has stays as it is. That a
// change is made to a copy is checked by the program tests/runs/given-copies; here, that one nobody can see is told.
#include "unit.h"

#include "base/arena.h"
#include "driver/compiler.h"

using namespace azora;

namespace {

/** What compiling [declarations] beside a `Copy` pack `Point` warns of, or nothing; an error is reported as one. */
std::string warningsOf(const std::string& declarations) {
    Arena own;
    std::string source = "import std.traits\npack Point derives Copy {\n    var x: Int\n    var y: Int\n}\npack Own {\n    var x: Int\n    var rows: Array<Int>\n}\n" + declarations +
                         "\nfunc main() {}\n";
    CompileResult result = Compiler().compile(own, source, false);
    std::string out;
    for (const std::string& error : result.errors) out += "error: " + error + "\n";
    for (const std::string& warning : result.warnings) out += warning + "\n";
    return out;
}

}  // namespace

TEST(aChangeToAGivenCopyNobodyReadsIsTold) {
    const std::string lost = "warning: line 11: the change to 'p' is lost - 'p' is given by value, so what changes is a copy of it; "
                             "declare it 'p: Point!' to change the caller's\n";
    EXPECT_EQ(lost, warningsOf("func set(p: Point) {\n    p.x = 1\n}"));
    EXPECT_EQ(lost, warningsOf("func set(p: Point) {\n    p.x += p.y\n    p.y = p.x\n}"));
    EXPECT_EQ(lost, warningsOf("func set(p: Point) {\n    p.x++\n}"));
    EXPECT_EQ("warning: line 12: the change to 'self' is lost - 'self' is given by value, so what changes is a copy of it; "
              "declare the member '!.set' to change what it is called on\n",
              warningsOf("impl Point {\n    func .set() {\n        self.x = 1\n    }\n}"));
    EXPECT_EQ("warning: line 12: the change to 'p' is lost - 'p' is given by value, so what changes is a copy of it; "
              "change it where it is kept\n",
              warningsOf("func each(f: (Point) -> Unit) scope f(Point(1, 2))\nfunc set() scope each { p: Point ->\n    p.x = 1\n}"));
}

TEST(aChangeToAGivenCopyThatIsReadIsNotTold) {
    EXPECT_EQ("", warningsOf("func set(p: Point): Int {\n    p.x = 1\n    return p.y\n}"));
    EXPECT_EQ("", warningsOf("func set(p: Point): Point {\n    p.x = 1\n    return p\n}"));
    EXPECT_EQ("", warningsOf("func next(p: Point!): Int = p.x\nfunc set(p: Point): Int {\n    p.x = 1\n    return next(p)\n}"));
    EXPECT_EQ("", warningsOf("func set(p: Point!) {\n    p.x = 1\n}"));
    // What a pointer points at is nobody's copy.
    EXPECT_EQ("", warningsOf("func set(p: Int^) {\n    p[0] = 1\n}"));
    // It was given away, so there is no caller's to change.
    EXPECT_EQ("", warningsOf("func set(p: Own) {\n    p.x = 1\n}"));
}

TEST(genericTransfersRequireIndependentOwners) {
    EXPECT_IN("cannot pass 'a[…]' by ownership", warningsOf("func<T> each(a: Array<T>&, f: (T) -> Unit) { f(a[0]) }"));
    EXPECT_IN("cannot pass 'a[…]' by ownership", warningsOf("func<T> both(a: Array<T>&): Array<T> = [a[0], a[0]]"));
    EXPECT_EQ("", warningsOf("func<T> each(a: Array<T>&, f: (T&) -> Unit) { f(a[0]) }"));
    EXPECT_EQ("", warningsOf("func<T> both(a: Array<T>&): Array<T> where T: Copy = [a[0], a[0]]"));
    const std::string box = "pack Box<T> { var item: T }\n";
    EXPECT_IN("cannot initialise 'c' from 'b'", warningsOf(box + "func bad(b: Box<Own>) { let c = b }"));
    EXPECT_EQ("", warningsOf(box + "func good(b: Box<Point>) { let c = b }"));
    EXPECT_IN("Own does not implement Copy", warningsOf(box + "func<T: Copy> twice(x: T&): T = x\n"
              "func bad(b: Box<Own>&) { fin c = twice(b) }"));
    EXPECT_IN("cannot pass 'named' by ownership", warningsOf("func bad(named: Own&, read: (Own) -> Unit) { read(named) }"));
    EXPECT_IN("cannot give a borrow", warningsOf("func size(box: Own): Int = box.x\nfunc bad(a: Own&) { size(a.&) }"));
    EXPECT_IN("cannot store pointer 'work'", warningsOf("pack Held { var p: Point^ }\nfunc bad() {\n"
              "    fin work: Point^ = alloc^ Point(5, 6)\n    fin held = Held(work)\n}"));
}

TEST(aListOfOwnersRefusesAnExplicitBorrow) {
    Arena own;
    auto result = Compiler().compile(own, "import std.container.list\npack Mesh { var xs: Array<Int> }\n"
                                    "func main() {\n    fin a = Mesh([1])\n    var all: ArrayList<Mesh> = .()\n    all.add(a.&)\n}\n", false);
    std::string errors;
    for (const auto& error : result.errors) errors += error;
    EXPECT_IN("cannot give a borrow", errors);
}

TEST(conditionalViewsExplainUnmetRequirements) {
    EXPECT_IN("does not implement Shape", warningsOf(
        "spec Shape { func &.area(): Int }\npack Box<T> { var item: T }\nspec Show { func &.show(): Int }\n"
        "impl Show for Box<T: Shape> { func &.show(): Int = self.item.area() }\n"
        "func display(s: Show&): Int = s.show()\nfunc bad(): Int = display(Box<Int>(4))"));
    Arena own;
    auto result = Compiler().compile(own, "import std.container.map\nunsafe union Mesh { x: Int }\n"
                                   "func copied(a: Map<Int, Mesh>&): Map<Int, Mesh> = a.clone()\nfunc main() {}\n", false);
    std::string errors;
    for (const auto& error : result.errors) errors += error;
    EXPECT_IN("Mesh does not implement Clone", errors);
}
