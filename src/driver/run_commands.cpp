// See run_commands.h.
#include "driver/run_commands.h"

#include "backend/interp_value.h"
#include "backend/ir_interpreter.h"
#include "base/arena.h"
#include "base/failure.h"
#include "base/fs.h"
#include "base/ordered.h"
#include "base/process.h"
#include "base/text.h"
#include "driver/build_config.h"
#include "driver/compiler.h"
#include "driver/project_commands.h"
#include "driver/test_run.h"
#include "driver/toolchain.h"
#include "driver/watch.h"

#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>

namespace azora {

namespace {

void printOut(const std::string& text) {
    std::fwrite(text.data(), 1, text.size(), stdout);
    std::fputc('\n', stdout);
}

void printError(const std::string& text) {
    std::fwrite(text.data(), 1, text.size(), stderr);
    std::fputc('\n', stderr);
}

/** Reports [message] on stderr and exits with [status]. */
[[noreturn]] void exitWith(int status, const std::string& message) {
    std::fflush(stdout);
    printError(message);
    std::exit(status);
}

/** A stack overflow is not a failure the program reports: it ends the process, as an uncaught error does. */
[[noreturn]] void overflowed() {
    std::fflush(stdout);
    printError("stack overflow");
    std::exit(1);
}

/** Text read from a file or a stream: malformed UTF-8 replaced by U+FFFD. */
std::string decoded(std::string_view bytes) { return encodeUtf8(decodeUtf8(bytes)); }

/** The text of [path], or a failure naming it and why it cannot be read. */
std::string readText(const std::string& path) {
    errno = 0;
    std::optional<std::string> bytes = readFile(path);
    if (!bytes) {
        int reason = errno;
        fail(path + " (" + (reason != 0 ? std::strerror(reason) : "cannot be read") + ")");
    }
    return decoded(*bytes);
}

// -- Paths, as a file's path names them ------------------------------------------------------

std::string nameOf(const std::string& path) {
    size_t slash = path.rfind('/');
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

/** The directory holding [path], or none for a bare name or the root. */
std::optional<std::string> parentOf(const std::string& path) {
    size_t slash = path.rfind('/');
    if (slash == std::string::npos) return std::nullopt;
    if (slash == 0) return path.size() > 1 ? std::optional<std::string>("/") : std::nullopt;
    return path.substr(0, slash);
}

std::string extensionOf(const std::string& path) {
    std::string name = nameOf(path);
    size_t dot = name.rfind('.');
    return dot == std::string::npos ? "" : name.substr(dot + 1);
}

std::string child(const std::string& directory, const std::string& name) {
    return directory == "/" ? "/" + name : directory + "/" + name;
}

/** [root], then everything below it, each directory before what it holds, in listing order. */
void walkTopDown(const std::string& root, const std::function<void(const std::string&)>& visit) {
    visit(root);
    if (!isDirectory(root)) return;
    for (const std::string& name : listDirectory(root)) walkTopDown(child(root, name), visit);
}

bool sameOrBelow(const std::string& path, const std::string& root) {
    return path == root || startsWith(path, root == "/" ? root : root + "/");
}

// -- Compilation units --------------------------------------------------------------------------

bool isRegexSpace(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\x0B' || c == '\f' || c == '\r'; }
bool isWordChar(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'; }

/** The module a source declares: the first `module a.b` header, after any visibility words. */
std::optional<std::string> declaredModule(const std::string& source) {
    static const char* const modifiers[] = {"export", "exposed", "confined", "protected"};
    auto skipSpace = [&](size_t at) {
        while (at < source.size() && isRegexSpace(source[at])) at++;
        return at;
    };
    for (size_t start : lineStarts(source)) {
        size_t at = skipSpace(start);
        while (true) {
            bool advanced = false;
            for (const char* modifier : modifiers) {
                size_t length = std::strlen(modifier);
                if (source.compare(at, length, modifier) == 0 && at + length < source.size() && isRegexSpace(source[at + length])) {
                    at = skipSpace(at + length);
                    advanced = true;
                    break;
                }
            }
            if (!advanced) break;
        }
        if (source.compare(at, 6, "module") != 0) continue;
        at += 6;
        if (at >= source.size() || !isRegexSpace(source[at])) continue;
        at = skipSpace(at);
        if (at >= source.size()) continue;
        char first = source[at];
        if (!((first >= 'A' && first <= 'Z') || (first >= 'a' && first <= 'z') || first == '_')) continue;
        size_t end = at + 1;
        while (end < source.size() && (isWordChar(source[end]) || source[end] == '.')) end++;
        return source.substr(at, end - at);
    }
    return std::nullopt;
}

/**
 * The directory a module's own path is relative to. A file declaring
 * `module engine.ecs` sits at `engine/ecs/…` below its source root, so
 * climbing out of the directories its module path accounts for lands on the
 * root. The file name may or may not repeat the last segment (`engine/ecs.az`
 * and `engine/ecs/ecs.az` both declare `module engine.ecs`), so a segment is
 * credited to the file name only when the enclosing directory has not already
 * claimed it. A file with no module declaration keeps its own directory.
 */
std::optional<std::string> sourceRootOf(const std::string& entryPath, const std::string& source) {
    std::string entry = absolutePath(entryPath);
    std::optional<std::string> dir = parentOf(entry);
    if (!dir) return std::nullopt;
    std::optional<std::string> declared = declaredModule(source);
    if (!declared) return dir;

    std::vector<std::string> segments = split(*declared, ".");
    std::string current = *dir;
    int64_t index = (int64_t)segments.size() - 1;
    // The IR preview writes an unsaved buffer beside its source as `.azora-preview-<name>.az`;
    // it is still that source for module-root purposes.
    std::string stem = removePrefix(substringBeforeLast(nameOf(entry), "."), ".azora-preview-");
    if (nameOf(current) != segments[(size_t)index] && stem == segments[(size_t)index]) index--;
    while (index >= 0 && nameOf(current) == segments[(size_t)index]) {
        std::optional<std::string> parent = parentOf(current);
        if (!parent) return current;
        current = *parent;
        index--;
    }
    return current;
}

std::vector<std::string> siblingsOf(const std::string& entryPath, const std::string& entrySource,
                                    const std::optional<std::string>& sourceDir) {
    if (!sourceDir) return {};

    // A file under the active `std/` package is already one of the standard library's
    // modules: its siblings are not fed back as libraries.
    std::optional<std::string> moduleName = declaredModule(entrySource);
    std::optional<std::string> stdRoot = canonicalPath(child(*sourceDir, "std"));
    std::optional<std::string> entry = canonicalPath(entryPath);
    bool isStdModule = moduleName && (*moduleName == "std" || startsWith(*moduleName, "std."));
    bool isInsideStdRoot = stdRoot && entry && sameOrBelow(*entry, *stdRoot);
    if (isStdModule && isInsideStdRoot) return {};

    // Every `.az` file in the source directory and below it, except the entry and any `main.az`.
    std::string entryAbsolute = absolutePath(entryPath);
    std::vector<std::string> siblings;
    walkTopDown(*sourceDir, [&](const std::string& file) {
        if (isFile(file) && extensionOf(file) == "az" && file != entryAbsolute && nameOf(file) != "main.az") siblings.push_back(file);
    });
    std::stable_sort(siblings.begin(), siblings.end(),
                     [](const std::string& a, const std::string& b) { return compareUtf16(nameOf(a), nameOf(b)) < 0; });

    return siblings;
}

SourceCompilation resolveCompilation(const std::string& entryPath) {
    std::string entrySource = readText(entryPath);
    auto sourceDir = sourceRootOf(entryPath, entrySource);
    if (!sourceDir) return {entrySource, {}};
    auto siblings = siblingsOf(entryPath, entrySource, sourceDir);
    std::string prefix = *sourceDir == "/" ? "/" : *sourceDir + "/";
    std::vector<LibrarySource> libraries;
    for (const std::string& sibling : siblings) libraries.push_back(LibrarySource{removePrefix(sibling, prefix), readText(sibling), true});
    return SourceCompilation{entrySource, libraries};
}

/**
 * The `config.az` overrides on a command line: `-D NAME=VAL`, `-DNAME=VAL`,
 * `--define=NAME=VAL`, and the named flags for the standard config constants
 * (`--debug`/`--release`, `--test`, `--auto-import-macros`).
 */
OrderedMap<std::string, std::string> parseDefines(const std::vector<std::string>& args) {
    OrderedMap<std::string, std::string> defines;
    auto define = [&](const std::string& assignment) {
        size_t eq = assignment.find('=');
        if (eq == std::string::npos) return;
        defines.set(trim(assignment.substr(0, eq)), trim(assignment.substr(eq + 1)));
    };
    for (const std::string& a : args) {
        if (startsWith(a, "-D") && a.size() > 2 && a[2] == ' ') {
            define(a.substr(3));
        } else if (startsWith(a, "-D") && a.find('=') != std::string::npos) {
            define(a.substr(2));
        } else if (startsWith(a, "--define=")) {
            define(a.substr(9));
        } else if (a == "--debug") {
            defines.set("DEBUG", "true");
            defines.set("RELEASE", "false");
        } else if (a == "--release") {
            defines.set("DEBUG", "false");
            defines.set("RELEASE", "true");
        } else if (a == "--test") {
            defines.set("testMode", "true");
        } else if (a == "--auto-import-macros") {
            defines.set("autoImportMacros", "true");
        }
    }
    traceDefines(args, defines);
    return defines;
}

// -- Native test runs ---------------------------------------------------------------------------

/**
 * Runs a file's `test` blocks as native code, one process per test: a driver
 * `main` is appended that runs the block whose index it is given. A failed
 * assertion aborts its process, ending one test rather than the run. None
 * when the toolchain is unavailable, so no test is reported as passing that
 * never ran.
 */
std::optional<std::vector<TestResult>> runTestsViaLlvm(const std::string& llvm, const NativeTests& selected,
                                                       const std::vector<std::string>& linkArgs, bool release) {
    const auto& testNames = selected.names;
    const auto& symbols = selected.symbols;
    if (testNames.empty()) return std::vector<TestResult>{};
    std::optional<std::string> clang = findClang();
    if (!clang) return std::nullopt;

    if (symbols.size() != testNames.size()) return std::nullopt;

    // A program's own `main` stays an ordinary function; the driver supplies the entry point.
    std::string body = withRenamedMain(llvm);
    bool needsAtoi = body.find("declare i32 @atoi(") == std::string::npos;
    std::string driver = "\n";
    if (needsAtoi) driver += "declare i32 @atoi(i8*)\n";
    driver += "define i32 @main(i32 %argc, i8** %argv) {\n";
    driver += "entry:\n";
    driver += "  %has = icmp sgt i32 %argc, 1\n";
    driver += "  br i1 %has, label %pick, label %done\n";
    driver += "pick:\n";
    // What the program's own `main` does first: make the values its constants hold.
    for (const std::string initializer : {"__azora_init_globals", "__azora_init_threadlocals"}) {
        if (body.find("define void @" + initializer + "()") != std::string::npos) driver += "  call void @" + initializer + "()\n";
    }
    driver += "  %slot = getelementptr i8*, i8** %argv, i64 1\n";
    driver += "  %arg = load i8*, i8** %slot\n";
    driver += "  %idx = call i32 @atoi(i8* %arg)\n";
    driver += "  switch i32 %idx, label %done [";
    for (size_t i = 0; i < symbols.size(); i++) driver += " i32 " + str(i) + ", label %case" + str(i);
    driver += " ]\n";
    for (size_t i = 0; i < symbols.size(); i++) {
        driver += "case" + str(i) + ":\n";
        driver += "  call void @" + symbols[i] + "()\n";
        driver += "  br label %done\n";
    }
    driver += "done:\n";
    driver += "  ret i32 0\n";
    driver += "}\n";

    std::optional<std::string> work = createTemporaryDirectory("azora-test");
    if (!work) fail("cannot create a temporary directory");
    struct Cleanup {
        std::string path;
        ~Cleanup() { removeAll(path); }
    } cleanup{*work};
    std::string irFile = *work + "/tests.ll";
    writeFile(irFile, body + driver);
    std::string exe = *work + "/tests";
    std::vector<std::string> build{*clang, irFile, "-o", exe};
    if (release) build.push_back("-O2");
    build.insert(build.end(), linkArgs.begin(), linkArgs.end());
    for (const std::string& flag : systemLinkFlags()) build.push_back(flag);
    ProcessOutput built = captureProcess(build);
    std::vector<TestResult> outcomes;
    if (built.status != 0) {
        for (const std::string& name : testNames) {
            outcomes.push_back(TestResult{name, false, "native build failed: " + takeUnits(trim(built.output), 400)});
        }
        return outcomes;
    }
    for (size_t index = 0; index < testNames.size(); index++) {
        ProcessOutput ran = captureProcess({exe, str(index)});
        if (ran.status == 0) {
            outcomes.push_back(TestResult{testNames[index], true, std::nullopt});
        } else {
            std::string output = trim(ran.output);
            outcomes.push_back(TestResult{testNames[index], false, output.empty() ? "aborted with exit code " + str(ran.status) : output});
        }
    }
    return outcomes;
}

void writeOutput(const std::string& text) {
    std::fwrite(text.data(), 1, text.size(), stdout);
    std::fflush(stdout);
}

}  // namespace

std::vector<TestResult> interpretTests(const IrProgram& ir, bool checkLeaks) {
    try {
        IrInterpreter interpreter;
        interpreter.checkLeaks = checkLeaks;
        return interpreter.runTests(ir);
    } catch (const interp::InterpError& failure) {
        if (!failure.isException()) overflowed();
        throw;
    } catch (const CompileFailure& failure) {
        if (failure.kind == FailureKind::StackOverflow) overflowed();
        throw;
    }
}

void traceDefines(const std::vector<std::string>& args, OrderedMap<std::string, std::string>& defines) {
    for (const auto& arg : args) {
        if (arg == "--") break;
        if (startsWith(arg, "--trace-level=")) defines.set("trace.level", substringAfter(arg, "="));
        if (startsWith(arg, "--trace-sink=")) defines.set("trace.sink", substringAfter(arg, "="));
    }
}

bool namesProject(const std::vector<std::string>& args) {
    if (std::find(args.begin(), args.end(), "--project") != args.end()) return true;
    std::optional<std::string> named;
    for (size_t i = 0; i < args.size(); i++) {
        const auto& a = args[i];
        if (a == "--") break;
        if (a == "--profile" || a == "--features") { i++; continue; }
        if (!startsWith(a, "-")) {
            named = a;
            break;
        }
    }
    if (named && (endsWith(*named, ".az") || isDirectory(*named))) return false;
    return ProjectCommands::isProject(".");
}

int runFile(const std::vector<std::string>& args) {
    auto named = std::find_if(args.begin(), args.end(), [](const std::string& a) { return !startsWith(a, "--"); });
    if (named == args.end()) exitWith(ExitStatus::USAGE, "Usage: azora run <file.az>");
    std::string filePath = *named;
    if (!pathExists(filePath)) exitWith(ExitStatus::USAGE, "File not found: " + filePath);

    std::vector<std::string> programArgs;
    auto endOptions = std::find(args.begin(), args.end(), "--");
    bool warningsAsErrors = std::find(args.begin(), endOptions, "--warnings-as-errors") != endOptions;
    bool watch = std::find(args.begin(), endOptions, "--watch") != endOptions;
    bool forwarded = false;
    for (auto it = named + 1; it != args.end(); ++it) {
        if (!forwarded && (*it == "--warnings-as-errors" || startsWith(*it, "--trace-level=") || startsWith(*it, "--trace-sink="))) continue;
        if (watch && !forwarded && (*it == "--watch" || *it == "--llvm" || *it == "--native" || *it == "--wasm" || *it == "--browser" ||
                                    startsWith(*it, "--target="))) continue;
        if (!forwarded && *it == "--") {
            forwarded = true;
            if (watch) continue;
        }
        programArgs.push_back(*it);
    }
    if (watch) {
        auto entry = absolutePath(filePath);
        WatchRun run{entry, currentDirectory(), programArgs, parseDefines({args.begin(), endOptions}), true, warningsAsErrors};
        run.configure({args.begin(), endOptions});
        run.files = [entry] {
            auto source = readText(entry);
            auto paths = siblingsOf(entry, source, sourceRootOf(entry, source));
            paths.push_back(entry);
            return paths;
        };
        run.read = [entry] { return resolveCompilation(entry); };
        return run.run();
    }
    SourceCompilation unit = resolveCompilation(filePath);
    Arena arena;
    Compiler compiler(unit.libraries);
    compiler.targets = {false, false};  // interpreted
    compiler.tests = false;
    compiler.warningsAsErrors = warningsAsErrors;
    CompileResult result = compiler.compile(arena, unit.source, true, false, parseDefines(args));
    if (!result.success) {
        for (const std::string& error : result.messages(filePath, unit.source)) printError(error);
        std::fflush(stdout);
        return ExitStatus::COMPILE_ERROR;
    }
    // Output is written as the program writes it: a long-running program is seen while it
    // runs, and one that fails keeps what it printed first.
    IrInterpreter interpreter;
    interpreter.programArgs = programArgs;
    interpreter.outputSink = writeOutput;
    try {
        interpreter.interpret(*result.ir);
    } catch (const interp::InterpError& failure) {
        if (!failure.isException()) overflowed();
        exitWith(ExitStatus::RUNTIME_FAILURE, failure.messageOrName());
    } catch (const CompileFailure& failure) {
        if (failure.kind == FailureKind::StackOverflow) overflowed();
        exitWith(ExitStatus::RUNTIME_FAILURE, failure.message);
    }
    std::fflush(stdout);
    return 0;
}

int runTests(std::vector<std::string> args) {
    TestRun run;
    if (auto error = run.parse(args)) exitWith(ExitStatus::USAGE, *error);
    if (namesProject(args)) return ProjectCommands::test(args, run);
    if (args.empty()) exitWith(ExitStatus::USAGE, "Usage: azora test <file.az | dir>");
    bool warningsAsErrors = std::find(args.begin(), args.end(), "--warnings-as-errors") != args.end();
    bool strict = warningsAsErrors || std::find(args.begin(), args.end(), "--strict") != args.end();
    bool native = std::find(args.begin(), args.end(), "--llvm") != args.end();
    std::vector<std::string> linkArgs;
    for (size_t i = 0; i + 1 < args.size(); i++) {
        if (args[i] == "--link") linkArgs.push_back(args[i + 1]);
    }
    std::vector<std::string> positional;
    for (size_t i = 0; i < args.size(); i++) {
        if (!startsWith(args[i], "--") && !(i > 0 && args[i - 1] == "--link")) positional.push_back(args[i]);
    }
    if (positional.empty()) exitWith(ExitStatus::USAGE, "Usage: azora test <file.az | dir> [--llvm] [--link <arg>]");
    std::string target = normalizedPath(positional.front());
    if (!pathExists(target)) exitWith(ExitStatus::USAGE, "Not found: " + target);
    std::vector<std::string> files;
    if (isDirectory(target)) {
        walkTopDown(target, [&](const std::string& file) {
            if (isFile(file) && extensionOf(file) == "az") files.push_back(file);
        });
        std::stable_sort(files.begin(), files.end(), [](const std::string& a, const std::string& b) { return compareUtf16(a, b) < 0; });
    } else {
        files.push_back(target);
    }

    for (const std::string& file : files) {
        Arena arena;
        CompileResult result;
        try {
            SourceCompilation unit = resolveCompilation(file);
            Compiler compiler(unit.libraries);
            compiler.warningsAsErrors = warningsAsErrors;
            compiler.targets = {native && !run.list, false};
            result = compiler.compile(arena, unit.source, run.release, false, parseDefines(args));
            if (!result.success && !run.azon) result.errors = result.messages(file, unit.source);
        } catch (const CompileFailure& failure) {
            if (failure.kind == FailureKind::StackOverflow) overflowed();
            run.fileError(file, "parse/compile error", {failure.message});
            continue;
        }
        if (!result.success) {
            run.fileError(file, "compile error", result.errors);
            continue;
        }
        IrProgram& program = run.release ? *result.optimizedIr : *result.ir;
        if (run.list) {
            run.discover(file, program);
            continue;
        }
        std::vector<TestResult> results;
        if (run.wasm) {
            results = run.runWasm(program);
        } else if (native) {
            auto ran = runTestsViaLlvm(result.llvm, run.selectNative(program, result.llvm), linkArgs, run.release);
            if (!ran) {
                const std::string* reason = result.backendErrors.get("llvm");
                run.fileError(file, "cannot run natively: " + (reason ? *reason : "there is no clang, or the IR has no test symbols"));
                continue;
            }
            results = std::move(*ran);
        } else {
            results = run.interpret(program);
        }
        for (const auto& result : results) run.record(file, result);
    }
    return run.finish(strict);
}

int repl() {
    printOut(std::string("Azora ") + BuildConfig::VERSION + " REPL");
    printOut("Type expressions or statements. Type 'exit' to quit.");
    printOut("");

    std::vector<std::string> history;
    while (true) {
        std::fputs("az> ", stdout);
        std::fflush(stdout);
        std::string bytes;
        bool any = false;
        int c;
        while ((c = std::fgetc(stdin)) != EOF) {
            any = true;
            if (c == '\n') break;
            bytes += (char)c;
        }
        if (!any) break;
        if (!bytes.empty() && bytes.back() == '\r') bytes.pop_back();
        std::string line = decoded(bytes);
        std::string trimmed = trim(line);
        if (trimmed == "exit" || trimmed == "quit") break;
        if (isBlank(line)) continue;

        try {
            std::string body;
            for (const std::string& previous : history) body += previous + "\n";
            body += line;
            std::string wrapped = "func main() {\n" + body + "\n}";
            Arena arena;
            Compiler compiler;
            compiler.targets = {false, false};  // interpreted
            CompileResult result = compiler.compile(arena, wrapped, false);
            if (result.success) {
                std::string output = IrInterpreter().interpret(*result.ir);
                if (!isBlank(output)) printOut(output);
                history.push_back(line);
            } else {
                for (const std::string& error : result.errors) printError(error);
            }
        } catch (const interp::InterpError& failure) {
            if (!failure.isException()) overflowed();
            printError("Error: " + failure.message.value_or("null"));
        } catch (const CompileFailure& failure) {
            if (failure.kind == FailureKind::StackOverflow) overflowed();
            printError("Error: " + failure.message);
        }
        std::fflush(stdout);
    }
    std::fflush(stdout);
    return 0;
}

}  // namespace azora
