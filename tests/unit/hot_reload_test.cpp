#include "unit.h"

#include "backend/hot_reload.h"
#include "backend/ir_interpreter.h"
#include "driver/compiler.h"

using namespace azora;

namespace {

HotReload::Program build(const std::string& source) {
    struct Storage {
        Arena arena;
        CompileResult result;
    };
    auto storage = std::make_shared<Storage>();
    Compiler compiler;
    compiler.targets = {false, false};
    compiler.tests = false;
    std::vector<std::string> tokens;
    compiler.watchDeclarations = &tokens;
    auto& result = storage->result;
    result = compiler.compile(storage->arena, source);
    if (!result.success) fail(result.errors.at(0));
    return {storage, &*result.ir};
}

}  // namespace

TEST(hotReloadKeepsActiveFramesAndClosuresAlive) {
    auto version = [](int number) {
        return build(R"(import std.io
func value(): Int = )" + std::to_string(number) + R"(
func makeReader(): () -> Int {
    fin n = value()
    println("inside")
    return [n] { n + value() }
}
func main() {
    println("begin")
    fin saved = makeReader()
    println("later")
    println(saved())
    println(value())
}
)");
    };
    auto original = version(1);
    auto second = version(2);
    auto third = version(3);
    auto fourth = version(4);
    std::weak_ptr<const IrProgram> held = second;
    HotReload reload(original);
    IrInterpreter interpreter;
    interpreter.reload = &reload;
    interpreter.outputListener = [&](const std::string& text) {
        if (text == "begin") EXPECT_EQ("", reload.replace(std::move(second)).value_or(""));
        if (text == "inside") {
            EXPECT_EQ("", reload.replace(std::move(third)).value_or(""));
            EXPECT(!held.expired());
        }
        if (text == "later") {
            EXPECT_EQ("", reload.replace(std::move(fourth)).value_or(""));
            EXPECT(!held.expired());
        }
    };
    EXPECT_EQ("begin\ninside\nlater\n6\n4", interpreter.interpret(*original));
    EXPECT(held.expired());
}

TEST(hotReloadRejectsTheEntireIncompatibleGeneration) {
    auto version = [](int number, const std::string& type) {
        return build("import std.io\nfunc value(): Int = " + std::to_string(number) +
                     "\nfunc other(x: " + type + ") {}\nfunc main() { println(value()) }\n");
    };
    auto original = version(1, "Int");
    HotReload reload(original);
    EXPECT_EQ("", reload.replace(version(2, "Int")).value_or(""));
    EXPECT(reload.replace(version(3, "Long")).has_value());
    IrInterpreter interpreter;
    interpreter.reload = &reload;
    EXPECT_EQ("2", interpreter.interpret(*original));
}

TEST(hotReloadComparesErasedStorageRecursively) {
    IrTypeNamed left{"Box", {IrTypes::string()}}, right{"Box", {IrTypes::intType()}};
    IrTypeArray a{&left}, b{&right};
    EXPECT(irEquals(&a, &b));
    EXPECT(!irSameStorage(&a, &b));
    IrTypePointer x{IrTypes::any(), false, &left}, y{IrTypes::any(), false, &right};
    EXPECT(!irSameStorage(&x, &y));
}
