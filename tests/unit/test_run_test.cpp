#include "unit.h"

#include "base/arena.h"
#include "driver/compiler.h"
#include "driver/test_run.h"
#include "packages/azon.h"

using namespace azora;

TEST(testOptionsLeaveTheTargetAndLinkerArgumentsAlone) {
    TestRun run;
    std::vector<std::string> args{"--filter", "two words", "a.az", "--azon", "--link", "--azon", "--llvm"};
    EXPECT(!run.parse(args));
    EXPECT_EQ("two words", run.filter);
    EXPECT(run.azon);
    EXPECT_EQ((std::vector<std::string>{"a.az", "--link", "--azon", "--llvm"}), args);

    TestRun project;
    args = {"--filter=one", "--project", "app"};
    EXPECT(!project.parse(args));
    EXPECT_EQ("one", project.filter);
    EXPECT_EQ((std::vector<std::string>{"--project", "app"}), args);
}

TEST(missingEmptyAndRepeatedTestFiltersAreUsageErrors) {
    for (auto args : std::vector<std::vector<std::string>>{
             {"--filter"}, {"--filter", "--azon"}, {"--filter="}, {"--filter", ""}, {"--filter=x", "--filter=y"}}) {
        TestRun run;
        EXPECT(run.parse(args).has_value());
    }
}

TEST(interpreterSkipsTheBodyOfAnExcludedTest) {
    Arena arena;
    Compiler compiler;
    compiler.targets = {false, false};
    auto compiled = compiler.compile(arena, R"az(
threadlocal var count: Int = 0
test "Skip" { count = 10 }
test "keep first" { assert count == 0 panic "the excluded block ran" }
test "Keep uppercase" { assert false panic "case matters" }
test "also keep" { assert true panic "ok" }
)az", false);
    EXPECT(compiled.success && compiled.ir);
    if (!compiled.success || !compiled.ir) return;
    TestRun run;
    run.filter = "keep";
    auto results = run.interpret(*compiled.ir);
    EXPECT_EQ(size_t(2), results.size());
    if (results.size() != 2) return;
    EXPECT_EQ("keep first", results[0].name);
    EXPECT_EQ("also keep", results[1].name);
    EXPECT(results[0].passed && results[1].passed);
}

TEST(nativeSelectionUsesTheOriginalSymbolIndexEvenForDuplicateNames) {
    IrTopLevelTest first{"yes"}, second{"no"}, third{"yes"};
    IrProgram ir;
    ir.items = {&first, &second, &third};
    const std::string llvm = "define void @test_a()\ndefine void @test_b()\ndefine void @test_c()\n";
    TestRun run;
    EXPECT_EQ(size_t(3), run.selectNative(ir, llvm).names.size());
    run.filter = "yes";
    auto selected = run.selectNative(ir, llvm);
    EXPECT_EQ((std::vector<std::string>{"yes", "yes"}), selected.names);
    EXPECT_EQ((std::vector<std::string>{"test_a", "test_c"}), selected.symbols);
    EXPECT(run.selectNative(ir, "define void @test_wrong()\n").symbols.empty());
    run.filter = "absent";
    EXPECT(run.selectNative(ir, llvm).names.empty());
}

TEST(azonTestReportRoundTripsMessagesAndKeepsCompileErrorsSeparate) {
    TestRun run;
    run.azon = true;
    const std::string name = "a \"quoted\" test \\ țărm";
    const std::string message = "first line\nsecond\tline";
    run.record("ok.az", TestResult{"works", true});
    run.record("bad.az", TestResult{name, false, message});
    run.fileError("broken.az", "compile error", {"a", message});
    auto report = Azon::parse(run.report());
    for (const char* key : {"version", "passed", "failed", "filesFailed"}) {
        EXPECT(report.get(key) && report.get(key)->content == "1");
    }
    auto tests = report.get("tests");
    auto errors = report.get("fileErrors");
    EXPECT(tests && tests->elements.size() == 2);
    EXPECT(errors && errors->elements.size() == 1);
    if (!tests || tests->elements.size() != 2 || !errors || errors->elements.size() != 1) return;
    EXPECT_EQ(name, textAt(tests->elements[1], "name"));
    EXPECT_EQ(message, textAt(tests->elements[1], "message"));
    auto success = tests->elements[0].get("message");
    EXPECT(success && success->kind == AzonValue::Kind::Null);
    auto diagnostics = errors->elements.front().get("diagnostics");
    EXPECT(diagnostics && diagnostics->elements.size() == 2 && diagnostics->elements.back().content == message);
}

TEST(emptyRunKeepsTheOriginalTextSummary) {
    TestRun run;
    EXPECT_EQ("\n0 passed, 0 failed\n", run.report());
}

TEST(listingFiltersNamesWithoutReportingPasses) {
    IrTopLevelTest first{"first"}, second{"second"};
    IrProgram ir;
    ir.items = {&first, &second};
    TestRun run;
    std::vector<std::string> args{"--list", "--azon", "--filter=sec", "--release", "a.az"};
    EXPECT(!run.parse(args));
    EXPECT(run.list && run.release);
    run.discover("a.az", ir);
    auto report = Azon::parse(run.report());
    EXPECT(!report.get("passed"));
    EXPECT(report.get("listed") && report.get("listed")->content == "1");
    auto tests = report.get("tests");
    EXPECT(tests && tests->elements.size() == 1 && textAt(tests->elements.front(), "name") == "second");
}

TEST(releaseAndDebugConflict) {
    TestRun run;
    std::vector<std::string> args{"--debug", "--release"};
    EXPECT(run.parse(args).has_value());
}

TEST(wasmIsAnExplicitBackendAndRejectsNativeLinkOptions) {
    TestRun run;
    std::vector<std::string> args{"--wasm", "--filter=foo", "--azon", "a.az"};
    EXPECT(!run.parse(args));
    EXPECT(run.wasm && run.azon);
    EXPECT_EQ((std::vector<std::string>{"a.az"}), args);
    for (auto conflict : std::vector<std::vector<std::string>>{{"--wasm", "--llvm"}, {"--link", "x", "--wasm"}}) {
        TestRun invalid;
        EXPECT(invalid.parse(conflict).has_value());
    }
}
