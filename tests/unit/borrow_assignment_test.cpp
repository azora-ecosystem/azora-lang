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

TEST(lentArgumentsCompareTheStoredPathsIncludingMethods) {
    auto check = [](const std::string& call) {
        Arena arena;
        CompileResult result = Compiler().compile(arena, R"(
pack Item { var number: Int }
pack Pair {
    var left: Item
    var right: Item
}
pack Duo<T> {
    var x: T
    var y: T
}
func<T> one(d: Duo<T>!): T! = d.x
func<T> two(d: Duo<T>!): T! = d.y
func leftOf(pair: Pair!): Item! = pair.left
func Pair&.read(): Item& = self.left
func Pair&.other(): Item& = self.right
func choice(pair: Pair&, flag: Bool): Item& {
    if flag then return pair.left
    return pair.right
}
func put(target: Item!, source: Item&) { target.number = source.number }
func main() {
    var p = Pair(Item(1), Item(2))
    var q = Pair(Item(3), Item(4))
    var d = Duo<Item>(Item(5), Item(6))
)" + call + "\n}", false);
        std::string out;
        for (const std::string& error : result.errors) out += error + "\n";
        return out;
    };
    EXPECT_EQ("", check("put(one(d), two(d))"));
    EXPECT_IN("cannot pass", check("put(one(d), one(d))"));
    EXPECT_EQ("", check("put(leftOf(p), p.other())"));
    EXPECT_EQ("", check("put(leftOf(p), q.read())"));
    EXPECT_IN("cannot pass", check("put(leftOf(p), p.read())"));
    EXPECT_IN("cannot pass", check("put(leftOf(p), choice(p, true))"));
    EXPECT_IN("cannot pass", check("put(leftOf(p), leftOf(p))"));
}
