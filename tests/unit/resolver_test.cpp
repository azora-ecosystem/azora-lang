// Resolution, the lockfile, workspaces and build plans (PACKAGES_DIP §3-§5) on
// real directories, and git dependencies on real repositories made for the
// test. The cache is a fresh directory per test: a clean machine.
#include "unit.h"

#include "backend/ir_interpreter.h"
#include "base/fs.h"
#include "base/process.h"
#include "base/text.h"
#include "driver/compiler.h"
#include "packages/package_host.h"
#include "packages/resolver.h"
#include "packages/vendor.h"

#include <algorithm>
#include <cstdlib>
#include <set>
#ifdef _WIN32
#include "base/windows_fs.h"
static int unsetenv(const char* key) {return _putenv_s(key,"");}
#endif

using namespace azora;

namespace azora {
// For EXPECT_EQ's messages.
static std::ostream& operator<<(std::ostream& out, const Lockfile::Locked& locked) {
    return out << locked.name << " " << locked.version << " " << locked.source << " " << locked.path << " " << locked.url.value_or("-") << " "
               << locked.reference.value_or("-") << " " << locked.rev.value_or("-");
}
}  // namespace azora

namespace {

/** An environment variable set for as long as this lives. */
struct Environment {
    Environment(const char* name, const std::string& value) : name(name), before(envVar(name)) { setenv(name, value.c_str(), 1); }
    ~Environment() {
        if (before) {
            setenv(name, before->c_str(), 1);
        } else {
            unsetenv(name);
        }
    }
    const char* name;
    std::optional<std::string> before;
};

const char* const PRINT_WORD = "import std.io\nimport lib.words\n\nfunc main() {\n    println(word())\n}";

/** A directory of packages, with the cache and git's configuration kept inside it. */
struct Place {
    std::string root = PackageHost::canonical(createTemporaryDirectory("azora-packages").value());
    std::string cache = root + "/cache";
    Environment home{"AZORA_HOME", cache};
    Environment global{"GIT_CONFIG_GLOBAL", "/dev/null"};
    Environment system{"GIT_CONFIG_NOSYSTEM", "1"};

    ~Place() { removeAll(root); }

    std::string dir(const std::string& path) const { return root + "/" + path; }
    void write(const std::string& path, const std::string& text) const { writeFile(dir(path), text + "\n"); }

    /** A package [name] whose one module [module] declares `func <function>(): String = "<value>"`. */
    void library(const std::string& at, const std::string& name, const std::string& module, const std::string& function, const std::string& value,
                 const std::string& extra = "") const {
        write(at + "/azora.azon", "package: { name: \"" + name + "\" version: \"1.0.0\" module: \"" + module + "\" }\n" + extra);
        write(at + "/src/" + substringAfterLast(module, ".") + ".az", "module " + module + "\n\nfunc " + function + "(): String = \"" + value + "\"");
    }

    void project(const std::string& at, const std::string& dependencies, const std::string& main) const {
        write(at + "/azora.azon", "project: { name: \"app\" version: \"0.1.0\" }\ndependencies: {\n" + dependencies + "\n}");
        write(at + "/src/main.az", main);
    }

    PackageResolver::Resolution resolve(const std::string& path, bool update = false) const {
        return PackageResolver([](const std::string&) {}).resolve(dir(path), update);
    }

    /** Why the project at [path] does not resolve. */
    std::string refusal(const std::string& path) const {
        try {
            resolve(path);
        } catch (const PackageError& error) {
            return error.message;
        }
        return "";
    }

    // -- Repositories --------------------------------------------------------------------

    std::string git(const std::string& at, std::vector<std::string> arguments) const {
        std::vector<std::string> command = {"git", "-c", "user.name=azora-test", "-c", "user.email=test@example.invalid",
                                            "-c", "commit.gpgsign=false", "-c", "tag.gpgsign=false"};
        command.insert(command.end(), arguments.begin(), arguments.end());
        ProcessOutput output = captureProcess(command, at);
        if (output.status != 0) unit::failed(__FILE__, __LINE__, "git failed: " + output.output);
        return trim(output.output);
    }

    std::string commitAll(const std::string& repository, const std::string& message) const {
        git(repository, {"add", "-A"});
        git(repository, {"commit", "--quiet", "-m", message});
        return git(repository, {"rev-parse", "HEAD"});
    }

    /** A repository holding the package `words` whose `word()` says [value]; answers its directory. */
    std::string wordsRepository(const std::string& value) const {
        library("origin/words", "words", "lib.words", "word", value);
        std::string repository = dir("origin/words");
        git(repository, {"init", "--quiet", "-b", "main"});
        commitAll(repository, "words " + value);
        return repository;
    }

    std::string setWord(const std::string& repository, const std::string& value) const {
        writeFile(repository + "/src/words.az", "module lib.words\n\nfunc word(): String = \"" + value + "\"\n");
        return commitAll(repository, "words " + value);
    }
};

std::string joinLines(const std::vector<std::string>& lines) {
    std::string out;
    for (const std::string& line : lines) out += line + "\n";
    return out;
}

/** Compiles the plan's entry and runs it. */
std::string runPlan(const BuildPlan& plan) {
    if (!plan.entryPath) return "not a project";
    Arena arena;
    Compiler compiler(plan.librariesFor(*plan.entryPath));
    CompileResult result = compiler.compile(arena, plan.ownSources.get(*plan.entryPath)->source);
    if (!result.success) return joinLines(result.errors);
    return IrInterpreter().interpret(*result.ir);
}

std::vector<std::string> names(const std::vector<PackageResolver::Resolved>& packages) {
    std::vector<std::string> out;
    for (const PackageResolver::Resolved& package : packages) out.push_back(package.name);
    return out;
}

Lockfile::Locked locked(const std::string& name, const std::string& version, const std::string& source, const std::string& path,
                        std::optional<std::string> url = std::nullopt, std::optional<std::string> reference = std::nullopt,
                        std::optional<std::string> rev = std::nullopt) {
    return Lockfile::Locked{name, version, source, path, std::move(url), std::move(reference), std::move(rev)};
}

using Strings = std::vector<std::string>;

}  // namespace

// -- Path dependencies -------------------------------------------------------------------

TEST(pathDependenciesResolveTransitivelyAndBuild) {
    Place place;
    place.library("libs/words", "words", "lib.words", "word", "world");
    place.write("libs/greet/azora.azon",
                "package: { name: \"greet\" version: \"2.0.0\" module: \"lib.greet\" }\ndependencies: { words: { path: \"../words\" } }");
    place.write("libs/greet/src/greet.az", "module lib.greet\n\nimport lib.words\n\nfunc greeting(): String = \"Hello, \" + word()");
    place.project("app", "    greet: { path: \"../libs/greet\" }", "import std.io\nimport lib.greet\n\nfunc main() {\n    println(greeting())\n}");

    PackageResolver::Resolution resolution = place.resolve("app");
    // Dependencies come before what depends on them.
    EXPECT_EQ((Strings{"words", "greet"}), names(resolution.packages));
    EXPECT_EQ((std::vector<Lockfile::Locked>{locked("words", "1.0.0", "path", "../libs/words"), locked("greet", "2.0.0", "path", "../libs/greet")}),
              resolution.lock.packages);
    BuildPlan plan = BuildPlan::of(resolution);
    std::set<std::string> paths;
    for (const LibrarySource& source : plan.dependencySources) paths.insert(source.path);
    EXPECT((paths == std::set<std::string>{"lib/words/words.az", "lib/greet/greet.az"}));
    EXPECT_EQ("Hello, world", runPlan(plan));
}

TEST(aCycleIsAnError) {
    Place place;
    place.write("a/azora.azon", "package: { name: \"a\" module: \"a\" }\ndependencies: { b: { path: \"../b\" } }");
    place.write("b/azora.azon", "package: { name: \"b\" module: \"b\" }\ndependencies: { a: { path: \"../a\" } }");
    place.project("app", "    a: { path: \"../a\" }", "func main() {}");
    EXPECT_IN("dependency cycle: app -> a -> b -> a", place.refusal("app"));
}

TEST(twoPackagesOfOneNameAreAnError) {
    Place place;
    place.library("one/util", "util", "one.util", "f", "1");
    place.library("two/util", "util", "two.util", "f", "2");
    place.write("mid/azora.azon", "package: { name: \"mid\" module: \"mid\" }\ndependencies: { util: { path: \"../two/util\" } }");
    place.project("app", "    util: { path: \"../one/util\" }\n    mid: { path: \"../mid\" }", "func main() {}");
    EXPECT_IN("two packages are named 'util'", place.refusal("app"));
}

TEST(aDependencyMustBeThePackageItNames) {
    Place place;
    place.library("libs/words", "words", "lib.words", "word", "w");
    place.project("app", "    letters: { path: \"../libs/words\" }", "func main() {}");
    EXPECT_IN("dependency 'letters' is the package 'words'", place.refusal("app"));
}

TEST(aMissingEntryIsNamed) {
    Place place;
    place.write("app/azora.azon", "project: { name: \"app\" entry: \"start.az\" }");
    place.write("app/src/main.az", "func main() {}");
    PackageResolver::Resolution resolution = place.resolve("app");
    std::string message;
    try {
        BuildPlan::of(resolution);
    } catch (const PackageError& error) {
        message = error.message;
    }
    EXPECT_IN("src/start.az does not exist", message);
}

TEST(aPlanLinksWhatEveryPackageLinks) {
    Place place;
    place.library("libs/gfx", "gfx", "lib.gfx", "f", "x", "native: { frameworks: [ \"Metal\" ] libs: [ \"objc\" ] sources: [ \"shim/gfx.c\" ] }");
    place.write("libs/gfx/shim/gfx.c", "int gfx_shim(void) { return 0; }");
    place.write("app/azora.azon",
                "project: { name: \"app\" }\ndependencies: { gfx: { path: \"../libs/gfx\" } }\nnative: { frameworks: [ \"Metal\" \"AppKit\" ] }");
    place.write("app/src/main.az", "func main() {}");
    BuildPlan plan = BuildPlan::of(place.resolve("app"));
    auto listed = [](const OrderedSet<std::string>& set) { return Strings(set.begin(), set.end()); };
    EXPECT_EQ((Strings{"Metal", "AppKit"}), listed(plan.frameworks));
    EXPECT_EQ((Strings{"objc"}), listed(plan.libs));
    EXPECT_EQ((Strings{place.dir("libs/gfx/shim/gfx.c")}), listed(plan.cSources));
}

TEST(aPackagePlanChecksEachSourceWithTheOthers) {
    Place place;
    place.write("libs/two/azora.azon", "package: { name: \"two\" module: \"lib.two\" }");
    place.write("libs/two/src/two.az", "module lib.two\n\nexposed import lib.two.part\n\nfunc both(): String = part() + part()");
    place.write("libs/two/src/part.az", "module lib.two.part\n\nfunc part(): String = \"p\"");
    BuildPlan plan = BuildPlan::of(place.resolve("libs/two"));
    EXPECT(plan.isPackage);
    EXPECT(!plan.entryPath);
    EXPECT_EQ((size_t)2, plan.ownSources.size());
    for (const auto& [file, own] : plan.ownSources.entries) {
        std::vector<LibrarySource> libraries = plan.librariesFor(file);
        EXPECT(std::none_of(libraries.begin(), libraries.end(), [&own = own](const LibrarySource& library) { return library.path == own.path; }));
        Arena arena;
        CompileResult result = Compiler(libraries).compile(arena, own.source);
        EXPECT_EQ("", joinLines(result.errors));
    }
}

// -- Workspaces --------------------------------------------------------------------------

static void makeWorkspace(const Place& place) {
    place.write("ws/workspace.azon",
                "workspace: { name: \"ws\" }\nmembers: [ \"packages/core\" \"packages/ui\" ]\npackage: { license: \"Apache-2.0\" }");
    place.library("ws/packages/core", "core", "ws.core", "core", "c");
    place.write("ws/packages/ui/package.azon", "package: { name: \"ui\" module: \"ws.ui\" }\ndependencies: { core: { path: \"../core\" } }");
    place.write("ws/packages/ui/src/ui.az", "module ws.ui\n\nimport ws.core\n\nfunc ui(): String = core() + \"u\"");
}

TEST(aWorkspaceResolvesItsMembersAgainstOneLockfile) {
    Place place;
    makeWorkspace(place);
    PackageResolver::Workspace workspace = PackageResolver([](const std::string&) {}).resolveWorkspace(place.dir("ws"), false);
    Strings members;
    for (const PackageResolver::Resolution& member : workspace.members) members.push_back(member.project.unit()->name);
    EXPECT_EQ((Strings{"core", "ui"}), members);
    EXPECT_EQ((std::vector<Lockfile::Locked>{locked("core", "1.0.0", "path", "packages/core")}), workspace.lock.packages);
}

TEST(aMemberFindsItsWorkspace) {
    Place place;
    makeWorkspace(place);
    PackageResolver resolver([](const std::string&) {});
    EXPECT_EQ(std::optional<std::string>(place.dir("ws")), resolver.enclosingWorkspace(place.dir("ws/packages/ui")));
    place.library("elsewhere", "elsewhere", "elsewhere", "f", "x");
    EXPECT_EQ(std::optional<std::string>(), resolver.enclosingWorkspace(place.dir("elsewhere")));
}

TEST(membersMustAgreeOnASharedPackage) {
    Place place;
    place.write("ws/workspace.azon", "workspace: { name: \"ws\" }\nmembers: [ \"a\" \"b\" ]");
    place.library("one/util", "util", "one.util", "f", "1");
    place.library("two/util", "util", "two.util", "f", "2");
    place.write("ws/a/azora.azon", "package: { name: \"a\" module: \"a\" }\ndependencies: { util: { path: \"../../one/util\" } }");
    place.write("ws/b/azora.azon", "package: { name: \"b\" module: \"b\" }\ndependencies: { util: { path: \"../../two/util\" } }");
    std::string message;
    try {
        PackageResolver([](const std::string&) {}).resolveWorkspace(place.dir("ws"), false);
    } catch (const PackageError& error) {
        message = error.message;
    }
    EXPECT_IN("workspace members resolve 'util' differently", message);
}

// -- Git dependencies --------------------------------------------------------------------

TEST(aGitDependencyBuildsOnACleanMachine) {
    Place place;
    std::string repository = place.wordsRepository("first");
    std::string url = "file://" + repository;
    std::string first = place.git(repository, {"rev-parse", "HEAD"});
    place.git(repository, {"tag", "v1"});
    place.setWord(repository, "second");
    place.project("app", "    words: { git: \"" + url + "\" tag: \"v1\" }", PRINT_WORD);

    EXPECT(!pathExists(place.cache));
    PackageResolver::Resolution resolution = place.resolve("app");
    EXPECT_EQ((std::vector<Lockfile::Locked>{locked("words", "1.0.0", "git", "", url, "tag:v1", first)}), resolution.lock.packages);
    EXPECT_EQ("first", runPlan(BuildPlan::of(resolution)));
}

TEST(theLockfileHoldsABranchUntilUpdate) {
    Place place;
    std::string repository = place.wordsRepository("first");
    place.project("app", "    words: { git: \"file://" + repository + "\" branch: \"main\" }", PRINT_WORD);
    PackageResolver::Resolution pinned = place.resolve("app");
    writeFile(place.dir("app/azora.lock"), pinned.lock.render());

    std::string second = place.setWord(repository, "second");
    PackageResolver::Resolution again = place.resolve("app");
    // A locked commit is used while the manifest asks for the same thing.
    EXPECT_EQ(pinned.lock.packages, again.lock.packages);
    EXPECT_EQ("first", runPlan(BuildPlan::of(again)));

    PackageResolver::Resolution updated = place.resolve("app", true);
    EXPECT_EQ(std::optional<std::string>(second), updated.lock.packages.at(0).rev);
    EXPECT_EQ("second", runPlan(BuildPlan::of(updated)));
}

TEST(changingTheReferenceResolvesAnew) {
    Place place;
    std::string repository = place.wordsRepository("first");
    std::string url = "file://" + repository;
    std::string first = place.git(repository, {"rev-parse", "HEAD"});
    place.project("app", "    words: { git: \"" + url + "\" }", PRINT_WORD);
    writeFile(place.dir("app/azora.lock"), place.resolve("app").lock.render());
    place.setWord(repository, "second");
    place.write("app/azora.azon", "project: { name: \"app\" }\ndependencies: {\n    words: { git: \"" + url + "\" rev: \"" + first + "\" }\n}");
    PackageResolver::Resolution resolution = place.resolve("app");
    EXPECT_EQ(std::optional<std::string>("rev:" + first), resolution.lock.packages.at(0).reference);
    EXPECT_EQ(std::optional<std::string>(first), resolution.lock.packages.at(0).rev);
}

TEST(aGitDependencyCanBeAWorkspaceMember) {
    Place place;
    place.write("origin/engine/workspace.azon", "workspace: { name: \"engine\" }\nmembers: [ \"packages/core\" \"packages/ui\" ]");
    place.library("origin/engine/packages/core", "core", "eng.core", "core", "c");
    place.write("origin/engine/packages/ui/package.azon", "package: { name: \"ui\" module: \"eng.ui\" }\ndependencies: { core: { path: \"../core\" } }");
    place.write("origin/engine/packages/ui/src/ui.az", "module eng.ui\n\nimport eng.core\n\nfunc ui(): String = core() + \"-ui\"");
    std::string repository = place.dir("origin/engine");
    place.git(repository, {"init", "--quiet", "-b", "main"});
    std::string rev = place.commitAll(repository, "engine");
    std::string url = "file://" + repository;
    place.project("app", "    ui: { git: \"" + url + "\" }\n    core: { git: \"" + url + "\" }",
                  "import std.io\nimport eng.ui\n\nfunc main() {\n    println(ui())\n}");

    PackageResolver::Resolution resolution = place.resolve("app");
    std::vector<Lockfile::Locked> packages = resolution.lock.packages;
    std::sort(packages.begin(), packages.end(), [](const Lockfile::Locked& a, const Lockfile::Locked& b) { return a.name < b.name; });
    EXPECT_EQ((std::vector<Lockfile::Locked>{locked("core", "1.0.0", "git", "packages/core", url, "default", rev),
                                             locked("ui", "0.0.0", "git", "packages/ui", url, "default", rev)}),
              packages);
    // Two packages of one repository share one checkout.
    EXPECT_EQ((size_t)1, listDirectory(place.cache + "/git/checkouts").size());
    EXPECT_EQ("c-ui", runPlan(BuildPlan::of(resolution)));
}

TEST(aGitPackageMayNotReachOutOfItsRepository) {
    Place place;
    place.library("outside", "outside", "outside", "f", "x");
    place.write("origin/leaky/azora.azon", "package: { name: \"leaky\" module: \"leaky\" }\ndependencies: { outside: { path: \"../../outside\" } }");
    place.write("origin/leaky/src/leaky.az", "module leaky\n\nfunc g(): String = \"g\"");
    std::string repository = place.dir("origin/leaky");
    place.git(repository, {"init", "--quiet", "-b", "main"});
    place.commitAll(repository, "leaky");
    place.project("app", "    leaky: { git: \"file://" + repository + "\" }", "func main() {}");
    EXPECT_IN("'outside' leaves the repository", place.refusal("app"));
}

TEST(gitFailuresAreNamed) {
    Place place;
    std::string url = "file://" + place.wordsRepository("first");
    place.project("app", "    words: { git: \"" + url + "\" tag: \"v9\" }", PRINT_WORD);
    EXPECT_IN("git rev-parse failed for words (tag:v9) in " + url, place.refusal("app"));

    place.project("app", "    letters: { git: \"" + url + "\" }", PRINT_WORD);
    EXPECT_IN("has no package named 'letters'", place.refusal("app"));

    place.project("app", "    words: { git: \"file://" + place.dir("nowhere") + "\" }", PRINT_WORD);
    EXPECT(!place.refusal("app").empty());
    EXPECT(!listDirectory(place.cache + "/git/db").empty());
}

TEST(offlineResolutionNeverOpensTheOrigin) {
    Place place;
    auto repository = place.wordsRepository("cached");
    place.project("app", "words: { git: \"file://" + repository + "\" branch: \"main\" }", PRINT_WORD);
    std::vector<std::string> actions;
    PackageResolver offline([&](const std::string& action) { actions.push_back(action); }, {.offline = true});
    std::string error;
    try {
        offline.resolve(place.dir("app"), false);
    } catch (const PackageError& failure) {
        error = failure.message;
    }
    EXPECT_IN("--offline", error);
    EXPECT(actions.empty());
    EXPECT(!pathExists(place.cache));

    auto pinned = place.resolve("app");
    renamePath(repository, place.dir("moved"));
    auto cached = offline.resolve(place.dir("app"), false);
    EXPECT_EQ(pinned.lock.packages, cached.lock.packages);
    writeFile(place.dir("app/azora.lock"), pinned.lock.render());
    PackageResolver both([](const std::string&) {}, {.offline = true, .locked = true});
    EXPECT_EQ(pinned.lock.packages, both.resolve(place.dir("app"), false).lock.packages);

    pinned.lock.packages[0].rev = std::string(40, '1');
    writeFile(place.dir("app/azora.lock"), pinned.lock.render());
    error.clear();
    try {
        both.resolve(place.dir("app"), false);
    } catch (const PackageError& failure) {
        error = failure.message;
    }
    EXPECT_IN("missing cached commit", error);
}

TEST(lockedResolutionNeedsTheCompleteCurrentGraph) {
    Place place;
    place.library("words", "words", "lib.words", "word", "hi");
    place.project("app", "words: { path: \"../words\" }", PRINT_WORD);
    PackageResolver locked([](const std::string&) {}, {.locked = true});
    auto failure = [&]() -> std::string {
        try {
            locked.resolve(place.dir("app"), false);
        } catch (const PackageError& error) {
            return error.message;
        }
        return "";
    };
    EXPECT_IN("--locked requires", failure());
    const std::string original = "// retained\n" + place.resolve("app").lock.render();
    writeFile(place.dir("app/azora.lock"), original);
    EXPECT_EQ("", failure());
    place.project("app", "", "func main() {}");
    EXPECT_IN("would change", failure());
    EXPECT_EQ(original, readFile(place.dir("app/azora.lock")));
}

TEST(vendoredGitPackageRunsWithoutTheOriginAndCache) {
    Place place;
    auto repository = place.wordsRepository("snapshot");
    place.project("app", "words: { git: \"file://" + repository + "\" }", PRINT_WORD);
    auto app = place.dir("app");
    auto resolved = place.resolve("app");
    writeFile(app + "/azora.lock", resolved.lock.render());
    Vendor::create(app, resolved.lock, {resolved});
    Vendor::create(app, resolved.lock, {resolved});
    renamePath(repository, place.dir("moved"));
    renamePath(place.cache, place.dir("absent"));
    PackageResolver vendored([](const std::string&) { EXPECT(false); }, {.vendored = true});
    auto snapshot = vendored.resolve(app, false);
    EXPECT_EQ(resolved.lock.packages, snapshot.lock.packages);
    EXPECT_EQ("snapshot", runPlan(BuildPlan::of(snapshot)));
    EXPECT(!pathExists(place.cache));
    writeFile(app + "/vendor/packages/words/src/words.az", "edited");
    std::string message;
    try {
        vendored.resolve(app, false);
    } catch (const PackageError& error) {
        message = error.message;
    }
    EXPECT_IN("vendored files have changed", message);
}

TEST(vendorProtectsExistingFilesAndRejectsEscapingNames) {
    Place place;
    place.write("app/vendor/user.txt", "keep");
    bool refused = false;
    try {
        Vendor::create(place.dir("app"), {}, {});
    } catch (const PackageError&) {
        refused = true;
    }
    EXPECT(refused);
    EXPECT_EQ("keep\n", readFile(place.dir("app/vendor/user.txt")));
    for (const auto& name : {".", "..", "a/b", "/absolute", "a\\b"}) {
        refused = false;
        try {
            Vendor::location(place.root, name);
        } catch (const PackageError&) {
            refused = true;
        }
        EXPECT(refused);
    }
}
