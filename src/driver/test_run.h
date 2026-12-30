// Selection and reporting shared by file, directory and project test runs.
#pragma once

#include "backend/ir_interpreter.h"

namespace azora {

struct CompileTargets;

struct NativeTests {
    std::vector<std::string> names;
    std::vector<std::string> symbols;
};

struct TestRun {
    std::string filter;
    bool azon = false;
    bool list = false;
    bool release = false;
    bool wasm = false;
    bool checkLeaks = false;

    /** Remove runner options before resolving the positional file or project. */
    std::optional<std::string> parse(std::vector<std::string>& args);
    CompileTargets targets(bool native) const;
    void discover(const std::string& file, const IrProgram& ir);
    std::vector<TestResult> runWasm(const IrProgram& program) const;
    NativeTests selectNative(const IrProgram& ir, const std::string& llvm) const;
    /** The driver owns this program and consumes it once. */
    std::vector<TestResult> interpret(IrProgram& ir) const;

    void fileError(const std::string& file, const std::string& reason, const std::vector<std::string>& errors = {});
    void record(const std::string& file, const TestResult& result);
    std::string report() const;
    int finish(bool strict) const;

private:
    size_t listed = 0;
    size_t passed = 0;
    size_t failed = 0;
    size_t broken = 0;
    std::string tests;
    std::string fileErrors;
};

}  // namespace azora
