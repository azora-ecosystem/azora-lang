// What answers `inject T`: the program's `solo pack`s and the entries of its
// graphs, and the functions that build what they define.
#pragma once

#include "base/ordered.h"
#include "frontend/ast.h"

#include <optional>
#include <string>
#include <vector>

namespace azora {

/** One way to build a value `inject` answers with. */
struct Definition {
    /** The pack it builds. */
    std::string type;
    /** The graph it is an entry of; empty for a `solo pack` no graph builds. */
    std::string graph;
    ProviderLifetime lifetime = ProviderLifetime::SOLO;
    int32_t line = 0;
    /** The function that builds it. */
    std::string builder;
    /** The fields a `solo pack` no graph builds has no value for. */
    std::vector<std::string> missing = {};
};

/** The definitions of a program, by the name `inject` writes: a pack's, or a spec's one binds. */
struct Definitions {
    OrderedMap<std::string, std::vector<Definition>> byName;

    /** The definitions [name] may mean; none when nothing answers it. */
    const std::vector<Definition>& of(const std::string& name) const;
    /** The one definition [name] means, or null when none or several do. */
    const Definition* only(const std::string& name) const;

    /**
     * [program] with one function for each definition, which builds its value:
     * `func __singleton_Config(): Config = Config("https://api")`. The checker
     * reads an entry's arguments there, and `inject` calls it.
     */
    static Program expand(Arena& arena, const Program& program, Definitions& out);

    /** A message for each ring of definitions that need each other to be built. */
    std::vector<std::string> cycles(Arena& arena, const Program& program) const;
};

/** What the function that builds [name] is called, by how long what it builds lives. */
std::string builderOf(const std::string& name, ProviderLifetime lifetime);

}  // namespace azora
