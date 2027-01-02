// The standard library is a file tree the user can point at, replace and read:
// which tree answers, what it refuses, and that a new one replaces the old; and
// the listing of what its stable surface is.
#include "unit.h"

#include "base/fs.h"
#include "driver/compiler.h"
#include "frontend/ast_validator.h"
#include "frontend/lexer.h"
#include "frontend/parser.h"
#include "semantic/serialization_deriver.h"
#include "stdlib/az_stdlib.h"
#include "stdlib/std_surface.h"
#include "stdlib/stdlib_injector.h"

#include <algorithm>
#include <set>

using namespace azora;

namespace {

/** Makes standard library trees to point the compiler at, and puts the default one back. */
struct Trees {
    ~Trees() {
        AzStdlib::setOverrideRoot(std::nullopt);
        AzStdlib::invalidate();
        AzStdlib::loadPrograms();
        for (const std::string& root : made) removeAll(root);
    }

    /** A minimal package with `package.azon` beside its `std/` source root; points the compiler at it. */
    std::string use(const std::string& body = "", const std::string& version = AzStdlib::bundleVersion(),
                    const std::string& name = AzStdlib::bundlePackageName(), bool manifest = true) {
        std::string root = createTemporaryDirectory("azstd").value();
        made.push_back(root);
        if (manifest) writeFile(root + "/package.azon", "package: { name: \"" + name + "\" version: \"" + version + "\" }\n");
        writeFile(root + "/std/core.az", "module std.core\n" + body);
        AzStdlib::setOverrideRoot(root + "/std");
        return root + "/std";
    }

    /** Why the tree pointed at is refused. */
    static std::string refusal() {
        return unit::failureOf([] { AzStdlib::tree(); }).value_or("");
    }

    std::vector<std::string> made;
};

std::string marker(const std::string& name) { return "scope std {\n    func " + name + "(): Int { return 7 }\n}\n"; }

std::vector<std::string> paths(const std::vector<StdlibFile>& files) {
    std::vector<std::string> out;
    for (const StdlibFile& file : files) out.push_back(file.path);
    std::sort(out.begin(), out.end());
    return out;
}

/** The listing's lines for a module of its own, less the header. */
std::vector<std::string> surface(const std::string& text) {
    std::string listing = StdSurface::survey({{"demo.az", trimIndent(text)}}).listing;
    EXPECT(startsWith(listing, StdSurface::HEADER));
    std::vector<std::string> out;
    for (const std::string& line : split(listing.substr(std::string(StdSurface::HEADER).size()), "\n")) {
        if (!isBlank(line)) out.push_back(line);
    }
    return out;
}

}  // namespace

TEST(reflectionRejectsUnknownPropertiesBeforeUnrollingEmptyLoops) {
    Arena arena;
    CompileResult result = Compiler().compile(arena, R"(
        import std.reflection
        annot @Step for (.Func) {}
        func main() {
            inline for S in reflect<*>.withAnnot<Step> {
                fin line = reflect<S>.declLnie
            }
        }
    )", false);
    EXPECT(!result.success);
    EXPECT_IN("unknown bridge property 'std.reflection.Reflected.declLnie'", join(result.errors, "\n"));
}

TEST(onlyTheActiveStandardLibraryCanDeclareCompilerProperties) {
    const auto files = AzStdlib::tree().files;
    Trees trees;
    const auto root = trees.use();
    for (const auto& file : files) {
        std::string source = file.source;
        if (file.path == "core.az") {
            source = replaceAll(source, "bridge prop &.name: String", "prop &.name: String {}");
            source = replaceAll(source, "bridge prop &.value: V", "bridge prop &.value: Int");
        }
        if (file.path == "reflection.az") {
            source = replaceAll(source, "&.declLine: Int", "&.otherLine: Int");
            source = replaceAll(source, "&.declColumn: Int", "&.declColumn: String");
        }
        writeFile(root + "/" + file.path, source);
    }
    auto rejected = [](const std::string& code, const std::string& expected) {
        Arena arena;
        CompileResult result = Compiler().compile(arena, code, false);
        EXPECT(!result.success);
        EXPECT_IN(expected, join(result.errors, "\n"));
    };
    rejected("enum E { A }\nfunc main() { fin x: E = .A\n fin n = x.name }", "unknown bridge property 'std.core.Enum.name'");
    rejected("enum E { A }\nfunc main() { inline fin n = E.A.name }", "unknown bridge property 'std.core.Enum.name'");
    rejected("enum E: Int { A(1) }\nfunc main() { fin x: E = .A\n fin n = x.value }", "incompatible bridge property 'std.core.ValuedEnum.value'");
    const std::string query = R"(
        import std.reflection
        annot @Step for (.Func) {}
        @Step
        func step() {}
        func main() {
            inline for S in reflect<*>.withAnnot<Step> {
                fin n = reflect<S>.FIELD
            }
        }
    )";
    rejected(replaceAll(query, "FIELD", "declLine"), "unknown bridge property 'std.reflection.Reflected.declLine'");
    rejected(replaceAll(query, "FIELD", "declColumn"), "incompatible bridge property 'std.reflection.Reflected.declColumn'");
}

TEST(thePackageManifestReaderIgnoresCommentsAndOtherObjects) {
    std::optional<StdlibPackageManifest> manifest = parseStdlibPackageManifest(trimIndent(R"(
        // The std package owns its version.
        package: {
            name: "std"
            metadata: { channel: "development" }
            version: "0.1.0-dev.1"
        }
        dependencies: { local: { path: "../local" } }
    )"));
    EXPECT_EQ("std", manifest->name);
    EXPECT_EQ("0.1.0-dev.1", manifest->version);
}

TEST(aNamedTreeIsReadRatherThanTheBundle) {
    Trees trees;
    trees.use(marker("vendoredMarker"));
    const StdlibTree& tree = AzStdlib::tree();
    EXPECT_EQ("explicit override", tree.origin);
    EXPECT_EQ((std::vector<std::string>{"core.az"}), paths(tree.files));
    EXPECT_IN("vendoredMarker", tree.files.at(0).source);
}

TEST(theBundledTreeIsUsedWhenNoDiskRootAnswers) {
    StdlibTree tree = AzStdlib::resolve({});
    EXPECT_EQ("bundled with the compiler", tree.origin);
    EXPECT_EQ(AzStdlib::bundleVersion(), tree.version);
    EXPECT(tree.files.size() > 1);
    for (const auto& file : tree.files) EXPECT(file.path != "parallelism/thread.az");
    EXPECT_EQ(tree.files.size(), AzStdlib::parse(tree, true).size());
}

TEST(theCompleteDiskTreeLoadsWithItsCompileTimeEnvironment) {
    Trees trees;
    AzStdlib::setOverrideRoot(canonicalPath("std"));
    const StdlibTree& tree = AzStdlib::tree();
    EXPECT_EQ("explicit override", tree.origin);
    EXPECT_EQ(paths(stdlibBundleFiles()), paths(tree.files));
    EXPECT_EQ(tree.files.size(), AzStdlib::loadPrograms().size());
    EXPECT(AzStdlib::comptimeLists().contains("Numbers"));
}

TEST(aTreeThatIsNotThisReleasesStandardLibraryIsRefused) {
    Trees trees;
    trees.use("", "9.9.9");
    EXPECT_IN("version mismatch", Trees::refusal());
    EXPECT_IN("9.9.9", Trees::refusal());
    trees.use("", AzStdlib::bundleVersion(), "not-std");
    EXPECT_IN("belongs to package 'not-std'", Trees::refusal());
    trees.use("", AzStdlib::bundleVersion(), AzStdlib::bundlePackageName(), false);
    EXPECT_IN(STDLIB_PACKAGE_MANIFEST, Trees::refusal());
}

TEST(switchingRootsReplacesTheOldTree) {
    Trees trees;
    trees.use(marker("first"));
    EXPECT_IN("first", AzStdlib::tree().files.at(0).source);
    trees.use(marker("second"));
    EXPECT_IN("second", AzStdlib::tree().files.at(0).source);
    EXPECT_NOT_IN("first", AzStdlib::tree().files.at(0).source);
}

TEST(theTreeIsParsedOnceAndReused) {
    Trees trees;
    trees.use();
    EXPECT(&AzStdlib::loadPrograms() == &AzStdlib::loadPrograms());
    EXPECT_EQ(&AzStdlib::loadPrograms().at(0), &AzStdlib::loadPrograms().at(0));
}

TEST(compileTimeListsAreRebuiltFromTheResolvedTree) {
    Trees trees;
    trees.use("scope std {\n    typealias Pair = [Int, Long]\n}\n");
    AzStdlib::loadPrograms();
    EXPECT(AzStdlib::comptimeLists().contains("Pair"));
    // A tree without the list must not inherit it from the one before.
    trees.use();
    AzStdlib::loadPrograms();
    EXPECT(!AzStdlib::comptimeLists().contains("Pair"));
}

TEST(noStableDeclarationNamesAnExperimentalType) {
    EXPECT_EQ(std::vector<std::string>{}, StdSurface::survey(readStdlibTree("std").value()).contradictions);
}

TEST(theCheckedInListingIsWhatStdDeclares) {
    // After an intended change, AZORA_REGENERATE_SURFACE=1 writes the listing; review the difference.
    std::string generated = StdSurface::survey(readStdlibTree("std").value()).listing;
    if (envVar("AZORA_REGENERATE_SURFACE") == std::optional<std::string>("1")) writeFile("std/STABLE_SURFACE.txt", generated);
    std::vector<std::string> was = split(readFile("std/STABLE_SURFACE.txt").value_or(""), "\n");
    std::vector<std::string> now = split(generated, "\n");
    std::set<std::string> before(was.begin(), was.end()), after(now.begin(), now.end());
    std::vector<std::string> removed, added;
    for (const std::string& line : was) {
        if (!after.count(line)) removed.push_back(line);
    }
    for (const std::string& line : now) {
        if (!before.count(line)) added.push_back(line);
    }
    EXPECT_EQ(std::vector<std::string>{}, removed);
    EXPECT_EQ(std::vector<std::string>{}, added);
    EXPECT(was == now);
}

TEST(experimentalAndPrivateDeclarationsAreLeftOutOfTheSurface) {
    EXPECT_EQ((std::vector<std::string>{
                  "std.demo  (demo.az)",
                  "  func shown(a: Int, b: String& = \"x\"): Int  @Since(\"0.1\")",
                  "  fin limit: Int",
              }),
              surface(R"(
                  module std.demo
                  @Since("0.1")
                  func shown(a: Int, b: String& = "x"): Int { return a }
                  @Experimental(since: "0.1")
                  func trial(): Int { return 1 }
                  func _helper(): Int { return 2 }
                  fin limit: Int = 3
                  fin _cache: Int = 4
              )"));
}

TEST(membersOfAnExperimentalTypeAreLeftOutWhereverTheyAreWritten) {
    EXPECT_EQ((std::vector<std::string>{
                  "std.demo  (demo.az)",
                  "  pack Kept",
                  "    var v: Int = 0",
                  "  impl Kept",
                  "    func &.get(): Int",
                  "    func !.set(v: Int)",
                  "    prop &.twice: Int",
              }),
              surface(R"(
                  module std.demo
                  @Experimental(since: "0.1")
                  pack Trial { var v: Int = 0 }
                  impl Trial {
                      func &.get(): Int { return self.v }
                  }
                  pack Kept {
                      var v: Int = 0
                      var _hidden: Int = 0
                  }
                  impl Kept {
                      func &.get(): Int { return self.v }
                      func !.set(v: Int) { self.v = v }
                      @Experimental(since: "0.1")
                      func &.peek(): Int { return self.v }
                      prop &.twice: Int = self.v * 2
                  }
              )"));
}

TEST(deprecationIsShownBesideTheDeclaration) {
    EXPECT_EQ((std::vector<std::string>{
                  "std.demo  (demo.az)",
                  "  func stale(): Int  @Deprecated(since: \"0.2\", replacement: \"fresh\")",
                  "  enum Mode { Fast, Slow  @Deprecated(since: \"0.2\") }",
                  "  error Fault { Lost, Broken }",
              }),
              surface(R"(
                  module std.demo
                  @Deprecated(since: "0.2", replacement: "fresh")
                  func stale(): Int { return 1 }
                  enum Mode {
                      Fast
                      Slow @Deprecated(since: "0.2")
                  }
                  error Fault {
                      Lost
                      Broken
                  }
              )"));
}

TEST(specsAndConformancesAreListedWithTheirMembers) {
    EXPECT_EQ((std::vector<std::string>{
                  "std.demo  (demo.az)",
                  "  spec Shape",
                  "    func &.area(): Int",
                  "  pack Square",
                  "    var side: Int = 1",
                  "  impl Shape for Square",
                  "    func &.area(): Int",
                  "    func &.sketch(): Int",
              }),
              surface(R"(
                  module std.demo
                  spec Shape {
                      func &.area(): Int
                      @Experimental(since: "0.1")
                      func &.sketch(): Int
                  }
                  pack Square { var side: Int = 1 }
                  impl Shape for Square {
                      func &.area(): Int { return self.side * self.side }
                      func &.sketch(): Int { return 0 }
                  }
              )"));
}

// -- What the standard library declares --------------------------------------------------

namespace {

const std::string& sourceOf(const std::string& module) {
    static const std::string none;
    for (const StdlibFile& file : AzStdlib::tree().files) {
        if (StdlibInjector::declaredModuleIn(file.source) == std::optional<std::string>(module)) return file.source;
    }
    EXPECT(!"the module is in the tree");
    return none;
}

Program parsed(Arena& arena, const std::string& source) {
    return Parser(arena, Lexer(source).tokenize()).parse();
}

/** How many declarations of kind [T] in [program] satisfy [matches]. */
template <class T, class Matches>
int declarations(const Program& program, Matches matches) {
    int count = 0;
    for (const TopLevel& item : program.items) {
        const T* declaration = as<T>(item);
        if (declaration != nullptr && matches(*declaration)) count++;
    }
    return count;
}

}  // namespace

TEST(theRootModuleDeclaresWhatTheCompilerPredefines) {
    Arena arena;
    Program core = parsed(arena, sourceOf("std.core"));
    for (const char* name : {"Unit", "Nothing", "Any"}) {
        EXPECT_EQ(1, declarations<TopLevelPack>(core, [&](const TopLevelPack& pack) { return pack.name == name && pack.isBridge; }));
    }
    for (const char* name : {"DecoTarget", "TestMethod", "Target"}) {
        EXPECT_EQ(1, declarations<TopLevelEnum>(core, [&](const TopLevelEnum& e) { return e.name == name; }));
    }
    // The annotation a generator-backed decorator carries.
    EXPECT_EQ(1, declarations<TopLevelDeco>(core, [](const TopLevelDeco& deco) { return deco.name == "Derive"; }));
    EXPECT_EQ(1, declarations<TopLevelBridge>(core, [](const TopLevelBridge& bridge) {
                  return std::any_of(bridge.funcs.begin(), bridge.funcs.end(), [](const BridgeSig& f) { return f.name == "stringLength"; });
              }));
}

TEST(printingIsACompilerBridge) {
    Arena arena;
    Program io = parsed(arena, sourceOf("std.io"));
    for (const char* name : {"println", "print"}) {
        EXPECT_EQ(0, declarations<TopLevelFunc>(io, [&](const TopLevelFunc& f) { return f.decl.name == name; }));
        EXPECT_EQ(1, declarations<TopLevelBridge>(io, [&](const TopLevelBridge& bridge) {
                      return bridge.target == "Compiler" && bridge.funcs.size() == 1 && bridge.funcs[0].name == name;
                  }));
    }
}

TEST(serializationIsDerivedForAFixture) {
    Arena arena;
    Program serializer = parsed(arena, sourceOf("std.serializer"));
    EXPECT_EQ(std::vector<std::string>{}, AstValidator().validate(serializer));
    SerializationDeriver::Result derived = SerializationDeriver::derive(arena, serializer);
    EXPECT_EQ(std::vector<std::string>{}, derived.errors);
    std::set<std::string> methods;
    std::set<std::string> imports;
    for (const TopLevel& item : derived.program.items) {
        if (const TopLevelImpl* impl = as<TopLevelImpl>(item); impl != nullptr && impl->typeName == "SerializerMetadataFixture") {
            for (const FuncDecl& method : impl->methods) methods.insert(method.name);
        }
        if (const TopLevelUseImport* import = as<TopLevelUseImport>(item)) {
            for (const ImportSpec& spec : import->specs) imports.insert(spec.path);
        }
    }
    EXPECT((methods == std::set<std::string>{"toSerialValue", "fromSerialValue", "toAzon", "fromAzon"}));
    // What the generated bodies call; `toString` is the compiler's own.
    EXPECT(imports.count("std.serializer") == 1);
    EXPECT(imports.count("std.container.list") == 1);
    EXPECT(imports.count("std.convert") == 0);
}

TEST(theIndexNamesTheModuleThatDeclaresACollection) {
    std::shared_ptr<StdlibInjector> standard = StdlibInjector::standard();
    EXPECT_EQ(std::optional<std::string>("std.container.list"), standard->moduleOf("List"));
    EXPECT_EQ(std::optional<std::string>("std.container.map"), standard->moduleOf("Map"));
    EXPECT_EQ(std::optional<std::string>("std.container.set"), standard->moduleOf("Set"));
}

TEST(aFileMustBeWhereItsModuleSays) {
    auto refusal = [](const std::string& path, const std::string& module) {
        return unit::failureOf([&] { StdlibInjector::checkFileMatchesModule(path, module); }).has_value();
    };
    EXPECT(!refusal("/work/azora-lang/std/container/array.az", "std.container.array"));
    EXPECT(!refusal("/work/azora-lang/std/container/container.az", "std.container"));
    EXPECT(refusal("/work/azora-lang/std/container/array.az", "std.container.map"));
    // A snake_case file holds a camelCase module.
    EXPECT(!refusal("pause_menu.az", "game.pauseMenu"));
    EXPECT(refusal("pause_menu.az", "game.pauseScreen"));
}
