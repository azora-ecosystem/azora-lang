// Copies of values that are more than one block of plain data.
//
// `__isolated(v)` is an independent copy of `v`. The backends make one of a pack
// or an array whose parts are plain data, packs and arrays by copying blocks.
// Everything else has a part only the program knows how to copy: which case a
// value of a variant enum is, which pack a spec's value is, what a pack's own
// `clone` does, how many values the block behind a pack's pointer holds. Such a copy is a function made here, one for each type a program
// copies, so that every backend makes the same copy.
//
// Behind a spec's value the type arguments of a generic pack are not known where
// it is copied. The value knows them: it carries what each stored type parameter
// is destroyed as (see the IR generator's drop descriptors), and is copied by
// the same.
//
// This runs after the ownership pass, which decides where a value is copied.
#pragma once

#include "base/arena.h"
#include "base/ordered.h"
#include "ir/ir.h"

#include <functional>
#include <string>
#include <vector>

namespace azora {
namespace ValueCopies {

/** What the name of the member that copies a spec's value starts with; the spec's name follows. */
inline constexpr const char* COPIED_VIEW = "__copy_";

/** What the program tells besides its code. */
struct Facts {
    /** The type parameters each pack's own `clone` takes a descriptor of, by the function's name. */
    OrderedMap<std::string, std::vector<std::string>> cloners;
    /** The specs whose values separately compiled code copies. */
    OrderedSet<std::string> specs;
};

struct Lowered {
    IrProgram program;
    /** Whether a copy goes by the descriptor a value carries: any of the program's [described] types may be asked for. */
    bool described = false;
};

/** [program] with a function for each copy the backends cannot make by themselves. [copied]: whether a type is `Copy`. */
Lowered lower(Arena& arena, const IrProgram& program, const std::function<bool(const IrType&)>& copied, const Facts& facts);

}  // namespace ValueCopies
}  // namespace azora
