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

/** Whether [ref] is `Any`, given by value or lent. */
bool isAnyRef(const TypeRef& ref);

/**
 * The type parameters of [written], and after them one for each parameter it takes as `Any`, called what it is written as
 * (`value: Any`): a copy may be told what those hold too.
 */
std::vector<std::string> toldParams(const FuncDecl& written);

/**
 * [written], which [symbol] declares, with [arguments] for its type parameters, called [name]. A number given for a constant
 * parameter is written wherever the body reads it. Arguments past the type parameters say what its `Any`s hold (see toldParams).
 */
TypedCopy typedCopy(Arena& arena, const FuncDecl& written, const FunctionSymbol& symbol, const std::string& name,
                    const std::vector<TypeRef>& arguments, const std::vector<TypeFunctionDecl>& typeFunctions);

/**
 * [written], a member of the generic type [owner] with the parameters [ownerParams], with [arguments] for those and then for
 * its own, called [name]. It stays a member: what it is called on is an [owner] of the given types.
 */
TypedCopy typedMember(Arena& arena, const FuncDecl& written, const FunctionSymbol& symbol, const std::string& owner,
                      const std::vector<std::string>& ownerParams, const std::string& name, const std::vector<TypeRef>& arguments,
                      const std::vector<TypeFunctionDecl>& typeFunctions);

}  // namespace azora
