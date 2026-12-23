// Tuples that are only ever taken apart, as the values they hold.
//
// `for row in query { row.1.x += row.2.x }` and `let (id, at) = place()` build a
// tuple nobody keeps: it is made to be read by position. Such a tuple is never
// built. The local that would hold it becomes one local for each of its values,
// and the small function that makes it is written where it was called.
//
// This runs before the ownership pass, which then sees ordinary locals: a value
// built for the tuple is freed with its block, a borrowed one is left alone.
#pragma once

#include "base/arena.h"
#include "ir/ir.h"

#include <functional>
#include <string>

namespace azora {
namespace TupleLocals {

/**
 * [program] with each tuple local that is only read by position split into the
 * values it is made of. A tuple used whole anywhere is left as it is. [owns]:
 * a tuple's block has an owner, which frees it and the parts it was given.
 */
IrProgram split(Arena& arena, const IrProgram& program, const std::function<bool(const std::string&)>& returnsBorrow,
                const std::function<bool(const IrType&)>& copied, bool owns);

}  // namespace TupleLocals
}  // namespace azora
