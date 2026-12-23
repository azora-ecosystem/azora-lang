#include "frontend/test_scopes.h"

#include "base/text.h"

#include <type_traits>

namespace azora {

namespace {

/** The test scope of [program] that [item] is written in, or none. */
const TestScope* scopeOf(const Program& program, const TopLevel& item) {
    int32_t line = lineOf(item);
    for (const TestScope& scope : program.testScopes) {
        if (scope.firstLine <= line && line <= scope.lastLine) return &scope;
    }
    return nullptr;
}

}  // namespace

int32_t lineOf(const TopLevel& item) {
    return std::visit(
        [](const auto& node) -> int32_t {
            using Node = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<Node, std::monostate>) {
                return 0;
            } else if constexpr (std::is_same_v<Node, TopLevelFunc*>) {
                return node->decl.line;
            } else {
                return node->line;
            }
        },
        item.v);
}

std::string onlyForTests(const std::string& name, Reach reach) {
    const char* tests = "any file";
    if (reach == Reach::CONFINED) tests = "this file";
    if (reach == Reach::PROTECTED) tests = "this folder";
    return "'" + substringAfterLast(name, "__") + "' is declared in a 'test scope' and can only be used from a test in " + tests;
}

bool isInTestScope(const Program& program, const TopLevel& item) { return scopeOf(program, item) != nullptr; }

Program withoutTests(const Program& program, bool shared /*= false*/) {
    Program out = program;
    out.items.clear();
    for (const TopLevel& item : program.items) {
        if (is<TopLevelTest>(item)) continue;
        const TestScope* scope = scopeOf(program, item);
        if (scope && !(shared && scope->visibility.reach != Reach::CONFINED)) {
            if (const TopLevelPack* pack = as<TopLevelPack>(item)) out.localPackNames.remove(pack->name);
            continue;
        }
        out.items.push_back(item);
    }
    return out;
}

}  // namespace azora
