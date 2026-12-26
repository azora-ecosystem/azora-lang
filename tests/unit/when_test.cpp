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
                         "    func &.filter(keep: (Int) -> Bool): Rows = Rows(if keep(self.size) then 1 else 0)\n}\n"
                         "pack File {\n    var id: Int\n}\nimpl File {\n    dtor .() { fin closed = self.id }\n}\n";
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
    // `= when …` is `return when …`.
    EXPECT_EQ("", refusalOf("return n\n}\nfunc body(a: Int): Int = when a {\n1 then 2\n3 {\n    fin twice = a * 2\n    twice + 1\n}\nelse {\n    if a > 9 then return 9\n    0\n}\n}\n"
                            "func rest(a: Int): Int {\nvar n = a"));
}

TEST(aWhenUsedAsAValueRunsTheStatementsOfItsBranch) {
    for (const std::string& block : {"fin twice = a\ntwice", "n = 2\na", "return 4", "if b then return 1\na"}) {
        std::string branches = "when a {\n1 {\n" + block + "\n}\nelse 3\n}";
        for (const std::string& place : {"n = ", "n += ", "fin x = ", "var x: Int = ", "n = 1 + ", "n = pick(1, b, mode, xs) + "}) {
            EXPECT_EQ("", refusalOf(place + branches));
        }
    }
    EXPECT_IN("a `when` branch block must end in a value at line 9", refusalOf("n = when a {\n1 {\nfin twice = a\n}\nelse 3\n}"));
    EXPECT_IN("no branch of the 'when' at line 7 gives a value: each of them leaves", refusalOf("n = when a {\n1 { return 2 }\nelse return 3\n}"));
}

TEST(aWhenUsedAsAValueNamesThePartsOfACase) {
    const std::string shapes = "return n\n}\nvariant enum Shape {\n    Circle(Int)\n    Rect(Int, Int)\n    Empty\n}\nfunc area(shape: Shape): Int {\nvar n = 0\n";
    EXPECT_EQ("", refusalOf(shapes + "n = when shape {\n.Circle(r) then r * r\n.Rect(w, h) {\n    fin all = w * h\n    all\n}\n.Empty then 0\n}"));
    EXPECT_IN("non-exhaustive when: missing variants Empty", refusalOf(shapes + "n = when shape {\n.Circle(r) then r * r\n.Rect(w, h) then w\n}"));
}

TEST(aWhenThatRunsStatementsGivesAValueWhateverItIsAskedAbout) {
    const std::string block = " {\n    n += 1\n    2\n}\n";
    EXPECT_IN("a 'when' used as a value needs an 'else': its branches do not cover every Int", refusalOf("fin x = when a {\n1" + block + "2 then 3\n}"));
    EXPECT_IN("non-exhaustive when: missing variants On", refusalOf("fin x = when mode {\n.Off" + block + "}"));
    EXPECT_EQ("", refusalOf("fin x = when b {\ntrue" + block + "false then 3\n}"));
    EXPECT_EQ("", refusalOf("fin x = when mode {\n.Off" + block + ".On then 3\n}"));
}

TEST(theBranchesOfAWhenThatRunsStatementsMeetAtOneType) {
    auto given = [](const std::string& one, const std::string& other) { return refusalOf("fin x = when a {\n1 {\n    n = 2\n    " + one + "\n}\nelse " + other + "\n}"); };
    for (const auto& [one, other] : std::vector<std::pair<std::string, std::string>>{
             {"2", "0.5"}, {"0.5", "2"}, {"null", "2"}, {"2", "null"}, {"Long(1)", "2"}, {"[a]", "[1, 2]"}, {"[1, 2]", "[]"}, {"Mode.Off", ".On"}}) {
        EXPECT_EQ("", given(one, other));
    }
    // A number written plainly is read at the type its place asks for.
    const std::string taking = "return n\n}\nfunc long(x: Long) {}\nfunc byte(x: UByte) {}\nfunc other(a: Int): Int {\nvar n = 0\n";
    EXPECT_EQ("", refusalOf(taking + "long(when a {\n1 {\n    n = 2\n    2\n}\nelse 3\n})"));
    EXPECT_IN("integer literal 300 does not fit UByte", refusalOf(taking + "byte(when a {\n1 {\n    n = 2\n    300\n}\nelse 3\n})"));
    EXPECT_IN("expected Long, got Int", refusalOf(taking + "long(when a {\n1 {\n    n = 2\n    n\n}\nelse 3\n})"));
    EXPECT_IN("one branch of the 'when' gives Int and this one String", given("2", "\"two\""));
    EXPECT_IN("nothing here says what type this value of the 'when' has", given("(.Off)", "Mode.On"));
    EXPECT_EQ("", refusalOf("fin x: Mode = when a {\n1 {\n    n = 2\n    (.Off)\n}\nelse .On\n}"));
    EXPECT_IN("this branch of the 'when' gives String, and its value is Int", refusalOf("n = 1 + 1\nfin x: Int = when a {\n1 {\n    n = 2\n    \"one\"\n}\nelse 2\n}"));
}

TEST(aTestedOptionalIsWhatItHoldsInABranchThatRunsStatements) {
    EXPECT_EQ("", refusalOf("fin o: Int? = a\nn = when {\no != null {\n    n = 2\n    o + 1\n}\nelse 3\n}"));
    EXPECT_EQ("", refusalOf("fin o: Int? = a\nn = when {\no == null {\n    n = 2\n    1\n}\nelse o + 1\n}"));
}

TEST(aBranchThatRunsStatementsLendsOnlyWhatIsThereAfterIt) {
    auto given = [](const std::string& one, const std::string& other) {
        return refusalOf("var p = Rows(1)\nvar q = Rows(2)\nfin x = when a {\n1 {\n    let own = Rows(3)\n    " + one + "\n}\nelse " + other + "\n}\nn = x.size");
    };
    EXPECT_EQ("", given("p.&", "q.&"));
    EXPECT_EQ("", given("own", "Rows(4)"));
    EXPECT_IN("'own' ends with this branch of the 'when', so its value cannot borrow it", given("own.&", "q.&"));
    EXPECT_IN("cannot give 'f' as the value of the 'when' - 'File' is not Copy; transfer ownership with 'take f'",
              refusalOf("fin f = File(1)\nfin x = when a {\n1 {\n    n = 2\n    f\n}\nelse File(2)\n}"));
    EXPECT_IN("write '.clone()' where it lends", given("Rows(4)", "q.&"));
    EXPECT_IN("write '.clone()' where that one lends", given("p.&", "Rows(4)"));
    EXPECT_IN("cannot lend with '.!'", given("p.!", "q.!"));
    // What was lent may be any of them.
    for (const std::string& changed : {"p", "q"}) {
        EXPECT_IN("'x' borrows something that may be gone",
                  refusalOf("var p = Rows(1)\nvar q = Rows(2)\nfin x = when a {\n1 {\n    n = 2\n    p.&\n}\nelse q.&\n}\n" + changed + " = Rows(3)\nn = x.size"));
    }
}

TEST(aWhenThatRunsStatementsStandsWhereAStatementCan) {
    const std::string value = "when 1 {\n1 {\n    fin two = 2\n    two\n}\nelse 3\n}";
    const std::string refusal = "a 'when' whose branches hold statements or name the parts of a case cannot stand in ";
    EXPECT_IN(refusal + "the condition of a 'while'", refusalOf("while " + value + " == a { n += 1 }"));
    EXPECT_IN(refusal + "what follows a '?" "?'", refusalOf("fin o: Int? = a\nn = o ?" "? " + value));
    EXPECT_IN(refusal + "a parameter's default", refusalOf("return n\n}\nfunc other(k: Int = " + value + ") {\nvar n = 0"));
    EXPECT_IN(refusal + "a field's default", refusalOf("return n\n}\npack Held { var k: Int = " + value + " }\nfunc other() {\nvar n = 0"));
    EXPECT_IN(refusal + "a declaration outside a function", refusalOf("return n\n}\nfin outside = " + value + "\nfunc other() {\nvar n = 0"));
    // Read where the value of one is, a `for` says so too.
    EXPECT_IN("a 'for' used as a value cannot stand in a declaration outside a function",
              refusalOf("return n\n}\nfin outside = for i: Int in 0..<3 { if i == 1 { break i } } else 0\nfunc other() {\nvar n = 0"));
}

TEST(aGuardWhenKnowsWhatItsConditionsProved) {
    const std::string start = "let left: Int? = a\nlet right: Int? = null\n";
    // As a statement, as what a function returns, and as a value.
    EXPECT_EQ("", refusalOf(start + "when {\nleft != null { n = left + 1 }\nelse { n = 2 }\n}"));
    EXPECT_EQ("", refusalOf(start + "when true {\nleft != null then n = left + 1\n}"));
    EXPECT_EQ("", refusalOf(start + "return when {\nleft == null then 0\nright == null then left\nelse left + right\n}"));
    EXPECT_EQ("", refusalOf(start + "return when {\nleft != null {\n    fin more = left + 1\n    more\n}\nelse 0\n}"));
    // What a branch that leaves has ruled out stays so after it.
    EXPECT_EQ("", refusalOf(start + "when {\nleft == null then return 0\n}\nn = left + 1"));
    // One of two conditions proves neither.
    EXPECT_IN("without unwrapping the optional", refusalOf(start + "when {\nleft != null, right != null { n = left + 1 }\n}"));
}

TEST(aWhenUsedAsAValueCoversWhateverItIsAskedAbout) {
    for (const std::string& source : {"n = when mode {\n.On then 1\n}", "fin x = when mode {\nMode.On then 1\n}", "fin x = [when mode {\n.Off, .Off then 1\n}]"}) {
        EXPECT_IN("line 7: non-exhaustive when: missing variants O", refusalOf(source));
    }
    EXPECT_EQ("", refusalOf("n = when mode {\n.On then 1\n.Off then 2\n}"));
    EXPECT_EQ("", refusalOf("n = when mode {\n.On, .Off then 2\n}"));
    EXPECT_EQ("", refusalOf("n = when b {\ntrue then 1\nfalse then 2\n}"));
    EXPECT_IN("a 'when' used as a value needs an 'else': its branches do not cover every Bool", refusalOf("n = when b {\ntrue then 1\ntrue then 2\n}"));
    EXPECT_IN("a 'when' used as a value needs an 'else': its branches do not cover every Int", refusalOf("n = when a {\n1 then 1\n2 then 2\n}"));
    // So is what a function returns.
    for (const std::string& body : {"return when a {\n1 then 1\n2 then 2\n}", "return n\n}\nfunc other(a: Int): Int = when a {\n1 then 1\n2 { 2 }\n}\nfunc last(n: Int): Int {"}) {
        EXPECT_IN("its branches do not cover every Int", refusalOf(body));
    }
    EXPECT_IN("missing variants Off", refusalOf("return when mode {\n.On then 1\n}"));
    EXPECT_IN("requires an 'else' branch", refusalOf("return when {\na > 1 then 1\n}"));
    EXPECT_EQ("", refusalOf("return when mode {\n.On then 1\n.Off { return 2 }\n}"));
    EXPECT_IN("cannot compare Int and String", refusalOf("return when a {\n\"a\" then 1\nelse 2\n}"));
    // An optional is one of its cases, or none.
    const std::string maybe = "let some: Mode? = mode\n";
    EXPECT_EQ("", refusalOf(maybe + "n = when some {\nnull then 0\n.On then 1\n.Off then 2\n}"));
    EXPECT_IN("missing variants null", refusalOf(maybe + "n = when some {\n.On then 1\n.Off then 2\n}"));
    EXPECT_IN("missing variants Off", refusalOf(maybe + "n = when some {\nnull then 0\n.On then 1\n}"));
    // A caught error is one of the cases its branches name.
    const std::string caught = "return n\n}\nvariant error Fault {\n    Missing\n    Over(Int)\n}\nfunc fails(): Int ?! Fault = .Missing\nfunc other(): Int {\nvar n = 0\ntry { n = fails() } catch {\ne -> return when e {\n";
    EXPECT_EQ("", refusalOf(caught + "Fault.Missing then 1\nFault.Over(k) then k\n}\n}"));
    EXPECT_IN("missing variants Over", refusalOf(caught + "Fault.Missing then 1\n}\n}"));
    // Branches that run statements are asked for the same.
    EXPECT_IN("missing variants null", refusalOf(maybe + "n = when some {\n.On {\n    n = 3\n    1\n}\n.Off then 2\n}"));
    EXPECT_EQ("", refusalOf(maybe + "n = when some {\n.On {\n    n = 3\n    1\n}\n.Off then 2\nnull then 0\n}"));
    // What is known while compiling is asked for the same, and so is a test of what a value is.
    EXPECT_IN("missing variants Off", refusalOf("return n\n}\nfunc size(): Mode = .Off\nfunc other(): Int {\nvar n = 0\nn = when size() {\n.On then 1\n}"));
    EXPECT_IN("its branches do not cover every Int", refusalOf("n = when 9 {\n1 then 1\n2 then 2\n}"));
    EXPECT_IN("its branches do not cover every Int", refusalOf("return n\n}\ninline fin k: Int = 9\nfunc other(): Int {\nvar n = 0\nn = when k {\n1 then 1\n2 then 2\n}"));
    EXPECT_EQ("", refusalOf("return n\n}\ninline fin k: Bool = false\nfunc other(): Int {\nvar n = 0\nn = when k {\ntrue then 1\nfalse then 2\n}"));
    // The last branch is what the others leave, and matches what can be matched all the same.
    EXPECT_IN("Onn", refusalOf("n = when mode {\n.Off then 1\n.On then 2\n.Onn then 3\n}"));
    EXPECT_IN("Onn", refusalOf("n = when mode {\n.Off then 1\n.On then 2\nMode.Onn then 3\n}"));
    EXPECT_IN("cannot compare Bool and Int", refusalOf("n = when b {\ntrue then 1\nfalse then 2\n3 then 3\n}"));
    EXPECT_EQ("", refusalOf("n = when mode {\n.Off then 1\n.On then 2\nmode then 3\n}"));
    // An `if` a person wrote says what holds otherwise.
    EXPECT_EQ("", refusalOf("n = if mode == .On then 1 else 2"));
}

TEST(whatAWhenAsksACallForIsAskedOnce) {
    // It is asked before the statement, so it is refused where there is none; asked once anyway, it stays where it is.
    const std::string rows = "return n\n}\nfunc size(xs: Rows&): Int = xs.size\nfunc other(xs: Rows&): Int {\nvar n = 0\n";
    EXPECT_EQ("", refusalOf(rows + "n = when size(xs) {\n1 then 1\n2 then 2\nelse 3\n}"));
    EXPECT_EQ("", refusalOf(rows + "while when size(xs) {\n1 then true\nelse false\n} { n += 1 }"));
    EXPECT_IN("a 'when' that asks about what a call gives cannot stand in the condition of a 'while'",
              refusalOf(rows + "while when size(xs) {\n1 then true\n2 then true\nelse false\n} { n += 1 }"));
}

TEST(aWhenComparesOnlyWhatCompares) {
    const std::string rows = "return n\n}\nfunc name(): String = \"a\"\nfunc two(): Array<Int> = [1, 2]\nfunc other(): Int {\nvar n = 0\n";
    for (const std::string& subject : {"name()", "\"a\""}) {
        EXPECT_IN("cannot compare String and Int", refusalOf(rows + "when " + subject + " {\n1 { n = 1 }\nelse { n = 0 }\n}"));
        EXPECT_IN("cannot compare String and Int", refusalOf(rows + "n = when " + subject + " {\n1 then 1\n2 then 2\nelse 3\n}"));
        EXPECT_IN("cannot compare String and Int", refusalOf(rows + "n = when " + subject + " {\n1 {\n    n = 4\n    1\n}\nelse 3\n}"));
    }
    EXPECT_IN("cannot compare Array<Int> and Array<Int, 2>", refusalOf(rows + "when two() {\n[1, 2] { n = 1 }\nelse { n = 0 }\n}"));
    EXPECT_IN("cannot compare Array<Int> and Array<Int, 2>", refusalOf(rows + "n = when two() {\n[1, 2] then 1\n[2, 2] then 2\nelse 3\n}"));
}

TEST(anIfBlockGivesItsLastExpression) {
    EXPECT_EQ("", refusalOf("fin x = if b {\nfin t = a + 1\nt\n} else {\nreturn a\n}\nn = x"));
    EXPECT_IN("branch block must end in a value", refusalOf("n = if b {\nfin t = a\n} else 2"));
}
