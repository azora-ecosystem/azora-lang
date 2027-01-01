// A program built on its packages' interface (PackageBuild) runs as the whole
// program does: the packages' functions are compiled once, without the program,
// and linked with the program's own parts, which declare them.
#include "unit.h"

#include "base/fs.h"
#include "base/process.h"
#include "base/sha256.h"
#include "driver/compiler.h"
#include "driver/package_interface.h"

#include <algorithm>
#include <map>
#include <regex>

using namespace azora;

namespace {

/**
 * A package with what crosses the boundary: an owned array kept by its callee,
 * a fresh pack handed back, a closure, a global set by a call, and a function
 * that enumerates the program's `@Step` functions.
 */
const LibrarySource TALLY{"pkg/tally.az", R"az(module pkg.tally

import std.io

annot @Step for (.Func) {
    fin order: Int = 0
}

pack Tally {
    var name: String
    var counts: Array<Int> = []
}

fin banner = "tally of " + label(12)

func record(tally: Tally!, value: Int): Int {
    tally.counts.add(value)
    return value
}

func fresh(name: String): Tally = .(name: name)

func absorb(tally: Tally!, values: Array<Int>&) {
    for v in values then tally.counts.add(v)
}

func describe(tally: Tally&): String = "${tally.name}: ${tally.counts.size} values"

func apply(xs: Array<Int>&, action: (Int) -> Int): Int {
    var sum = 0
    for x in xs then sum = sum + action(x)
    return sum
}

func label(n: Int): String = if n > 10 then "large" else "small"

func runSteps() {
    inline for S in reflect<*>.withAnnot<Step> {
        println(reflect<S>.declName)
        S()
    }
}
)az",
                          true};

std::string program(const std::string& extra = "") {
    return R"az(import std.io
import pkg.tally

@Step
func first() { println("first ran") }

@Step
func second() { println("second ran") }

func main() {
    var t = fresh("first")
    var total = 0
    for i: Int in 0..<5 then total = total + record(t, i * 3)
    println(banner)
    println(describe(t))
    fin offset = 4
    println(apply(t.counts, [offset] { value: Int -> value + offset }))
    println(label(total))
    runSteps()
    )az" + extra +
           "\n}";
}

/** An interface cache in memory. */
struct Memory {
    std::map<std::string, std::string> files;

    PackageBuild::Store store() {
        PackageBuild::Store out;
        out.read = [this](const std::string& path) {
            auto found = files.find(path);
            return found == files.end() ? std::optional<std::string>() : found->second;
        };
        out.write = [this](const std::string& path, const std::string& text) { files[path] = text; };
        out.list = [this](const std::string& directory) { return list(directory); };
        out.remove = [this](const std::string& path) {
            std::erase_if(files, [&](const auto& file) { return file.first == path || startsWith(file.first, path + "/"); });
        };
        return out;
    }

    std::vector<std::string> list(const std::string& directory) const {
        std::string prefix = directory.empty() ? "" : directory + "/";
        std::vector<std::string> names;
        for (const auto& [path, text] : files) {
            if (!startsWith(path, prefix)) continue;
            std::string name = path.substr(prefix.size());
            name = name.substr(0, name.find('/'));
            if (std::find(names.begin(), names.end(), name) == names.end()) names.push_back(name);
        }
        return names;
    }
};

PackageBuild::Outcome build(Memory& memory, const std::string& source) {
    PackageBuild builder(memory.store(), "test", [](const LibrarySource& library) { return startsWith(library.path, "pkg/"); });
    PackageBuild::Result result = builder.compile(source, {TALLY}, 4, {}, true);
    for (const std::string& error : result.errors) unit::failed(__FILE__, __LINE__, error);
    return result.outcome.value_or(PackageBuild::Outcome{});
}

std::vector<LlvmUnits::Part> whole(const std::string& source) {
    Arena arena;
    CompileResult result = Compiler({TALLY}).compile(arena, source);
    for (const std::string& error : result.errors) unit::failed(__FILE__, __LINE__, error);
    return LlvmUnits::split(result.llvm, 4);
}

std::string text(const std::vector<LlvmUnits::Part>& parts) {
    std::string out;
    for (const LlvmUnits::Part& part : parts) out += part.text + "\n";
    return out;
}

bool noted(const PackageBuild::Outcome& outcome, const std::string& start, const std::string& part = "") {
    return std::any_of(outcome.notes.begin(), outcome.notes.end(),
                       [&](const std::string& note) { return startsWith(note, start) && contains(note, part); });
}

/** Whether a line of [module] that starts with [keyword] (`define`, `declare`) names the function [name]. */
bool has(const std::string& module, const std::string& keyword, const std::string& name) {
    for (const std::string& line : split(module, "\n")) {
        if (startsWith(line, keyword + " ") && contains(line, "@" + name + "(")) return true;
    }
    return false;
}

std::string succeeded(const std::vector<std::string>& command) {
    ProcessOutput output = captureProcess(command, std::nullopt, 60);
    if (output.status != 0) unit::failed(__FILE__, __LINE__, command[0] + " failed:\n" + output.output);
    return output.output;
}

/** Links [parts] and the interface parts [memory] holds at [link]: what the program printed. */
std::string run(const std::vector<LlvmUnits::Part>& parts, const Memory& memory, const std::vector<std::string>& link) {
    std::string directory = createTemporaryDirectory("azora-interface").value();
    std::vector<LlvmUnits::Part> sources = parts;
    for (const std::string& path : link) sources.push_back({"interface-" + substringAfterLast(path, "/"), memory.files.at(path)});
    std::vector<std::string> linking = {"clang"};
    for (const LlvmUnits::Part& source : sources) {
        std::string file = directory + "/" + source.name;
        writeFile(file, source.text);
        succeeded({"clang", "-O1", "-c", "-Wno-override-module", file, "-o", file + ".o"});
        linking.push_back(file + ".o");
    }
    linking.insert(linking.end(), {"-o", directory + "/program"});
    succeeded(linking);
    std::string out = trim(succeeded({directory + "/program"}));
    removeAll(directory);
#ifdef _WIN32
    out = std::regex_replace(out, std::regex("\r\n"), "\n");
#endif
    return out;
}

}  // namespace

TEST(lambdasAtTheSameCoordinatesInDifferentModulesKeepTheirTypesAndCaptures) {
    // Both closures begin at the same line and column. The parameter type
    // and capture of the library closure must not leak into the entry file.
    const LibrarySource library{"pkg/second.az", R"az(module pkg.second
import std.io
pack Right { var right: Int }
func useB(body: (Right&) -> Int): Int = body(Right(5))
func second() {
    fin plusB = 20
    println(useB([plusB] { item -> item.right + plusB }))
}
)az", true};
    Arena arena;
    CompileResult result = Compiler({library}).compile(arena, R"az(import pkg.second
import std.io
pack Left { var left: Int }
func useA(body: (Left&) -> Int): Int = body(Left(3))
func main() {
    fin plusA = 10
    println(useA([plusA] { item -> item.left + plusA }))
    second()
}
)az");
    for (const std::string& error : result.errors) unit::failed(__FILE__, __LINE__, error);
    EXPECT_EQ("13\n25", run(LlvmUnits::split(result.llvm, 1), Memory{}, {}));
}

TEST(aProgramBuiltOnItsPackagesInterfaceRunsAsTheWholeProgramDoes) {
    Memory memory;
    PackageBuild::Outcome first = build(memory, program());
    EXPECT(noted(first, "package interface made"));
    EXPECT(!first.link.empty());
    EXPECT(first.prepare.empty());

    PackageBuild::Outcome second = build(memory, program());
    EXPECT(noted(second, "package interface used"));
    EXPECT_EQ(first.link, second.link);
    EXPECT_EQ(text(first.parts), text(second.parts));
    std::string programText = text(second.parts);
    // The package's own functions are declared, not defined, by the program, but
    // what enumerates the program's declarations is the program's.
    EXPECT(has(programText, "declare", "describe"));
    EXPECT(!has(programText, "define", "describe"));
    EXPECT(has(programText, "define", "runSteps"));

    std::string expected = run(whole(program()), memory, {});
    EXPECT_EQ("tally of large\nfirst: 5 values\n50\nlarge\nfirst\nfirst ran\nsecond\nsecond ran", expected);
    EXPECT_EQ(expected, run(first.parts, memory, first.link));
    EXPECT_EQ(expected, run(second.parts, memory, second.link));
}

TEST(aChangedSetOfPackageDeclarationsMatchesACleanBuildImmediately) {
    Memory memory;
    build(memory, program());
    std::string edited = program("absorb(t, [7, 8, 9])\n    println(describe(t))");
    PackageBuild::Outcome third = build(memory, edited);
    EXPECT(noted(third, "package interface used"));
    EXPECT(noted(third, "package interface made"));
    EXPECT(has(text(third.parts), "declare", "absorb"));
    Memory clean;
    auto fresh = build(clean, edited);
    EXPECT_EQ(fresh.link, third.link);
    EXPECT_EQ(text(fresh.parts), text(third.parts));
    PackageBuild::Outcome fourth = build(memory, edited);
    EXPECT(has(text(fourth.parts), "declare", "absorb"));

    std::string expected = run(whole(edited), memory, {});
    EXPECT(endsWith(expected, "first: 8 values"));
    EXPECT_EQ(expected, run(third.parts, memory, third.link));
    EXPECT_EQ(expected, run(fourth.parts, memory, fourth.link));
    auto reverted = build(memory, program());
    Memory original;
    auto before = build(original, program());
    EXPECT_EQ(before.link, reverted.link);
    EXPECT_EQ(text(before.parts), text(reverted.parts));
}

TEST(anInterfaceThatDisagreesWithTheProgramIsNotUsed) {
    Memory memory;
    build(memory, program());
    std::string path = memory.list("").at(0) + "/" + PackageBuild::INTERFACE;
    // The interface now says `label` takes a Double: the program's call would
    // not match the code linked for it.
    std::string& kept = memory.files.at(path);
    kept = std::regex_replace(kept, std::regex("(\nfunction\tlabel\tdeclare \\S+ @label\\()i32\\)\n"), "$1double)\n");
    EXPECT_IN("@label(double)", kept);
    PackageBuild::Outcome refused = build(memory, program());
    EXPECT(noted(refused, "package interface not used", "@label"));
    // The whole program, linked alone; its parts' objects are kept for later builds.
    EXPECT(refused.link.empty());
    EXPECT(!refused.prepare.empty());
    EXPECT_EQ(run(whole(program()), memory, {}), run(refused.parts, memory, refused.link));
}

TEST(aSymbolTheProgramsForeignFunctionLinksToIsLeftToItByTheInterface) {
    // A Double's text is made with the standard `chr`, which a package's code
    // would otherwise carry under the very symbol the foreign function has.
    const LibrarySource report{"pkg/report.az", "module pkg.report\n\nfunc shown(x: Double): String = \"<${x}>\"\n", true};
    const LibrarySource sound{"game/sound.az",
                              "module game.sound\n\nbridge .C {\n    func chr(s: String): Int\n}\n\nfunc weighed(s: String): Int = chr(s)\n",
                              true};
    std::string start = "import std.io\nimport pkg.report\n";
    std::string main = "func main() {\n    println(weighed(\"ab\"))\n    println(shown(1.5))\n}\n";
    std::vector<std::pair<std::string, std::vector<LibrarySource>>> programs = {
        {start + "bridge .C {\n    func \"chr\" weighed(s: String): Int\n}\n" + main, {report}},
        {start + "import game.sound::weighed\n" + main, {report, sound}},
    };
    for (const auto& [source, libraries] : programs) {
        Memory memory;
        PackageBuild builder(memory.store(), "test", [](const LibrarySource& library) { return startsWith(library.path, "pkg/"); });
        PackageBuild::Result first = builder.compile(source, libraries, 2, {}, true);
        for (const std::string& error : first.errors) unit::failed(__FILE__, __LINE__, error);
        PackageBuild::Outcome second = builder.compile(source, libraries, 2, {}, true).outcome.value_or(PackageBuild::Outcome{});
        EXPECT(noted(second, "package interface used"));
        EXPECT(!second.link.empty());
        for (const std::string& path : second.link) EXPECT(!has(memory.files.at(path), "define", "chr"));
        EXPECT(has(text(second.parts), "declare", "chr"));
        std::vector<LlvmUnits::Part> parts = second.parts;
        parts.push_back({"foreign.ll", "define i32 @chr(i8* %s) {\n  ret i32 4200\n}\n"});
        EXPECT_EQ("4200\n<1.5>", run(parts, memory, second.link));
    }
}

TEST(aViewAPrecompiledFunctionOnlyLooksAtIsTheCallers) {
    // `described` enumerates the program, so it is the program's: the package's
    // `twice` calls it by name, and counts on what it does with the view.
    const LibrarySource shapes{"pkg/shapes.az", R"az(module pkg.shapes

import std.io

annot @Unit for (.Func) {
    fin order: Int = 0
}

spec Shape {
    func &.area(): Int
}

pack Tile { var count: Int }
impl Shape for Tile {
    func &.area(): Int = self.count
}

pack Frame { var shape: Shape& }

func areaOf(shape: Shape&): Int = shape.area()
func framed(shape: Shape&): Frame = Frame(shape)
func described(shape: Shape&, times: Int): Int {
    inline for U in reflect<*>.withAnnot<Unit> {
        println(reflect<U>.declName)
    }
    return shape.area() * times
}
func twice(shape: Shape&): Int = described(shape, 2)
)az", true};
    const std::string source = R"az(import std.io
import pkg.shapes

@Unit
func metre() { println("m") }

pack Square { var side: Int }
impl Shape for Square {
    func &.area(): Int = self.side * self.side
}

func main() {
    fin square = Square(3)
    println(areaOf(square))
    println(framed(square).shape.area())
    println(twice(square))
    println(areaOf(Tile(4)))
}
)az";
    Memory memory;
    PackageBuild builder(memory.store(), "test", [](const LibrarySource& library) { return startsWith(library.path, "pkg/"); });
    PackageBuild::Result first = builder.compile(source, {shapes}, 2, {}, true);
    for (const std::string& error : first.errors) unit::failed(__FILE__, __LINE__, error);
    EXPECT(first.outcome && noted(*first.outcome, "package interface made"));
    std::string path = memory.list("").at(0) + "/" + PackageBuild::INTERFACE;
    EXPECT_IN("\nlooks\tareaOf\t0\n", memory.files.at(path));
    EXPECT_IN("\nlooks\tdescribed\t0\n", memory.files.at(path));
    EXPECT_IN("\nlooks\ttwice\t0\n", memory.files.at(path));
    EXPECT(!contains(memory.files.at(path), "\nlooks\tframed\t"));

    PackageBuild::Outcome second = builder.compile(source, {shapes}, 2, {}, true).outcome.value_or(PackageBuild::Outcome{});
    EXPECT(noted(second, "package interface used"));
    // Three of the four views are `main`'s own; the frame keeps the other.
    EXPECT_IN("%view2 = alloca [2 x i64]", text(second.parts));
    EXPECT(!contains(text(second.parts), "%view3 = alloca"));
    EXPECT_EQ("9\n9\nmetre\n18\n4", run(second.parts, memory, second.link));

    // Code that counts on more than the program's `described` does is not linked with it.
    std::string& kept = memory.files.at(path);
    kept = replaceAll(kept, "\nlooks\tdescribed\t0\n", "\nlooks\tdescribed\t0,1\n");
    PackageBuild::Outcome refused = builder.compile(source, {shapes}, 2, {}, true).outcome.value_or(PackageBuild::Outcome{});
    EXPECT(noted(refused, "package interface not used", "@described"));
}

TEST(aPackAPrecompiledFunctionChangesThroughAViewIsACopy) {
    const LibrarySource movers{"pkg/movers.az", R"az(module pkg.movers

spec Moves {
    func !.move()
    func &.at(): Int
}

func moved(m: Moves): Int {
    m.move()
    return m.at()
}
func movedLater(m: Moves!): Int {
    m.move()
    return m.at()
}
func passed(m: Moves): Int = movedLater(m)
func looked(m: Moves): Int = m.at()
)az", true};
    const std::string source = R"az(import std.io
import std.traits
import pkg.movers

pack Point derives Copy { var x: Int }
impl Moves for Point {
    func !.move() scope self.x += 1
    func &.at(): Int = self.x
}

func main() {
    var p = Point(1)
    println("${moved(p)} ${passed(p)} ${looked(p)} ${p.x}")
    println("${movedLater(p)} ${p.x}")
}
)az";
    Memory memory;
    PackageBuild builder(memory.store(), "test", [](const LibrarySource& library) { return startsWith(library.path, "pkg/"); });
    PackageBuild::Result first = builder.compile(source, {movers}, 2, {}, true);
    for (const std::string& error : first.errors) unit::failed(__FILE__, __LINE__, error);
    std::string path = memory.list("").at(0) + "/" + PackageBuild::INTERFACE;
    EXPECT_IN("\nchanges\tmoved\t0\n", memory.files.at(path));
    EXPECT_IN("\nchanges\tpassed\t0\n", memory.files.at(path));
    EXPECT(!contains(memory.files.at(path), "\nchanges\tlooked\t"));
    EXPECT(!contains(memory.files.at(path), "\nchanges\tmovedLater\t"));
    PackageBuild::Outcome second = builder.compile(source, {movers}, 2, {}, true).outcome.value_or(PackageBuild::Outcome{});
    EXPECT(noted(second, "package interface used"));
    EXPECT_EQ("2 2 1 1\n2 2", run(second.parts, memory, second.link));
}

TEST(aTextIsKeptAroundAPrecompiledFunctionThatMayLetGoOfIt) {
    // `described` enumerates the program, so it is the program's: the package's
    // `twice` calls it by name, and counts on what it lets go of.
    const LibrarySource labels{"pkg/labels.az", R"az(module pkg.labels

import std.io

annot @Unit for (.Func) {
    fin order: Int = 0
}

pack Tag { var text: String }

func label(n: Int): String = if n == 0 then "none" else "label ${n}"
func measured(text: String): Int = text.length
func tagged(text: String): Tag = Tag(text)
func described(shown: String, tag: Tag!): Int {
    inline for U in reflect<*>.withAnnot<Unit> {
        println(reflect<U>.declName)
    }
    tag.text = "new ${shown}"
    return shown.length
}
func twice(n: Int): Int {
    var tag = Tag("twice ${n}")
    return described(tag.text, tag!) * 2
}
)az", true};
    const std::string source = R"az(import std.io
import pkg.labels

@Unit
func metre() { println("m") }

func main() {
    println(measured("built ${1}") + measured(label(2)) + measured(label(0)))
    println(tagged("tag ${3}").text)
    println(twice(4))
}
)az";
    Memory memory;
    PackageBuild builder(memory.store(), "test", [](const LibrarySource& library) { return startsWith(library.path, "pkg/"); });
    PackageBuild::Result first = builder.compile(source, {labels}, 2, {}, true);
    for (const std::string& error : first.errors) unit::failed(__FILE__, __LINE__, error);
    EXPECT(first.outcome && noted(*first.outcome, "package interface made"));
    std::string path = memory.list("").at(0) + "/" + PackageBuild::INTERFACE;
    for (const char* quiet : {"measured", "label", "tagged"}) EXPECT_IN(std::string("\nquiet\t") + quiet + "\n", memory.files.at(path));
    EXPECT(!contains(memory.files.at(path), "\nquiet\tdescribed\n"));

    PackageBuild::Outcome second = builder.compile(source, {labels}, 2, {}, true).outcome.value_or(PackageBuild::Outcome{});
    EXPECT(noted(second, "package interface used"));
    // `described` writes over the text it is shown, which has one owner more meanwhile.
    EXPECT_IN("call i8* @__azora_text_keep(", text(second.parts));
    EXPECT_EQ("18\ntag 3\nmetre\n14", run(second.parts, memory, second.link));

    // Code that counts on less than the program's `described` does is not linked with it.
    std::string& kept = memory.files.at(path);
    std::string written = kept;
    kept = replaceAll(written, "\nquiet\tmeasured\n", "\nquiet\tdescribed\nquiet\tmeasured\n");
    PackageBuild::Outcome refused = builder.compile(source, {labels}, 2, {}, true).outcome.value_or(PackageBuild::Outcome{});
    EXPECT(noted(refused, "package interface not used", "@described"));
}

TEST(aPackAPrecompiledFunctionKeepsIsItsOwn) {
    const LibrarySource shapes{"pkg/shapes.az", R"az(module pkg.shapes

spec Shape {
    func &.area(): Int
}

pack Tile { var count: Int }
impl Shape for Tile {
    func &.area(): Int = self.count
}

pack Frame { var shape: Shape }

func areaOf(shape: Shape): Int = shape.area()
func same(shape: Shape): Shape { return shape }
func framed(shape: Shape): Frame { return Frame(take shape) }
)az", true};
    const std::string source = R"az(import std.io
import pkg.shapes

pack Square { var side: Int }
impl Shape for Square {
    func &.area(): Int = self.side * self.side
}

func main() {
    var square = Square(3)
    let back = same(square)
    let frame = framed(square)
    square.side = 4
    println(back.area())
    println(frame.shape.area())
    println(areaOf(square))
    println(same(Tile(5)).area())
}
)az";
    Memory memory;
    PackageBuild builder(memory.store(), "test", [](const LibrarySource& library) { return startsWith(library.path, "pkg/"); });
    PackageBuild::Result first = builder.compile(source, {shapes}, 2, {}, true);
    for (const std::string& error : first.errors) unit::failed(__FILE__, __LINE__, error);
    EXPECT(first.outcome && noted(*first.outcome, "package interface made"));
    const std::string& kept = memory.files.at(memory.list("").at(0) + "/" + PackageBuild::INTERFACE);
    EXPECT_IN("\nlooks\tareaOf\t0\n", kept);
    EXPECT(!contains(kept, "\nlooks\tsame\t"));
    EXPECT(!contains(kept, "\nlooks\tframed\t"));

    PackageBuild::Outcome second = builder.compile(source, {shapes}, 2, {}, true).outcome.value_or(PackageBuild::Outcome{});
    EXPECT(noted(second, "package interface used"));
    // `areaOf` is lent the square itself; the other two are given copies of it.
    EXPECT_IN("%view0 = alloca [2 x i64]", text(second.parts));
    EXPECT(!contains(text(second.parts), "%view1 = alloca"));
    EXPECT_EQ("9\n9\n16\n5", run(second.parts, memory, second.link));
}

TEST(aClosureAPrecompiledPackageMakesOrCallsCopiesTheCopyPackItKeeps) {
    // A closure is lent a `Copy` pack, wherever it was compiled: the package's
    // closures copy what they keep of the program's pack, and the program's
    // closure copies what it keeps of the package's.
    const LibrarySource closures{"pkg/closures.az", R"az(module pkg.closures

pack Box {
    var w: Int
    var h: Int
}
pack Holder { var box: Box }

func holder(): (Box) -> Holder = { b: Box -> Holder(take b) }
func looker(): (Box) -> Int = { b: Box -> b.w * b.h }
func sameOf(): (Box) -> Box = { b: Box -> take b }
func handOut(f: (Box) -> Holder): Holder {
    var own = Box(8, 1)
    let h = f(own)
    own.w = 0
    return h
}
)az", true};
    const std::string source = R"az(import std.io
import pkg.closures

func main() {
    let hold = holder()
    let same = sameOf()
    let look = looker()
    var a = Box(2, 3)
    var kept = hold(a)
    var back = same(a)
    kept.box.w = 7
    back.w = 9
    let given = handOut({ b: Box -> Holder(take b) })
    println(kept.box.w)
    println(back.w)
    println(given.box.w)
    println(look(a))
    println(a.w)
}
)az";
    Memory memory;
    PackageBuild builder(memory.store(), "test", [](const LibrarySource& library) { return startsWith(library.path, "pkg/"); });
    PackageBuild::Result first = builder.compile(source, {closures}, 2, {}, true);
    for (const std::string& error : first.errors) unit::failed(__FILE__, __LINE__, error);
    EXPECT(first.outcome && noted(*first.outcome, "package interface made"));
    PackageBuild::Outcome second = builder.compile(source, {closures}, 2, {}, true).outcome.value_or(PackageBuild::Outcome{});
    EXPECT(noted(second, "package interface used"));
    EXPECT_EQ("7\n9\n8\n6\n2", run(second.parts, memory, second.link));
}

TEST(aClosureWritesToThePlaceItIsLentAcrossThePackagesEdge) {
    const LibrarySource closures{"pkg/setting.az", R"az(module pkg.setting

func through(n: Int!, f: (Int!) -> Unit) {
    f(n!)
}
func renamed(name: String!, f: (String!) -> Unit) {
    f(name!)
}
func doubling(): (Int!) -> Unit = { n: Int! -> n *= 2 }
)az", true};
    const std::string source = R"az(import std.io
import pkg.setting

func main() {
    var n = 20
    through(n!, { x -> x += 1 })
    let twice = doubling()
    twice(n!)
    var name = "one"
    renamed(name!, { x -> x = "two" })
    println("$n $name")
}
)az";
    Memory memory;
    PackageBuild builder(memory.store(), "test", [](const LibrarySource& library) { return startsWith(library.path, "pkg/"); });
    PackageBuild::Result first = builder.compile(source, {closures}, 2, {}, true);
    for (const std::string& error : first.errors) unit::failed(__FILE__, __LINE__, error);
    EXPECT(first.outcome && noted(*first.outcome, "package interface made"));
    PackageBuild::Outcome second = builder.compile(source, {closures}, 2, {}, true).outcome.value_or(PackageBuild::Outcome{});
    EXPECT(noted(second, "package interface used"));
    EXPECT_EQ("42 two", run(second.parts, memory, second.link));
}

TEST(eachInstanceOfAGenericPackKeepsItsOwnDescriptorInPrecompiledCode) {
    // `Tag`'s `==` is the package's; `Mark`'s is the program's, which the
    // package's own build does not see. Either way each instance is compared
    // with the descriptor of its own type argument.
    const LibrarySource tags{"pkg/tags.az", R"az(module pkg.tags

import std.traits

pack Tag<T> { var item: T }

impl PartialEqual for Tag<T: Equal> {
    oper== &.(rhs: Self&): Bool = self.item == rhs.item
}

pack Mark<T> { var item: T }

func tagText(n: Int): Tag<String> = Tag("t${n}")
func tagNumber(n: Int): Tag<Int> = Tag(n)
func markText(n: Int): Mark<String> = Mark("m${n}")
func markNumber(n: Int): Mark<Int> = Mark(n)
func<T> same(a: T, b: T): Bool = a == b
func inside(): String = "${same(tagNumber(3), tagNumber(3))} ${same(tagText(1), tagText(1))} ${same(markNumber(3), markNumber(3))} ${same(markText(1), markText(1))}"
)az", true};
    const std::string source = R"az(import std.io
import std.traits
import pkg.tags

impl PartialEqual for Mark<T: Equal> {
    oper== &.(rhs: Self&): Bool = self.item == rhs.item
}

func main() {
    println(inside())
    println("${same(tagText(1), tagText(2))} ${same(markText(1), markText(1))} ${same(markNumber(3), markNumber(4))}")
}
)az";
    Memory memory;
    PackageBuild builder(memory.store(), "test", [](const LibrarySource& library) { return startsWith(library.path, "pkg/"); });
    PackageBuild::Result made = builder.compile(source, {tags}, 2, {}, true);
    for (const std::string& error : made.errors) unit::failed(__FILE__, __LINE__, error);
    PackageBuild::Outcome first = made.outcome.value_or(PackageBuild::Outcome{});
    EXPECT(noted(first, "package interface made"));
    PackageBuild::Outcome second = builder.compile(source, {tags}, 2, {}, true).outcome.value_or(PackageBuild::Outcome{});
    EXPECT(noted(second, "package interface used"));
    EXPECT_EQ("true true true true\nfalse true false", run(first.parts, memory, first.link));
    EXPECT_EQ("true true true true\nfalse true false", run(second.parts, memory, second.link));
}

TEST(precompiledCodeComparesByTheEqualityTheProgramDeclares) {
    // Nothing in the program compares two `Mark`s, or two `Plain`s, through a type parameter: only the package does.
    const LibrarySource marks{"pkg/marks.az", R"az(module pkg.marks

pack Mark<T> { var item: T }

pack Plain {
    var id: Int
    var note: Int
}

func mark(n: Int): Mark<Int> = Mark(n)
func text(n: Int): Mark<String> = Mark("m${n}")
func<T> same(a: T, b: T): Bool = a == b
func marks(): String = "${same(mark(3), mark(3))} ${same(mark(3), mark(4))} ${same(text(1), text(1))}"
func plains(): String = "${same(Plain(1, 2), Plain(1, 3))} ${same(Plain(1, 2), Plain(2, 2))} ${same([Plain(1, 2)], [Plain(1, 5)])}"
)az", true};
    const std::string source = R"az(import std.io
import std.traits
import pkg.marks

impl PartialEqual for Mark<T: Equal> {
    oper== &.(rhs: Self&): Bool = self.item == rhs.item
}

impl PartialEqual for Plain { oper== &.(rhs: Self&): Bool = self.id == rhs.id }

func main() {
    println(marks())
    println(plains())
}
)az";
    Memory memory;
    PackageBuild builder(memory.store(), "test", [](const LibrarySource& library) { return startsWith(library.path, "pkg/"); });
    PackageBuild::Result made = builder.compile(source, {marks}, 2, {}, true);
    for (const std::string& error : made.errors) unit::failed(__FILE__, __LINE__, error);
    PackageBuild::Outcome first = made.outcome.value_or(PackageBuild::Outcome{});
    EXPECT(noted(first, "package interface made"));
    PackageBuild::Outcome second = builder.compile(source, {marks}, 2, {}, true).outcome.value_or(PackageBuild::Outcome{});
    EXPECT(noted(second, "package interface used"));
    EXPECT_EQ("true false true\ntrue false true", run(first.parts, memory, first.link));
    EXPECT_EQ("true false true\ntrue false true", run(second.parts, memory, second.link));
}

TEST(anOldValueAPrecompiledMemberHandsBackIsItsCallers) {
    // Nobody keeps what `put`, `swap` and `last` hand back, so the program destroys it, as it does in one build.
    const LibrarySource slots{"pkg/slots.az", R"az(module pkg.slots

pack Slot<T> { var item: T }

func<T> filled(item: T): Slot<T> = Slot(take item)

impl Slot<T> {
    func !.swap(item: T): T {
        fin old = take self.item
        self.item = take item
        return old
    }
    func !.put(item: T): T = self.swap(take item)
}
)az", true};
    const std::string source = R"az(import std.io
import std.container.list::*
import pkg.slots

pack File {
    var id: Int
    var bytes: Array<Int>
}

impl File {
    dtor .() { println("close ${self.id}") }
}

func file(id: Int): File = File(id, [id])

func<T> churn(slot: Slot<T>!, item: T) { slot.put(take item) }

func main() {
    var slot = filled(file(1))
    slot.swap(file(2))
    churn(slot.!, file(3))
    let last = slot.put(file(4))
    println("last ${last.id}")
}
)az";
    Memory memory;
    PackageBuild builder(memory.store(), "test", [](const LibrarySource& library) { return startsWith(library.path, "pkg/"); });
    PackageBuild::Result made = builder.compile(source, {slots}, 2, {}, true);
    for (const std::string& error : made.errors) unit::failed(__FILE__, __LINE__, error);
    PackageBuild::Outcome first = made.outcome.value_or(PackageBuild::Outcome{});
    EXPECT(noted(first, "package interface made"));
    PackageBuild::Outcome second = builder.compile(source, {slots}, 2, {}, true).outcome.value_or(PackageBuild::Outcome{});
    EXPECT(noted(second, "package interface used"));
    const std::string expected = "close 1\nclose 2\nlast 3\nclose 3\nclose 4";
    EXPECT_EQ(expected, run(first.parts, memory, first.link));
    EXPECT_EQ(expected, run(second.parts, memory, second.link));
}

TEST(aLocalNamedAsALibraryFunctionAsksNothingOfIt) {
    // `min` is a number here: the package needs no `std.math::min` for every type there is.
    const LibrarySource spans{"pkg/spans.az", R"az(module pkg.spans

import std.math

pack Span {
    var min: Double = 1.0
    var max: Double = 3.5
}

func wide(span: Span&): Double {
    fin min = span.min
    fin max = span.max
    return max - min
}
)az", true};
    const std::string source = "import std.io\nimport pkg.spans\n\nfunc main() { println(\"${wide(Span())}\") }";
    Memory memory;
    PackageBuild builder(memory.store(), "test", [](const LibrarySource& library) { return startsWith(library.path, "pkg/"); });
    PackageBuild::Outcome first = builder.compile(source, {spans}, 2, {}, true).outcome.value_or(PackageBuild::Outcome{});
    EXPECT(noted(first, "package interface made"));
    PackageBuild::Outcome second = builder.compile(source, {spans}, 2, {}, true).outcome.value_or(PackageBuild::Outcome{});
    EXPECT(noted(second, "package interface used"));
    EXPECT_EQ("2.5", run(second.parts, memory, second.link));
}

TEST(aSpecOnlyTheProgramImplementsIsCalledFromThePackage) {
    const LibrarySource readers{"pkg/readers.az", R"az(module pkg.readers

spec Source {
    func &.strength(code: Int): Int
}

func total(sources: Array<Source>&): Int {
    var sum = 0
    for source in sources then sum += source.strength(2)
    return sum
}
)az", true};
    const std::string source = R"az(import std.io
import pkg.readers

pack Hand {
    var grip: Int
}

impl Source for Hand {
    func &.strength(code: Int): Int = self.grip * code
}

func main() {
    println("${total([Hand(3), Hand(4)])}")
}
)az";
    Memory memory;
    PackageBuild builder(memory.store(), "test", [](const LibrarySource& library) { return startsWith(library.path, "pkg/"); });
    PackageBuild::Outcome first = builder.compile(source, {readers}, 2, {}, true).outcome.value_or(PackageBuild::Outcome{});
    EXPECT(noted(first, "package interface made"));
    PackageBuild::Outcome second = builder.compile(source, {readers}, 2, {}, true).outcome.value_or(PackageBuild::Outcome{});
    EXPECT(noted(second, "package interface used"));
    EXPECT_EQ("14", run(second.parts, memory, second.link));
}

TEST(theInterfaceReadsBackAsItWasWritten) {
    Memory memory;
    build(memory, program());
    std::string key = memory.list("").at(0);
    std::string written = memory.files.at(key + "/" + PackageBuild::INTERFACE);
    Arena arena;
    std::optional<PackageInterface> read = PackageInterface::parse(arena, written);
    EXPECT(read.has_value());
    if (read) {
        EXPECT_EQ(key, read->key);
        EXPECT_EQ(written, read->render());
    }
    // An interface cut short is not one.
    EXPECT(!PackageInterface::parse(arena, removeSuffix(written, "end\n")));
}

TEST(anIncompatibleInterfaceIsRebuiltFromSource) {
    Memory memory;
    auto first = build(memory, program());
    const std::string path = memory.list("").at(0) + "/" + PackageBuild::INTERFACE;
    auto& file = memory.files.at(path);
    const std::string original = file;
    file.replace(0, file.find('\n'), std::string(PackageInterface::FORMAT) + "\t" + str(PackageInterface::VERSION + 1));
    auto next = build(memory, program());
    EXPECT(noted(next, "package interface made"));
    EXPECT_EQ(original, memory.files.at(path));
    EXPECT_EQ(first.link, next.link);
    EXPECT_EQ(text(first.parts), text(next.parts));
}

TEST(typesRoundTripThroughTheirText) {
    Arena arena;
    auto made = [&](auto type) { return IrType(make(arena, std::move(type))); };
    auto named = [&](const std::string& name, std::vector<IrType> args = {}, std::vector<std::optional<int64_t>> constants = {}) {
        return made(IrTypeNamed{name, std::move(args), std::move(constants)});
    };
    IrTypeFunction callable;
    callable.params = {IrTypes::intType()};
    callable.ret = IrTypes::boolean();
    callable.receivers = {named("Self")};
    callable.kind = CallableKind::TASK;
    callable.isEscaping = true;
    IrTypeFunction writing = callable;
    writing.exclusive = {0, 1};
    IrTypeFunction reading = callable;
    reading.shared = {0, 1};
    IrTypeTuple borrowed{{named("Box"), made(IrTypeNullable{named("Box")})}};
    borrowed.lent.set(0, RefKind::BORROWED);
    borrowed.lent.set(1, RefKind::MUTABLE);
    std::vector<IrType> types = {
        IrTypes::intType(),
        IrTypes::longType(),
        IrTypes::integer(arena, 8, false),
        IrTypes::string(),
        IrTypes::any(),
        IrTypes::quad(),
        made(IrTypeArray{IrTypes::doubleType(), std::nullopt}),
        made(IrTypeArray{IrTypes::floatType(), 4}),
        made(IrTypeMap{IrTypes::string(), made(IrTypeNullable{named("Box", {IrTypes::intType()})})}),
        made(IrTypeSet{IrTypes::charType()}),
        made(IrTypeTask{IrTypes::unit()}),
        made(IrTypeTuple{{IrTypes::boolean(), IrTypes::half()}}),
        made(std::move(borrowed)),
        made(IrTypeVariant{{IrTypes::intType(), IrTypes::string()}}),
        made(IrTypePointer{IrTypes::intType(), true}),
        named("Vec", {IrTypes::doubleType()}, {std::nullopt, 3}),
        named("odd name%"),
        made(std::move(callable)),
        made(std::move(writing)),
        made(std::move(reading)),
    };
    for (const IrType& type : types) {
        std::string encoded = IrTypeCodec::encode(type);
        IrType decoded = IrTypeCodec::decode(arena, encoded);
        EXPECT(irEquals(type, decoded));
        EXPECT_EQ(toString(type), toString(decoded));
        EXPECT_EQ(shown(type), shown(decoded));
        EXPECT_EQ(encoded, IrTypeCodec::encode(decoded));
    }
}

TEST(sha256MatchesTheStandardVectors) {
    EXPECT_EQ("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855", Sha256::hex(""));
    EXPECT_EQ("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", Sha256::hex("abc"));
    EXPECT_EQ("248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1",
              Sha256::hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"));
    EXPECT_EQ("cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0", Sha256::hex(std::string(1000000, 'a')));
}

TEST(aPrecompiledClosureDropsOnlyTheArgumentsGivenToIt) {
    const LibrarySource library{"pkg/owned.az", R"az(module pkg.owned
import std.io
pack Item { var n: Int }
impl Item { dtor .() { println("drop ${self.n}") } }
func reader(): (Item&) -> Unit = { item: Item& -> println(item.n) }
func send(f: (Item) -> Unit) { f(Item(3)) }
)az", true};
    const std::string source = R"az(import std.io
import pkg.owned
func main() {
    let read = reader()
    let named = Item(1)
    read(named)
    read(Item(2))
    send({ item: Item -> println(item.n) })
    println(named.n)
}
)az";
    Memory memory;
    PackageBuild builder(memory.store(), "test", [](const LibrarySource& lib) { return startsWith(lib.path, "pkg/"); });
    PackageBuild::Result first = builder.compile(source, {library}, 2, {}, true);
    for (const std::string& error : first.errors) unit::failed(__FILE__, __LINE__, error);
    EXPECT(first.outcome && noted(*first.outcome, "package interface made"));
    PackageBuild::Outcome second = builder.compile(source, {library}, 2, {}, true).outcome.value_or(PackageBuild::Outcome{});
    EXPECT(noted(second, "package interface used"));
    EXPECT_EQ("1\n2\ndrop 2\n3\ndrop 3\n1\ndrop 1", run(second.parts, memory, second.link));
}
