// A literal such as [1, 2] has no element width of its own. Read it at the
// width another argument gives the shared parameter, before resolving it.
#pragma once

#include "semantic/type_resolver.h"

namespace azora::CollectionArguments {

inline bool needsContext(TypeResolver& resolver, const Expr& expr) {
    if (const auto* group = as<ExprGrouping>(expr)) return needsContext(resolver, group->expr);
    if (const auto* array = as<ExprArrayLiteral>(expr)) {
        if (array->elements.empty()) return true;
        for (const Expr& element : array->elements) {
            if (resolver.isUntypedLiteral(element) || resolver.takesItsTypeFromContext(element) || needsContext(resolver, element)) return true;
        }
        // An array made entirely of typed values already states its own width.
        return false;
    }
    return is<ExprMapLit>(expr) || is<ExprSetLiteral>(expr);
}

// Reuse types already checked. For a later argument only consult its
// declaration, never resolve the expression early or consume a value twice.
template <class Pattern>
IrType expected(TypeResolver& resolver, size_t index, const std::vector<Expr>& args, const std::vector<IrType>& earlier,
                const OrderedSet<std::string>& params, Pattern pattern, TypeResolver::Bindings bindings = {},
                const IrTypeNamed* receiver = nullptr) {
    TypeRef written = pattern(index);
    if (!written || !resolver.mentionsOwnTypeParameter(written, params)) return {};
    for (size_t j = 0; j < args.size(); j++) {
        if (j == index || !args[j] || resolver.isUntypedLiteral(args[j])) continue;
        TypeRef ref = pattern(j);
        if (!ref) continue;
        IrType type = j < index && j < earlier.size() ? earlier[j] : resolver.pathType(args[j]);
        if (!type) {
            TypeRef declared = resolver.declaredRefOf(args[j]);
            if (const auto* cast = as<ExprCast>(args[j]); cast && cast->kind == CastKind::STATIC) declared = cast->targetType;
            if (declared) type = IrTypes::resolve(resolver.arena, declared);
            else if (const auto* call = as<ExprCall>(args[j]); call && !call->receiver) {
                const auto* function = resolver.table.lookupFunction(call->callee);
                if (function && function->typeParams.empty()) type = function->returnType;
            }
        }
        if (type) resolver.unifyTypeArguments(ref, type, params, bindings);
    }
    TypeRef known = receiver ? resolver.boundMemberParameter(written, *receiver, params, bindings)
                             : resolver.boundParameterType(written, params, bindings);
    return known ? IrTypes::resolve(resolver.arena, known) : IrType{};
}

}  // namespace azora::CollectionArguments
