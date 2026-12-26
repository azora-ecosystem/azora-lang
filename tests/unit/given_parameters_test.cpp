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
