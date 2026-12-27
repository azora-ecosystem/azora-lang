// The import a fix adds, the name a diagnostic suggests, its code, and the
// positions its spans stand for.
#include "unit.h"

#include "base/arena.h"
#include "driver/compiler.h"

#include "diagnostics/diagnostics.h"
#include "diagnostics/import_edit_planner.h"
#include "diagnostics/legacy_diagnostic_adapter.h"
#include "diagnostics/source_model.h"
#include "diagnostics/suggestions.h"

#include <set>

using namespace azora;

namespace {

/** [source] with the planned import added, or none when it needs none. */
std::optional<std::string> withImport(const std::string& source, const std::string& module, const std::string& symbol) {
    std::optional<PlannedImportEdit> edit = ImportEditPlanner::plan(source, module, symbol);
    if (!edit) return std::nullopt;
    return source.substr(0, (size_t)edit->start) + edit->replacement + source.substr((size_t)edit->endExclusive);
}

const std::vector<std::string> names = {"Experimental", "Stable", "Deprecated", "Serializable"};
const std::optional<std::string> none;

std::optional<std::string> some(const char* text) { return std::string(text); }

}  // namespace

TEST(anImportGoesAfterTheModuleHeader) {
    EXPECT_EQ(some("module app.main\n\nimport std.io::println\n\nfunc main() {}"),
              withImport("module app.main\n\nfunc main() {}", "std.io", "println"));
}

TEST(aSelectionIsJoinedWithBraces) {
    EXPECT_EQ(some("import std.io::{print, println}\nfunc main() {}"),
              withImport("import std.io::print\nfunc main() {}", "std.io", "println"));
}

TEST(anImportedSymbolIsNotImportedAgain) {
    EXPECT_EQ(none, withImport("import std.io::{print, println}\n", "std.io", "println"));
}

TEST(swappedLettersFindTheName) { EXPECT_EQ(some("Experimental"), closestName("Experiemntal", names)); }

TEST(aChangeOfCaseIsCloserThanAnyOtherEdit) { EXPECT_EQ(some("Stable"), closestName("stable", names)); }

TEST(aWordTooFarFromEveryNameFindsNothing) { EXPECT_EQ(none, closestName("Frobnicate", names)); }

TEST(theNameItselfIsNotASuggestion) { EXPECT_EQ(none, closestName("Stable", {"Stable"})); }

TEST(aShortNameAllowsOneEdit) {
    EXPECT_EQ(some("abs"), closestName("abd", {"abs", "max"}));
    EXPECT_EQ(none, closestName("xyz", {"abs", "max"}));
}

TEST(theSentenceIsEmptyWithoutASuggestion) {
    EXPECT_EQ(" - did you mean '@Stable'?", didYouMean("Stabel", names, [](const std::string& name) { return "@" + name; }));
    EXPECT_EQ("", didYouMean("Frobnicate", names));
}

TEST(everyDiagnosticCodeIsRegisteredOnce) {
    std::set<std::string> codes;
    for (const DiagnosticDescriptor& descriptor : DiagnosticRegistry::descriptors()) codes.insert(descriptor.code);
    EXPECT(!codes.empty());
    EXPECT_EQ(codes.size(), DiagnosticRegistry::descriptors().size());
}

TEST(positionsRoundTripInEveryEncoding) {
    // `a😀\r\nβx\n`: eight UTF-16 units, the emoji taking two.
    StringLineIndex index("a\xF0\x9F\x98\x80\r\n\xCE\xB2x\n");
    for (PositionEncoding encoding : {PositionEncoding::UTF16, PositionEncoding::UTF8, PositionEncoding::UTF32}) {
        for (int32_t offset : {0, 1, 3, 5, 6, 8}) EXPECT_EQ(std::optional<int32_t>(offset), index.offset(index.position(offset, encoding), encoding));
    }
    auto character = [&](int32_t offset, PositionEncoding encoding) { return index.position(offset, encoding).character; };
    EXPECT_EQ(3, character(3, PositionEncoding::UTF16));
    EXPECT_EQ(5, character(3, PositionEncoding::UTF8));
    EXPECT_EQ(2, character(3, PositionEncoding::UTF32));
    EXPECT_EQ(1, index.position(5).line);
    EXPECT_EQ(0, index.position(5).character);
}

TEST(everyRegisteredDiagnosticHasAnExactMessage) {
    using namespace Diagnostics;
    std::set<std::string> exercised;
    auto check = [&](const std::string& code, const AzoraDiagnostic& diagnostic, const std::string& message) {
        EXPECT_EQ(code, diagnostic.code);
        EXPECT_EQ(message, DiagnosticRenderer::summary(diagnostic));
        exercised.insert(code);
    };
    check("AZ-LEX-0001", unexpectedCharacter("§", {}), "unexpected character '§'");
    check("AZ-PAR-0003", unexpectedToken({TokenType::PLUS, {"a name", "a number"}, ""}, {}), "unexpected PLUS; expected a name or a number");
    check("AZ-PAR-0004", missingToken(")", {}, {}), "expected ')'");
    check("AZ-SYM-0001", undefinedSymbol({"x", SymbolNamespace::VALUE, {}, {}}, {}), "undefined value 'x'");
    check("AZ-SYM-0001", undefinedSymbol({"Item", SymbolNamespace::TYPE, {}, {{"Box::Item", {}}}}, {}),
          "undefined type 'Item'; 'Item' is part of scope 'Box', use 'Box::Item' instead");
    check("AZ-TYP-0001", typeMismatch("Int", "String", {}), "expected Int, found String");
    check("AZ-SEM-0001", unusedDeclaration("x", "Variable", {}), "Variable 'x' is never used");
    check("AZ-SEM-0002", redundantVariantQualifier("Color", "Red", {}, {}),
          "the expected type is already known; write '.Red' instead of 'Color.Red'");
    check("AZ-OWN-0002", useAfterTake("file", {}, {}), "'file' is unavailable after ownership was transferred");
    auto adapted = [&](const std::string& code, const std::string& text, bool warning = false) {
        auto diagnostic = LegacyDiagnosticAdapter::convert((warning ? "warning: " : "") + text, {});
        EXPECT(diagnostic.severity == (warning ? DiagnosticSeverity::WARNING : DiagnosticSeverity::ERROR));
        check(code, diagnostic, text);
    };
    adapted("AZ-CFG-0001", "invalid configuration");
    adapted("AZ-MOD-0001", "module 'missing' is not available");
    adapted("AZ-LEX-0002", "Unterminated string at line 1");
    adapted("AZ-PAR-0001", "Expected expression at line 1");
    adapted("AZ-SYM-0002", "duplicate function 'f'");
    adapted("AZ-SYM-0003", "no member 'x' on pack Point");
    adapted("AZ-SYM-0004", "undefined error set 'Bad'");
    adapted("AZ-TYP-0002", "cannot assign Bool to Int");
    adapted("AZ-TYP-0003", "arg 1 of 'call' expects Int");
    adapted("AZ-TYP-0005", "spec 'Twin' cannot be used as a type because 'Twin.twin' returns 'Self'. Use a type parameter bounded by 'Twin'");
    check("AZ-TYP-0006", LegacyDiagnosticAdapter::convert("line 1:3: cannot dereference 'Int' as a raw pointer", {}),
          "cannot dereference 'Int' as a raw pointer");
    adapted("AZ-TYP-0004", "integer literal out of range");
    adapted("AZ-BOR-0001", "cannot borrow 'x' twice");
    adapted("AZ-OWN-0001", "cannot transfer ownership");
    adapted("AZ-SEM-0003", "'old' is deprecated since 0.1", true);
    adapted("AZ-SEM-0004", "'new' is experimental", true);
    adapted("AZ-SEM-0005", "the change to 'x' is lost", true);
    adapted("AZ-SEM-0006", "unclassified warning", true);
    adapted("AZ-SEM-0007", "'X' does not implement 'S.f'");
    adapted("AZ-SEM-0008", "cannot mutate 'x'");
    check("AZ-CMP-9000", legacyUnstructured("unhandled message", DiagnosticStage::COMPILER, DiagnosticSeverity::ERROR, {}), "unhandled message");
    check("AZ-CMP-9999", internalCompilerFailure("123", "lowering", {}), "the compiler failed internally during lowering (crash 123)");
    for (const auto& descriptor : DiagnosticRegistry::descriptors()) {
        EXPECT_EQ(descriptor.code, exercised.count(descriptor.code) ? descriptor.code : "missing diagnostic test");
    }
    EXPECT_EQ(DiagnosticRegistry::descriptors().size(), exercised.size());
}

namespace {
void refusesWith(const std::string& source, const std::string& message) {
    Arena arena;
    std::vector<std::string> errors;
    auto stopped = unit::failureOf([&] { errors = Compiler().compile(arena, source + "\nfunc main() {}\n", false).errors; });
    if (stopped) errors.push_back(*stopped);
    EXPECT_EQ(std::vector<std::string>{message}, errors);
}
}  // namespace

TEST(theSuggestedImportMakesTheSpecAvailable) {
    std::string pack = "pack Label derives Clone { var n: Int }";
    refusesWith(pack, "line 1: undefined spec or decorator 'Clone' - 'Clone' is provided by 'std.traits': add 'import std.traits::Clone'");
    Arena arena;
    EXPECT(Compiler().compile(arena, "import std.traits::Clone\n" + pack + "\nfunc main() {}\n", false).success);
}

TEST(receiverRemediesUseTheDottedDeclaration) {
    refusesWith("impl as Int for Label { }",
                "'impl as <Type> for <Type>' was removed at line 1; write 'impl Cast<To> for Source { prop &.castValue: To { … } }' (or CheckedCast for 'as?', BitCast for 'as*')");
    refusesWith("impl Into<Int> for Counter { self& -> 3 }",
                "an in-brace receiver is not a declaration at line 1; declare the receiver on the member, as in 'prop &.into: T { … }'");
    refusesWith("pack Counter { var n: Int }\nimpl Counter { prop !.amount: Int = self.n }",
                "a 'prop' only observes, so write 'prop &.amount' at line 2: declare a 'func' for one that writes through its receiver");
    refusesWith("pack Counter { var _value: Int }\nfunc Counter!.bump() { self._value = 1 }",
                "line 2: pack 'Counter' has no exposed fields, so extension 'bump' cannot take an exclusive receiver ('!.')");
}

TEST(aThreeWayComparisonNeedsOnePair) {
    refusesWith("func f(): Int = 1 <=> 2 <=> 3", "'<=>' does not chain at line 1; compare one pair at a time, as in 'a <=> b'");
}

TEST(sourceUnderlinesCountCharactersAndExpandTabs) {
    CompileResult result;
    result.errors = {"line 1: unknown value"};
    SourceUnit source = Compiler::memoryUnit("\tβ = x\r\nnext");
    result.diagnostics = {Diagnostics::undefinedSymbol({"x"}, {SourceSpan::of(source.id, 5, 6)})};
    EXPECT_EQ("file.az:1:6: error: [AZ-SYM-0001] unknown value\n1 |     β = x\n  |         ^", result.messages("file.az", source.text).front());
}

TEST(anInsertionGetsACaretAndAnUnlocatedErrorStaysPlain) {
    CompileResult result;
    result.errors = {"line 1: expected ')'", "unavailable toolchain"};
    auto messages = result.messages("file.az", "f(1\n");
    EXPECT_EQ("file.az:1:4: error: [AZ-PAR-0004] expected ')'\n1 | f(1\n  |    ^", messages.at(0));
    EXPECT_EQ("unavailable toolchain", messages.at(1));
}

TEST(aMultilineSpanEndingAtTheNextLineStartDoesNotUnderlineThatLine) {
    CompileResult result;
    result.errors = {"line 1: bad token"};
    auto unit = Compiler::memoryUnit("ab\r\ncd\nef");
    result.diagnostics = {Diagnostics::unexpectedCharacter("b", {SourceSpan::of(unit.id, 1, 7)})};
    EXPECT_EQ("file.az:1:2: error: [AZ-LEX-0001] bad token\n1 | ab\n  |  ^\n2 | cd\n  | ^~", result.messages("file.az", unit.text).front());
}

TEST(staticAndSelfReturningMembersPreventSpecViews) {
    refusesWith("spec Twin { func &.twin(): Self }\nfunc f(t: Twin&) {}",
                "line 2: spec 'Twin' cannot be used as a type because 'Twin.twin' returns 'Self'. Use a type parameter bounded by 'Twin'");
    refusesWith("spec Build { func make(): Int }\nfunc f(t: Build&) {}",
                "line 2: spec 'Build' cannot be used as a type because 'Build.make' is static. Use a type parameter bounded by 'Build'");
    refusesWith("spec Base { prop &.next: Self? }\nspec Child : Base {}\npack Store { var xs: Array<Child> }",
                "line 3: spec 'Child' cannot be used as a type because 'Base.next' returns 'Self?'. Use a type parameter bounded by 'Child'");
    refusesWith("spec Base { prop count: Int }\nfunc f(t: Base&) {}",
                "line 2: spec 'Base' cannot be used as a type because 'Base.count' is static. Use a type parameter bounded by 'Base'");
}

TEST(aSpecThatCannotBeAViewCanStillBeABound) {
    Arena arena;
    EXPECT(Compiler().compile(arena, R"AZ(
spec Twin { func &.twin(): Self }
spec Child : Twin {}
pack Box { var n: Int }
impl Twin for Box { func &.twin(): Self = Box(self.n) }
func<T> accept(t: T&) where T: Twin {}
func main() { accept(Box(3)) }
)AZ", false).success);
}
