// Member type instantiation (substituteMemberType lives in constraints.h):
// a member's or field's types read at a receiver's type
// arguments, and the IrType -> TypeRef conversion type functions read.
#pragma once

#include "frontend/ast.h"
#include "ir/ir_type.h"
#include "semantic/symbol_table.h"

#include <optional>
#include <string>
#include <unordered_set>
#include <utility>

namespace azora {

/** Both plain and payload-carrying enums expose the active case's name. */
inline bool hasEnumName(const SymbolTable& table, const IrTypeNamed& type) {
    return table.lookupEnum(type.name) || (table.lookupSlot(type.name) && !table.lookupFail(type.name));
}

/** A field's type at [receiver]'s arguments. */
IrType instantiateField(Arena& arena, const StructType& owner, const IrTypeNamed& receiver, const StructField& field);
/** Call-site types of [function] on [receiver]; the registered function keeps its erased signature. */
FunctionSymbol instantiateMember(Arena& arena, const SymbolTable& table, const IrTypeNamed& receiver, const FunctionSymbol& function);
/** A spec member's signature where the receiver is [receiver]. */
SpecMethodSig instantiateSpecMember(Arena& arena, const SymbolTable& table, const IrTypeNamed& receiver, const SpecMethodSig& sig);
/** [receiver] seen as its ancestor spec [owner], its arguments passed along each parent. */
const IrTypeNamed* asAncestorSpec(Arena& arena, const SymbolTable& table, const IrTypeNamed& receiver, const std::string& owner,
                                  std::unordered_set<std::string>& seen);
/** The element type of [type] when `for … in` walks it by position, or none. */
IrType indexedElementType(Arena& arena, const SymbolTable& table, const IrType& type);
/** The spec [actual] is through [conformance], or none. */
const IrTypeNamed* conformedSpec(Arena& arena, const IrTypeNamed& actual, const TraitConformance& conformance);
/** What the bracket constructor a sequence literal calls takes and builds for [target]. */
std::pair<IrType, IrType> literalFactoryTypes(Arena& arena, const SymbolTable& table, const IrTypeNamed& target, const FunctionSymbol& factory);
/** An inferred IR type back in the source form type functions read. */
TypeRef typeRefOf(Arena& arena, const IrType& type);
/** What `alloc .(…)` builds. */
Expr allocatedConstruction(Arena& arena, const SymbolTable& table, const Expr& value);

}  // namespace azora
