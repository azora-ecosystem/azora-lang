// How the branches of a `when` are written: `condition then value` or `condition { statements }`, and `else value` or
// `else { statements }`. What they do is checked by the program tests/runs/when-branches.
#include "unit.h"

#include "base/arena.h"
#include "driver/compiler.h"
#include "frontend/lexer.h"
#include "frontend/parser.h"

using namespace azora;

namespace {

/** What compiling [body] as a function over `a: Int`, `b: Bool`, `mode: Mode` and `xs: Rows` refuses, or nothing. */
std::string refusalOf(const std::string& body) {
    Arena own;
    std::string source = "enum Mode {\n    Off\n    On\n}\nfunc pick(a: Int, b: Bool, mode: Mode, xs: Rows&): Int {\n    var n = 0\n" + body +
                         "\n    return n\n}\nfunc main() {}\npack Rows {\n    var size: Int\n}\nimpl Rows {\n"
                         "    func &.any(keep: (Int) -> Bool): Bool = keep(self.size)\n"
                         "    func &.filter(keep: (Int) -> Bool): Rows = Rows(if keep(self.size) then 1 else 0)\n}\n";
    CompileResult result = Compiler().compile(own, source, false);
    std::string out;
    for (const std::string& error : result.errors) out += error + "\n";
    return out;
}

/** Each way a `when` is written, around [branches]. */
std::vector<std::string> everyWhen(const std::string& branches) {
    return {"when a {\n" + branches + "\n}", "return when a {\n" + branches + "\n}", "n = when a {\n" + branches + "\n}"};
}

}  // namespace

TEST(aWhenBranchIsAValueAfterThenOrABlock) {
    for (const std::string& source : everyWhen("1 then a\n2 { a + 1 }\n3, 4 then 5\n5, else { 6 }")) EXPECT_EQ("", refusalOf(source));
    EXPECT_EQ("", refusalOf("return when mode {\n.Off then a\n.On { a }\n}"));
    EXPECT_EQ("", refusalOf("return when {\na > 1 then\n    a\nelse\n    2\n}"));
}

TEST(aWhenBranchHasNoArrow) {
    for (const std::string& source : everyWhen("1 -> 2\nelse 3")) {
        EXPECT_IN("a 'when' branch is written 'condition then value' or 'condition { … }', without '->' at line 8", refusalOf(source));
    }
    for (const std::string& source : everyWhen("1 then 2\n2 -> { 3 }\nelse 3")) EXPECT_IN("without '->' at line 9", refusalOf(source));
    for (const std::string& source : everyWhen("1 then 2\nelse -> 3")) {
        EXPECT_IN("the last branch of a 'when' is written 'else value' or 'else { … }', without '->' at line 9", refusalOf(source));
    }
    // Reported where it is, not as a member of the value before it.
    EXPECT_IN("without '->' at line 9", refusalOf("return when mode {\n.Off then a\n.On -> 3\n}"));
}

TEST(thenTakesNoBlockAndElseTakesNoThen) {
    for (const std::string& source : everyWhen("1 then { 2 }\nelse 3")) {
        EXPECT_IN("a 'when' branch with a block is written 'condition { … }', without 'then' at line 8", refusalOf(source));
    }
    for (const std::string& source : everyWhen("1 then 2\nelse then 3")) {
        EXPECT_IN("the last branch of a 'when' is written 'else value' or 'else { … }', without 'then' at line 9", refusalOf(source));
    }
    for (const std::string& source : everyWhen("1\nelse 3")) EXPECT_IN("Expected 'then' or '{' after a 'when' condition", refusalOf(source));
}

TEST(aBraceAfterAWhenConditionOpensItsBlock) {
    EXPECT_IN("put a condition that ends in a lambda in parentheses, at line 8", refusalOf("when {\nxs.any { it > 1 } then n = 1\nelse n = 2\n}"));
    EXPECT_EQ("", refusalOf("when {\n(xs.any { it > 1 }) then n = 1\nelse n = 2\n}"));
    EXPECT_EQ("", refusalOf("when {\nxs.any({ it > 1 }) { n = 1 }\nelse n = 2\n}"));
}

TEST(anElseThatOpensALineBelongsToTheWhen) {
    // `if b` has no `else`, so nothing says what 1 is where `b` is false.
    for (const std::string& source : everyWhen("1 then if b then 1\nelse 3")) {
        if (!startsWith(source, "when")) EXPECT_IN("an 'else' that opens a line in a 'when' belongs to the 'when'", refusalOf(source));
    }
    EXPECT_IN("an 'else' that opens a line in a 'when' belongs to the 'when'", refusalOf("when a {\n1 then if b then n = 1\nelse n = 2\nelse n = 3\n}"));
    EXPECT_EQ("", refusalOf("return when a {\n1 then if b then 1 else 2\nelse 3\n}"));
    EXPECT_EQ("", refusalOf("return when a {\n1 then (if b then 1\n    else 2)\nelse 3\n}"));
    EXPECT_EQ("", refusalOf("when a {\n1 {\n    if b then n = 1\n    else n = 2\n}\nelse n = 3\n}"));
    // The last branch has no other `else` to be taken for.
    EXPECT_EQ("", refusalOf("return when a {\n1 then 1\nelse if b then 2\nelse 3\n}"));
}

TEST(aChainGoesOnInsideABranch) {
    EXPECT_EQ("", refusalOf("n = when mode {\n.Off then xs\n    .filter { it > 1 }\n    .size\n.On { 2 }\n}"));
    EXPECT_EQ("", refusalOf("when mode {\n.Off then if xs\n    .any({ it > 1 }) then n = 1\n.On then n = 2\n}"));
}

TEST(aBodyThatIsAWhenHasStatementsInItsBlocks) {
    // `= when …` is `return when …`; elsewhere a block of a `when` that is a value holds the one value.
    EXPECT_EQ("", refusalOf("return n\n}\nfunc body(a: Int): Int = when a {\n1 then 2\n3 {\n    fin twice = a * 2\n    twice + 1\n}\nelse {\n    if a > 9 then return 9\n    0\n}\n}\n"
                            "func rest(a: Int): Int {\nvar n = a"));
    for (const std::string& block : {"fin twice = a\ntwice", "n = 2\na"}) {
        EXPECT_IN("a block of a 'when' used as a value holds one value, and not statements, at line 9",
                  refusalOf("n = when a {\n1 {\n" + block + "\n}\nelse 3\n}"));
    }
}
