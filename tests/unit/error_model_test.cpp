// `T ?! E` is the one way a function says that it can fail, so its signature says all it may fail with: an error set it
// names exists, a failure it passes on with `try` is declared, and a member fails only as its spec says it may. What a
// failure does when the program runs is checked by tests/runs/fallible-conversions.
#include "unit.h"

#include "base/arena.h"
#include "driver/compiler.h"

using namespace azora;

namespace {

/** What compiling [declarations] beside two error sets, two specs and a pack `P` refuses, or nothing. */
std::string refusalOf(const std::string& declarations) {
    Arena own;
    std::string source = "error A { X }\nerror B { Low }\npack P { var n: Int }\nspec Reads { func &.read(): Int ?! A }\n"
                         "spec Total { func &.read(): Int }\nspec TurnsTo<T, E> { prop &.turned: T ?! E }\n"
                         "func low(): Int ?! B { return .Low }\nfunc either(): Int ?! [A, B] { return A.X }\n" +
                         declarations + "\nfunc main() {}\n";
    CompileResult result = Compiler().compile(own, source, false);
    std::string out;
    for (const std::string& error : result.errors) out += error + "\n";
    return out;
}

}  // namespace

TEST(whatFollowsTheFailureMarkIsAnErrorSet) {
    EXPECT_EQ("line 9: 'String' is no error set: a function fails with one ('error Name { … }')\n", refusalOf("func f(): Int ?! String { return 4 }"));
    EXPECT_EQ("line 9: 'Nope' is no error set: a function fails with one ('error Name { … }')\n", refusalOf("func f(): Int ?! [A, Nope] { return 4 }"));
    EXPECT_EQ("line 9: 'Nope' is no error set: a function fails with one ('error Name { … }')\n", refusalOf("spec S { func &.f(): Int ?! Nope }"));
    EXPECT_EQ("line 9: 'P' is no error set: a function fails with one ('error Name { … }')\n", refusalOf("impl P { prop &.f: Int ?! P = 4 }"));
    // A type parameter stands for one.
    EXPECT_EQ("", refusalOf("func<S, E> turn(s: S&): Int ?! E where S: TurnsTo<Int, E> = try s.turned"));
    EXPECT_IN("line 10: 'String' is no error set", refusalOf("impl TurnsTo<Int, String> for P {\nprop &.turned: Int ?! String = 4 }"));
}

TEST(aFailurePassedOnIsDeclared) {
    EXPECT_EQ("line 9: this may fail with 'B', and the function declares '!A' - add 'B' to it, or handle the failure with 'catch'\n",
              refusalOf("func f(): Int ?! A { return try low() }"));
    EXPECT_EQ("line 9: this may fail with 'B', and the function declares '!A' - add 'B' to it, or handle the failure with 'catch'\n",
              refusalOf("impl P { func &.f(): Int ?! A { return try either() } }"));
    EXPECT_EQ("line 9: this may fail with 'B', and the function does not say it can fail - write '?! B' after what it returns, or handle the "
              "failure with 'catch'\n",
              refusalOf("func f(): Int { return try low() }"));
    EXPECT_EQ("", refusalOf("func f(): Int ?! [A, B] { return try low() + try either() }"));
    // What is handled goes nowhere.
    EXPECT_EQ("", refusalOf("func f(): Int { return try low() catch 4 }"));
    EXPECT_EQ("", refusalOf("func f(): Int {\n    try { return try low() } catch { return 3 }\n}"));
    // Nothing calls a test, as nothing calls `main`: what it passes on ends it.
    EXPECT_EQ("", refusalOf("test \"t\" { fin n = try low() }"));
}

TEST(aClosurePassesNoFailureOn) {
    EXPECT_EQ("line 9: this may fail with 'B', and a closure cannot pass a failure on - handle it with 'catch'\n",
              refusalOf("func f() { fin g: () -> Int = { try low() } }"));
    // Nor for a function that declares it: the closure may run when the function is long over.
    EXPECT_EQ("line 10: this may fail with 'B', and a closure cannot pass a failure on - handle it with 'catch'\n",
              refusalOf("func f(): Int ?! B {\n    fin g: () -> Int = { try low() }\n    return g()\n}"));
    EXPECT_EQ("", refusalOf("func f() { fin g: () -> Int = { try low() catch 3 } }"));
}

TEST(aMemberFailsWithADeclaredSet) {
    EXPECT_EQ("line 9: function declares '!A' but returns an error from 'B'\n", refusalOf("impl P { func &.f(): Int ?! A { return B.Low } }"));
    EXPECT_EQ("line 9: function declares '!A' but returns an error from 'B'\n", refusalOf("impl P { prop &.f: Int ?! A { return B.Low } }"));
}

TEST(aMemberFailsOnlyAsItsSpecSays) {
    EXPECT_EQ("line 9: 'read' may fail with 'B', and 'Reads' says it fails with 'A' - fail with that, or handle the failure in it\n",
              refusalOf("impl Reads for P { func &.read(): Int ?! B { return .Low } }"));
    EXPECT_EQ("line 9: 'read' may fail with 'B', and 'Total' says it cannot fail - handle the failure in it\n",
              refusalOf("impl Total for P { func &.read(): Int ?! B { return .Low } }"));
    EXPECT_EQ("line 9: 'turned' may fail with 'B', and 'TurnsTo' says it fails with 'A' - fail with that, or handle the failure in it\n",
              refusalOf("impl TurnsTo<Int, A> for P { prop &.turned: Int ?! B { return .Low } }"));
    EXPECT_EQ("", refusalOf("impl TurnsTo<Int, B> for P { prop &.turned: Int ?! B { return .Low } }"));
    // One that never fails keeps every promise.
    EXPECT_EQ("", refusalOf("impl Reads for P { func &.read(): Int = 4 }"));
}
