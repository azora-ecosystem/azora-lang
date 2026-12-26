// Rebinding an owner and repointing a borrow have different lifetime requirements.
#include "unit.h"

#include "base/arena.h"
#include "driver/compiler.h"

using namespace azora;

namespace {

std::string refusalOf(const std::string& body) {
    Arena arena;
    std::string source = "pack File { var id: Int }\nimpl File { dtor .() { fin closed = self.id } }\n"
                         "func main() {\n    var a = File(1)\n    var b = File(2)\n" + body + "\n}\n";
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
