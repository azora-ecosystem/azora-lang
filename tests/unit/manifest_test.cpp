// AZON, `azora.azon` and `azora.lock` as PACKAGES_DIP §1, §2 and §4 describe
// them, and the path arithmetic package locations use.
#include "unit.h"

#include "packages/azon.h"
#include "packages/lockfile.h"
#include "packages/manifest.h"
#include "packages/package_host.h"

using namespace azora;

namespace {

Manifest manifest(const std::string& text) { return Manifest::parse("/p", "/p/azora.azon", text); }

/** Whether [text] is refused as a manifest. */
bool refused(const std::string& text) {
    try {
        manifest(text);
    } catch (const PackageError&) {
        return true;
    }
    return false;
}

Manifest::Dependency fromGit(const std::string& name, const std::string& url) {
    Manifest::Dependency dependency;
    dependency.name = name;
    dependency.git = url;
    return dependency;
}

Manifest::Dependency fromPath(const std::string& name, const std::string& path) {
    Manifest::Dependency dependency;
    dependency.name = name;
    dependency.path = path;
    return dependency;
}

std::vector<std::string> dependencyNames(const Manifest& m) {
    std::vector<std::string> names;
    for (const Manifest::Dependency& dependency : m.dependencies) names.push_back(dependency.name);
    return names;
}

const std::optional<std::string> none;

}  // namespace

TEST(azonReadsAnImplicitDocumentWithComments) {
    AzonValue doc = Azon::parse(trimIndent(R"(
        // a comment
        name: "demo"   // trailing comment
        count: 3
        ratio: -1.5e2
        on: true
        off: false
        none: null
        list: [ "a" "b", 3 ]
        nested: { key-with-dash: "x" }
        /* block
           comment */
    )"));
    EXPECT_EQ("demo", doc.get("name")->content);
    EXPECT_EQ("3", doc.get("count")->content);
    EXPECT_EQ("-1.5e2", doc.get("ratio")->content);
    EXPECT_EQ(true, doc.get("on")->truth);
    EXPECT_EQ(false, doc.get("off")->truth);
    EXPECT(doc.get("none")->kind == AzonValue::Kind::Null);
    EXPECT_EQ((size_t)3, doc.get("list")->elements.size());
    EXPECT_EQ("x", doc.get("nested")->get("key-with-dash")->content);
}

TEST(azonAcceptsJson) {
    AzonValue doc = Azon::parse(R"({ "project": { "name": "j", "version": "1.0.0" }, "dependencies": {} })");
    EXPECT_EQ("j", doc.get("project")->get("name")->content);
}

TEST(azonErrorsNameTheLine) {
    std::string message;
    try {
        Azon::parse("a: 1\nb: {\n  c: \n");
    } catch (const AzonError& error) {
        message = error.message;
    }
    EXPECT(startsWith(message, "line "));
}

TEST(azonQuotesWhatItCannotLeaveBare) {
    EXPECT_EQ("\"a\\\"b\"", Azon::quote("a\"b"));
    EXPECT_EQ("plain-key", Azon::key("plain-key"));
    EXPECT_EQ("\"has space\"", Azon::key("has space"));
}

TEST(aProjectTakesItsDefaults) {
    Manifest m = manifest("project: { name: \"game\" }");
    EXPECT_EQ("game", m.unit()->name);
    EXPECT_EQ("0.0.0", m.unit()->version);
    EXPECT_EQ("main.az", m.unit()->entry);
    EXPECT_EQ("src", m.unit()->src);
    EXPECT(!m.pkg);
    EXPECT(m.dependencies.empty());
}

TEST(profilesSelectDeclaredBooleanFeatures) {
    Manifest m = manifest(R"(features: { fast: false } profiles: { ci: { release: true features: ["fast"] } })");
    EXPECT(!*m.features.get("fast"));
    EXPECT(m.profiles.get("ci")->release);
    EXPECT_EQ("fast", m.profiles.get("ci")->features.at(0));
    EXPECT(refused("features: { fast: 1 }"));
    EXPECT(refused("features: { bad-name: true }"));
    EXPECT(refused("profiles: { debug: { release: true } }"));
    EXPECT(refused(R"(profiles: { ci: { release: false features: ["typo"] } })"));
}

TEST(aPackageNamesItsModuleAndWhatItLinks) {
    Manifest m = manifest(
        "package: { name: \"gfx\" version: \"0.2.0\" module: \"lib.gfx\" }\n"
        "native: { frameworks: [ \"Metal\" ] libs: [ \"objc\" ] sources: [ \"shim.c\" ] }");
    EXPECT_EQ(std::optional<std::string>("lib.gfx"), m.pkg->module);
    EXPECT_EQ((std::vector<std::string>{"Metal"}), m.native.frameworks);
    EXPECT_EQ((std::vector<std::string>{"objc"}), m.native.libs);
    EXPECT_EQ((std::vector<std::string>{"shim.c"}), m.native.sources);
}

TEST(aWorkspacesNamelessPackageIsMetadata) {
    Manifest m = manifest("workspace: { name: \"engine\" }\nmembers: [ \"packages/a\" \"packages/b\" ]\npackage: { authors: [ \"Azora\" ] }");
    EXPECT(m.isWorkspace());
    EXPECT(m.unit() == nullptr);
    EXPECT_EQ((std::vector<std::string>{"packages/a", "packages/b"}), m.members);
}

TEST(dependenciesNeedOneSourceAndOneReference) {
    EXPECT(refused("project: { name: \"p\" }\ndependencies: { a: { } }"));
    EXPECT(refused("project: { name: \"p\" }\ndependencies: { a: { path: \"x\" git: \"y\" } }"));
    EXPECT(refused("project: { name: \"p\" }\ndependencies: { a: { git: \"y\" tag: \"v1\" branch: \"main\" } }"));
    EXPECT(refused("project: { name: \"p\" }\npackage: { name: \"q\" }"));
    Manifest m = manifest("project: { name: \"p\" }\ndependencies: { a: { git: \"https://example.org/a.git\" tag: \"v1\" } }");
    EXPECT_EQ("tag:v1", m.dependencies.at(0).reference());
    Manifest::Dependency dependency = fromGit("b", "u");
    EXPECT_EQ("default", dependency.reference());
    dependency.rev = "abc";
    EXPECT_EQ("rev:abc", dependency.reference());
    dependency.rev.reset();
    dependency.branch = "dev";
    EXPECT_EQ("branch:dev", dependency.reference());
}

TEST(addingADependencyKeepsTheRestOfTheFile) {
    std::string text = trimIndent(R"(
        // my game
        project: { name: "game" }
        dependencies: {
            // drawing
            gfx: { path: "../gfx" }
        }
    )") + "\n";
    Manifest::Dependency audio = fromGit("audio", "https://example.org/audio.git");
    audio.tag = "v2";
    std::string added = manifest(text).withDependency(audio);
    EXPECT_EQ(trimIndent(R"(
        // my game
        project: { name: "game" }
        dependencies: {
            // drawing
            gfx: { path: "../gfx" }
            audio: { git: "https://example.org/audio.git" tag: "v2" }
        }
    )") + "\n", added);
    std::string removed = manifest(added).withoutDependency("gfx");
    EXPECT_EQ(trimIndent(R"(
        // my game
        project: { name: "game" }
        dependencies: {
            // drawing
            audio: { git: "https://example.org/audio.git" tag: "v2" }
        }
    )") + "\n", removed);
    EXPECT_EQ(removed, manifest(removed).withoutDependency("missing"));
}

TEST(addingReplacesADependencyOfTheSameName) {
    std::string text = "project: { name: \"game\" }\ndependencies: {\n    gfx: { path: \"../gfx\" }\n}\n";
    Manifest replaced = manifest(manifest(text).withDependency(fromPath("gfx", "../gfx2")));
    EXPECT_EQ((std::vector<std::string>{"gfx"}), dependencyNames(replaced));
    EXPECT_EQ(std::optional<std::string>("../gfx2"), replaced.dependencies.at(0).path);
    EXPECT_EQ(none, replaced.dependencies.at(0).git);
}

TEST(addingCreatesTheDependenciesBlock) {
    EXPECT_EQ("project: { name: \"game\" }\n\ndependencies: {\n    gfx: { path: \"../gfx\" }\n}\n",
              manifest("project: { name: \"game\" }\n").withDependency(fromPath("gfx", "../gfx")));
    std::string json = manifest("{ \"project\": { \"name\": \"game\" } }").withDependency(fromPath("gfx", "../gfx"));
    EXPECT_EQ((std::vector<std::string>{"gfx"}), dependencyNames(manifest(json)));
}

TEST(theLockfileReadsBackWhatItWrites) {
    Lockfile lock;
    lock.packages = {{"b", "1.0.0", "git", "", "https://example.org/b.git", "tag:v1", "0123456789abcdef0123456789abcdef01234567"},
                     {"a", "0.1.0", "path", "../a", std::nullopt, std::nullopt, std::nullopt}};
    std::string text = lock.render();
    EXPECT_IN("version: 1", text);
    // Sorted by name, so the file does not churn with resolution order.
    EXPECT(text.find("name: \"a\"") < text.find("name: \"b\""));
    std::vector<Lockfile::Locked> sorted = {lock.packages[1], lock.packages[0]};
    EXPECT(sorted == Lockfile::parse("azora.lock", text).packages);
    bool versionRefused = false;
    try {
        Lockfile::parse("azora.lock", "version: 2\npackages: []");
    } catch (const PackageError&) {
        versionRefused = true;
    }
    EXPECT(versionRefused);
}

TEST(pathsAreRelativeBothWays) {
    EXPECT_EQ("../b/c", Paths::relative("/x/a", "/x/b/c"));
    EXPECT_EQ(".", Paths::relative("/x/a", "/x/a"));
    EXPECT_EQ("a/b", Paths::relative("/", "/a/b"));
    EXPECT_EQ("/x/y", Paths::join("/x/", "y"));
    EXPECT_EQ("/abs", Paths::join("/x", "/abs"));
    EXPECT_EQ("/x", Paths::parent("/x/y"));
    EXPECT_EQ("/", Paths::parent("/x"));
}

TEST(windowsPathsPreserveDriveAndNetworkRoots) {
    EXPECT_EQ("C:/", Paths::parent("C:/Projects"));
    EXPECT_EQ("C:/", Paths::parent("C:/"));
    EXPECT_EQ("C:/Space Here/src/main.az", Paths::join("C:/Space Here", "src\\main.az"));
    EXPECT_EQ("D:/lib", Paths::join("C:/Projects", "D:\\lib"));
    EXPECT_EQ("../lib", Paths::relative("C:/Projects/app", "c:/projects/lib"));
    EXPECT_EQ("D:/lib", Paths::relative("C:/Projects/app", "D:/lib"));
    EXPECT_EQ("//server/share", Paths::parent("//server/share/work"));
    EXPECT_EQ("//server/share", Paths::parent("//server/share"));
    EXPECT_EQ("//server/other/lib", Paths::relative("//server/share/work", "//server/other/lib"));
}
