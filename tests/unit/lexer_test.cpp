// Tokens that no program shows on their own: escapes, characters, operators
// read whole, columns, and which words are keywords.
#include "unit.h"

#include "base/arena.h"
#include "frontend/lexer.h"
#include "frontend/parser.h"
#include "ir/ir_type.h"
#include "semantic/symbol_collector.h"
#include "semantic/symbol_table.h"

using namespace azora;

namespace {

std::vector<Token> tokens(const std::string& source) { return Lexer(source).tokenize(); }

/** The names of the tokens of [source], without the line ends. */
std::vector<std::string> types(const std::string& source) {
    std::vector<std::string> out;
    for (const Token& token : tokens(source)) {
        if (token.type != TokenType::NEWLINE && token.type != TokenType::EOF_) out.push_back(tokenTypeName(token.type));
    }
    return out;
}

std::string textOf(const std::string& source) { return literalString(tokens(source).at(0)); }
int32_t characterOf(const std::string& source) { return std::get<int32_t>(tokens(source).at(0).literal); }
std::string refusal(const std::string& source) { return unit::failureOf([&] { tokens(source); }).value_or(""); }

using Types = std::vector<std::string>;

}  // namespace

TEST(controlEscapesAreLossless) {
    EXPECT_EQ(std::string("\b\f\n\r\t\0", 6), textOf(R"("\b\f\n\r\t\0")"));
    EXPECT_EQ("\"/\\", textOf(R"("\"\/\\")"));
    std::vector<int32_t> characters;
    for (const char* source : {R"('\b')", R"('\f')", R"('\n')", R"('\r')", R"('\t')", R"('\0')"}) characters.push_back(characterOf(source));
    EXPECT_EQ((std::vector<int32_t>{8, 12, 10, 13, 9, 0}), characters);
}

TEST(aCharacterIsOneCodePoint) {
    EXPECT_EQ(0x1F600, characterOf("'\xF0\x9F\x98\x80'"));
    EXPECT_EQ(0xE9, characterOf("'\\u00E9'"));
    // A surrogate is half of a UTF-16 pair, not a code point a `Char` can hold.
    EXPECT_IN("not a Unicode scalar value", refusal("'\\uD800'"));
}

TEST(anUnknownEscapeIsRejected) { EXPECT_IN("Unknown escape sequence", refusal("\"\\x\"")); }

TEST(operatorsAreReadWhole) {
    EXPECT_EQ((Types{"ARROW", "FAT_ARROW"}), types("-> =>"));
    EXPECT_EQ((Types{"EXCHANGE", "SPACESHIP", "LESS_EQUAL"}), types("<> <=> <="));
    EXPECT_EQ((Types{"IDENTIFIER", "GREATER_DOT_DOT", "IDENTIFIER", "IDENTIFIER", "GREATER", "IDENTIFIER", "IDENTIFIER", "GREATER_EQUAL",
                     "IDENTIFIER", "IDENTIFIER", "LESS", "IDENTIFIER", "LESS", "IDENTIFIER", "SHIFT_RIGHT"}),
              types("a>..b a>b a>=b A<B<C>>"));
    EXPECT_EQ(">..", tokens("a>..b").at(1).lexeme);
    EXPECT_EQ((Types{"SHIFT_RIGHT_UNSIGNED", "SHIFT_RIGHT_UNSIGNED_EQUAL", "SHIFT_RIGHT", "GREATER", "SHIFT_RIGHT_EQUAL"}),
              types(">>> >>>= >> > >>="));
}

TEST(aWideOperatorMovesTheColumnsAfterIt) {
    std::vector<int32_t> columns;
    for (const Token& token : tokens("a == b -> c && d")) columns.push_back(token.column);
    columns.pop_back();
    EXPECT_EQ((std::vector<int32_t>{1, 3, 6, 8, 11, 13, 16}), columns);
}

TEST(everyGrammarKeywordHasATokenOfItsOwn) {
    EXPECT_EQ((Types{"MODULE", "UNION", "ASYNC", "WHERE", "ESCAPING", "DERIVES", "INCLUDES", "BINDS", "REQUIRES", "ASSOC", "LEND", "SEAL"}),
              types("module union async where escaping derives includes binds requires assoc lend seal"));
    EXPECT_EQ((Types{"IDENTIFIER", "IDENTIFIER"}), types("replace reverse"));
}

TEST(aDoubleCloserEndsTheInnerTypeAndTheOuterOne) {
    // `Bool` is Pair's second argument, not an extra one of the inner Box.
    Arena arena;
    Program program = Parser(arena, tokens("pack Box<T> { var value: T }\n"
                                           "pack Pair<A, B> { var first: A\n    var second: B }\n"
                                           "pack Holder { var value: Pair<Box<Box<Int>>, Bool> }"))
                          .parse();
    SymbolTable symbols;
    EXPECT_EQ(std::vector<std::string>{}, SymbolCollector::collect(arena, program, symbols));
    EXPECT_EQ("Pair<Box<Box<Int>>, Bool>", shown(symbols.lookupStruct("Holder")->field("value")->type));
}
