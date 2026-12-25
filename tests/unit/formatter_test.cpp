#include "unit.h"

#include "driver/source_tools.h"

using namespace azora;

TEST(formatterNormalizesIndentationOperatorsAndArguments) {
    std::string source = "func  f (x:Int,y: Int):Int{\n\tfin z=x+y*2   \nreturn call(:x,:y,z: z)\n}";
    auto output = source::format(source);
    EXPECT_EQ("func f(x: Int, y: Int): Int {\n    fin z = x + y * 2\n    return call(:x, :y, z: z)\n}\n", output);
    EXPECT_EQ(output, source::format(output));
}

TEST(formatterLeavesRawStringsEscapesAndNestedCommentsIntact) {
    const std::string literal = R"az("""a  {
    b} // c
""")az";
    const std::string line = R"az("text \"x\" ${name}  // {}")az";
    auto formatted = source::format("/* outer /* } */ inner */\nfin  text=" + literal + "\nfin x=" + line + "\n");
    EXPECT_EQ("/* outer /* } */ inner */\nfin text = " + literal + "\nfin x = " + line + "\n", formatted);
    EXPECT_EQ(formatted, source::format(formatted));
}

TEST(formatterPreservesContinuationAndShorthandAdjacency) {
    const std::string input = "func f(){\nfin x=1+\n2\ncall(\nx\n:y\n-2\n)\n}";
    EXPECT_EQ("func f() {\n    fin x = 1 +\n        2\n    call(\n        x\n        :y\n        -2\n    )\n}\n", source::format(input));
}

TEST(formatterKeepsAzoraPunctuationAndCrLf) {
    std::string original = "import std::{List, Int}\r\n// țară\r\ninline prop to${T.typeName}: T = into<T>\r\n"
                           "oper== Box<T>&.(rhs: Box<T>&): Bool {}\r\nunsafe fin ptr: T*\r\n";
    EXPECT_EQ(original, source::format(original));
}

TEST(formatterRejectsUnbalancedInput) {
    for (auto input : {"func f(]", "func f() {", "/* /* */", "fin x = \"unterminated"}) {
        EXPECT(unit::failureOf([&]() { source::format(input); }));
    }
}

TEST(chainsAndNestedCallsIndentByLine) {
    std::string original = "func f() {\n    fin x = Modifier()\n        .size(1)\n        .finish()\n"
                           "    f(g(when {\n        else 0\n    }))\n}\n";
    EXPECT_EQ(original, source::format(original));
}

TEST(whenArmsAndLeadingNamespaceReferencesKeepTheirSpacing) {
    std::string original = "func f() {\n    if fail then return ::zero\n    when mode {\n"
                           "        .Scale then .Multiply(2.0)\n        .Clamp then .Range(0.0, 1.0)\n        .Off, .Low { f() }\n"
                           "        .Rect(w, h) {\n            g()\n        }\n        .Both(w) then g()\n            .size { it }\n"
                           "        .Last then g()\n        .Any, else ::zero\n    }\n}\n";
    EXPECT_EQ(original, source::format(original));
}

TEST(widthSplitsOnlySafeListsAndIsStable) {
    std::string input = "func f(){\ncall(123456,234567,345678)\n}";
    auto formatted = source::format(input, 24);
    EXPECT_EQ("func f() {\n    call(\n        123456,\n        234567,\n        345678\n    )\n}\n", formatted);
    EXPECT_EQ(formatted, source::format(formatted, 24));
    EXPECT_EQ(source::format(input, 100), source::format(input));
    std::string tricky = "fin x = call(Map<A, B>(), 3) // note\r\nfin y = \"many, many, commas\"\r\n";
    EXPECT_EQ(tricky, source::format(tricky, 20));
}

TEST(widthWrapsNestedListsAndRetainsLineEndings) {
    std::string input = "fin x = outer(inner(111111, 222222, 333333), 4)\r\n";
    auto formatted = source::format(input, 22);
    EXPECT_IN("inner(\r\n        111111,", formatted);
    EXPECT_EQ(formatted, source::format(formatted, 22));
}

TEST(comparisonsKeepNestedGenericAnglesTight) {
    auto output = source::format("func f(x:Int){\nif x<10&&x>0{use(List<Box<Int>>())}\n}\n");
    EXPECT_EQ("func f(x: Int) {\n    if x < 10 && x > 0 { use(List<Box<Int>>()) }\n}\n", output);
}
