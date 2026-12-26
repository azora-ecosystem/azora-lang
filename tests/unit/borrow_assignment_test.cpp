// Rebinding an owner and repointing a borrow have different lifetime requirements.
#include "unit.h"

#include "base/arena.h"
#include "driver/compiler.h"

using namespace azora;

namespace {

std::string refusalOf(const std::string& body, const std::string& declarations = "") {
    Arena arena;
    std::string source = "pack File { var id: Int }\nimpl File { dtor .() { fin closed = self.id } }\n"
                         "func main() {\n    var a = File(1)\n    var b = File(2)\n" + body + "\n}\n" + declarations;
    CompileResult result = Compiler().compile(arena, source, false);
    std::string out;
    for (const std::string& error : result.errors) out += error + "\n";
    return out;
}

}  // namespace

TEST(anOwnerCannotBeReboundToABorrow) {
    for (const char* value : {"a.&", "a.!", "((a.&))", "if a.id == 1 then a.& else b.&"}) {
        EXPECT_IN("cannot assign a borrow to 'x'", refusalOf(std::string("var x = File(3)\nx = ") + value));
    }
    EXPECT_EQ("", refusalOf("var x = File(3)\nx = take b"));
    EXPECT_EQ("", refusalOf("var x = a.&\nx = b.&"));
}

TEST(anArrayParameterPreservesElementOwnership) {
    const std::string fill = "func fill(xs: Array<File!?>!, f: File!) { xs[0] = f.! }";
    EXPECT_IN("expected Array<File!?>, got Array<File?>", refusalOf("var xs: Array<File?> = [null]\nfill(xs.!, a.!)", fill));
    EXPECT_IN("expected Array<File?>, got Array<File!?>",
              refusalOf("var xs: Array<File!?> = [a.!]\nclear(xs.!)", "func clear(xs: Array<File?>!) { xs[0] = null }"));
    EXPECT_EQ("", refusalOf("var xs: Array<File!?> = [null]\nfill(xs.!, a.!)", fill));
}

TEST(aBorrowCannotBeRepointedIntoAShorterBlock) {
    for (const char* start : {"var x = a.&", "var x: File& = a.&", "var x = a.!"}) {
        std::string body = std::string(start) + "\nif b.id == 2 {\nvar inner = File(5)\nx = ";
        EXPECT_IN("cannot assign a borrow of 'inner' to 'x'", refusalOf(body + (contains(start, ".!") ? "inner.!" : "inner.&") + "\n}"));
    }
    EXPECT_IN("cannot assign a borrow of 'inner' to 'x'",
              refusalOf("var x = a.&\nif b.id == 2 {\nfin inner = File(5)\nfin alias = inner.&\nx = alias\n}\nfin id = x.id"));
    EXPECT_EQ("", refusalOf("var x = a.&\nif b.id == 2 {\nfin alias = b.&\nx = alias\n}\nfin id = x.id"));
}

TEST(aCallThatLendsItsArgumentKeepsTheBorrowActive) {
    EXPECT_IN("cannot use 'a' while a mutable borrow",
              refusalOf("let held = view(a.!)\nfin id = a.id", "func view(x: File!): File! = x"));
    EXPECT_IN("cannot use 'a' while a mutable borrow", refusalOf("let held = a.!\nfin id = a.id"));
}
