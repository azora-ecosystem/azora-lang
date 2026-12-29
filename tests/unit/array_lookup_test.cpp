// `contains`, `indexOf` and `in` compare an array's elements with what is looked for by the elements' own `==`: a value the
// array cannot hold, and elements that have no `==`, are refused. That the rest finds is checked by tests/runs/array-index-of.
#include "unit.h"

#include "base/arena.h"
#include "driver/compiler.h"

using namespace azora;

namespace {

/** What compiling [line] in a `main` beside a few arrays is refused with. */
std::string errorsOf(const std::string& line) {
    Arena own;
    std::string source = "import std.io\nimport std.traits\npack Plain { var n: Int = 0 }\npack Named derives Equal { var name: String = \"\" }\n"
                         "func main() {\n    var ids: Array<Int> = [1, 2]\n    var plain: Array<Plain> = [Plain(1)]\n"
                         "    var named: Array<Named> = [Named(\"a\")]\n    var pairs: Array<(Int, Plain)> = [(1, Plain(2))]\n    println(" + line + ")\n}\n";
    std::string out;
    for (const std::string& error : Compiler().compile(own, source, false).errors) out += error + "\n";
    return out;
}

}  // namespace

TEST(whatAnArrayCannotHoldIsNotLookedForInIt) {
    for (const char* line : {"ids.contains(\"1\")", "ids.indexOf(\"1\")", "\"1\" in ids"}) EXPECT_IN("cannot look for String in an array of Int", errorsOf(line));
    EXPECT_IN("cannot look for Float in an array of Int", errorsOf("ids.contains(1.5)"));
    EXPECT_IN("cannot look for Named in an array of Plain", errorsOf("plain.indexOf(Named(\"a\"))"));
    EXPECT_EQ("", errorsOf("ids.contains(2)"));
    EXPECT_EQ("", errorsOf(".(\"a\") in named"));
}

TEST(elementsWithoutAnEqualityAreNotLookedFor) {
    for (const char* line : {"plain.contains(Plain(1))", "plain.indexOf(Plain(1))", "Plain(1) in plain", "pairs.contains((1, Plain(2)))"}) {
        EXPECT_IN("does not implement PartialEqual; add 'derive Equal for Plain'", errorsOf(line));
    }
}
