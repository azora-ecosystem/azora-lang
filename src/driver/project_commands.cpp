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
#include "driver/test_run.h"
#include "driver/toolchain.h"
#include "driver/watch.h"
#include "packages/package_host.h"
#include "packages/resolver.h"
#include "packages/vendor.h"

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

PackageResolver resolver(ResolutionOptions options = {}) {
    return PackageResolver([](const std::string& message) { printError("    " + message); }, options);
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
std::vector<PackageResolver::Resolution> resolveTargets(const std::string& dir, const std::vector<std::string>& args, bool vendor = false) {
    ResolutionOptions options{has(args, "--offline"), has(args, "--locked")};
    options.vendored = has(args, "--vendored");
    if (options.vendored) options.locked = options.offline = true;
    bool update = has(args, "--update");
    if (update && (options.offline || options.locked)) stop("--update conflicts with --offline, --locked or --vendored", ExitStatus::USAGE);
    auto packages = resolver(options);
    std::optional<Manifest> manifest = packages.readManifest(dir);
    if (!manifest) throw PackageError{dir + " has no " + Manifest::FILE + "; create a project with 'azora new <name>'"};
    auto finish = [&](const std::string& root, const Lockfile& lock, const std::vector<PackageResolver::Resolution>& members) {
        if (vendor) Vendor::create(root, lock, members);
        if (!options.locked) writeLock(root, lock);
    };
    if (!manifest->unit()) {
        if (!manifest->isWorkspace()) throw PackageError{manifest->file + " declares no project, package or workspace"};
        PackageResolver::Workspace workspace = packages.resolveWorkspace(dir, update);
        finish(workspace.root.dir, workspace.lock, workspace.members);
        return workspace.members;
    }
    if (std::optional<std::string> root = packages.enclosingWorkspace(dir)) {
        PackageResolver::Workspace workspace = packages.resolveWorkspace(*root, update);
        finish(workspace.root.dir, workspace.lock, workspace.members);
        for (const PackageResolver::Resolution& member : workspace.members) {
            if (member.project.dir == manifest->dir) return {member};
        }
        failWith(FailureKind::NoSuchElement, "Collection contains no element matching the predicate.");
    }
    PackageResolver::Resolution resolution = packages.resolve(dir, update);
    std::vector<PackageResolver::Resolution> members;
    members.push_back(std::move(resolution));
    finish(members.front().project.dir, members.front().lock, members);
    return members;
}

/** Building for another machine is not supported yet (TARGETS_DIP §1); say so rather than build for this one. */
void refuseCrossTarget(const std::vector<std::string>& args) {
    for (const std::string& a : args) {
        if (a == "--target" || startsWith(a, "--target=")) {
            stop("azora builds for this machine only; --target (cross-compiling) is not supported yet (TARGETS_DIP §1)", ExitStatus::USAGE);
        }
    }
}

std::vector<BuildPlan> plansFor(const std::string& dir, const std::vector<std::string>& args, bool testing = false,
                                PackageResolver::Resolution* watched = nullptr) {
    std::optional<std::string> profile;
    std::vector<std::string> features;
    for (size_t i = 0; i < args.size(); i++) {
        const auto& arg = args[i];
        if (arg == "--project") { i++; continue; }
        bool selection = arg == "--profile" || startsWith(arg, "--profile=");
        std::string value;
        if (arg == "--profile" || arg == "--features") {
            if (++i == args.size() || startsWith(args[i], "-")) stop(arg + " needs a value", ExitStatus::USAGE);
            value = args[i];
        } else if (selection || startsWith(arg, "--features=")) {
            value = arg.substr(arg.find('=') + 1);
        } else if (arg == "--debug" || arg == "--release") {
            selection = true;
            value = arg.substr(2);
        } else continue;
        if (value.empty()) stop(arg + " needs a value", ExitStatus::USAGE);
        if (selection) {
            if (profile) stop("choose only one of --profile, --debug and --release", ExitStatus::USAGE);
            profile = value;
        } else {
            for (const auto& name : split(value, ",")) features.push_back(name);
        }
    }
    std::string name = profile.value_or(testing ? "debug" : "release");
    try {
        std::vector<BuildPlan> plans;
        for (const auto& resolution : resolveTargets(dir, args)) {
            const Manifest& manifest = resolution.project;
            const auto* selected = manifest.profiles.get(name);
            if (!selected) throw PackageError{manifest.file + ": unknown profile '" + name + "'"};
            if (watched) *watched = resolution;
            BuildPlan plan = BuildPlan::of(resolution);
            plan.release = selected->release;
            plan.warningsAsErrors = has(args, "--warnings-as-errors");
            traceDefines(args, plan.defines);
            plan.defines.set("DEBUG", plan.release ? "false" : "true");
            plan.defines.set("RELEASE", plan.release ? "true" : "false");
            auto enabled = manifest.features;
            if (has(args, "--no-default-features")) {
                for (auto& entry : enabled) entry.second = false;
            }
            for (const auto& feature : selected->features) enabled.set(feature, true);
            for (const auto& feature : features) {
                if (!enabled.contains(feature)) throw PackageError{manifest.file + ": unknown feature '" + feature + "'"};
                enabled.set(feature, true);
            }
            for (const auto& [feature, on] : enabled) {
                std::string symbol = feature;
                symbol[0] += 'A' - 'a';
                plan.defines.set("feature" + symbol, on ? "true" : "false");
            }
            plans.push_back(std::move(plan));
        }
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
        resolveTargets(dir, {});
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

std::vector<std::string> linkArguments(const BuildPlan& plan, bool includeSystem = true) {
#ifndef __APPLE__
    if (!plan.frameworks.empty()) stop(plan.name + " requires macOS frameworks: " + join(plan.frameworks.items, ", "));
#endif
    std::vector<std::string> link = plan.cSources.items;
    for (const std::string& framework : plan.frameworks) {
        link.push_back("-framework");
        link.push_back(framework);
    }
    for (const std::string& lib : plan.libs) link.push_back("-l" + lib);
    if (includeSystem) for (const std::string& flag : systemLinkFlags()) link.push_back(flag);
    return link;
}

/** The LLVM text of [file] of [plan] compiled as the entry; none, having said why, when it does not compile for the LLVM target. */
std::optional<std::string> compileLlvm(const BuildPlan& plan, const std::string& file, const std::string& base) {
    Arena arena;
    Compiler compiler(plan.librariesFor(file));
    compiler.warningsAsErrors = plan.warningsAsErrors;
    compiler.tests = false;
    CompileResult result = compiler.compile(arena, plan.ownSources.get(file)->source, plan.release, false, plan.defines);
    std::string shown = Paths::relative(base, file);
    if (!result.success) {
        printError("error: " + shown + " does not compile");
        for (const std::string& error : result.messages(shown, plan.ownSources.get(file)->source)) printError(error);
        return std::nullopt;
    }
    if (const std::string* reason = result.backendErrors.get("llvm")) {
        printError("error: the LLVM target cannot build " + shown + ": " + *reason);
        return std::nullopt;
    }
    return result.llvm;
}

/** Checks every source of a package, each as the entry; whether all of them compile. */
bool check(const BuildPlan& plan, const std::string& base) {
    size_t broken = 0;
    for (const auto& [file, source] : plan.ownSources) {
        if (!compileLlvm(plan, file, base)) broken++;
    }
    size_t count = plan.ownSources.size();
    if (broken == 0) printOut("Checked " + plan.name + " (" + str(count) + (count == 1 ? " source)" : " sources)"));
    return broken == 0;
}

/** Compiles and links a project into `build/<name>`; none, having said why, when it fails. */
std::optional<std::string> link(const BuildPlan& plan, bool quiet) {
    std::optional<std::string> llvm = compileLlvm(plan, *plan.entryPath, PackageHost::canonical("."));
    if (!llvm) return std::nullopt;
    std::string out = plan.projectDir + "/build";
    makeDirectories(out);
    std::string ir = out + "/" + plan.name + ".ll";
    writeFile(ir, *llvm);
    std::string executable = out + "/" + plan.name;
    std::vector<std::string> command{clang(), ir, "-Wno-override-module", plan.release ? "-O2" : "-O0"};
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

/** Each test as its own process: a driver `main` calls the test whose index it is given. */
std::vector<TestResult> runTestsNatively(const std::string& llvm, const NativeTests& selected, const std::vector<std::string>& linkWith, bool release) {
    const auto& names = selected.names;
    const auto& symbols = selected.symbols;
    auto all = [&](const std::string& message) {
        std::vector<TestResult> outcomes;
        for (const std::string& name : names) outcomes.push_back(TestResult{name, false, message});
        return outcomes;
    };
    if (names.empty()) return {};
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
    if (release) command.push_back("-O2");
    command.insert(command.end(), linkWith.begin(), linkWith.end());
    command.push_back("-o");
    command.push_back(executable);
    ProcessOutput built = PackageHost::run(command);
    if (built.status != 0) return all("native build failed: " + takeUnits(trim(built.output), 400));
    std::vector<TestResult> outcomes;
    for (size_t i = 0; i < names.size(); i++) {
        ProcessOutput ran = captureProcess({executable, str(i)}, std::nullopt, 120);
        std::string output = trim(ran.output);
        if (ran.timedOut) {
            outcomes.push_back(TestResult{names[i], false, "timed out"});
        } else if (ran.status == 0) {
            outcomes.push_back(TestResult{names[i], true, std::nullopt});
        } else {
            outcomes.push_back(TestResult{names[i], false, output.empty() ? "exited with " + str(ran.status) : output});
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

int fetch(const std::vector<std::string>& args, bool vendor) {
    bool project = false;
    for (size_t i = 0; i < args.size(); i++) {
        const auto& arg = args[i];
        if (arg == "--project" && !project && i + 1 < args.size() && !startsWith(args[i + 1], "--")) {
            project = true;
            i++;
            continue;
        }
        if (arg != "--update" && arg != "--offline" && arg != "--locked")
            stop("usage: azora fetch | vendor [--project <dir>] [--update | --offline | --locked]", ExitStatus::USAGE);
    }
    try {
        for (const auto& member : resolveTargets(projectDir(args), args, vendor)) {
            printOut(member.project.unit()->name + " (" + str(member.packages.size()) +
                     (member.packages.size() == 1 ? " dependency)" : " dependencies)"));
            for (const auto& package : member.packages) {
                const auto& entry = package.locked;
                printOut("  " + entry.name + " " + entry.version + " " + (entry.rev ? *entry.rev : entry.path));
            }
        }
        return 0;
    } catch (const PackageError& error) {
        stop(error.message);
    }
}

int build(const std::vector<std::string>& args) {
    refuseCrossTarget(args);
    std::string dir = projectDir(args);
    std::vector<BuildPlan> plans = plansFor(dir, args);
    size_t failed = 0;
    for (const BuildPlan& plan : plans) {
        bool ok = plan.isPackage ? check(plan, dir) : link(plan, false).has_value();
        if (!ok) failed++;
    }
    if (plans.size() > 1) printOut("\n" + str(plans.size() - failed) + " of " + str(plans.size()) + " members built");
    return failed > 0 ? 1 : 0;
}

int run(const std::vector<std::string>& args) {
    auto split = std::find(args.begin(), args.end(), "--");
    std::vector<std::string> own(args.begin(), split);
    std::vector<std::string> programArgs(split == args.end() ? split : split + 1, args.end());
    bool watch = has(own, "--watch");
    if (!watch) refuseCrossTarget(own);
    PackageResolver::Resolution resolved;
    std::vector<BuildPlan> plans = plansFor(projectDir(own), own, false, watch ? &resolved : nullptr);
    if (plans.size() != 1) stop("a workspace has no program to run; run one of its projects with --project <dir>");
    const BuildPlan& plan = plans.front();
    if (plan.isPackage) stop("'" + plan.name + "' is a package, which has no program to run; 'azora test' runs its tests");
    if (watch) {
        WatchRun run{*plan.entryPath, plan.projectDir, programArgs, plan.defines, plan.release, plan.warningsAsErrors};
        run.configure(own);
        if (run.backend == WatchBackend::Llvm) run.linkArguments = linkArguments(plan, false);
        else if (!plan.cSources.empty() || !plan.libs.empty() || !plan.frameworks.empty())
            stop("native dependencies require --watch --llvm", ExitStatus::USAGE);
        run.files = [&] {
            auto paths = PackageHost::azoraSources(Paths::join(plan.projectDir, resolved.project.unit()->src));
            for (const auto& package : resolved.packages) {
                auto sources = PackageHost::azoraSources(package.srcDir);
                paths.insert(paths.end(), sources.begin(), sources.end());
            }
            return paths;
        };
        run.read = [&] {
            auto current = BuildPlan::of(resolved);
            return SourceCompilation{current.ownSources.get(*current.entryPath)->source, current.librariesFor(*current.entryPath)};
        };
        return run.run();
    }
    std::optional<std::string> executable = link(plan, true);
    if (!executable) return 1;
    std::vector<std::string> command{*executable};
    command.insert(command.end(), programArgs.begin(), programArgs.end());
    std::fflush(stdout);
    return runProcessIn(plan.projectDir, command);
}

int test(const std::vector<std::string>& args, TestRun& run) {
    refuseCrossTarget(args);
    std::string dir = projectDir(args);
    bool native = has(args, "--llvm");
    for (const BuildPlan& plan : plansFor(dir, args, true)) {
        for (const auto& [file, own] : plan.ownSources) {
            if (!hasTestBlock(own.source)) continue;
            std::string shown = Paths::relative(dir, file);
            Arena arena;
            Compiler compiler(plan.librariesFor(file));
            compiler.warningsAsErrors = plan.warningsAsErrors;
            compiler.tests = true;
            compiler.targets = {native && !run.list, false};
            CompileResult result = compiler.compile(arena, own.source, plan.release, false, plan.defines);
            if (!result.success) {
                run.fileError(shown, "compile error", run.azon ? result.errors : result.messages(shown, own.source));
                continue;
            }
            IrProgram& program = plan.release ? *result.optimizedIr : *result.ir;
            if (run.list) {
                run.discover(shown, program);
                continue;
            }
            std::vector<TestResult> outcomes;
            if (run.wasm) {
                outcomes = run.runWasm(program);
            } else if (native) {
                NativeTests selected = run.selectNative(program, result.llvm);
                if (const std::string* reason = result.backendErrors.get("llvm")) {
                    for (const auto& name : selected.names) outcomes.push_back(TestResult{name, false, "cannot run natively: " + *reason});
                } else {
                    outcomes = runTestsNatively(result.llvm, selected, linkArguments(plan), plan.release);
                }
            } else {
                outcomes = run.interpret(program);
            }
            for (const auto& outcome : outcomes) run.record(shown, outcome);
        }
    }
    return run.finish(true);
}

}  // namespace azora::ProjectCommands
