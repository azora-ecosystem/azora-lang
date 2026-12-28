// One program's LLVM module as parts that compile on their own and link into
// the same program, so a build can keep each part's object file and compile
// again only the parts an edit changed.
//
// Every function the program defines is in exactly one part, chosen by a hash
// of its name. The program's variables live in a part of their own
// (globals.ll); the other parts declare what they use from elsewhere.
//
// A part's text depends only on what it holds. Names the code generator
// numbers over the whole program - string constants (`@.str.N`), drop
// functions, closure and task bodies and their context types - are copied
// into each part that uses them, private to it and numbered again by where
// the part first uses them. None of them is ever compared by address, so the
// copies behave as the one did. The compiler's runtime functions are given to
// every part that calls them as `linkonce_odr`, and so are the names of enum
// variants (`@__azora_variant.<name>`), whose addresses are compared: the
// linker keeps one of each.
#pragma once

#include "base/ordered.h"

#include <cstdint>
#include <string>
#include <vector>

namespace azora {
namespace LlvmUnits {

/** One part: its file name and its LLVM module text. */
struct Part {
    std::string name;
    std::string text;
};

/** The file the program's variables are defined in. */
inline const char* const GLOBALS = "globals.ll";

/** [module], the code generator's output for a whole program, as [parts] function parts and GLOBALS. */
std::vector<Part> split(const std::string& module, int32_t parts);

/**
 * Only the functions of [module] that [placed] names, as [parts] parts, and
 * GLOBALS as the module defines it. Every other function the parts call is
 * declared, to be defined by another module.
 */
std::vector<Part> splitOnly(const std::string& module, int32_t parts, const OrderedSet<std::string>& placed,
                            const OrderedSet<std::string>& helpers = {});

/**
 * Numbered over the program and never compared by address: drop functions,
 * closure, task and C-callback bodies, and the generated `==`/`hash`,
 * valued-enum, `is` and `as?` helpers. A part keeps its own copy of each it
 * uses.
 */
bool isCopied(const std::string& name);

/**
 * What one module defines and declares: each function's `declare`, each
 * variable's `external` line and its definition as a part of its own would
 * give it, each named type's definition, and the module's own `declare`s.
 */
struct Listing {
    OrderedMap<std::string, std::string> functions;
    /** Functions the module keeps to itself (`internal`/`private`). */
    OrderedSet<std::string> localFunctions;
    OrderedMap<std::string, std::string> variables;
    OrderedMap<std::string, std::string> variableDefinitions;
    OrderedMap<std::string, std::string> types;
    OrderedMap<std::string, std::string> declarations;
};

Listing listing(const std::string& module);

/** The process owns the mutable globals and the permanent entry points. A
 * patch defines a new table of implementations and imports that same state. */
struct LiveModule {
    std::string text;
    std::vector<std::string> layout;
    bool takesArguments = false;
};
LiveModule liveModule(const std::string& module, const OrderedSet<std::string>& names, bool patch, bool windows = false);

/** The part the function [name] is defined in: FNV-1a of its UTF-8 bytes. */
int32_t partOf(const std::string& name, int32_t parts);

}  // namespace LlvmUnits
}  // namespace azora
