// `azora run`, `azora test` and `azora repl`: programs compiled and run by the
// interpreter, with no toolchain needed (`test --llvm` builds natively instead).
#pragma once

#include "backend/ir_interpreter.h"

#include <string>
#include <vector>

namespace azora {

/** What `azora` exits with, so a script can tell a program that never ran from one that ran and failed. */
namespace ExitStatus {
/** The program has errors and was not run. */
inline constexpr int COMPILE_ERROR = 1;
/** The command line, or a file it names, is wrong; nothing was compiled. */
inline constexpr int USAGE = 2;
/** The program ran and failed: a panic, a failed assertion, an error nothing caught. */
inline constexpr int RUNTIME_FAILURE = 101;
}  // namespace ExitStatus

/**
 * Whether `run` / `test` with [args] means the project rather than a file: no
 * `.az` file or directory is named (or `--project` is), and there is a manifest.
 */
bool namesProject(const std::vector<std::string>& args);

/** Carry trace options alongside build flags, including across package interfaces. */
void traceDefines(const std::vector<std::string>& args, OrderedMap<std::string, std::string>& defines);

/** `azora run <file.az> [args…]`: compiles the file with its siblings and interprets it. Answers the exit status. */
int runFile(const std::vector<std::string>& args);

/** Run tests in a file, directory or project, with optional --filter and --azon. */
int runTests(std::vector<std::string> args);

/** Every `test` block of [ir], interpreted; a stack overflow ends the process. */
std::vector<TestResult> interpretTests(const IrProgram& ir, bool checkLeaks);

/** `azora repl`: reads statements, running each with those before it as the body of `main`. */
int repl();

}  // namespace azora
