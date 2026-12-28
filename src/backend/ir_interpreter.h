// Runs an IrProgram directly instead of generating code: `azora run`, `azora
// test` and the REPL go through this.
//
// Variables live in a stack of scopes, so `scope { }` blocks introduce new
// ones. Each task (`task`, `async`) runs on a thread of its own with
// its own execution state: its own scopes, deferred blocks and thread-local
// variables. It also sees the scopes its body was written in, which it shares
// with the code that started it: that code may go on declaring variables there,
// and a variable is always read and written whole (interp_value.h). What an
// array or a pack holds is the program's to guard. Every task belongs to the
// run; the run ends when they all have, and the first task that fails makes the
// run fail.
//
// A failure that ends the run is an interp::InterpError: the value a program
// threw and nothing caught, a panic, a failed assertion, or a runtime fault.
#pragma once

#include "backend/interp_value.h"
#include "ir/ir.h"

#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace azora {

/** The outcome of one `test` block run by IrInterpreter::runTests. */
struct TestResult {
    std::string name;
    bool passed = false;
    std::optional<std::string> message;
};

class HotReload;

struct IrInterpreter {
    /** Optional dispatch and shutdown control for one watched run. */
    HotReload* reload = nullptr;

    /** When set, receives each `__dbg` line event of a debug-instrumented program with the variables in scope. */
    std::function<void(int32_t line, const std::vector<std::pair<std::string, interp::Value>>& locals)> debugHost;

    /** When set, receives each println/trace line as it is produced. */
    std::function<void(const std::string&)> outputListener;

    /**
     * When set, receives exactly the text the program writes, newlines
     * included, as it writes it; the text is then not also kept, so interpret
     * answers nothing.
     */
    std::function<void(const std::string&)> outputSink;

    /** The arguments `func main(...args: String)` receives. */
    std::vector<std::string> programArgs;

    /**
     * Runs the program: every global in order, `main`, then every `test`
     * block, then waits for the tasks it started. Answers the output it kept,
     * trailing whitespace removed. Fails with interp::InterpError.
     */
    std::string interpret(const IrProgram& program);

    /** Check explicit heap blocks allocated by each test through completion of its tasks. */
    bool checkLeaks = false;

    /**
     * Runs every `test` block of [program] as a program of its own, with no
     * `main` needed: none sees what another changed, and a failure in one does
     * not stop the others. One result per test, in source order.
     */
    std::vector<TestResult> runTests(const IrProgram& program);
};

}  // namespace azora
