// Inlining of blocks passed to `inline` parameters.
//
// `rows.each { row -> … }` runs the block where it was written: the call is
// replaced by the member's own body, with the block's statements where the
// member calls the block. No closure is made and nothing is captured, so a
// member that walks something costs what the loop written by hand costs.
#pragma once

#include "base/arena.h"
#include "frontend/ast.h"
#include "semantic/symbol_table.h"

#include <string>
#include <vector>

namespace azora {
namespace InlineCallables {

/**
 * The program with every expandable call expanded.
 *
 * A call is expanded where it is a statement and its expansion means exactly
 * what the call means; any other keeps its block as a closure. A `break` or
 * `continue` that leaves the block has no meaning in a closure, so one in a
 * block that stays a closure is added to [errors].
 */
Program apply(Arena& arena, const Program& program, SymbolTable& table, std::vector<std::string>& errors);

}  // namespace InlineCallables
}  // namespace azora
