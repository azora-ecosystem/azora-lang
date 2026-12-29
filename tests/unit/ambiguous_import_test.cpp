// Two imported modules may declare a type of the same name: whoever writes it says which one is meant. The ways to say so
// are run by the program tests/runs/same-names; here is what is refused.
#include "unit.h"

#include "base/arena.h"
#include "driver/compiler.h"

using namespace azora;

namespace {

const std::vector<LibrarySource> MODULES = {
    {"one.az", "module one\npack Net { var a: Int = 1 }\nerror Lost { Gone }\nscope inner {\n    pack Part { var a: Int = 1 }\n}\n"},
    {"two.az", "module two\npack Net { var a: Int = 2 }\nerror Lost { Away }\nspec Named { func &.name(): String }\n"},
    {"three.az", "module three\nimport one\nimport two\nfunc made(): Int {\n    fin net: Net = .()\n    return net.a\n}\nfunc plain(): Int = 3\n"},
};

/** What compiling [source] beside [MODULES] is refused with. */
std::string errorsOf(const std::string& source) {
    Arena own;
    std::string out;
    for (const std::string& error : Compiler(MODULES).compile(own, source, false).errors) out += error + "\n";
    return out;
}

const std::string BOTH = "'Net' is ambiguous: 'one' and 'two' both declare it; import the one meant by name, as in 'import one::Net', or leave the other "
                         "out, as in 'import two::{*, without Net}'\n";

}  // namespace

TEST(aTypeTwoImportsBringIsRefusedWhereItIsNamed) {
    const std::string imports = "import one\nimport two\n";
    EXPECT_EQ("line 4: " + BOTH, errorsOf(imports + "func main() {\n    fin net: Net = .()\n}"));
    EXPECT_EQ("line 4: " + BOTH, errorsOf(imports + "func main() {\n    fin net = Net()\n}"));
    EXPECT_EQ("line 3: " + BOTH, errorsOf(imports + "func read(nets: Array<Net>&) {}\nfunc main() {}"));
    EXPECT_EQ("line 3: " + BOTH, errorsOf(imports + "impl Net {\n    func &.twice(): Int = self.a * 2\n}\nfunc main() {}"));
    EXPECT_EQ("line 3: " + BOTH, errorsOf(imports + "pack Holds { var net: Net }\nfunc main() {}"));
    EXPECT_IN("line 3: 'Lost' is ambiguous: 'one' and 'two' both declare it", errorsOf(imports + "func find(): Int ?! Lost = 1\nfunc main() {}"));
}

TEST(aTypeTwoImportsBringIsNoFaultWhereNobodyNamesIt) {
    EXPECT_EQ("", errorsOf("import one\nimport two\nfunc main() {}"));
    EXPECT_EQ("", errorsOf("import one\nimport two\npack Net { var c: Int = 3 }\nfunc main() {\n    fin net: Net = .()\n    fin c = net.c\n}"));
    EXPECT_EQ("", errorsOf("import three::plain\nfunc main() {\n    fin x = plain()\n}"));
}

TEST(twoImportsByNameAreAmbiguousToo) {
    EXPECT_EQ("line 4: 'Net' is ambiguous: 'one' and 'two' both declare it, and both are imported by name; keep one of the two imports\n",
              errorsOf("import one::Net\nimport two::Net\nfunc main() {\n    fin net: Net = .()\n}"));
}

TEST(aBlockIsAskedToChooseAsAFileIs) {
    EXPECT_EQ("line 4: " + BOTH, errorsOf("func main() {\n    import one\n    import two\n    fin net: Net = .()\n}"));
    EXPECT_EQ("", errorsOf("import one\nimport two\nfunc main() {\n    import two::Net\n    fin net: Net = .()\n}"));
}

TEST(aLibraryFileIsAskedToChooseWhereItIsUsed) {
    EXPECT_EQ("module 'three', line 5: " + BOTH, errorsOf("import three\nfunc main() {\n    fin a = made()\n}"));
}
