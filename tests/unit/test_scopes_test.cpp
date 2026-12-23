// What is written for tests alone: it is compiled with them, left out of every build, and out of the program's reach.
#include "unit.h"

#include "base/arena.h"
#include "base/text.h"
#include "driver/compiler.h"

using namespace azora;

namespace {

const char* const FIXTURES = R"az(
pack Kept {
    var x: Int = 1
}

test scope {
    fin start = 40

    pack OnlyTested<T> {
        var x: Int = seed(2)
        var held: T
    }

    impl OnlyTested<T> {
        func fresh(held: T): OnlyTested<T> = .(held: take held)
    }

    impl Kept {
        func !.bump() { self.x += start }
    }

    func seed(more: Int): Int = start + more
}

test "fixtures" {
    var kept: Kept = .()
    kept.bump()
    assert kept.x == 41 && OnlyTested::fresh("a").x == 42 panic "reachable"
}
)az";

/** The compile of [FIXTURES] followed by [program]; without its tests, as a build is, unless [tests]. */
CompileResult compiled(Arena& arena, const std::string& program, bool tests, const std::vector<LibrarySource>& libraries = {}) {
    Compiler compiler(libraries);
    compiler.tests = tests;
    return compiler.compile(arena, FIXTURES + program, false);
}

bool mentions(const CompileResult& result, const std::string& name) { return contains(result.ir->prettyPrint(), name); }

LibrarySource library(const std::string& path, const std::string& source) {
    LibrarySource out;
    out.path = path;
    out.source = source;
    return out;
}

}  // namespace

TEST(aBuildHasNothingThatIsWrittenForTests) {
    Arena arena;
    CompileResult built = compiled(arena, "func main() {}", false);
    EXPECT(built.success);
    EXPECT(built.ir->tests().empty());
    for (const char* name : {"OnlyTested", "seed", "start", "bump"}) EXPECT(!mentions(built, name));

    CompileResult tested = compiled(arena, "func main() {}", true);
    EXPECT(tested.success);
    EXPECT_EQ((size_t)1, tested.ir->tests().size());
    for (const char* name : {"OnlyTested", "seed", "start", "bump"}) EXPECT(mentions(tested, name));
}

TEST(aProgramCannotUseWhatATestScopeDeclares) {
    // Refused alike by a build, which has none of it, and by the tests' own compile.
    for (bool tests : {false, true}) {
        for (const auto& [body, name] : std::vector<std::pair<std::string, std::string>>{
                 {"var one: OnlyTested<Int> = .(held: 1)", "OnlyTested"},
                 {"fin one = OnlyTested::fresh(1)", "OnlyTested"},
                 {"fin one = seed(1)", "seed"},
                 {"fin one = start", "start"},
                 {"var kept: Kept = .()\n    kept.bump()", "Kept.bump"},
             }) {
            Arena arena;
            CompileResult refused = compiled(arena, "func main() {\n    " + body + "\n}", tests);
            EXPECT(!refused.success);
            if (refused.errors.empty()) continue;
            EXPECT(contains(refused.errors[0], "'" + name + "' is declared in a 'test scope' and can only be used from a test in this file"));
        }
    }
}

TEST(aNameOfATestScopeIsFreeForALocal) {
    Arena arena;
    for (bool tests : {false, true}) EXPECT(compiled(arena, "func main() {\n    fin seed = 3\n    fin more = seed + 1\n}", tests).success);
}

TEST(aTestScopeReachesOtherFilesOnlyWhenItSaysSo) {
    const std::string shapes = "module shapes\n\nfunc sides(): Int = 4\n\n";
    const std::string uses = "\ntest \"more\" { assert corners() == sides() panic \"corners\" }\nfunc main() {}";
    const std::string source = "import shapes\n" + std::string(FIXTURES) + uses;
    auto compile = [&](const std::string& scope, bool tests) {
        Arena arena;
        Compiler compiler({library("shapes.az", shapes + scope + " {\n    func corners(): Int = 4\n}\n")});
        compiler.tests = tests;
        return compiler.compile(arena, source, false).success;
    };
    EXPECT(compile("exposed test scope", true));
    EXPECT(!compile("test scope", true));
    // A build compiles neither the tests nor the fixture they would have missed.
    EXPECT(compile("test scope", false));
}

TEST(anErrorInsideATextSaysWhereItStands) {
    Arena arena;
    CompileResult refused = Compiler().compile(arena, "import std.io\nfunc main() {\n    println(\"a\n ${missing}\")\n}", false);
    EXPECT(!refused.success);
    EXPECT_EQ(std::string("line 4: undefined value 'missing'"), refused.errors.empty() ? std::string() : refused.errors[0]);
}
