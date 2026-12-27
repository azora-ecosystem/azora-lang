// Repeat a run with AZORA_FUZZ_SEED, or increase AZORA_FUZZ_CASES locally.
#include "unit.h"

#include "base/arena.h"
#include "base/fs.h"
#include "base/numbers.h"
#include "driver/compiler.h"
#include "frontend/lexer.h"
#include "frontend/parser.h"

#include <random>

using namespace azora;

namespace {

void parse(const std::string& source) {
    Arena arena;
    Parser(arena, Lexer(source).tokenize()).parse();
}

}  // namespace

TEST(parserAcceptsOrDiagnosesMutatedPrograms) {
    const auto seed = toIntOrNull(envVar("AZORA_FUZZ_SEED").value_or(""), 10).value_or(130);
    const int count = toIntOrNull(envVar("AZORA_FUZZ_CASES").value_or(""), 10).value_or(2000);
    EXPECT(count > 0);
    std::mt19937 next(seed);
    const std::vector<std::string> corpus = {
        "func main() { fin x = [1, 2, 3]\nif x.size > 1 then println(x[0]) }",
        "pack Box<T> { var item: T }\nfunc<T> get(x: Box<T>&): T& = x.item",
        "module demo\nimport std.io\nfunc main() { println(\"n=${2+3}\") }",
        "variant enum Choice { Some(Int)\nNone }\nfunc f(n: Int?): Int = n ?? 0",
        "inline for T in [Int, Long] { func read$T(x: T): T = x }",
        "test \"sum\" { assert 1 + 1 == 2 panic \"bad\" }",
    };
    const std::vector<std::string> fragments = {"", "(", "]", ">", "?", "\n", "/*", "*/", "=>", "!", "@", "\"", "}", "...", "λ", "then", "take "};
    for (int i = 0; i < count; ++i) {
        std::string input = corpus[next() % corpus.size()];
        const int edits = 1 + next() % 5;
        for (int j = 0; j < edits; ++j) {
            const size_t at = next() % (input.size() + 1);
            const size_t size = next() % 8;
            const size_t fragment = next() % fragments.size();
            input.replace(at, size, fragments[fragment]);
        }
        try {
            parse(input);
        } catch (const CompileFailure& e) {
            const bool syntax = e.kind == FailureKind::IllegalState || e.kind == FailureKind::IllegalArgument || e.kind == FailureKind::NumberFormat;
            if (syntax && !e.message.empty() && !contains(e.message, "unreachable:") && !contains(e.message, "Exception") &&
                !contains(e.message, "internal error")) continue;
            unit::failed(__FILE__, __LINE__, "seed " + str(seed) + " case " + str(i) + ": " + e.message + "\n" + input);
            return;
        }
    }
}

TEST(excessiveExpressionNestingHasASourceDiagnostic) {
    const std::string source = "func main() { fin x = " + std::string(20000, '(') + "1" + std::string(20000, ')') + " }";
    EXPECT_IN("nesting is too deep at line 1", unit::failureOf([&] { parse(source); }).value_or(""));
    parse("func main() {}");
}

TEST(onlyAnOwnerOnEveryContinuingPathCanBeRead) {
    // Enumerate both branches against an independent model of which paths
    // reach the join and which of the two resources remain live on each.
    struct Path { std::string body; int live; bool returns = false; };
    const std::vector<Path> paths = {
        {"look(a)", 3}, {"keep(take a)", 2}, {"keep(take b)", 1},
        {"keep(take a)\na = File(3)", 3}, {"keep(take a)\nreturn", 2, true},
        {"keep(take b)\nreturn", 1, true}, {"keep(take a)\nkeep(take b)", 0},
    };
    for (const auto& left : paths) for (const auto& right : paths) {
        if (left.returns && right.returns) continue;
        int live = (left.returns ? 3 : left.live) & (right.returns ? 3 : right.live);
        for (const std::string name : {"a", "b"}) {
            const std::string source =
                "pack File { var id: Int }\nimpl File { dtor .() { fin closed = self.id } }\n"
                "func keep(x: File) {}\nfunc look(x: File&) {}\nfunc work(cond: Bool) {\n"
                "var a = File(1)\nvar b = File(2)\nif cond {\n" + left.body + "\n} else {\n" + right.body +
                "\n}\nlook(" + name + ")\n}\nfunc main() {}";
            Arena arena;
            auto result = Compiler().compile(arena, source, false);
            const bool allowed = live & (name == "a" ? 1 : 2);
            if (allowed ? result.success : (!result.success && result.errors.size() == 1 &&
                    contains(result.errors.front(), "use of taken value '" + name + "'"))) continue;
            unit::failed(__FILE__, __LINE__, source + "\n" + unit::shown(result.errors));
            return;
        }
    }
}
