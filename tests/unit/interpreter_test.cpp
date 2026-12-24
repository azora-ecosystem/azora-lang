// What an interpreted program tells its host: the lines a debug build reaches
// with the variables in scope, and each line of output as it is written.
#include "unit.h"

#include "backend/ir_interpreter.h"
#include "driver/compiler.h"

#include <map>

using namespace azora;

namespace {

/** [source] compiled without optimization, instrumented when [debug]. */
struct Compiled {
    explicit Compiled(const std::string& source, bool debug = true) : result(Compiler().compile(arena, source, false, debug)) {
        if (!result.success) unit::failed(__FILE__, __LINE__, "does not compile: " + (result.errors.empty() ? "" : result.errors[0]));
    }
    Arena arena;
    CompileResult result;
};

using Lines = std::vector<int32_t>;

}  // namespace

TEST(lineEventsFireWithLocals) {
    Compiled compiled("import std.io\nfunc main() {\n    var x = 1\n    x = x + 1\n    println(x)\n}");
    Lines lines;
    std::map<int32_t, int64_t> x;
    IrInterpreter interpreter;
    interpreter.debugHost = [&](int32_t line, const std::vector<std::pair<std::string, interp::Value>>& locals) {
        lines.push_back(line);
        for (const auto& [name, value] : locals) {
            if (name == "x") x.emplace(line, value.asLong());
        }
    };
    EXPECT_EQ("2", interpreter.interpret(*compiled.result.ir));
    EXPECT_EQ((Lines{3, 4, 5}), lines);
    // At line 4 (x = x + 1) the local x is still 1; at line 5 it is 2.
    EXPECT_EQ((int64_t)1, x[4]);
    EXPECT_EQ((int64_t)2, x[5]);
}

TEST(nestedBlocksAreInstrumented) {
    Compiled compiled("import std.io\nfunc main() {\n    for i in 1..2 {\n        println(i)\n    }\n}");
    Lines lines;
    IrInterpreter interpreter;
    interpreter.debugHost = [&](int32_t line, const std::vector<std::pair<std::string, interp::Value>>&) { lines.push_back(line); };
    interpreter.interpret(*compiled.result.ir);
    // The loop body's line fires per iteration.
    EXPECT_EQ((Lines{3, 4, 4}), lines);
}

TEST(aBuildWithoutDebugHasNoInstrumentation) {
    Compiled compiled("import std.io\nfunc main() {\n    println(1)\n}", false);
    EXPECT_NOT_IN("__dbg", compiled.result.ir->prettyPrint());
}

TEST(outputStreamsLive) {
    Compiled compiled("import std.io\nfunc main() {\n    println(\"a\")\n    println(\"b\")\n}");
    std::vector<std::string> streamed;
    IrInterpreter interpreter;
    interpreter.outputListener = [&](const std::string& line) { streamed.push_back(line); };
    interpreter.interpret(*compiled.result.ir);
    EXPECT_EQ((std::vector<std::string>{"a", "b"}), streamed);
}

TEST(aDebugBuildRunsWithoutAHost) {
    Compiled compiled("import std.io\nfunc main() {\n    var total = 0\n    for i in 1..5 {\n        total = total + i\n    }\n    println(total)\n}");
    EXPECT_EQ("15", IrInterpreter().interpret(*compiled.result.ir));
}

TEST(reflectedExtensionPassesItsReceiverBeforeOtherArguments) {
    Compiled compiled(R"az(import std.io

annot @Step for .Func {
    fin amount: Int = 0
}

pack Counter { var total: Int = 0 }

@Step(amount: 7)
func Counter!.update(amount: Int)
scope self.total += amount

func main() {
    var counter = Counter()
    inline for S in reflect<*>.withAnnot<Step> {
        var count = 0
        inline for P in reflect<S>.params { count++ }
        assert count == 2 panic "expected receiver and explicit parameter"
        assert reflect<S>.declName == "update" panic "expected the extension name"
        S(counter, reflect<S>.annotMeta<Step>.amount)
    }
    println(counter.total)
}
)az", false);
    EXPECT_EQ("7", IrInterpreter().interpret(*compiled.result.ir));
}

TEST(outputBeforeAFailureReachesTheSink) {
    Compiled compiled("import std.io\nfunc main() {\n    print(\"a\")\n    println(\"b\")\n    fin xs = [1]\n    fin at = 1\n    println(xs[at])\n}", false);
    std::string written;
    std::optional<std::string> failure;
    IrInterpreter interpreter;
    interpreter.outputSink = [&](const std::string& text) { written += text; };
    try {
        interpreter.interpret(*compiled.result.ir);
    } catch (const interp::InterpError& error) {
        failure = error.message;
    }
    EXPECT_EQ(std::optional<std::string>("panic: index 1 out of bounds for size 1"), failure);
    EXPECT_EQ("ab\n", written);
}

TEST(eachTaskOfATestHasItsOwnThreadLocals) {
    Compiled compiled(R"az(
threadlocal var count = 5
func bump(): Int {
    count = count + 1
    return count
}
test "its own" {
    fin worker = async {
        bump()
        bump()
    }
    assert bump() == 6 panic "the test's own"
    assert await worker == 7 panic "the task's own"
}
)az", false);
    std::vector<TestResult> results = IrInterpreter().runTests(*compiled.result.ir);
    EXPECT_EQ(size_t(1), results.size());
    for (const TestResult& result : results) EXPECT_EQ("", result.message.value_or(""));
}

TEST(aLazyValueThatWaitsForItselfThroughATaskFails) {
    Arena arena;
    Compiler compiler;
    compiler.targets = {false, false};
    CompileResult compiled = compiler.compile(arena, R"az(import std.io
func main() {
    var work: () -> Int = { 1 }
    lazy fin a = work()
    work = [a.&] { await async [a.&] { a } }
    println(a)
}
)az", false);
    EXPECT(compiled.success);
    if (!compiled.success) return;
    std::string failure;
    try {
        IrInterpreter().interpret(*compiled.ir);
    } catch (const interp::InterpError& error) {
        failure = error.messageOrName();
    }
    EXPECT_EQ("cyclic lazy initialization of 'a'", failure);
}
