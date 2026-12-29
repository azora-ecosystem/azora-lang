// An array literal owns its elements, also one that is only looped over or asked something: it destroys them when it goes.
// So a place is given away, copied or shown where it is. That what is accepted runs right is checked by the program
// tests/runs/array-literal-places.
#include "unit.h"

#include "base/arena.h"
#include "driver/compiler.h"

using namespace azora;

namespace {

/** What compiling [body], a `main` beside a few types, is refused with. */
std::string errorsOf(const std::string& body) {
    Arena own;
    std::string source = "import std.io\nimport std.traits\nimport std.container.list\npack Box { var xs: Array<Int> }\npack Point derives Copy { var x: Int }\n"
                         "variant enum Held { Rows(Array<Int>)  None }\nfunc size(all: Array<Array<Int>>&): Int = all.size\n"
                         "func main() {\n    var old: Array<Int> = [1, 2, 3]\n    var now: Array<Int> = [4]\n    var box: Box = Box([1])\n"
                         "    var held: Held = .Rows([1])\n    fin at: Point = Point(1)\n" + body + "\n}\n";
    std::string out;
    for (const std::string& error : Compiler().compile(own, source, false).errors) out += error + "\n";
    return out;
}

/** How a refusal of the place [name] on line 14 ends, where nothing says what the literal holds. */
std::string ways(const std::string& name) {
    return "' is not Copy; transfer ownership with 'take " + name + "', or create an independent value with '" + name +
           ".clone()', or show every element where it is, as with '" + name + ".&'";
}

}  // namespace

TEST(anArrayLiteralThatIsNotKeptOwnsItsElementsToo) {
    std::string places = errorsOf("    for list: Array<Int> in [now, old] { println(list.size) }");
    EXPECT_IN(ways("now"), places);
    EXPECT_IN(ways("old"), places);
    EXPECT_IN(ways("old"), errorsOf("    println([old].size)"));
    EXPECT_IN(ways("old"), errorsOf("    println([old][0].size)"));
    EXPECT_IN(ways("box"), errorsOf("    for b in [box] { println(b.xs.size) }"));
    EXPECT_IN(ways("held"), errorsOf("    for h in [held] { println(1) }"));
    EXPECT_IN("cannot store 'old' in a constructed value - 'Array<Int>' is not Copy; transfer ownership with 'take old'", errorsOf("    println(size([old]))"));
}

TEST(anArrayLiteralShowsEveryElementOrOwnsEveryOne) {
    EXPECT_EQ("", errorsOf("    for list in [now.&, old.&] { println(list.size) }"));
    EXPECT_EQ("", errorsOf("    fin both = [now.&, old.&]\n    println(both[1].size)"));
    EXPECT_IN("line 14: an array owns every element or shows every one where it is; borrow this one too, or give the others with 'take' or '.clone()'",
              errorsOf("    for list in [now.&, old] { println(list.size) }"));
    EXPECT_IN("line 14: cannot store a borrow of 'old' in a collection, which owns its elements; transfer ownership with 'take old', or create an "
              "independent value with 'old.clone()'",
              errorsOf("    var all: List<Array<Int>> = [old.&]"));
}

TEST(anArrayLiteralTakesWhatIsGivenCopiedOrMade) {
    EXPECT_EQ("", errorsOf("    for list in [take now, old.clone(), [7]] { println(list.size) }"));
    EXPECT_EQ("", errorsOf("    for p in [at, at] { println(p.x) }"));
    EXPECT_EQ("", errorsOf("    println(size([old.clone()]))"));
}
