// See project_commands.h.
#include "driver/project_commands.h"

#include "backend/interp_value.h"
#include "backend/ir_interpreter.h"
#include "base/arena.h"
#include "base/failure.h"
#include "base/fs.h"
#include "base/text.h"
#include "driver/compiler.h"
#include "driver/run_commands.h"
#include "driver/toolchain.h"
#include "packages/package_host.h"
#include "packages/resolver.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>

namespace azora::ProjectCommands {

namespace {

void printOut(const std::string& text) {
    std::fwrite(text.data(), 1, text.size(), stdout);
    std::fputc('\n', stdout);
}

/** Reports on stderr, after what was already written to stdout. */
void printError(const std::string& text) {
    std::fflush(stdout);
    std::fwrite(text.data(), 1, text.size(), stderr);
    std::fputc('\n', stderr);
}

/** Reports `error: <message>` and ends the process. */
[[noreturn]] void stop(const std::string& message, int status = 1) {
    printError("error: " + message);
    std::exit(status);
}

PackageResolver& resolver() {
    static PackageResolver shared([](const std::string& message) { printError("    " + message); });
    return shared;
}

bool has(const std::vector<std::string>& args, const std::string& flag) { return std::find(args.begin(), args.end(), flag) != args.end(); }

/** The value after option [name], or none when it is not given. */
std::optional<std::string> option(const std::vector<std::string>& args, const std::string& name, const std::string& wanted = "a value") {
    auto at = std::find(args.begin(), args.end(), name);
    if (at == args.end()) return std::nullopt;
    if (at + 1 == args.end()) stop(name + " needs " + wanted, ExitStatus::USAGE);
    return *(at + 1);
}

std::string projectDir(const std::vector<std::string>& args) {
    return PackageHost::canonical(option(args, "--project", "a directory").value_or("."));
}

/** Whether [name] can name a package: lowercase letters, digits, `-` and `_`, starting with a letter. */
bool isPackageName(const std::string& name) {
    auto letter = [](char c) { return c >= 'a' && c <= 'z'; };
    return !name.empty() && letter(name[0]) &&
           std::all_of(name.begin(), name.end(), [&](char c) { return letter(c) || (c >= '0' && c <= '9') || c == '_' || c == '-'; });
}

std::optional<std::string> firstPlain(const std::vector<std::string>& args) {
    for (const std::string& a : args) {
        if (!startsWith(a, "-")) return a;
    }
    return std::nullopt;
}

// -- Resolution and the lockfile ----------------------------------------------------------------

void writeLock(const std::string& dir, const Lockfile& lock) {
    std::string path = Paths::join(dir, Lockfile::FILE);
    std::string text = lock.render();
    if (!pathExists(path) || PackageHost::readText(path) != text) writeFile(path, text);
}

/**
 * What a command in [dir] works on, resolved, with its lockfile written: the
 * project or package there, or every member of the workspace there. A
 * workspace member resolves with its whole workspace, whose root holds the
 * one lockfile.
 */
std::vector<PackageResolver::Resolution> resolveTargets(const std::string& dir, bool update) {
    std::optional<Manifest> manifest = resolver().readManifest(dir);
    if (!manifest) throw PackageError{dir + " has no " + Manifest::FILE + "; create a project with 'azora new <name>'"};
    if (!manifest->unit()) {
        if (!manifest->isWorkspace()) throw PackageError{manifest->file + " declares no project, package or workspace"};
        PackageResolver::Workspace workspace = resolver().resolveWorkspace(dir, update);
        writeLock(workspace.root.dir, workspace.lock);
        return workspace.members;
    }
    if (std::optional<std::string> root = resolver().enclosingWorkspace(dir)) {
        PackageResolver::Workspace workspace = resolver().resolveWorkspace(*root, update);
        writeLock(workspace.root.dir, workspace.lock);
        for (const PackageResolver::Resolution& member : workspace.members) {
            if (member.project.dir == manifest->dir) return {member};
        }
        failWith(FailureKind::NoSuchElement, "Collection contains no element matching the predicate.");
    }
    PackageResolver::Resolution resolution = resolver().resolve(dir, update);
    writeLock(resolution.project.dir, resolution.lock);
    return {resolution};
}

/** Building for another machine is not supported yet (TARGETS_DIP §1); say so rather than build for this one. */
void refuseCrossTarget(const std::vector<std::string>& args) {
    for (const std::string& a : args) {
        if (a == "--target" || startsWith(a, "--target=")) {
            stop("azora builds for this machine only; --target (cross-compiling) is not supported yet (TARGETS_DIP §1)", ExitStatus::USAGE);
        }
    }
}

std::vector<BuildPlan> plansFor(const std::string& dir, bool update) {
    try {
        std::vector<BuildPlan> plans;
        for (const PackageResolver::Resolution& resolution : resolveTargets(dir, update)) plans.push_back(BuildPlan::of(resolution));
        return plans;
    } catch (const PackageError& error) {
        stop(error.message);
    }
}

Manifest manifestOf(const std::string& dir) {
    try {
        std::optional<Manifest> manifest = resolver().readManifest(dir);
        if (manifest && manifest->unit()) return *manifest;
    } catch (const PackageError& error) {
        stop(error.message);
    }
    stop(dir + " has no project or package " + Manifest::FILE + "; dependencies belong to a project, a package or a workspace member");
}

/** Rewrites [manifest] as [text], keeping it only when the graph still resolves. */
void edit(const Manifest& manifest, const std::string& dir, const std::string& text) {
    writeFile(manifest.file, text);
    std::string reason;
    try {
        resolveTargets(dir, false);
        return;
    } catch (const PackageError& error) {
        reason = error.message;
    } catch (const CompileFailure& failure) {
        reason = failure.message;
    }
    writeFile(manifest.file, manifest.source);
    stop(reason + "\n" + manifest.file + " is unchanged");
}

// -- Compiling and linking ----------------------------------------------------------------------

std::string clang() {
    if (std::optional<std::string> found = findClang()) return *found;
    stop("building needs clang (set AZORA_CLANG, or install the platform's C toolchain)");
}

std::vector<std::string> linkArguments(const BuildPlan& plan) {
#ifndef __APPLE__
    if (!plan.frameworks.empty()) stop(plan.name + " requires macOS frameworks: " + join(plan.frameworks.items, ", "));
#endif
    std::vector<std::string> link = plan.cSources.items;
    for (const std::string& framework : plan.frameworks) {
        link.push_back("-framework");
        link.push_back(framework);
    }
    for (const std::string& lib : plan.libs) link.push_back("-l" + lib);
    for (const std::string& flag : systemLinkFlags()) link.push_back(flag);
    return link;
}

/** Compiles [file] of [plan] as the entry, with its [tests] or without. */
CompileResult compileEntry(Arena& arena, const BuildPlan& plan, const std::string& file, bool release, bool tests) {
    Compiler compiler(plan.librariesFor(file));
    compiler.tests = tests;
    return compiler.compile(arena, plan.ownSources.get(file)->source, release);
}

/** The LLVM text of [file] of [plan] compiled as the entry; none, having said why, when it does not compile for the LLVM target. */
std::optional<std::string> compileLlvm(const BuildPlan& plan, const std::string& file, bool debug, const std::string& base) {
    Arena arena;
    CompileResult result = compileEntry(arena, plan, file, !debug, false);
    std::string shown = Paths::relative(base, file);
    if (!result.success) {
        printError("error: " + shown + " does not compile");
        for (const std::string& error : result.errors) printError("    " + error);
        return std::nullopt;
    }
    if (const std::string* reason = result.backendErrors.get("llvm")) {
        printError("error: the LLVM target cannot build " + shown + ": " + *reason);
        return std::nullopt;
    }
    return result.llvm;
}

/** Checks every source of a package, each as the entry; whether all of them compile. */
bool check(const BuildPlan& plan, bool debug, const std::string& base) {
    size_t broken = 0;
    for (const auto& [file, source] : plan.ownSources) {
        if (!compileLlvm(plan, file, debug, base)) broken++;
    }
    size_t count = plan.ownSources.size();
    if (broken == 0) printOut("Checked " + plan.name + " (" + str(count) + (count == 1 ? " source)" : " sources)"));
    return broken == 0;
}

/** Compiles and links a project into `build/<name>`; none, having said why, when it fails. */
std::optional<std::string> link(const BuildPlan& plan, bool debug, bool quiet) {
    std::optional<std::string> llvm = compileLlvm(plan, *plan.entryPath, debug, PackageHost::canonical("."));
    if (!llvm) return std::nullopt;
    std::string out = plan.projectDir + "/build";
    makeDirectories(out);
    std::string ir = out + "/" + plan.name + ".ll";
    writeFile(ir, *llvm);
    std::string executable = out + "/" + plan.name;
    std::vector<std::string> command{clang(), ir, "-Wno-override-module", debug ? "-O0" : "-O2"};
    for (const std::string& argument : linkArguments(plan)) command.push_back(argument);
    command.push_back("-o");
    command.push_back(executable);
    ProcessOutput linked = PackageHost::run(command, plan.projectDir);
    if (linked.status != 0) {
        printError("error: linking " + plan.name + " failed:\n" + trim(linked.output));
        return std::nullopt;
    }
    if (!quiet) printOut("Built " + Paths::relative(PackageHost::canonical("."), PackageHost::canonical(executable)));
    return executable;
}

// -- Tests --------------------------------------------------------------------------------------

/** Whether [source] has a line that starts, after whitespace, with `test` and whitespace. */
bool hasTestBlock(const std::string& source) {
    auto space = [](char c) { return c == ' ' || (c >= '\t' && c <= '\r'); };
    for (size_t at : lineStarts(source)) {
        while (at < source.size() && space(source[at])) at++;
        if (source.compare(at, 4, "test") == 0 && at + 4 < source.size() && space(source[at + 4])) return true;
    }
    return false;
}

struct Outcome {
    std::string name;
    bool passed = false;
    std::optional<std::string> message;
};

/** Each test as its own process: a driver `main` calls the test whose index it is given. */
std::vector<Outcome> runTestsNatively(const std::string& llvm, const std::vector<std::string>& names, const std::vector<std::string>& linkWith) {
    auto all = [&](const std::string& message) {
        std::vector<Outcome> outcomes;
        for (const std::string& name : names) outcomes.push_back(Outcome{name, false, message});
        return outcomes;
    };
    if (names.empty()) return {};
    std::vector<std::string> symbols = testSymbols(llvm);
    if (symbols.size() != names.size()) return all("the native build has no symbol for this test");
    std::string body = withRenamedMain(llvm);
    std::string driver;
    if (!contains(body, "declare i32 @atoi(")) driver += "declare i32 @atoi(i8*)\n";
    driver +=
        "define i32 @main(i32 %argc, i8** %argv) {\n"
        "entry:\n"
        "  %slot = getelementptr i8*, i8** %argv, i64 1\n"
        "  %arg = load i8*, i8** %slot\n"
        "  %index = call i32 @atoi(i8* %arg)\n"
        "  switch i32 %index, label %done [";
    for (size_t i = 0; i < symbols.size(); i++) driver += " i32 " + str(i) + ", label %case" + str(i);
    driver += " ]\n";
    for (size_t i = 0; i < symbols.size(); i++) {
        driver += "case" + str(i) + ":\n  call void @" + symbols[i] + "()\n  br label %done\n";
    }
    driver += "done:\n  ret i32 0\n}\n";

    std::optional<std::string> work = createTemporaryDirectory("azora-tests");
    if (!work) fail("cannot create a temporary directory");
    struct Cleanup {
        std::string path;
        ~Cleanup() { removeAll(path); }
    } cleanup{*work};
    std::string ir = *work + "/tests.ll";
    writeFile(ir, body + "\n" + driver);
    std::string executable = *work + "/tests";
    std::vector<std::string> command{clang(), ir, "-Wno-override-module"};
    command.insert(command.end(), linkWith.begin(), linkWith.end());
    command.push_back("-o");
    command.push_back(executable);
    ProcessOutput built = PackageHost::run(command);
    if (built.status != 0) return all("native build failed: " + takeUnits(trim(built.output), 400));
    std::vector<Outcome> outcomes;
    for (size_t i = 0; i < names.size(); i++) {
        ProcessOutput ran = captureProcess({executable, str(i)}, std::nullopt, 120);
        std::string output = trim(ran.output);
        if (ran.timedOut) {
            outcomes.push_back(Outcome{names[i], false, "timed out"});
        } else if (ran.status == 0) {
            outcomes.push_back(Outcome{names[i], true, std::nullopt});
        } else {
            outcomes.push_back(Outcome{names[i], false, output.empty() ? "exited with " + str(ran.status) : output});
        }
    }
    return outcomes;
}

}  // namespace

bool isProject(const std::string& dir) {
    return std::any_of(std::begin(Manifest::NAMES), std::end(Manifest::NAMES), [&](const char* name) { return isFile(dir + "/" + name); });
}

// -- azora new <name> -----------------------------------------------------------------------------

int create(const std::vector<std::string>& args) {
    std::optional<std::string> name = firstPlain(args);
    if (!name) stop("usage: azora new <name>", ExitStatus::USAGE);
    if (!isPackageName(*name)) {
        stop("'" + *name + "' is not a package name: lowercase letters, digits, '-' and '_', starting with a letter", ExitStatus::USAGE);
    }
    if (pathExists(*name)) stop(*name + " already exists", ExitStatus::USAGE);
    makeDirectories(*name + "/src");
    writeFile(*name + "/" + Manifest::FILE,
              "project: {\n    name: \"" + *name +
                  "\"\n    version: \"0.1.0\"\n    entry: \"main.az\"\n    src: \"src\"\n}\ndependencies: {\n}\n");
    writeFile(*name + "/src/main.az",
              "import std.io\n\n"
              "func greeting(name: String): String = \"Hello, \" + name\n\n"
              "func main() {\n    println(greeting(\"" + *name +
                  "\"))\n}\n\n"
                  "test \"greeting names who it greets\" {\n"
                  "    assert greeting(\"Azora\") == \"Hello, Azora\" panic \"greeting must name its argument\"\n"
                  "}\n");
    printOut("Created project '" + *name + "' in " + *name);
    return 0;
}

// -- azora add / remove ---------------------------------------------------------------------------

int add(const std::vector<std::string>& args) {
    std::optional<std::string> name;
    for (const std::string& a : args) {
        // The word before its first use says whether it is an option's value.
        auto first = std::find(args.begin(), args.end(), a);
        if (!startsWith(a, "-") && !(first != args.begin() && startsWith(*(first - 1), "--"))) {
            name = a;
            break;
        }
    }
    if (!name) stop("usage: azora add <name> (--path <dir> | --git <url> [--rev <commit> | --tag <tag> | --branch <branch>])", ExitStatus::USAGE);
    if (!isPackageName(*name)) stop("'" + *name + "' is not a package name", ExitStatus::USAGE);
    Manifest::Dependency dependency{*name, option(args, "--path"), option(args, "--git"), option(args, "--rev"), option(args, "--tag"), option(args, "--branch")};
    if (dependency.path.has_value() == dependency.git.has_value()) stop("give exactly one of --path and --git", ExitStatus::USAGE);
    if (dependency.path && dependency.references() > 0) stop("--rev, --tag and --branch apply to a --git dependency", ExitStatus::USAGE);
    if (dependency.references() > 1) stop("give at most one of --rev, --tag and --branch", ExitStatus::USAGE);
    std::string dir = projectDir(args);
    Manifest manifest = manifestOf(dir);
    edit(manifest, dir, manifest.withDependency(dependency));
    printOut("Added '" + *name + "'");
    return 0;
}

int remove(const std::vector<std::string>& args) {
    std::optional<std::string> name = firstPlain(args);
    if (!name) stop("usage: azora remove <name>", ExitStatus::USAGE);
    std::string dir = projectDir(args);
    Manifest manifest = manifestOf(dir);
    bool declared = std::any_of(manifest.dependencies.begin(), manifest.dependencies.end(), [&](const Manifest::Dependency& d) { return d.name == *name; });
    if (!declared) stop(manifest.file + " has no dependency '" + *name + "'");
    edit(manifest, dir, manifest.withoutDependency(*name));
    printOut("Removed '" + *name + "'");
    return 0;
}

// -- azora build / run / test ---------------------------------------------------------------------

int build(const std::vector<std::string>& args) {
    refuseCrossTarget(args);
    bool debug = has(args, "--debug");
    std::string dir = projectDir(args);
    std::vector<BuildPlan> plans = plansFor(dir, has(args, "--update"));
    size_t failed = 0;
    for (const BuildPlan& plan : plans) {
        bool ok = plan.isPackage ? check(plan, debug, dir) : link(plan, debug, false).has_value();
        if (!ok) failed++;
    }
    if (plans.size() > 1) printOut("\n" + str(plans.size() - failed) + " of " + str(plans.size()) + " members built");
    return failed > 0 ? 1 : 0;
}

int run(const std::vector<std::string>& args) {
    auto split = std::find(args.begin(), args.end(), "--");
    std::vector<std::string> own(args.begin(), split);
    std::vector<std::string> programArgs(split == args.end() ? split : split + 1, args.end());
    refuseCrossTarget(own);
    std::vector<BuildPlan> plans = plansFor(projectDir(own), has(own, "--update"));
    if (plans.size() != 1) stop("a workspace has no program to run; run one of its projects with --project <dir>");
    const BuildPlan& plan = plans.front();
    if (plan.isPackage) stop("'" + plan.name + "' is a package, which has no program to run; 'azora test' runs its tests");
    std::optional<std::string> executable = link(plan, has(own, "--debug"), true);
    if (!executable) return 1;
    std::vector<std::string> command{*executable};
    command.insert(command.end(), programArgs.begin(), programArgs.end());
    std::fflush(stdout);
    return runProcessIn(plan.projectDir, command);
}

int test(const std::vector<std::string>& args) {
    refuseCrossTarget(args);
    std::string dir = projectDir(args);
    bool native = has(args, "--llvm");
    size_t passed = 0;
    size_t failed = 0;
    size_t broken = 0;
    for (const BuildPlan& plan : plansFor(dir, false)) {
        for (const auto& [file, own] : plan.ownSources) {
            if (!hasTestBlock(own.source)) continue;
            std::string shown = Paths::relative(dir, file);
            Arena arena;
            CompileResult result = compileEntry(arena, plan, file, false, true);
            if (!result.success) {
                broken++;
                printOut("✗ " + shown + " - compile error");
                for (const std::string& error : result.errors) printOut("    " + error);
                continue;
            }
            std::vector<Outcome> outcomes;
            if (native) {
                std::vector<std::string> names;
                for (const IrTopLevelTest* test : result.ir->tests()) names.push_back(test->name);
                if (const std::string* reason = result.backendErrors.get("llvm")) {
                    for (const std::string& name : names) outcomes.push_back(Outcome{name, false, "cannot run natively: " + *reason});
                } else {
                    outcomes = runTestsNatively(result.llvm, names, linkArguments(plan));
                }
            } else {
                for (const TestResult& test : interpretTests(*result.ir)) outcomes.push_back(Outcome{test.name, test.passed, test.message});
            }
            for (const Outcome& outcome : outcomes) {
                if (outcome.passed) {
                    passed++;
                } else {
                    failed++;
                }
                printOut((outcome.passed ? "✓ " : "✗ ") + shown + " :: " + outcome.name);
                if (!outcome.passed && outcome.message) printOut("    " + *outcome.message);
            }
        }
    }
    std::string summary = "\n" + str(passed) + " passed, " + str(failed) + " failed";
    if (broken > 0) summary += ", " + str(broken) + " file(s) failed to compile";
    printOut(summary);
    return failed > 0 || broken > 0 ? 1 : 0;
}

}  // namespace azora::ProjectCommands
