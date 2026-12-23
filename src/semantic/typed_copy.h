// A generic function as it reads with its type parameters given: a function of its own, declared under a name of its own.
#pragma once

#include "base/arena.h"
#include "frontend/ast.h"
#include "semantic/symbol_table.h"

#include <string>
#include <vector>

namespace azora {

struct TypedCopy {
    FuncDecl decl;
    FunctionSymbol symbol;
};

/**
 * [written], which [symbol] declares, with [arguments] for its type parameters, called [name]. A number given for a constant
 * parameter is written wherever the body reads it.
 */
TypedCopy typedCopy(Arena& arena, const FuncDecl& written, const FunctionSymbol& symbol, const std::string& name,
                    const std::vector<TypeRef>& arguments, const std::vector<TypeFunctionDecl>& typeFunctions);

}  // namespace azora
